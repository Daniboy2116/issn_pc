// SPDX-FileCopyrightText: Copyright 2025-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstdlib>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <thread>
#include <algorithm>
#include <optional>
#include <string>
#include <utility>
#include <vector>
#include "common/assert.h"
#include "common/debug.h"
#include "common/fault_monitor.h"
#include "common/thread.h"
#include "core/debug_state.h"
#include "core/emulator_settings.h"
#include "core/libraries/kernel/time.h"
#include "core/libraries/videoout/driver.h"
#include "core/libraries/videoout/videoout_error.h"
#include "imgui/renderer/imgui_core.h"
#include "issn_overlay.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/renderer_vulkan/vk_dlss.h"
#include "video_core/renderer_vulkan/vk_presenter.h"

extern std::unique_ptr<Vulkan::Presenter> presenter;
extern std::unique_ptr<AmdGpu::Liverpool> liverpool;

// issn 0.3.6: the runtime's disk read totals (src/runtime_file.c).
extern "C" void runtime_file_io_stats(std::uint64_t* bytes, std::uint64_t* read_ns,
                                      std::uint64_t* copy_ns, std::uint64_t* opened);

namespace Libraries::VideoOut {

constexpr static bool Is32BppPixelFormat(PixelFormat format) {
    switch (format) {
    case PixelFormat::A8R8G8B8Srgb:
    case PixelFormat::A8B8G8R8Srgb:
    case PixelFormat::A2R10G10B10:
    case PixelFormat::A2R10G10B10Srgb:
    case PixelFormat::A2R10G10B10Bt2020Pq:
        return true;
    default:
        return false;
    }
}

constexpr u32 PixelFormatBpp(PixelFormat pixel_format) {
    switch (pixel_format) {
    case PixelFormat::A16R16G16B16Float:
        return 8;
    default:
        return 4;
    }
}

VideoOutDriver::VideoOutDriver(u32 width, u32 height) {
    main_port.resolution.full_width = width;
    main_port.resolution.full_height = height;
    main_port.resolution.pane_width = width;
    main_port.resolution.pane_height = height;
    present_thread = std::jthread([&](std::stop_token token) { PresentThread(token); });
}

VideoOutDriver::~VideoOutDriver() = default;

int VideoOutDriver::Open(const ServiceThreadParams* params) {
    if (main_port.is_open) {
        return ORBIS_VIDEO_OUT_ERROR_RESOURCE_BUSY;
    }
    main_port.is_open = true;
    liverpool->SetVoPort(&main_port);
    return 1;
}

void VideoOutDriver::Close(s32 handle) {
    std::scoped_lock lock{mutex};

    // Mark as closed
    main_port.is_open = false;
    main_port.flip_rate = 0;
    main_port.prev_index = -1;

    // Clear port information
    std::memset(main_port.buffer_labels.data(), 0, sizeof(main_port.buffer_labels));
    std::memset(main_port.groups.data(), 0, sizeof(main_port.groups));
    std::memset(&main_port.vblank_status, 0, sizeof(main_port.vblank_status));
    main_port.flip_status = FlipStatus{};

    // Re-initialize buffers
    std::memset(main_port.buffer_slots.data(), 0, sizeof(main_port.buffer_slots));
    for (auto& buffer : main_port.buffer_slots) {
        buffer.group_index = -1;
    }

    // Clear events
    for (auto event : main_port.flip_events) {
        auto equeue = Kernel::GetEqueue(event);
        if (equeue != nullptr) {
            equeue->RemoveEvent(static_cast<u64>(OrbisVideoOutInternalEventId::Flip),
                                Kernel::OrbisKernelEvent::Filter::VideoOut);
        }
    }
    main_port.flip_events.clear();
    for (auto event : main_port.vblank_events) {
        auto equeue = Kernel::GetEqueue(event);
        if (equeue != nullptr) {
            equeue->RemoveEvent(static_cast<u64>(OrbisVideoOutInternalEventId::Vblank),
                                Kernel::OrbisKernelEvent::Filter::VideoOut);
        }
    }
    main_port.vblank_events.clear();
}

VideoOutPort* VideoOutDriver::GetPort(int handle) {
    if (handle != 1) [[unlikely]] {
        return nullptr;
    }
    return &main_port;
}

int VideoOutDriver::RegisterBuffers(VideoOutPort* port, s32 startIndex, void* const* addresses,
                                    s32 bufferNum, const BufferAttribute* attribute) {
    const s32 group_index = port->FindFreeGroup();
    if (group_index >= MaxDisplayBufferGroups) {
        return ORBIS_VIDEO_OUT_ERROR_NO_EMPTY_SLOT;
    }

    if (startIndex + bufferNum > MaxDisplayBuffers || startIndex > MaxDisplayBuffers ||
        bufferNum > MaxDisplayBuffers) {
        LOG_ERROR(Lib_VideoOut,
                  "Attempted to register too many buffers startIndex = {}, bufferNum = {}",
                  startIndex, bufferNum);
        return ORBIS_VIDEO_OUT_ERROR_INVALID_VALUE;
    }

    const s32 end_index = startIndex + bufferNum;
    if (bufferNum > 0 &&
        std::any_of(port->buffer_slots.begin() + startIndex, port->buffer_slots.begin() + end_index,
                    [](auto& buffer) { return buffer.group_index != -1; })) {
        return ORBIS_VIDEO_OUT_ERROR_SLOT_OCCUPIED;
    }

    if (attribute->reserved0 != 0 || attribute->reserved1 != 0) {
        LOG_ERROR(Lib_VideoOut, "Invalid reserved members");
        return ORBIS_VIDEO_OUT_ERROR_INVALID_VALUE;
    }
    if (attribute->aspect_ratio != 0) {
        LOG_ERROR(Lib_VideoOut, "Invalid aspect ratio = {}", attribute->aspect_ratio);
        return ORBIS_VIDEO_OUT_ERROR_INVALID_ASPECT_RATIO;
    }
    if (attribute->width > attribute->pitch_in_pixel) {
        LOG_ERROR(Lib_VideoOut, "Buffer width {} is larger than pitch {}", attribute->width,
                  attribute->pitch_in_pixel);
        return ORBIS_VIDEO_OUT_ERROR_INVALID_PITCH;
    }
    if (attribute->tiling_mode < TilingMode::Tile || attribute->tiling_mode > TilingMode::Linear) {
        LOG_ERROR(Lib_VideoOut, "Invalid tilingMode = {}",
                  static_cast<u32>(attribute->tiling_mode));
        return ORBIS_VIDEO_OUT_ERROR_INVALID_TILING_MODE;
    }

    LOG_INFO(Lib_VideoOut,
             "startIndex = {}, bufferNum = {}, pixelFormat = {}, aspectRatio = {}, "
             "tilingMode = {}, width = {}, height = {}, pitchInPixel = {}, option = {:#x}",
             startIndex, bufferNum, GetPixelFormatString(attribute->pixel_format),
             attribute->aspect_ratio, static_cast<u32>(attribute->tiling_mode), attribute->width,
             attribute->height, attribute->pitch_in_pixel, attribute->option);

    auto& group = port->groups[group_index];
    std::memcpy(&group.attrib, attribute, sizeof(BufferAttribute));
    group.is_occupied = true;

    for (u32 i = 0; i < bufferNum; i++) {
        const uintptr_t address = reinterpret_cast<uintptr_t>(addresses[i]);
        port->buffer_slots[startIndex + i] = VideoOutBuffer{
            .group_index = group_index,
            .address_left = address,
            .address_right = 0,
        };

        // Reset flip label also when registering buffer
        port->buffer_labels[startIndex + i] = 0;
        port->SignalVoLabel();

        presenter->RegisterVideoOutSurface(group, address);
        LOG_INFO(Lib_VideoOut, "buffers[{}] = {:#x}", i + startIndex, address);
    }

    return group_index;
}

int VideoOutDriver::UnregisterBuffers(VideoOutPort* port, s32 attributeIndex) {
    if (attributeIndex >= MaxDisplayBufferGroups || !port->groups[attributeIndex].is_occupied) {
        LOG_ERROR(Lib_VideoOut, "Invalid attribute index {}", attributeIndex);
        return ORBIS_VIDEO_OUT_ERROR_INVALID_VALUE;
    }

    auto& group = port->groups[attributeIndex];
    group.is_occupied = false;

    for (auto& buffer : port->buffer_slots) {
        if (buffer.group_index != attributeIndex) {
            continue;
        }
        buffer.group_index = -1;
    }

    return ORBIS_OK;
}

int VideoOutDriver::ChangeBufferAttribute(VideoOutPort* port, s32 attributeIndex,
                                          const BufferAttribute* attribute) {
    if (attributeIndex >= MaxDisplayBufferGroups || !port->groups[attributeIndex].is_occupied) {
        LOG_ERROR(Lib_VideoOut, "Invalid attribute index {}", attributeIndex);
        return ORBIS_VIDEO_OUT_ERROR_INVALID_VALUE;
    }

    if (attribute->reserved0 != 0 || attribute->reserved1 != 0) {
        LOG_ERROR(Lib_VideoOut, "Invalid reserved members");
        return ORBIS_VIDEO_OUT_ERROR_INVALID_VALUE;
    }
    if (attribute->aspect_ratio != 0) {
        LOG_ERROR(Lib_VideoOut, "Invalid aspect ratio = {}", attribute->aspect_ratio);
        return ORBIS_VIDEO_OUT_ERROR_INVALID_ASPECT_RATIO;
    }
    if (attribute->width > attribute->pitch_in_pixel) {
        LOG_ERROR(Lib_VideoOut, "Buffer width {} is larger than pitch {}", attribute->width,
                  attribute->pitch_in_pixel);
        return ORBIS_VIDEO_OUT_ERROR_INVALID_PITCH;
    }
    if (attribute->tiling_mode < TilingMode::Tile || attribute->tiling_mode > TilingMode::Linear) {
        LOG_ERROR(Lib_VideoOut, "Invalid tilingMode = {}",
                  static_cast<u32>(attribute->tiling_mode));
        return ORBIS_VIDEO_OUT_ERROR_INVALID_TILING_MODE;
    }

    LOG_INFO(Lib_VideoOut,
             "attributeIndex = {}, pixelFormat = {}, aspectRatio = {}, "
             "tilingMode = {}, width = {}, height = {}, pitchInPixel = {}, option = {:#x}",
             attributeIndex, GetPixelFormatString(attribute->pixel_format), attribute->aspect_ratio,
             static_cast<u32>(attribute->tiling_mode), attribute->width, attribute->height,
             attribute->pitch_in_pixel, attribute->option);

    std::unique_lock lock{port->port_mutex};
    std::memcpy(&port->groups[attributeIndex].attrib, attribute, sizeof(BufferAttribute));
    return 0;
}

/// SHADPS4_VO_EARLY_RELEASE=1 (see SubmitFlipInternal).
static bool VoEarlyRelease() {
    static const bool enabled = [] {
        const char* value = std::getenv("SHADPS4_VO_EARLY_RELEASE");
        return value && value[0] == '1';
    }();
    return enabled;
}

// issn: SHADPS4_PRESENT_ASAP, adapted from HayatoG/iss_pc PR #986 (e66bd35)
static bool PresentAsap() {
    static const bool enabled = [] {
        const char* value = std::getenv("SHADPS4_PRESENT_ASAP");
        const bool on = value && value[0] == '1';
        if (on) {
            LOG_INFO(Lib_VideoOut, "SHADPS4_PRESENT_ASAP=1");
        }
        return on;
    }();
    return enabled;
}

// issn-axy: frame generation without frame pacing: the game's frame goes to the screen half of
// the measured interval between game frames after the generated one (at most 25 ms).
static void PaceGeneratedFrame(std::chrono::steady_clock::time_point flip_start) {
    static std::chrono::steady_clock::time_point last_flip{};
    static double interval_ms = 16.6;
    const double since = std::chrono::duration<double, std::milli>(flip_start - last_flip).count();
    last_flip = flip_start;
    if (since > 2.0 && since < 100.0) {
        interval_ms = interval_ms * 0.9 + since * 0.1;
    }
    const auto target = flip_start + std::chrono::microseconds(
                                         static_cast<s64>(std::min(interval_ms * 0.5, 25.0) * 1000));
    if (std::chrono::steady_clock::now() < target) {
        std::this_thread::sleep_until(target);
    }
}

void VideoOutDriver::Flip(const Request& req, bool already_presented) {
    u64 present_ns = 0;
    if (!already_presented) {
        // Update HDR status before presenting.
        presenter->SetHDR(req.port->is_hdr);

        // Present the frame.
        const auto present_start = Common::FaultMonitor::Now();
        // "Fifo (half refresh)" / SHADPS4_VSYNC_DIVIDER (vk_swapchain.cpp): the same picture again,
        // so with FIFO it stays up exactly that many screen refreshes. The frame is held back from
        // reuse until the repeats are submitted: the game, running ahead in this mode, waits for a
        // free frame and would otherwise draw into it while it is still being shown (review 10-21).
        const u32 divider = Vulkan::VsyncDivider();
        IssnOverlay::NoteGameFrame(); // the FPS readout counts game frames, not the repeats
        // issn-axy: frame generation (issn_framegen.h): the frame made between the previous one and
        // this is shown first. With frame pacing it takes one of the frame's screen refreshes (72 FPS
        // on 144 Hz become 144); without, this frame follows half a frame interval later.
        const auto flip_clock = std::chrono::steady_clock::now();
        Vulkan::Frame* const generated = std::exchange(req.frame->generated, nullptr);
        if (generated) {
            presenter->Present(generated);
            // With V-Sync each present already waits for a refresh, so the game's frame follows the
            // generated one by one refresh. Sleeping here on top held the flip back and the game
            // dropped from ~70 to 48 FPS (test 10-30); pacing by time only without V-Sync.
            if (divider < 2 && !Vulkan::PresentWaitsForVsync()) {
                PaceGeneratedFrame(flip_clock);
            }
        }
        presenter->Present(req.frame, false, divider > 1);
        if (divider > 1) {
            for (u32 i = generated ? 2 : 1; i < divider; ++i) {
                DrawLastFrame();
            }
            presenter->ReleaseFrame(req.frame);
        }
        present_ns = Common::FaultMonitor::SinceNs(present_start);
    }

    // Update flip status.
    auto* port = req.port;
    {
        std::unique_lock lock{port->port_mutex};
        auto& flip_status = port->flip_status;
        Common::FaultMonitor::CountPresent(present_ns, flip_status.flip_pending_num);
        flip_status.count++;
        flip_status.process_time = Libraries::Kernel::sceKernelGetProcessTime();
        flip_status.tsc = Libraries::Kernel::sceKernelReadTsc();
        flip_status.flip_arg = req.flip_arg;
        flip_status.current_buffer = req.index;
        if (req.eop) {
            --flip_status.gc_queue_num;
        }
        --flip_status.flip_pending_num;
    }

    // Trigger flip events for the port.
    for (auto event : port->flip_events) {
        auto equeue = Kernel::GetEqueue(event);
        if (equeue != nullptr) {
            equeue->TriggerEvent(
                static_cast<u64>(OrbisVideoOutInternalEventId::Flip),
                Kernel::OrbisKernelEvent::Filter::VideoOut,
                reinterpret_cast<void*>(static_cast<u64>(OrbisVideoOutInternalEventId::Flip) |
                                        (req.flip_arg << 16)));
        }
    }

    // Reset prev flip label. With VO_EARLY_RELEASE it was released at submission, and the guest
    // may already have re-armed it for its next frame (label = 1 before that flip's IRQ):
    // resetting it here would trip the "Out of order flip IRQ" assert.
    if (!VoEarlyRelease() && port->prev_index != -1) {
        port->buffer_labels[port->prev_index] = 0;
        port->SignalVoLabel();
    }
    // save to prev buf index
    port->prev_index = req.index;

    // port: ISSN_FRAME_STATS=1 prints the frame rate every 5 s to stdout (the benchmark logs).
    static const bool frame_stats = [] {
        const char* v = std::getenv("ISSN_FRAME_STATS");
        return v && v[0] == '1';
    }();
    if (frame_stats) {
        using Clock = std::chrono::steady_clock;
        static Clock::time_point window_start = Clock::now(), last = window_start;
        static u32 frames = 0;
        static double worst_ms = 0.0;
        static u32 over_33 = 0;
        const auto now = Clock::now();
        const double frame_ms = std::chrono::duration<double, std::milli>(now - last).count();
        last = now;
        // issn 0.3.6: one line per slow frame with what happened during it, to tell streaming
        // (disk reads and copies into guest memory), guest faults, GPU waits and readbacks
        // apart (João's log 10-29: the spikes came with the game opening its b*.xpps blocks).
        static u64 prev_counters[Common::FaultMonitor::HitchCounterCount]{};
        static u64 prev_io[4]{};
        static u32 hitch_lines = 0;
        u64 counters[Common::FaultMonitor::HitchCounterCount];
        Common::FaultMonitor::HitchCounters(counters);
        u64 io[4];
        runtime_file_io_stats(&io[0], &io[1], &io[2], &io[3]);
        if (frame_ms > 45.0 && frame_ms < 5000.0 && hitch_lines < 400 && prev_io[0] != 0) {
            ++hitch_lines;
            const auto d = [&](u32 i) { return counters[i] - prev_counters[i]; };
            std::printf("Hitch: %.0f ms | disk %.1f MB, read %.1f ms, copy into game memory %.1f ms, "
                        "%llu files opened | faults read %llu write %llu | GPU waits %llu "
                        "(%.1f ms) wait-reg-mem %llu flip-label %llu | readbacks %llu (%.0f kB) "
                        "| draws %llu dispatches %llu submits %llu\n",
                        frame_ms, double(io[0] - prev_io[0]) / 1048576.0,
                        double(io[1] - prev_io[1]) / 1e6, double(io[2] - prev_io[2]) / 1e6,
                        (unsigned long long)(io[3] - prev_io[3]), (unsigned long long)d(0),
                        (unsigned long long)d(1), (unsigned long long)d(2), double(d(3)) / 1e6,
                        (unsigned long long)d(4), (unsigned long long)d(5),
                        (unsigned long long)d(6), double(d(7)) / 1024.0, (unsigned long long)d(8),
                        (unsigned long long)d(10), (unsigned long long)d(9));
        }
        std::memcpy(prev_counters, counters, sizeof(counters));
        std::memcpy(prev_io, io, sizeof(io));
        worst_ms = std::max(worst_ms, frame_ms);
        over_33 += frame_ms > 33.4 ? 1 : 0;
        ++frames;
        // issn 11-25: the window's frame times (1% low, median) and what the window did as a
        // whole, so a slow stretch without single hitches can be read too.
        static std::vector<float> times;
        static u64 window_counters[Common::FaultMonitor::HitchCounterCount]{};
        static bool window_primed = false;
        if (!window_primed) {
            std::memcpy(window_counters, counters, sizeof(counters));
            window_primed = true;
        }
        if (frame_ms < 5000.0) {
            times.push_back(static_cast<float>(frame_ms));
        }
        const double window_s = std::chrono::duration<double>(now - window_start).count();
        if (window_s >= 5.0) {
            double low1 = 0.0, median = 0.0;
            if (!times.empty()) {
                std::sort(times.begin(), times.end());
                median = times[times.size() / 2];
                const double p99 = times[std::min(times.size() - 1, times.size() * 99 / 100)];
                low1 = p99 > 0.0 ? 1000.0 / p99 : 0.0;
            }
            const auto w = [&](u32 i) { return counters[i] - window_counters[i]; };
            std::printf("Frame stats: %.1f FPS, 1%% low %.1f FPS, median %.1f ms, worst frame "
                        "%.1f ms, %u frames over 33 ms | faults read %llu write %llu, GPU waits "
                        "%.1f ms, readbacks %llu (%.1f MB), draws %llu dispatches %llu\n",
                        frames / window_s, low1, median, worst_ms, over_33,
                        (unsigned long long)w(0), (unsigned long long)w(1), double(w(3)) / 1e6,
                        (unsigned long long)w(6), double(w(7)) / 1048576.0,
                        (unsigned long long)w(8), (unsigned long long)w(10));
            {
                auto& why = Vulkan::Dlss::g_reset_why;
                u32 r[5];
                for (int i = 0; i < 5; ++i) {
                    r[i] = why[i].exchange(0, std::memory_order_relaxed);
                }
                if (r[0] + r[1] + r[2] + r[3] + r[4] != 0) {
                    std::printf("Frame stats: DLSS history resets %u (resolve gap %u, jitter mode "
                                "%u, jitter combo %u, eval gap %u, options %u)\n",
                                r[0] + r[1] + r[2] + r[3] + r[4], r[0], r[1], r[2], r[3], r[4]);
                }
            }
            const std::string cpu = Common::ThreadCpuSummary(window_s, 8);
            if (!cpu.empty()) {
                std::printf("Frame stats: %s\n", cpu.c_str());
            }
            std::fflush(stdout);
            window_start = now;
            frames = 0;
            worst_ms = 0.0;
            over_33 = 0;
            times.clear();
            std::memcpy(window_counters, counters, sizeof(counters));
        }
    }
}

void VideoOutDriver::DrawBlankFrame() {
    const auto empty_frame = presenter->PrepareBlankFrame(false);
    presenter->Present(empty_frame);
}

void VideoOutDriver::DrawLastFrame() {
    const auto frame = presenter->PrepareLastFrame();
    if (frame != nullptr) {
        presenter->Present(frame, true);
    }
}

bool VideoOutDriver::SubmitFlip(VideoOutPort* port, s32 index, s64 flip_arg,
                                bool is_eop /*= false*/) {
    {
        std::unique_lock lock{port->port_mutex};
        if (index != -1 && port->flip_status.flip_pending_num > 16) {
            LOG_ERROR(Lib_VideoOut, "Flip queue is full");
            return false;
        }

        if (is_eop) {
            ++port->flip_status.gc_queue_num;
        }
        ++port->flip_status.flip_pending_num; // integral GPU and CPU pending flips counter
        port->flip_status.submit_tsc = Libraries::Kernel::sceKernelReadTsc();
    }

    if (!is_eop) {
        // Non EOP flips can arrive from any thread so ask GPU thread to perform them
        liverpool->SendCommand([=, this]() { SubmitFlipInternal(port, index, flip_arg, is_eop); });
    } else {
        SubmitFlipInternal(port, index, flip_arg, is_eop);
    }

    return true;
}

void VideoOutDriver::SubmitFlipInternal(VideoOutPort* port, s32 index, s64 flip_arg, bool is_eop) {
    Vulkan::Frame* frame;
    if (index == -1) {
        frame = presenter->PrepareBlankFrame(false);
    } else {
        const auto& buffer = port->buffer_slots[index];
        ASSERT_MSG(buffer.group_index >= 0, "Trying to flip an unregistered buffer!");
        const auto& group = port->groups[buffer.group_index];
        frame = presenter->PrepareFrame(group, buffer.address_left);
        // SHADPS4_VO_EARLY_RELEASE=1: the presenter shows its own copy of the guest display
        // buffer, and PrepareFrame has just recorded that copy on the draw scheduler, ahead of
        // any later guest rendering into the buffer. So the buffer is free for the guest now,
        // not when the next flip is presented: its label (which the guest's command buffers wait
        // on before rendering into it) is released here. With the title's two display buffers
        // this turns "frame N+2 waits until N+1 is presented" into no wait. Flip status, flip
        // and vblank events are unchanged.
        if (VoEarlyRelease()) {
            port->buffer_labels[index] = 0;
            port->SignalVoLabel();
        }
    }

    {
        std::scoped_lock lock{mutex};
        requests.push({
            .frame = frame,
            .port = port,
            .flip_arg = flip_arg,
            .index = index,
            .eop = is_eop,
        });
    }
    if (PresentAsap()) {
        requests_cv.notify_one();
    }
}

void VideoOutDriver::PresentThread(std::stop_token token) {
    std::chrono::nanoseconds vblank_period(1000000000 / EmulatorSettings.GetVblankFrequency());

    Common::SetCurrentThreadName("shadPS4:PresentThread");
    Common::SetCurrentThreadRealtime(vblank_period);

    Common::AccurateTimer timer{vblank_period};

    const auto receive_request = [this] -> Request {
        std::scoped_lock lk{mutex};
        if (!requests.empty()) {
            const auto request = requests.front();
            requests.pop();
            return request;
        }
        return {};
    };

    // issn: SHADPS4_PRESENT_ASAP, adapted from HayatoG/iss_pc PR #986 (e66bd35)
    // Present finished frames between vblank ticks when the swapchain does not wait for the
    // display (Mailbox, Immediate). The guest still sees its flip (status, events, buffer label)
    // at the tick that would have taken the request, keeping flip rate and vblank timing unchanged.
    const bool present_asap = PresentAsap();
    std::optional<Request> shown_early; // on screen, the guest not yet told
    double present_ns_avg = 750'000.0;  // recent present time (exponential average)
    const auto note_present = [&](std::chrono::steady_clock::time_point begin) {
        const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now() - begin)
                            .count();
        present_ns_avg = present_ns_avg * 0.9 + static_cast<double>(ns) * 0.1;
    };

    u32 vblank_hz = EmulatorSettings.GetVblankFrequency();
    while (!token.stop_requested()) {
        // F3 -> Vblank Frequency applies live (user 10-21): the tick follows the setting.
        if (const u32 hz = EmulatorSettings.GetVblankFrequency(); hz != vblank_hz) [[unlikely]] {
            vblank_hz = hz;
            vblank_period = std::chrono::nanoseconds(1000000000 / hz);
            timer.SetInterval(vblank_period);
            LOG_INFO(Lib_VideoOut, "vblank_frequency now {} Hz", hz);
        }
        timer.Start();
        const auto tick_start = present_asap ? std::chrono::steady_clock::now()
                                             : std::chrono::steady_clock::time_point{};

        if (DebugState.IsGuestThreadsPaused()) {
            DrawLastFrame();
            timer.End();
            continue;
        }

        // Check if it's time to take a request.
        auto& vblank_status = main_port.vblank_status;
        const bool flip_due = vblank_status.count % (main_port.flip_rate + 1) == 0;
        if (shown_early) {
            // Already on screen: tell the guest at the tick that would have taken it.
            if (flip_due) {
                Flip(*shown_early, true);
                shown_early.reset();
                FRAME_END;
            }
        } else if (flip_due) {
            const auto request = receive_request();
            if (!request) {
                if (timer.GetTotalWait().count() < 0) { // Dont draw too fast
                    if (!main_port.is_open) {
                        DrawBlankFrame();
                    } else if (ImGui::Core::MustKeepDrawing()) {
                        DrawLastFrame();
                    }
                }
            } else {
                if (present_asap) {
                    const auto present_begin = std::chrono::steady_clock::now();
                    Flip(request);
                    note_present(present_begin);
                } else {
                    Flip(request);
                }
                FRAME_END;
            }
        }

        {
            // Needs lock here as can be concurrently read by `sceVideoOutGetVblankStatus`
            std::scoped_lock lock{main_port.vo_mutex};

            // Trigger flip events for the port
            for (auto event : main_port.vblank_events) {
                auto equeue = Kernel::GetEqueue(event);
                if (equeue != nullptr) {
                    equeue->TriggerEvent(
                        static_cast<u64>(OrbisVideoOutInternalEventId::Vblank),
                        Kernel::OrbisKernelEvent::Filter::VideoOut,
                        reinterpret_cast<void*>(
                            static_cast<u64>(OrbisVideoOutInternalEventId::Vblank) |
                            (vblank_status.count << 16)));
                }
            }

            // Update vblank status
            vblank_status.count++;
            vblank_status.process_time = Libraries::Kernel::sceKernelGetProcessTime();
            vblank_status.tsc = Libraries::Kernel::sceKernelReadTsc();
            main_port.vblank_cv.notify_all();
        }

        // issn: SHADPS4_PRESENT_ASAP, adapted from HayatoG/iss_pc PR #986 (e66bd35)
        // Until shortly before the next tick, show a frame the next flip tick would take.
        // The wait and the present stay inside this tick's interval so timer.End() keeps the
        // vblank rate; with FIFO (V-Sync) PresentsWithoutWait() is false and this does nothing.
        if (present_asap && !shown_early && presenter->PresentsWithoutWait() &&
            vblank_status.count % (main_port.flip_rate + 1) == 0) {
            const auto margin = std::chrono::nanoseconds(std::clamp<s64>(
                static_cast<s64>(2.0 * present_ns_avg) + 250'000, 300'000, 1'500'000));
            const auto deadline = tick_start + vblank_period - margin;
            if (std::chrono::steady_clock::now() < deadline) {
                std::unique_lock lk{mutex};
                if (requests_cv.wait_until(lk, deadline, [this] { return !requests.empty(); })) {
                    // Leave frame-generated flips for Flip() at the tick so PaceGeneratedFrame
                    // cannot sleep past the next vblank tick.
                    if (requests.front().frame != nullptr &&
                        requests.front().frame->generated == nullptr) {
                        shown_early = requests.front();
                        requests.pop();
                    }
                }
            }
            if (shown_early) {
                const auto present_begin = std::chrono::steady_clock::now();
                presenter->SetHDR(shown_early->port->is_hdr);
                IssnOverlay::NoteGameFrame();
                presenter->Present(shown_early->frame);
                note_present(present_begin);
            }
        }

        timer.End();
    }
}

} // namespace Libraries::VideoOut
