// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/sampling_profiler.h"


#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <windows.h>
#include <dbghelp.h>
#pragma comment(lib, "dbghelp.lib")

#include "common/logging/log.h"
#include "common/polyfill_thread.h"
#include "common/thread.h"
#include "common/types.h"

namespace Common::Perf {

namespace {

constexpr auto SampleInterval = std::chrono::milliseconds{4};
constexpr auto ReportInterval = std::chrono::seconds{30};
/// Off unless INFAMOUS_SAMPLER=2 (light) or 1 (full): only the draw, recording and
/// GPU command threads and the game's main thread (its first 8 minutes), the ones that set the
/// frame rate, every 20 ms (~150 samples a second in
/// all), reported each minute with function names from the PDB next to the exe. Every play
/// session then tells where these threads spend their time.
constexpr auto LightSampleInterval = std::chrono::milliseconds{20};
constexpr auto LightReportInterval = std::chrono::seconds{60};

enum class Mode { Off, Light, Full };
Mode SamplerMode() {
    static const Mode mode = [] {
        const char* env = std::getenv("INFAMOUS_SAMPLER");
        // Light by default (11-09): the draw thread and the game's main thread set the frame
        // rate now, and every session's log should say where they spend it. =0 turns it off.
        if (!env) {
            return Mode::Light;
        }
        return env[0] == '1' ? Mode::Full : env[0] == '2' ? Mode::Light : Mode::Off;
    }();
    return mode;
}
/// The half-minute reports stop after this long: by then they have seen the game in play.
/// Sampling goes on for the slow frame reports.
constexpr auto SamplingTime = std::chrono::minutes{8};
/// Recent samples kept per thread for slow frame reports: about 4 s.
constexpr size_t NumRecentSamples = 1024;
constexpr size_t NumTopSlowFrame = 8;
/// Threads run with a 2 MB stack, so this holds any of them whole.
constexpr size_t MaxStackCopy = 4_MB;
/// Unwinding reads a little around the frames it walks: below the stack pointer when it is set
/// from a frame pointer, and past the copy for the outermost frame. Room is left on both sides.
constexpr size_t StackCopyHeadroom = 64_KB;
constexpr size_t StackCopyGuard = 4_MB;
constexpr u32 MaxFrames = 96;

/// Nonvolatile registers, as numbered in unwind data, and where CONTEXT holds them.
DWORD64& Register(CONTEXT& context, u32 index) {
    return (&context.Rax)[index];
}

/// Returns false if unwinding the function could read memory through a register that doesn't
/// point into the copied stack. Unwinding reads relative to the frame register once a function
/// set one up, and a frame register that was never relocated can point anywhere.
bool FrameRegistersInRange(const RUNTIME_FUNCTION* function, u64 image_base, CONTEXT& context,
                           u64 copy_begin, u64 copy_end) {
    constexpr u8 UnwindFlagChainInfo = 0x4;
    for (u32 depth = 0; function && depth < 8; ++depth) {
        u32 unwind_data = function->UnwindData;
        if (unwind_data & 1) {
            // Points at the function entry whose unwind data this fragment shares.
            function = reinterpret_cast<const RUNTIME_FUNCTION*>(image_base + (unwind_data & ~1u));
            unwind_data = function->UnwindData;
        }
        const auto* info = reinterpret_cast<const u8*>(image_base + unwind_data);
        const u8 flags = info[0] >> 3;
        const u8 count_of_codes = info[2];
        const u8 frame_register = info[3] & 0xF;
        if (frame_register != 0) {
            const u64 value = Register(context, frame_register);
            if (value < copy_begin || value >= copy_end) {
                return false;
            }
        }
        if (!(flags & UnwindFlagChainInfo)) {
            break;
        }
        // The chained entry follows the unwind codes, which are padded to an even count.
        const u32 codes_size = ((count_of_codes + 1u) & ~1u) * sizeof(u16);
        function = reinterpret_cast<const RUNTIME_FUNCTION*>(info + 4 + codes_size);
    }
    return true;
}
constexpr size_t NumTopSelf = 15;
constexpr size_t NumTopOwn = 25;
constexpr size_t NumTopCalls = 20;
constexpr size_t NumTopInclusive = 80;
constexpr size_t NumTopAt = 150;

struct SampledThread {
    std::string name;
    DWORD thread_id{};
    HANDLE handle{};
    u64 stack_low{};
    u64 stack_high{};
    u64 samples{};
    /// Samples in code without unwind data and no emulator frame: the game's own code.
    u64 no_unwind{};
    /// Game threads: the game's frames are walked too, and samples counted by call chain, as
    /// the innermost emulator function (0 if none) and the game's return addresses after it.
    bool guest_chains_on{};
    std::map<std::array<u64, 8>, u64> guest_chains;
    /// Samples by function start: where the thread was, and every function on its stack.
    std::unordered_map<u64, u64> self;
    std::unordered_map<u64, u64> inclusive;
    /// Samples by the innermost function of the emulator itself on the stack, so time spent in
    /// the system libraries and drivers it calls, such as memcpy or locking, is counted for it.
    std::unordered_map<u64, u64> own;
    /// The same by the exact address in that function, to tell which of its lines the time is
    /// spent on once symbolized.
    std::unordered_map<u64, u64> own_at;
    /// For samples in a system library or driver, where in it, by the emulator function that
    /// called in: tells a copy from a lock or a driver call.
    std::unordered_map<u64, std::unordered_map<u64, u64>> own_calls;
    /// The last samples: when, the exact address in the innermost emulator function, and the
    /// system library or driver function it was in, if any.
    struct Recent {
        std::chrono::steady_clock::time_point time{};
        u64 at{};
        u64 callee{};
    };
    std::array<Recent, NumRecentSamples> recent{};
    size_t next_recent{};
};

class Sampler {
public:
    static Sampler& Instance() {
        static Sampler sampler;
        return sampler;
    }

    void Add(std::string_view name) {
        HANDLE handle{};
        if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &handle,
                             THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT |
                                 THREAD_QUERY_LIMITED_INFORMATION,
                             FALSE, 0)) {
            LOG_WARNING(Common, "Sampler: can't sample thread {}", name);
            return;
        }
        auto thread = std::make_unique<SampledThread>();
        thread->name = std::string{name};
        thread->guest_chains_on = name == "game" || name == "jobs";
        thread->thread_id = GetCurrentThreadId();
        thread->handle = handle;
        ULONG_PTR low{};
        ULONG_PTR high{};
        GetCurrentThreadStackLimits(&low, &high);
        thread->stack_low = low;
        thread->stack_high = high;

        std::scoped_lock lock{mutex};
        threads.push_back(std::move(thread));
        if (!worker.joinable()) {
            HMODULE exe = GetModuleHandleW(nullptr);
            const auto* dos_header = reinterpret_cast<const IMAGE_DOS_HEADER*>(exe);
            const auto* nt_headers = reinterpret_cast<const IMAGE_NT_HEADERS*>(
                reinterpret_cast<const u8*>(exe) + dos_header->e_lfanew);
            exe_begin = reinterpret_cast<u64>(exe);
            exe_end = exe_begin + nt_headers->OptionalHeader.SizeOfImage;
            LOG_INFO(Common, "Sampler: started, {} loaded at {:#x}", ModuleName(exe),
                     reinterpret_cast<u64>(exe));
            worker = std::jthread{[this](std::stop_token token) { Run(token); }};
        }
    }

    void ReportSlowFrame(std::chrono::steady_clock::time_point since) {
        std::scoped_lock lock{mutex};
        for (const auto& thread : threads) {
            // Samples by where in the emulator, and the library or driver function it called.
            std::map<std::pair<u64, u64>, u64> where;
            u64 total = 0;
            for (const auto& sample : thread->recent) {
                if (sample.time >= since && sample.at != 0) {
                    ++where[{sample.at, sample.callee}];
                    ++total;
                }
            }
            if (total == 0) {
                continue;
            }
            std::vector<std::pair<std::pair<u64, u64>, u64>> sorted(where.begin(), where.end());
            std::ranges::sort(sorted,
                              [](const auto& a, const auto& b) { return a.second > b.second; });
            std::string text;
            for (size_t i = 0; i < std::min(sorted.size(), NumTopSlowFrame); ++i) {
                const auto [location, samples] = sorted[i];
                const auto [at, callee] = location;
                text += fmt::format("\n  {:5.1f}% {}{}",
                                    static_cast<double>(samples) * 100.0 / total, Describe(at),
                                    callee ? fmt::format(" -> {}", Describe(callee)) : "");
            }
            LOG_WARNING(Common, "Sampler: slow frame, thread {} ({} samples):{}", thread->name,
                        total, text);
        }
    }

    void Remove() {
        const DWORD thread_id = GetCurrentThreadId();
        std::scoped_lock lock{mutex};
        std::erase_if(threads, [&](const auto& thread) {
            if (thread->thread_id != thread_id) {
                return false;
            }
            CloseHandle(thread->handle);
            return true;
        });
    }

private:
    Sampler() {
        // Committed up front, so unwinding never touches memory that isn't there.
        stack_buffer = static_cast<u8*>(
            VirtualAlloc(nullptr, StackCopyHeadroom + MaxStackCopy + StackCopyGuard,
                         MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        stack_copy = stack_buffer ? stack_buffer + StackCopyHeadroom : nullptr;
    }

    ~Sampler() {
        if (worker.joinable()) {
            worker.request_stop();
            worker.join();
        }
    }

    void Run(std::stop_token token) {
        Common::SetCurrentThreadName("InfamousSecondSon:Sampler");
        Common::SetCurrentThreadPriority(Common::ThreadPriority::High);
        HANDLE timer = CreateWaitableTimerExW(
            nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        const auto start = std::chrono::steady_clock::now();
        auto last_report = start;
        const bool light = SamplerMode() == Mode::Light;
        const auto interval = light ? LightSampleInterval : SampleInterval;
        const auto report_interval = light ? LightReportInterval : ReportInterval;
        while (!token.stop_requested()) {
            if (timer) {
                LARGE_INTEGER due{};
                due.QuadPart = -static_cast<LONGLONG>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(interval).count() / 100);
                SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
                WaitForSingleObject(timer, INFINITE);
            } else {
                Sleep(4);
            }

            std::scoped_lock lock{mutex};
            if (!stack_copy) {
                continue;
            }
            const auto now = std::chrono::steady_clock::now();
            aggregate = now - start < SamplingTime;
            for (auto& thread : threads) {
                // The light mode samples the game's main thread only while it reports: each
                // sample stops it for its stack copy.
                if (light && !aggregate && thread->guest_chains_on) {
                    continue;
                }
                SampleThread(*thread, now);
            }
            if (aggregate && now - last_report >= report_interval) {
                const double seconds = std::chrono::duration<double>(now - last_report).count();
                // The first report loads the PDB (~160 MB): below the game's threads, so on a
                // 4-core PC it doesn't take a core from them.
                Common::SetCurrentThreadPriority(Common::ThreadPriority::Low);
                for (auto& thread : threads) {
                    Report(*thread, seconds);
                }
                Common::SetCurrentThreadPriority(Common::ThreadPriority::High);
                last_report = now;
            }
        }
        if (timer) {
            CloseHandle(timer);
        }
    }

    void SampleThread(SampledThread& thread, std::chrono::steady_clock::time_point now) {
        // While the thread is stopped only copy its registers and stack: it may hold any lock,
        // so anything that could take one has to wait until it runs again.
        alignas(16) CONTEXT context{};
        context.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
        if (SuspendThread(thread.handle) == static_cast<DWORD>(-1)) {
            return;
        }
        if (!GetThreadContext(thread.handle, &context)) {
            ResumeThread(thread.handle);
            return;
        }
        const u64 rsp = context.Rsp;
        u64 copied{};
        if (rsp >= thread.stack_low && rsp < thread.stack_high) {
            copied = std::min<u64>(thread.stack_high - rsp, MaxStackCopy);
            std::memcpy(stack_copy, reinterpret_cast<const void*>(rsp), copied);
        } else if (MEMORY_BASIC_INFORMATION info{};
                   VirtualQuery(reinterpret_cast<LPCVOID>(rsp), &info, sizeof(info)) != 0 &&
                   info.State == MEM_COMMIT && (info.Protect & PAGE_READWRITE) != 0) {
            // Game threads run on stacks the game allocated: copied up to the end of the region.
            const u64 end = reinterpret_cast<u64>(info.BaseAddress) + info.RegionSize;
            copied = std::min<u64>(end - rsp, MaxStackCopy);
            std::memcpy(stack_copy, reinterpret_cast<const void*>(rsp), copied);
        }
        ResumeThread(thread.handle);

        std::array<u64, MaxFrames> functions{};
        std::array<u64, MaxFrames> pcs{};
        const u32 num_frames = Unwind(context, rsp, copied, functions, pcs, thread.guest_chains_on);
        if (num_frames == 0) {
            return;
        }
        auto& recent = thread.recent[thread.next_recent++ % NumRecentSamples];
        recent = {now, pcs[0], 0};
        for (u32 i = 0; i < num_frames; ++i) {
            if (functions[i] >= exe_begin && functions[i] < exe_end) {
                recent.at = i == 0 ? pcs[i] : pcs[i] - 1;
                recent.callee = i == 0 ? 0 : functions[0];
                break;
            }
        }
        if (!aggregate) {
            return;
        }
        ++thread.samples;
        ++thread.self[functions[0]];
        // No unwind data for the innermost frame and nothing of the emulator below it: the game's
        // own code (or a system leaf function).
        bool in_emulator = false;
        for (u32 i = 0; i < num_frames; ++i) {
            if (functions[i] >= exe_begin && functions[i] < exe_end) {
                in_emulator = true;
                ++thread.own[functions[i]];
                // Deeper frames hold the return address, one past the call.
                ++thread.own_at[i == 0 ? pcs[i] : pcs[i] - 1];
                if (i != 0) {
                    ++thread.own_calls[functions[i]][functions[0]];
                }
                break;
            }
        }
        if (!in_emulator && functions[0] == pcs[0]) {
            ++thread.no_unwind;
        }
        if (thread.guest_chains_on) {
            std::array<u64, 8> chain{};
            u32 out = 1;
            for (u32 i = 0; i < num_frames && out < chain.size(); ++i) {
                if (chain[0] == 0 && functions[i] >= exe_begin && functions[i] < exe_end) {
                    chain[0] = functions[i];
                } else if (IsGuestCode(pcs[i])) {
                    chain[out++] = pcs[i];
                }
            }
            ++thread.guest_chains[chain];
        }
        // Count each function once per sample, however deep it recursed.
        std::sort(functions.begin(), functions.begin() + num_frames);
        const auto end = std::unique(functions.begin(), functions.begin() + num_frames);
        for (auto it = functions.begin(); it != end; ++it) {
            ++thread.inclusive[*it];
        }
    }

    /// Walks the copied stack, filling in the start of each function on it, innermost first.
    /// The game's modules are mapped below 1 TB; the emulator and system libraries far above.
    bool IsGuestCode(u64 pc) const {
        return pc != 0 && pc < (1ull << 40) && (pc < exe_begin || pc >= exe_end);
    }

    u32 Unwind(CONTEXT& context, u64 rsp, u64 copied, std::array<u64, MaxFrames>& functions,
               std::array<u64, MaxFrames>& pcs, bool guest_frames) {
        const u64 copy_begin = reinterpret_cast<u64>(stack_copy);
        const u64 copy_end = copy_begin + copied;
        // Pointers into the stack, saved on it or held in registers, now point into the copy.
        const auto relocate = [&](u64 value) {
            return value >= rsp && value < rsp + copied ? value - rsp + copy_begin : value;
        };
        auto* words = reinterpret_cast<u64*>(stack_copy);
        for (u64 i = 0; i < copied / sizeof(u64); ++i) {
            words[i] = relocate(words[i]);
        }
        for (u32 reg = 0; reg < 16; ++reg) {
            Register(context, reg) = relocate(Register(context, reg));
        }

        u32 num_frames{};
        while (num_frames < MaxFrames) {
            const u64 pc = context.Rip;
            if (pc == 0) {
                break;
            }
            DWORD64 image_base{};
            const auto* function = RtlLookupFunctionEntry(pc, &image_base, nullptr);
            if (!function && guest_frames && IsGuestCode(pc)) {
                // The game's code has no unwind data but keeps frame pointers: the caller's
                // return address sits above the saved frame pointer.
                pcs[num_frames] = pc;
                functions[num_frames++] = pc;
                const u64 rbp = context.Rbp;
                if (copied == 0 || rbp < copy_begin || rbp + 2 * sizeof(u64) > copy_end) {
                    break;
                }
                const auto* frame = reinterpret_cast<const u64*>(rbp);
                context.Rip = frame[1];
                context.Rsp = rbp + 2 * sizeof(u64);
                context.Rbp = frame[0];
                if (context.Rbp <= rbp) {
                    // Frames go up the stack; anything else is not a frame pointer chain.
                    context.Rbp = 0;
                }
                continue;
            }
            if (!function && num_frames > 0) {
                // Only the innermost frame may lack unwind data. Further out it means the walk
                // went wrong, and its addresses can't be trusted.
                break;
            }
            pcs[num_frames] = pc;
            functions[num_frames++] = function ? image_base + function->BeginAddress : pc;
            if (copied == 0) {
                break;
            }
            if (function) {
                if (!FrameRegistersInRange(function, image_base, context, copy_begin, copy_end)) {
                    break;
                }
                PVOID handler_data{};
                DWORD64 establisher_frame{};
                RtlVirtualUnwind(UNW_FLAG_NHANDLER, image_base, pc,
                                 const_cast<PRUNTIME_FUNCTION>(function), &context, &handler_data,
                                 &establisher_frame, nullptr);
            } else {
                // Leaf function without unwind data: the return address is on top.
                if (context.Rsp < copy_begin || context.Rsp + sizeof(u64) > copy_end) {
                    break;
                }
                context.Rip = *reinterpret_cast<const u64*>(context.Rsp);
                context.Rsp += sizeof(u64);
            }
            if (context.Rsp < copy_begin || context.Rsp >= copy_end) {
                break;
            }
        }
        return num_frames;
    }

    void Report(SampledThread& thread, double seconds) {
        if (thread.samples == 0) {
            return;
        }
        LOG_INFO(Common, "Sampler: thread {}, {} samples over {:.0f} s, {:.1f}% in game code",
                 thread.name, thread.samples, seconds,
                 static_cast<double>(thread.no_unwind) * 100.0 /
                     static_cast<double>(thread.samples));
        const auto log_top = [&](std::string_view kind, const std::unordered_map<u64, u64>& counts,
                                 size_t count) {
            std::vector<std::pair<u64, u64>> sorted(counts.begin(), counts.end());
            const size_t num = std::min(count, sorted.size());
            std::partial_sort(sorted.begin(), sorted.begin() + num, sorted.end(),
                              [](const auto& a, const auto& b) { return a.second > b.second; });
            for (size_t i = 0; i < num; ++i) {
                const auto [address, samples] = sorted[i];
                LOG_INFO(Common, "Sampler: {} {} {:5.1f}% {}", thread.name, kind,
                         static_cast<double>(samples) * 100.0 / static_cast<double>(thread.samples),
                         Describe(address));
            }
        };
        const bool light = SamplerMode() == Mode::Light;
        log_top("self", thread.self, NumTopSelf);
        log_top("own", thread.own, NumTopOwn);
        log_top("total", thread.inclusive, light ? 30 : NumTopInclusive);
        log_top("at", thread.own_at, light ? 0 : NumTopAt);
        if (!light) {
            // The same by source line: the costs inside the big functions.
            std::unordered_map<std::string, u64> by_line;
            for (const auto& [address, samples] : thread.own_at) {
                by_line[LineOf(address)] += samples;
            }
            std::vector<std::pair<std::string, u64>> lines(by_line.begin(), by_line.end());
            const size_t num = std::min<size_t>(60, lines.size());
            std::partial_sort(lines.begin(), lines.begin() + num, lines.end(),
                              [](const auto& a, const auto& b) { return a.second > b.second; });
            for (size_t i = 0; i < num; ++i) {
                LOG_INFO(Common, "Sampler: {} line {:5.1f}% {}", thread.name,
                         static_cast<double>(lines[i].second) * 100.0 /
                             static_cast<double>(thread.samples),
                         lines[i].first);
            }
        }

        struct Call {
            u64 caller;
            u64 callee;
            u64 samples;
        };
        std::vector<Call> calls;
        for (const auto& [caller, callees] : thread.own_calls) {
            for (const auto& [callee, samples] : callees) {
                calls.push_back({caller, callee, samples});
            }
        }
        const size_t num_calls = std::min(NumTopCalls, calls.size());
        std::partial_sort(calls.begin(), calls.begin() + num_calls, calls.end(),
                          [](const Call& a, const Call& b) { return a.samples > b.samples; });
        for (size_t i = 0; i < num_calls; ++i) {
            LOG_INFO(Common, "Sampler: {} calls {:5.1f}% {} -> {}", thread.name,
                     static_cast<double>(calls[i].samples) * 100.0 /
                         static_cast<double>(thread.samples),
                     Describe(calls[i].caller), Describe(calls[i].callee));
        }

        if (!thread.guest_chains.empty()) {
            std::vector<std::pair<std::array<u64, 8>, u64>> chains(thread.guest_chains.begin(),
                                                                   thread.guest_chains.end());
            const size_t num = std::min<size_t>(20, chains.size());
            std::partial_sort(chains.begin(), chains.begin() + num, chains.end(),
                              [](const auto& a, const auto& b) { return a.second > b.second; });
            for (size_t i = 0; i < num; ++i) {
                const auto& [chain, samples] = chains[i];
                std::string text = chain[0] ? Describe(chain[0]) : std::string{"game"};
                for (size_t j = 1; j < chain.size() && chain[j] != 0; ++j) {
                    text += fmt::format(" <- {:#x}", chain[j]);
                }
                LOG_INFO(Common, "Sampler: {} chain {:5.1f}% {}", thread.name,
                         static_cast<double>(samples) * 100.0 /
                             static_cast<double>(thread.samples),
                         text);
            }
            thread.guest_chains.clear();
        }

        thread.samples = 0;
        thread.no_unwind = 0;
        thread.self.clear();
        thread.own.clear();
        thread.own_at.clear();
        thread.own_calls.clear();
        thread.inclusive.clear();
    }

    /// Names an address as module+offset, e.g. "InfamousSecondSon.exe+0x1a2b30".
    std::string Describe(u64 address) {
        HMODULE module{};
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                    GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                reinterpret_cast<LPCWSTR>(address), &module)) {
            return fmt::format("{:#x}", address);
        }
        const u64 offset = address - reinterpret_cast<u64>(module);
        if (address >= exe_begin && address < exe_end) {
            if (const auto name = SymbolName(address); !name.empty()) {
                return fmt::format("{} (+{:#x})", name, offset);
            }
        }
        return fmt::format("{}+{:#x}", ModuleName(module), offset);
    }

    /// The source file and line of an address of the exe ("?" without them).
    std::string LineOf(u64 address) {
        SymbolName(address); // loads the symbols
        IMAGEHLP_LINE64 line{};
        line.SizeOfStruct = sizeof(line);
        DWORD displacement{};
        if (symbols_ready && SymGetLineFromAddr64(GetCurrentProcess(), address, &displacement, &line)) {
            std::string_view file{line.FileName};
            if (const auto slash = file.find_last_of("\/"); slash != std::string_view::npos) {
                file = file.substr(slash + 1);
            }
            return fmt::format("{}:{}", file, line.LineNumber);
        }
        return "?";
    }

    /// The function at an address of the exe, from InfamousSecondSon.pdb beside it; empty
    /// without the PDB. Only the sampler thread uses DbgHelp.
    std::string SymbolName(u64 address) {
        if (!symbols_tried) {
            symbols_tried = true;
            SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_FAIL_CRITICAL_ERRORS |
                          SYMOPT_NO_PROMPTS | SYMOPT_LOAD_LINES);
            std::array<char, MAX_PATH> path{};
            const DWORD length = GetModuleFileNameA(nullptr, path.data(), MAX_PATH);
            std::string dir{path.data(), length};
            dir = dir.substr(0, dir.find_last_of("\\/"));
            symbols_ready = SymInitialize(GetCurrentProcess(), dir.c_str(), FALSE) &&
                            SymLoadModuleEx(GetCurrentProcess(), nullptr, path.data(), nullptr,
                                            exe_begin, static_cast<DWORD>(exe_end - exe_begin),
                                            nullptr, 0) != 0;
        }
        if (!symbols_ready) {
            return {};
        }
        if (const auto it = symbol_names.find(address); it != symbol_names.end()) {
            return it->second;
        }
        alignas(SYMBOL_INFO) std::array<u8, sizeof(SYMBOL_INFO) + 256> buffer{};
        auto* symbol = reinterpret_cast<SYMBOL_INFO*>(buffer.data());
        symbol->SizeOfStruct = sizeof(SYMBOL_INFO);
        symbol->MaxNameLen = 255;
        DWORD64 displacement{};
        std::string name;
        if (SymFromAddr(GetCurrentProcess(), address, &displacement, symbol)) {
            name = displacement ? fmt::format("{}+{:#x}", symbol->Name, displacement)
                                : std::string{symbol->Name};
        }
        symbol_names.emplace(address, name);
        return name;
    }

    std::string ModuleName(HMODULE module) {
        const auto it = module_names.find(module);
        if (it != module_names.end()) {
            return it->second;
        }
        std::array<char, MAX_PATH> path{};
        const DWORD length = GetModuleFileNameA(module, path.data(), MAX_PATH);
        std::string name{path.data(), length};
        if (const auto slash = name.find_last_of("\\/"); slash != std::string::npos) {
            name = name.substr(slash + 1);
        }
        module_names.emplace(module, name);
        return name;
    }

    std::mutex mutex;
    std::vector<std::unique_ptr<SampledThread>> threads;
    std::unordered_map<HMODULE, std::string> module_names;
    std::unordered_map<u64, std::string> symbol_names;
    bool symbols_tried{};
    bool symbols_ready{};
    u64 exe_begin{};
    u64 exe_end{};
    u8* stack_buffer{};
    u8* stack_copy{};
    /// Whether samples still go into the half-minute reports.
    bool aggregate{true};
    std::jthread worker;
};

} // Anonymous namespace

void SampleCurrentThread(std::string_view name) {
    // Full with INFAMOUS_SAMPLER=1 (settings.ini profiler = true): every 4 ms it suspends each
    // sampled thread (the GPU command, draw and game threads, the ones that set the frame rate)
    // and copies its stack, at high priority; a 4-core laptop CPU ran at 90-98%. Otherwise the
    // light mode (SamplerMode).
    const Mode mode = SamplerMode();
    if (mode == Mode::Off ||
        (mode == Mode::Light && name != "draw" && name != "recorder" && name != "gpu" &&
         name != "game")) {
        return;
    }
    Sampler::Instance().Add(name);
}

void StopSamplingCurrentThread() {
    Sampler::Instance().Remove();
}

void ReportSlowFrame(std::chrono::steady_clock::time_point since) {
    if (SamplerMode() != Mode::Full) {
        return;
    }
    Sampler::Instance().ReportSlowFrame(since);
}

} // namespace Common::Perf

