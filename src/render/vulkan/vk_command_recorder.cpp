// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <chrono>
#include <functional>
#include <limits>
#include <optional>
#include <immintrin.h>

#include "common/assert.h"
#include "common/sampling_profiler.h"
#include "common/thread.h"
#include "render/vulkan/vk_command_recorder.h"
#include "render/vulkan/vk_scheduler.h"

namespace Render::Vk {

namespace {

u64 NowNs() {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now().time_since_epoch())
                                .count());
}

constexpr u64 AlignUp(u64 value, u64 align) {
    return (value + align - 1) & ~(align - 1);
}

} // Anonymous namespace

vk::CommandBuffer RecordContext::Upload() {
    return scheduler->UploadCommandBufferHere();
}

CommandRecorder::CommandRecorder(Scheduler& scheduler)
    : ring{std::make_unique<u8[]>(Capacity)}, ctx{{}, &scheduler} {
    thread = std::jthread{[this](std::stop_token token) { Run(token); }};
}

CommandRecorder::~CommandRecorder() {
    Sync();
    thread.request_stop();
    wake.fetch_add(1, std::memory_order_seq_cst);
    wake.notify_all();
}

u8* CommandRecorder::Begin(RunFunc run, u32 payload_size) {
    const u64 size = AlignUp(sizeof(Header) + payload_size, Align);
    ASSERT_MSG(size <= Capacity / 4, "Recorded command too large: {} bytes", size);
    u64 offset = write_pos % Capacity;
    // A command doesn't wrap around the end of the ring: the rest is skipped instead.
    if (Capacity - offset < size) {
        WaitForSpace(Capacity - offset);
        auto* skip = reinterpret_cast<Header*>(ring.get() + offset);
        skip->run = nullptr;
        skip->size = static_cast<u32>(Capacity - offset);
        write_pos += Capacity - offset;
        offset = 0;
    }
    WaitForSpace(size);
    auto* header = reinterpret_cast<Header*>(ring.get() + offset);
    header->run = run;
    header->size = static_cast<u32>(size);
    pending_pos = write_pos + size;
    return ring.get() + offset + sizeof(Header);
}

void CommandRecorder::PublishNow() {
    published_pos = write_pos;
    published.store(write_pos, std::memory_order_seq_cst);
    if (sleeping.load(std::memory_order_seq_cst)) {
        wake.fetch_add(1, std::memory_order_seq_cst);
        wake.notify_one();
    }
}

void CommandRecorder::WaitForSpace(u64 needed) {
    // The read position the recording thread last stored is only loaded when the one seen
    // before doesn't leave room, so the two threads don't trade its cache line per command.
    if (write_pos + needed - seen_read_pos <= Capacity) {
        return;
    }
    seen_read_pos = read_pos.load(std::memory_order_acquire);
    if (write_pos + needed - seen_read_pos <= Capacity) {
        return;
    }
    // What was written but not published yet can't be waited for, so it is published first.
    published_pos = write_pos;
    published.store(write_pos, std::memory_order_seq_cst);
    wake.fetch_add(1, std::memory_order_seq_cst);
    wake.notify_one();
    const u64 start = NowNs();
    while (write_pos + needed - (seen_read_pos = read_pos.load(std::memory_order_acquire)) >
           Capacity) {
        std::this_thread::yield();
    }
    waits.fetch_add(1, std::memory_order_relaxed);
    wait_ns.fetch_add(NowNs() - start, std::memory_order_relaxed);
}

void CommandRecorder::Sync() {
    if (published_pos != write_pos) {
        PublishNow();
    }
    if (read_pos.load(std::memory_order_acquire) == write_pos) {
        seen_read_pos = write_pos;
        return;
    }
    const u64 start = NowNs();
    for (u32 spins = 0; read_pos.load(std::memory_order_acquire) != write_pos; ++spins) {
        if (spins < 256) {
            _mm_pause();
        } else {
            std::this_thread::yield();
        }
    }
    seen_read_pos = write_pos;
    waits.fetch_add(1, std::memory_order_relaxed);
    wait_ns.fetch_add(NowNs() - start, std::memory_order_relaxed);
}

CommandRecorder::Stats CommandRecorder::TakeStats() {
    return {
        .commands = commands.exchange(0, std::memory_order_relaxed),
        .waits = waits.exchange(0, std::memory_order_relaxed),
        .wait_ns = wait_ns.exchange(0, std::memory_order_relaxed),
        .busy_ns = busy_ns.exchange(0, std::memory_order_relaxed),
        .multi_draws = multi_draws.exchange(0, std::memory_order_relaxed),
        .multi_draw_calls = multi_draw_calls.exchange(0, std::memory_order_relaxed),
        .run_stops = {run_stops[0].exchange(0, std::memory_order_relaxed),
                      run_stops[1].exchange(0, std::memory_order_relaxed),
                      run_stops[2].exchange(0, std::memory_order_relaxed),
                      run_stops[3].exchange(0, std::memory_order_relaxed),
                      run_stops[4].exchange(0, std::memory_order_relaxed)},
        .breakers = TakeBreakers(),
    };
}

// The executable's base address (MSVC and lld-link define it).
extern "C" char __ImageBase;

std::array<CommandRecorder::Stats::Breaker, 8> CommandRecorder::TakeBreakers() {
    std::array<Stats::Breaker, NumBreakers> all{};
    for (size_t i = 0; i < NumBreakers; ++i) {
        const RunFunc key = breaker_keys[i].load(std::memory_order_relaxed);
        all[i] = {
            .rva = key ? static_cast<u64>(reinterpret_cast<uintptr_t>(key) -
                                          reinterpret_cast<uintptr_t>(&__ImageBase))
                       : 0,
            .before_draw = breaker_before[i].exchange(0, std::memory_order_relaxed),
            .after_draw = breaker_after[i].exchange(0, std::memory_order_relaxed),
        };
    }
    std::ranges::sort(all, std::greater{}, [](const Stats::Breaker& b) {
        return b.before_draw + b.after_draw;
    });
    std::array<Stats::Breaker, 8> top{};
    std::copy_n(all.begin(), top.size(), top.begin());
    return top;
}

void CommandRecorder::Run(std::stop_token token) {
    Common::SetCurrentThreadName("InfamousSecondSon:CommandRecorder");
    Common::Perf::SampleCurrentThread("recorder");
    Common::SetCurrentThreadPriority(Common::ThreadPriority::High);
    Common::PinCurrentThreadToPerformanceCores();
    Common::PreferOwnPhysicalCore(2);
    // On 8 hardware threads or fewer a batch came about as often as the spin lasted, so this
    // thread never slept and spun ~58% of a GTX 1650 laptop's bridge frames (11-02), next to the
    // draw recording thread that is the limit there. It sleeps after a short spin instead.
    const u32 max_spins = Common::FewCpuThreads() ? 64 : 2048;
    u64 pos = 0;
    while (!token.stop_requested()) {
        u64 end = published.load(std::memory_order_acquire);
        if (pos == end) {
            // Spins a little before sleeping: the next command mostly comes within microseconds.
            for (u32 spins = 0; spins < max_spins && pos == end; ++spins) {
                _mm_pause();
                end = published.load(std::memory_order_acquire);
            }
            if (pos == end) {
                sleeping.store(true, std::memory_order_seq_cst);
                const u32 woken = wake.load(std::memory_order_seq_cst);
                end = published.load(std::memory_order_seq_cst);
                if (pos == end && !token.stop_requested()) {
                    wake.wait(woken, std::memory_order_seq_cst);
                }
                sleeping.store(false, std::memory_order_relaxed);
                continue;
            }
        }
        const u64 start = NowNs();
        u64 count = 0;
        while (pos != end) {
            auto* header = reinterpret_cast<Header*>(ring.get() + pos % Capacity);
            const u32 size = header->size;
            if (header->run == &RunCallable<BindIndexCmd> && multi_draw_max != 0) {
                if (const u64 next = RecordDrawRun(pos, end); next != pos) {
                    pos = next;
                    read_pos.store(pos, std::memory_order_release);
                    continue;
                }
            }
            if (header->run) {
                header->run(ring.get() + pos % Capacity + sizeof(Header), ctx);
                ++count;
            }
            pos += size;
            read_pos.store(pos, std::memory_order_release);
        }
        commands.fetch_add(count, std::memory_order_relaxed);
        busy_ns.fetch_add(NowNs() - start, std::memory_order_relaxed);
    }
}

void CommandRecorder::CountBreaker(RunFunc run, bool after_draw) {
    for (size_t i = 0; i < NumBreakers; ++i) {
        RunFunc key = breaker_keys[i].load(std::memory_order_relaxed);
        if (key == nullptr) {
            breaker_keys[i].store(run, std::memory_order_relaxed);
            key = run;
        }
        if (key == run) {
            (after_draw ? breaker_after : breaker_before)[i].fetch_add(1,
                                                                       std::memory_order_relaxed);
            return;
        }
    }
}

u64 CommandRecorder::RecordDrawRun(u64 pos, u64 end) {
    // The same as making the commands one by one: each draw keeps its own index range and vertex
    // offset, the index buffer is bound where the first binding put it with the later ones'
    // offsets added to their first index, and it is left bound where the last one put it. Draws
    // of a run share instances and the first instance. Only commands already published are
    // looked at, and a run doesn't go past the end of the ring.
    const auto payload = [&](u64 at) { return ring.get() + at % Capacity + sizeof(Header); };
    const auto& first_bind = *reinterpret_cast<const BindIndexCmd*>(payload(pos));
    const u64 index_size = first_bind.type == vk::IndexType::eUint16 ? 2 : 4;
    boost::container::small_vector<vk::MultiDrawIndexedInfoEXT, 64> draws;
    const DrawIndexedCmd* first_draw = nullptr;
    vk::DeviceSize bound = first_bind.offset;
    vk::DeviceSize last_bound = bound;
    u64 at = pos;
    u64 run_end = pos;
    u64 num_commands = 0;
    u64 run_commands = 0;
    RunStop stop = RunStop::Published;
    while (at != end) {
        if (draws.size() == multi_draw_max) {
            stop = RunStop::MaxCount;
            break;
        }
        const auto* header = reinterpret_cast<const Header*>(ring.get() + at % Capacity);
        if (header->run == &RunCallable<BindIndexCmd>) {
            const auto& bind = *reinterpret_cast<const BindIndexCmd*>(payload(at));
            if (bind.buffer != first_bind.buffer || bind.type != first_bind.type ||
                bind.offset < first_bind.offset ||
                (bind.offset - first_bind.offset) % index_size != 0) {
                stop = RunStop::OtherBuffer;
                break;
            }
            bound = bind.offset;
        } else if (header->run == &RunCallable<DrawIndexedCmd>) {
            const auto& draw = *reinterpret_cast<const DrawIndexedCmd*>(payload(at));
            if (!first_draw) {
                first_draw = &draw;
            } else if (draw.instances != first_draw->instances ||
                       draw.first_instance != first_draw->first_instance) {
                stop = RunStop::OtherInstances;
                break;
            }
            const u64 first_index =
                u64{draw.first_index} + (bound - first_bind.offset) / index_size;
            if (first_index > std::numeric_limits<u32>::max()) {
                stop = RunStop::OtherBuffer;
                break;
            }
            draws.push_back({
                .firstIndex = static_cast<u32>(first_index),
                .indexCount = draw.indices,
                .vertexOffset = draw.vertex_offset,
            });
            last_bound = bound;
            run_end = at + header->size;
            run_commands = num_commands + 1;
        } else {
            stop = RunStop::OtherCommand;
            CountBreaker(header->run, !draws.empty());
            break;
        }
        ++num_commands;
        at += header->size;
    }
    // Counted for every try, runs of one draw too.
    run_stops[static_cast<u32>(stop)].fetch_add(1, std::memory_order_relaxed);
    if (draws.size() < 2) {
        return pos;
    }
    ctx.cmd.bindIndexBuffer(first_bind.buffer, first_bind.offset, first_bind.type);
    ctx.cmd.drawMultiIndexedEXT(static_cast<u32>(draws.size()), draws.data(),
                                first_draw->instances, first_draw->first_instance,
                                sizeof(vk::MultiDrawIndexedInfoEXT), nullptr);
    if (last_bound != first_bind.offset) {
        ctx.cmd.bindIndexBuffer(first_bind.buffer, last_bound, first_bind.type);
    }
    commands.fetch_add(run_commands, std::memory_order_relaxed);
    multi_draws.fetch_add(draws.size(), std::memory_order_relaxed);
    multi_draw_calls.fetch_add(1, std::memory_order_relaxed);
    return run_end;
}

void CommandRecorder::Replay(CommandSegment* segment) {
    Push([segment](RecordContext& ctx) { segment->Replay(ctx); });
}

CommandSegment::~CommandSegment() {
    Reset();
}

u8* CommandSegment::Begin(RunFunc run, u32 payload_size, DestroyFunc destroy) {
    const u64 size = AlignUp(sizeof(Header) + payload_size, Align);
    ASSERT_MSG(size <= ChunkSize, "Recorded command too large: {} bytes", size);
    if (chunks.empty()) {
        chunks.push_back(std::make_unique<u8[]>(ChunkSize));
    }
    if (ChunkSize - pos < size) {
        if (ChunkSize - pos >= sizeof(Header)) {
            reinterpret_cast<Header*>(chunks[chunk].get() + pos)->run = nullptr;
        }
        if (++chunk == chunks.size()) {
            chunks.push_back(std::make_unique<u8[]>(ChunkSize));
        }
        pos = 0;
    }
    auto* header = reinterpret_cast<Header*>(chunks[chunk].get() + pos);
    header->run = run;
    header->destroy = destroy;
    header->size = static_cast<u32>(size);
    pos += size;
    ++num_commands;
    return reinterpret_cast<u8*>(header + 1);
}

void CommandSegment::Replay(RecordContext& ctx) {
    // The worker is mostly done by the time the recording thread gets here.
    for (u32 spins = 0; !finished.load(std::memory_order_acquire); ++spins) {
        if (spins < 1024) {
            _mm_pause();
        } else {
            finished.wait(false, std::memory_order_acquire);
        }
    }
    for (size_t c = 0; c <= chunk && c < chunks.size(); ++c) {
        const u64 end = c == chunk ? pos : ChunkSize;
        u64 at = 0;
        while (at + sizeof(Header) <= end) {
            auto* header = reinterpret_cast<Header*>(chunks[c].get() + at);
            if (!header->run) {
                break;
            }
            header->run(reinterpret_cast<u8*>(header + 1), ctx);
            at += header->size;
        }
    }
    replayed.store(true, std::memory_order_release);
    replayed.notify_all();
}

void CommandSegment::Discard() {
    while (!finished.load(std::memory_order_acquire)) {
        finished.wait(false, std::memory_order_acquire);
    }
    for (size_t c = 0; c <= chunk && c < chunks.size(); ++c) {
        const u64 end = c == chunk ? pos : ChunkSize;
        u64 at = 0;
        while (at + sizeof(Header) <= end) {
            auto* header = reinterpret_cast<Header*>(chunks[c].get() + at);
            if (!header->run) {
                break;
            }
            if (header->destroy) {
                header->destroy(reinterpret_cast<u8*>(header + 1));
            }
            at += header->size;
        }
    }
    replayed.store(true, std::memory_order_release);
    replayed.notify_all();
}

void CommandSegment::Reset() {
    // Only once the recording thread is done with it (and its commands destroyed).
    while (!replayed.load(std::memory_order_acquire)) {
        replayed.wait(false, std::memory_order_acquire);
    }
    chunk = 0;
    pos = 0;
    num_commands = 0;
    finished.store(false, std::memory_order_relaxed);
}

vk::CommandBuffer RecordCmd::Direct() const {
    ASSERT_MSG(!t_record_segment, "A draw worker can't use the command buffer directly");
    return recorder ? scheduler->CommandBuffer() : direct;
}

void RecordCmd::pushDescriptorSetKHR(vk::PipelineBindPoint point, vk::PipelineLayout layout,
                                     u32 set, std::span<const vk::WriteDescriptorSet> writes) const {
    if (!recorder) {
        direct.pushDescriptorSetKHR(point, layout, set, writes);
        return;
    }
    RecordDescriptorWrites(point, layout, set, writes, {}, {});
}

void RecordCmd::updateAndBindDescriptorSet(vk::Device device, vk::PipelineBindPoint point,
                                           vk::PipelineLayout layout, vk::DescriptorSet dst_set,
                                           std::span<vk::WriteDescriptorSet> writes) const {
    if (!recorder) {
        for (auto& write : writes) {
            write.dstSet = dst_set;
        }
        device.updateDescriptorSets(writes, {});
        direct.bindDescriptorSets(point, layout, 0, dst_set, {});
        return;
    }
    // The update is a driver call as costly as a push, so it is made on the recording thread
    // too. Only that thread uses the set until the command buffer is submitted.
    RecordDescriptorWrites(point, layout, 0, writes, device, dst_set);
}

void RecordCmd::RecordDescriptorWrites(vk::PipelineBindPoint point, vk::PipelineLayout layout,
                                       u32 set, std::span<const vk::WriteDescriptorSet> writes,
                                       vk::Device device, vk::DescriptorSet dst_set) const {
    // Laid out as the writes, then the image, buffer and texel buffer infos they point to, in
    // order, which the recording thread points them at again.
    size_t num_images = 0, num_buffers = 0, num_texels = 0;
    for (const auto& write : writes) {
        if (write.pImageInfo) {
            num_images += write.descriptorCount;
        } else if (write.pBufferInfo) {
            num_buffers += write.descriptorCount;
        } else if (write.pTexelBufferView) {
            num_texels += write.descriptorCount;
        }
    }
    struct Head {
        vk::PipelineBindPoint point;
        vk::PipelineLayout layout;
        u32 set;
        u32 num_writes;
        /// With a set to write into, the writes update it and it is bound; without, pushed.
        vk::Device device;
        vk::DescriptorSet dst_set;
    };
    const size_t writes_offset = AlignUp(sizeof(Head), alignof(vk::WriteDescriptorSet));
    const size_t images_offset =
        AlignUp(writes_offset + writes.size() * sizeof(vk::WriteDescriptorSet),
                alignof(vk::DescriptorImageInfo));
    const size_t buffers_offset =
        AlignUp(images_offset + num_images * sizeof(vk::DescriptorImageInfo),
                alignof(vk::DescriptorBufferInfo));
    const size_t texels_offset =
        AlignUp(buffers_offset + num_buffers * sizeof(vk::DescriptorBufferInfo),
                alignof(vk::BufferView));
    const size_t total = texels_offset + num_texels * sizeof(vk::BufferView);

    const auto run = [](u8* payload, RecordContext& ctx) {
        const auto* head = reinterpret_cast<const Head*>(payload);
        auto* out_writes = reinterpret_cast<vk::WriteDescriptorSet*>(
            payload + AlignUp(sizeof(Head), alignof(vk::WriteDescriptorSet)));
        if (head->dst_set) {
            for (u32 i = 0; i < head->num_writes; ++i) {
                out_writes[i].dstSet = head->dst_set;
            }
            head->device.updateDescriptorSets(std::span{out_writes, head->num_writes}, {});
            ctx.cmd.bindDescriptorSets(head->point, head->layout, head->set, head->dst_set, {});
            return;
        }
        ctx.cmd.pushDescriptorSetKHR(head->point, head->layout, head->set,
                                     std::span{out_writes, head->num_writes});
    };
    CommandSegment* const segment = t_record_segment;
    u8* payload = segment ? segment->Begin(run, static_cast<u32>(total))
                          : recorder->Begin(run, static_cast<u32>(total));
    new (payload) Head{point, layout, set, static_cast<u32>(writes.size()), device, dst_set};
    auto* out_writes = reinterpret_cast<vk::WriteDescriptorSet*>(payload + writes_offset);
    auto* images = reinterpret_cast<vk::DescriptorImageInfo*>(payload + images_offset);
    auto* buffers = reinterpret_cast<vk::DescriptorBufferInfo*>(payload + buffers_offset);
    auto* texels = reinterpret_cast<vk::BufferView*>(payload + texels_offset);
    for (size_t i = 0; i < writes.size(); ++i) {
        vk::WriteDescriptorSet write = writes[i];
        const u32 count = write.descriptorCount;
        if (write.pImageInfo) {
            std::memcpy(images, write.pImageInfo, count * sizeof(vk::DescriptorImageInfo));
            write.pImageInfo = images;
            images += count;
        } else if (write.pBufferInfo) {
            std::memcpy(buffers, write.pBufferInfo, count * sizeof(vk::DescriptorBufferInfo));
            write.pBufferInfo = buffers;
            buffers += count;
        } else if (write.pTexelBufferView) {
            std::memcpy(texels, write.pTexelBufferView, count * sizeof(vk::BufferView));
            write.pTexelBufferView = texels;
            texels += count;
        }
        // The ring doesn't move, so pointers into it stay good until the command is recorded.
        new (out_writes + i) vk::WriteDescriptorSet(write);
    }
    if (!segment) {
        recorder->Publish();
    }
}

void RecordCmd::NoteCopy() const {
    if (scheduler) {
        scheduler->NoteGap(&Scheduler::GapCounts::copies);
    }
}

void RecordCmd::pipelineBarrier2(const vk::DependencyInfo& info) const {
    if (scheduler) {
        using G = Scheduler::GapCounts;
        scheduler->NoteGap(&G::barriers);
        scheduler->NoteGap(&G::image_barriers, info.imageMemoryBarrierCount);
        bool full = false;
        const auto all = vk::PipelineStageFlagBits2::eAllCommands |
                         vk::PipelineStageFlagBits2::eBottomOfPipe;
        for (u32 i = 0; i < info.imageMemoryBarrierCount; ++i) {
            const auto& b = info.pImageMemoryBarriers[i];
            scheduler->NoteGap(&G::layout_changes, b.oldLayout != b.newLayout ? 1 : 0);
            full |= static_cast<bool>(b.srcStageMask & all);
        }
        if (info.memoryBarrierCount) {
            full |= static_cast<bool>(info.pMemoryBarriers[0].srcStageMask & all);
        }
        scheduler->NoteGap(&G::full_waits, full ? 1 : 0);
    }
    if (!recorder) {
        direct.pipelineBarrier2(info);
        return;
    }
    ASSERT(info.memoryBarrierCount <= 1 && info.bufferMemoryBarrierCount == 0 && !info.pNext);
    std::optional<vk::MemoryBarrier2> memory;
    if (info.memoryBarrierCount) {
        memory = info.pMemoryBarriers[0];
    }
    boost::container::small_vector<vk::ImageMemoryBarrier2, 4> images(
        info.pImageMemoryBarriers, info.pImageMemoryBarriers + info.imageMemoryBarrierCount);
    const vk::DependencyFlags flags = info.dependencyFlags;
    Do([memory, images = std::move(images), flags](RecordContext& ctx) {
        vk::DependencyInfo dep{.dependencyFlags = flags};
        if (memory) {
            dep.memoryBarrierCount = 1;
            dep.pMemoryBarriers = &*memory;
        }
        dep.imageMemoryBarrierCount = static_cast<u32>(images.size());
        dep.pImageMemoryBarriers = images.data();
        ctx.cmd.pipelineBarrier2(dep);
    });
}

} // namespace Render::Vk
