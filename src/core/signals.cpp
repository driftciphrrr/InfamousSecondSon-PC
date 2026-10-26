// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <atomic>
#include <chrono>
#include <thread>
#include <fmt/format.h>
#include "common/arch.h"
#include "common/logging/log.h"
#include "common/thread.h"
#include "common/assert.h"
#include "common/decoder.h"
#include "common/signal_context.h"
#include "core/cpu_patches.h" // Windows static guest red-zone protection
#include "core/libraries/kernel/kernel.h"
#include "core/libraries/kernel/threads/exception.h"
#include "core/signals.h"
#include "emulator.h"

#ifdef _WIN32
#include <csignal>
#include <cstdlib>
#include <exception>
#include <process.h>
#include <windows.h>
#include <dbghelp.h>
#include "common/path_util.h"
#include "common/string_util.h"
static constexpr DWORD MS_VC_EXCEPTION = 0x406D1388;
#else
#include <csignal>
#include <pthread.h>
#ifdef ARCH_X86_64
#include <Zydis/Formatter.h>
#endif
#endif

namespace Core {

#if defined(_WIN32)

/// "module+offset" for a code address, or the bare address outside any module (game code).
static std::string DescribeAddress(u64 address) {
    HMODULE module = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(address), &module)) {
        return fmt::format("{:#x}", address);
    }
    wchar_t path[MAX_PATH]{};
    GetModuleFileNameW(module, path, MAX_PATH);
    const wchar_t* name = wcsrchr(path, L'\\');
    return fmt::format("{}+{:#x}", Common::UTF16ToUTF8(name ? name + 1 : path),
                       address - reinterpret_cast<u64>(module));
}

/// Walks the stack of a crashed thread from its context, as far as unwind data goes. Returns the
/// number of return addresses found.
static u32 WalkStack(CONTEXT context, u64* frames, u32 max_frames) {
    u32 count = 0;
    __try {
        while (count < max_frames && context.Rip != 0) {
            frames[count++] = context.Rip;
            DWORD64 image_base = 0;
            PRUNTIME_FUNCTION function = RtlLookupFunctionEntry(context.Rip, &image_base, nullptr);
            if (!function) {
                // A leaf function, or code without unwind data: the return address is on top.
                context.Rip = *reinterpret_cast<const u64*>(context.Rsp);
                context.Rsp += 8;
                continue;
            }
            void* handler_data = nullptr;
            DWORD64 establisher_frame = 0;
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, image_base, context.Rip, function, &context,
                             &handler_data, &establisher_frame, nullptr);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return count;
}

/// Writes a minidump of the whole process next to the log (pExp: the crash, or nullptr).
static bool WriteDump(const wchar_t* name, EXCEPTION_POINTERS* pExp) {
    using MiniDumpWriteDumpFn =
        BOOL(WINAPI*)(HANDLE, DWORD, HANDLE, MINIDUMP_TYPE, PMINIDUMP_EXCEPTION_INFORMATION,
                      PMINIDUMP_USER_STREAM_INFORMATION, PMINIDUMP_CALLBACK_INFORMATION);
    const HMODULE dbghelp = LoadLibraryW(L"dbghelp.dll");
    const auto write_dump =
        dbghelp ? reinterpret_cast<MiniDumpWriteDumpFn>(GetProcAddress(dbghelp, "MiniDumpWriteDump"))
                : nullptr;
    if (!write_dump) {
        return false;
    }
    const auto dump_path = Common::FS::GetUserPath(Common::FS::PathType::LogDir) / name;
    const HANDLE file = CreateFileW(dump_path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                    FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return false;
    }
    // Game threads run on stacks of the game's own, which Windows doesn't know as their stacks and
    // a dump leaves out: the 64 KiB above each thread's stack pointer is added.
    struct StackRanges {
        std::array<u64, 256> rsps{};
        u32 count{};
        u32 next{};
    } stacks;
    MINIDUMP_CALLBACK_INFORMATION callback_info{
        .CallbackRoutine = [](PVOID param, PMINIDUMP_CALLBACK_INPUT input,
                              PMINIDUMP_CALLBACK_OUTPUT output) -> BOOL {
            auto* ranges = static_cast<StackRanges*>(param);
            if (input->CallbackType == ThreadCallback) {
                if (ranges->count < ranges->rsps.size()) {
                    ranges->rsps[ranges->count++] = input->Thread.Context.Rsp;
                }
            } else if (input->CallbackType == MemoryCallback) {
                if (ranges->next < ranges->count) {
                    output->MemoryBase = ranges->rsps[ranges->next++] & ~u64{0xF};
                    output->MemorySize = 64 * 1024;
                }
            }
            return TRUE;
        },
        .CallbackParam = &stacks,
    };
    MINIDUMP_EXCEPTION_INFORMATION exception_info{
        .ThreadId = GetCurrentThreadId(),
        .ExceptionPointers = pExp,
        .ClientPointers = FALSE,
    };
    const auto type = static_cast<MINIDUMP_TYPE>(MiniDumpWithThreadInfo |
                                                 MiniDumpWithIndirectlyReferencedMemory |
                                                 MiniDumpWithUnloadedModules);
    const bool written = write_dump(GetCurrentProcess(), GetCurrentProcessId(), file, type,
                                    pExp ? &exception_info : nullptr, nullptr, &callback_info);
    CloseHandle(file);
    if (written) {
        LOG_CRITICAL(Debug, "Dump written to {}", dump_path.string());
    }
    return written;
}

/// Logs where a crash happened and writes a minidump next to the log, so a crash met while
/// playing can be found without reproducing it.
static void ReportCrash(EXCEPTION_POINTERS* pExp) {
    const auto* record = pExp->ExceptionRecord;
    const u64 rip = reinterpret_cast<u64>(record->ExceptionAddress);
    LOG_CRITICAL(Debug, "Crash: exception {:#x} in {} on thread {}", record->ExceptionCode,
                 DescribeAddress(rip), Common::GetCurrentThreadName());
    if (record->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && record->NumberParameters >= 2) {
        const auto kind = record->ExceptionInformation[0];
        LOG_CRITICAL(Debug, "Crash: {} of address {:#x}",
                     kind == 0 ? "read" : (kind == 1 ? "write" : "execution"),
                     record->ExceptionInformation[1]);
    }
    std::array<u64, 32> frames{};
    const u32 num_frames = WalkStack(*pExp->ContextRecord, frames.data(), frames.size());
    for (u32 i = 0; i < num_frames; ++i) {
        LOG_CRITICAL(Debug, "Crash: #{:02} {}", i, DescribeAddress(frames[i]));
    }
    WriteDump(L"crash.dmp", pExp);
}

namespace {
std::atomic<s64> g_last_frame_ms{0};
std::atomic<bool> g_hang_watch_started{false};

s64 NowMs() {
    return static_cast<s64>(GetTickCount64());
}
} // Anonymous namespace

void NoteFrameShown() {
    g_last_frame_ms.store(NowMs(), std::memory_order_relaxed);
    if (g_hang_watch_started.exchange(true, std::memory_order_relaxed)) {
        return;
    }
    // A frozen game (no frame shown for 8 s) writes hang.dmp with every thread's stack, once per
    // freeze: a freeze leaves no crash to report, and the player can only close the window.
    std::thread([] {
        Common::SetCurrentThreadName("InfamousSecondSon:HangWatch");
        bool reported = false;
        while (true) {
            std::this_thread::sleep_for(std::chrono::seconds(1));
            const s64 stalled = NowMs() - g_last_frame_ms.load(std::memory_order_relaxed);
            if (stalled < 8000) {
                reported = false;
                continue;
            }
            if (reported) {
                continue;
            }
            reported = true;
            LOG_CRITICAL(Debug, "Hang: no frame shown for {:.1f} s, writing hang.dmp",
                         stalled / 1000.0);
            Common::Log::Flush();
            WriteDump(L"hang.dmp", nullptr);
            Common::Log::Flush();
        }
    }).detach();
}

static LONG WINAPI SignalHandler(EXCEPTION_POINTERS* pExp) noexcept {
    using namespace Libraries::Kernel;
    const auto* signals = Signals::Instance();

    const bool use_static_windows_guest_red_zone_protection =
        WindowsGuestRedZoneProtection::IsStaticPatchingEnabled();
    DWORD code = 0;
    PVOID address = nullptr;

    if (pExp != nullptr && pExp->ExceptionRecord != nullptr) {
        code = pExp->ExceptionRecord->ExceptionCode;
        address = pExp->ExceptionRecord->ExceptionAddress;
    }

    Ucontext guest_context{pExp->ContextRecord};
    Siginfo guest_info{
        ._si_signo = 0,
        ._si_errno = 0,
        ._si_code = POSIX_SI_NOINFO,
        ._si_addr = (void*)guest_context.uc_mcontext.mc_rip,
    };

    bool handled = false;
    bool static_protection_exception = false; // Windows static guest red-zone protection
    switch (code) {
    case EXCEPTION_ACCESS_VIOLATION:
        guest_info._si_signo = POSIX_SIGSEGV;
        guest_info._si_code = POSIX_SEGV_MAPERR;
        static_protection_exception = true; // Windows static guest red-zone protection
        handled = signals->DispatchAccessViolation(
            pExp, reinterpret_cast<void*>(pExp->ExceptionRecord->ExceptionInformation[1]));
        break;
    case EXCEPTION_ILLEGAL_INSTRUCTION:
        guest_info._si_signo = POSIX_SIGILL;
        guest_info._si_code = POSIX_ILL_ILLOPC;
        static_protection_exception = true; // Windows static guest red-zone protection
        handled = signals->DispatchIllegalInstruction(pExp);
        break;
    case EXCEPTION_PRIV_INSTRUCTION: // Windows static guest red-zone protection
        if (use_static_windows_guest_red_zone_protection) {
            static_protection_exception = true;
        }
        // Also without it: a thread that ran an instruction while the CPU patches rewrote it
        // could decode a privileged one (GTX 1650 PC crash, 10-26); the patch handler resumes it
        // only where an instruction was patched.
        handled = signals->DispatchIllegalInstruction(pExp);
        break;
    case EXCEPTION_IN_PAGE_ERROR:
        guest_info._si_signo = POSIX_SIGBUS;
        guest_info._si_code = POSIX_BUS_ADRALN;
        break;
    case EXCEPTION_INT_DIVIDE_BY_ZERO:
        guest_info._si_signo = POSIX_SIGFPE;
        guest_info._si_code = POSIX_FPE_INTDIV;
        break;
    case EXCEPTION_INT_OVERFLOW:
        guest_info._si_signo = POSIX_SIGFPE;
        guest_info._si_code = POSIX_FPE_INTOVF;
        break;
    case EXCEPTION_FLT_DIVIDE_BY_ZERO:
        guest_info._si_signo = POSIX_SIGFPE;
        guest_info._si_code = POSIX_FPE_FLTDIV;
        break;
    case EXCEPTION_FLT_INVALID_OPERATION:
        guest_info._si_signo = POSIX_SIGFPE;
        guest_info._si_code = POSIX_FPE_FLTINV;
        break;
    case EXCEPTION_FLT_OVERFLOW:
        guest_info._si_signo = POSIX_SIGFPE;
        guest_info._si_code = POSIX_FPE_FLTOVF;
        break;
    case EXCEPTION_FLT_UNDERFLOW:
        guest_info._si_signo = POSIX_SIGFPE;
        guest_info._si_code = POSIX_FPE_FLTUND;
        break;
    case EXCEPTION_FLT_DENORMAL_OPERAND:
        guest_info._si_signo = POSIX_SIGFPE;
        guest_info._si_code = POSIX_FPE_FLTSUB; // i am not sure about this one
        break;
    case EXCEPTION_FLT_INEXACT_RESULT:
        guest_info._si_signo = POSIX_SIGFPE;
        guest_info._si_code = POSIX_FPE_FLTRES;
        break;
    case EXCEPTION_FLT_STACK_CHECK:
        guest_info._si_signo = POSIX_SIGILL;
        guest_info._si_code = POSIX_ILL_BADSTK; // i am not sure about this one either
        break;
    case EXCEPTION_BREAKPOINT:
    case EXCEPTION_SINGLE_STEP:
        guest_info._si_signo = POSIX_SIGTRAP;
        guest_info._si_code = POSIX_TRAP_BRKPT;
        break;
    case DBG_PRINTEXCEPTION_C:
    case DBG_PRINTEXCEPTION_WIDE_C:
        // Used by OutputDebugString functions.
        return EXCEPTION_CONTINUE_EXECUTION;
    case MS_VC_EXCEPTION:
        LOG_DEBUG(Debug, "Pass MS_VC_EXCEPTION at {} to handler", address);
        return EXCEPTION_EXECUTE_HANDLER;
    default:
        break;
    }

    if (handled) {
        return EXCEPTION_CONTINUE_EXECUTION;
    }

    if (guest_info._si_signo != 0) {
        if (g_curthread &&
            g_curthread->DispatchSignal(guest_info._si_signo, &guest_info, &guest_context)) {
            return EXCEPTION_CONTINUE_EXECUTION;
        }
    }

    const bool report_unhandled =
        use_static_windows_guest_red_zone_protection ? static_protection_exception : true;
    if (report_unhandled) {
        LOG_CRITICAL(Debug, "Unhandled Exception code {:#x} at {}", code, address);
        if (code != EXCEPTION_BREAKPOINT && code != EXCEPTION_SINGLE_STEP) {
            static std::atomic_flag reported;
            if (!reported.test_and_set()) {
                ReportCrash(pExp);
            }
        }
        Common::Singleton<Core::Emulator>::Instance()->Shutdown();
    }

    return EXCEPTION_CONTINUE_SEARCH;
}

#else

void NoteFrameShown() {}

static std::string DisassembleInstruction(void* code_address) {
    char buffer[256] = "<unable to decode>";

#ifdef ARCH_X86_64
    ZydisDecodedInstruction instruction;
    ZydisDecodedOperand operands[ZYDIS_MAX_OPERAND_COUNT];
    const auto status =
        Common::Decoder::Instance()->decodeInstruction(instruction, operands, code_address);
    if (ZYAN_SUCCESS(status)) {
        ZydisFormatter formatter;
        ZydisFormatterInit(&formatter, ZYDIS_FORMATTER_STYLE_INTEL);
        ZydisFormatterFormatInstruction(&formatter, &instruction, operands,
                                        instruction.operand_count_visible, buffer, sizeof(buffer),
                                        reinterpret_cast<u64>(code_address), ZYAN_NULL);
    }
#endif

    return buffer;
}

static s32 NativeSiCodeToGuest(s32 sig, s32 code) {
    using namespace Libraries::Kernel;
    switch (sig) {
    case SIGUSR1:
        return POSIX_SI_LWP;
    case SIGSEGV:
        switch (code) {
        case SEGV_MAPERR:
            return POSIX_SEGV_MAPERR;
        case SEGV_ACCERR:
            return POSIX_SEGV_ACCERR;
        }
    case SIGBUS:
        switch (code) {
        case BUS_ADRALN:
            return POSIX_BUS_ADRALN;
        case BUS_ADRERR:
            return POSIX_BUS_ADRERR;
        case BUS_OBJERR:
            return POSIX_BUS_OBJERR;
        }
    case SIGILL:
        switch (code) {
        case ILL_ILLOPC:
            return POSIX_ILL_ILLOPC;
        case ILL_ILLOPN:
            return POSIX_ILL_ILLOPN;
        case ILL_ILLADR:
            return POSIX_ILL_ILLADR;
        case ILL_ILLTRP:
            return POSIX_ILL_ILLTRP;
        case ILL_PRVOPC:
            return POSIX_ILL_PRVOPC;
        case ILL_PRVREG:
            return POSIX_ILL_PRVREG;
        case ILL_COPROC:
            return POSIX_ILL_COPROC;
        case ILL_BADSTK:
            return POSIX_ILL_BADSTK;
        }
    case SIGFPE:
        switch (code) {
        case FPE_INTOVF:
            return POSIX_FPE_INTOVF;
        case FPE_INTDIV:
            return POSIX_FPE_INTDIV;
        case FPE_FLTDIV:
            return POSIX_FPE_FLTDIV;
        case FPE_FLTOVF:
            return POSIX_FPE_FLTOVF;
        case FPE_FLTUND:
            return POSIX_FPE_FLTUND;
        case FPE_FLTRES:
            return POSIX_FPE_FLTRES;
        case FPE_FLTINV:
            return POSIX_FPE_FLTINV;
        case FPE_FLTSUB:
            return POSIX_FPE_FLTSUB;
        }
    case SIGTRAP:
        switch (code) {
        case TRAP_BRKPT:
            return POSIX_TRAP_BRKPT;
        case TRAP_TRACE:
            return POSIX_TRAP_TRACE;
#ifdef __FreeBSD__
        case TRAP_DTRACE:
            return POSIX_TRAP_DTRACE;
#endif
        }

    default:
        return POSIX_SI_NOINFO;
    }
}

void SignalHandler(int sig, siginfo_t* info, void* raw_context) {
    using namespace Libraries::Kernel;
    auto* thread = g_curthread;
    const auto* signals = Signals::Instance();

    auto* code_address = Common::GetRip(raw_context);

    Ucontext context{info, reinterpret_cast<ucontext_t*>(raw_context)};
    Siginfo guest_info{};
    if (info) {
        guest_info = *reinterpret_cast<Siginfo*>(info);
        guest_info._si_signo = sig == SIGUSR1 ? 0 : NativeToOrbisSignal(info->si_signo);
        guest_info._si_errno = NativeToPosixErrno(info->si_errno);
        guest_info._si_code = NativeSiCodeToGuest(sig, info->si_code);
        guest_info._si_addr = (void*)context.uc_mcontext.mc_rip;
    }
    Siginfo* info_p = info ? &guest_info : nullptr;
    Ucontext* context_p = raw_context ? &context : nullptr;

    switch (sig) {
    case SIGSEGV:
    case SIGBUS: {
        const bool is_write = Common::IsWriteError(raw_context);
        const bool is_exec = Common::IsExecuteError(raw_context);
        if (!signals->DispatchAccessViolation(raw_context, info->si_addr)) {
            if (thread && thread->DispatchSignal(NativeToOrbisSignal(sig), info_p, context_p)) {
                return;
            }
            UNREACHABLE_MSG("Unhandled access violation at code address {}: {} address {}",
                            fmt::ptr(code_address),
                            is_write  ? "Write to"
                            : is_exec ? "Executed from"
                                      : "Read from",
                            fmt::ptr(info->si_addr));
        }
        break;
    }
    case SIGILL:
        if (signals->DispatchIllegalInstruction(raw_context)) {
            return;
        }
    case SIGFPE:
    case SIGTRAP:
    case SIGSYS: {
        if (thread && thread->DispatchSignal(NativeToOrbisSignal(sig), info_p, context_p)) {
            return;
        }

        UNREACHABLE_MSG("Unhandled signal {} at code address {}", sig, fmt::ptr(code_address));
    }
    case SIGSLEEP: {
        // Sleep thread until signal is received again
        sigset_t sigset;
        sigemptyset(&sigset);
        sigaddset(&sigset, SIGSLEEP);
        sigwait(&sigset, &sig);
        break;
    }
    case SIGUSR1:
        if (thread) {
            thread->DispatchPendingSignals(info_p, context_p);
        }
        break;
    default:
        UNREACHABLE_MSG("Unhandled signal {} at code address {}", sig, fmt::ptr(code_address));
    }
}

#endif

#if defined(_WIN32)
namespace {
std::atomic<bool> g_exit_reported{false};

/// Ends that never raise an exception (abort, std::terminate, a pure virtual call, the CRT's
/// invalid parameter check, exit) left a log that just stopped: they log where they came from,
/// write crash.dmp and flush the log first.
void ReportExit(const char* why, bool dump) {
    if (g_exit_reported.exchange(true)) {
        return;
    }
    LOG_CRITICAL(Debug, "Exit: {} on thread {}", why, Common::GetCurrentThreadName());
    CONTEXT context{};
    RtlCaptureContext(&context);
    std::array<u64, 32> frames{};
    const u32 num_frames = WalkStack(context, frames.data(), frames.size());
    for (u32 i = 0; i < num_frames; ++i) {
        LOG_CRITICAL(Debug, "Exit: #{:02} {}", i, DescribeAddress(frames[i]));
    }
    // Not on exit(): the log's writer may already be gone and Flush waits up to 5 s for it.
    if (dump) {
        Common::Log::Flush();
        WriteDump(L"crash.dmp", nullptr);
        Common::Log::Flush();
    }
}

void InstallExitReporters() {
    std::set_terminate([] {
        ReportExit("std::terminate (an exception nobody caught)", true);
        _exit(3);
    });
    std::signal(SIGABRT, [](int) {
        ReportExit("abort()", true);
        _exit(3);
    });
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    _set_purecall_handler([] {
        ReportExit("a pure virtual function call", true);
        _exit(3);
    });
    _set_invalid_parameter_handler(
        [](const wchar_t*, const wchar_t*, const wchar_t*, unsigned, uintptr_t) {
            ReportExit("an invalid parameter to a C runtime function", true);
            _exit(3);
        });
    // exit() from anywhere (the game's own exit, a library, the window closing): who called it.
    std::atexit([] { ReportExit("exit() called, the process is ending", false); });
}
} // Anonymous namespace
#endif

SignalDispatch::SignalDispatch() {
#if defined(_WIN32)
    ASSERT_MSG(handle = AddVectoredExceptionHandler(0, SignalHandler),
               "Failed to register exception handler.");
    InstallExitReporters();
#else
    struct sigaction action{};
    action.sa_sigaction = SignalHandler;
    action.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&action.sa_mask);

    ASSERT_MSG(
        sigaction(SIGSEGV, &action, nullptr) == 0 && sigaction(SIGBUS, &action, nullptr) == 0 &&
            sigaction(SIGILL, &action, nullptr) == 0 && sigaction(SIGFPE, &action, nullptr) == 0 &&
            sigaction(SIGTRAP, &action, nullptr) == 0 && sigaction(SIGSYS, &action, nullptr) == 0 &&
            sigaction(SIGUSR1, &action, nullptr) == 0 && sigaction(SIGSLEEP, &action, nullptr) == 0,
        "Failed to register signal handlers.");
#endif
}

void SignalDispatch::RemoveHandlers() {
    // asserting here would get into an infinite loop until too
    // many nested exceptions makes the OS kill the process
#if defined(_WIN32)
    if (!(RemoveVectoredExceptionHandler(handle))) {
        LOG_CRITICAL(Core, "Failed to remove exception handler.");
        std::quick_exit(1);
    }
#else
    struct sigaction action{};
    action.sa_handler = SIG_DFL;
    action.sa_flags = 0;
    sigemptyset(&action.sa_mask);

    if (!(sigaction(SIGSEGV, &action, nullptr) == 0 && sigaction(SIGBUS, &action, nullptr) == 0 &&
          sigaction(SIGILL, &action, nullptr) == 0 && sigaction(SIGFPE, &action, nullptr) == 0 &&
          sigaction(SIGTRAP, &action, nullptr) == 0 && sigaction(SIGSYS, &action, nullptr) == 0 &&
          sigaction(SIGUSR1, &action, nullptr) == 0 &&
          sigaction(SIGSLEEP, &action, nullptr) == 0)) {
        LOG_CRITICAL(Core, "Failed to remove signal handlers.");
        std::quick_exit(1);
    }
#endif
}

SignalDispatch::~SignalDispatch() {
    RemoveHandlers();
}

bool SignalDispatch::DispatchAccessViolation(void* context, void* fault_address) const {
    for (const auto& [handler, _] : access_violation_handlers) {
        if (handler(context, fault_address)) {
            return true;
        }
    }
    return false;
}

bool SignalDispatch::DispatchIllegalInstruction(void* context) const {
    for (const auto& [handler, _] : illegal_instruction_handlers) {
        if (handler(context)) {
            return true;
        }
    }
    return false;
}

} // namespace Core
