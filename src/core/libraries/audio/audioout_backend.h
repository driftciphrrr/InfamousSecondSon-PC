// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <memory>

namespace Libraries::AudioOut {

/// 0..1 on top of the volume setting, for every port: the cutscene skip fades the sound out and
/// back in (core/cutscene_skip.h).
inline std::atomic<float> g_fade_gain{1.0f};
/// Above 1: the ports take the game's buffers this many times faster than they play and drop
/// them, so the game's sound (and its dialogue, which waits for its lines to play) runs ahead.
/// The cutscene skip sets it while the screen is black.
inline std::atomic<float> g_fast_forward{1.0f};
struct PortOut;

class PortBackend {
public:
    virtual ~PortBackend() = default;

    /// Guaranteed to be called in intervals of at least port buffer time,
    /// with size equal to port buffer size.
    virtual void Output(void* ptr) = 0;

    virtual void SetVolume(const std::array<int, 8>& ch_volumes) = 0;
};

class AudioOutBackend {
public:
    AudioOutBackend() = default;
    virtual ~AudioOutBackend() = default;

    virtual std::unique_ptr<PortBackend> Open(PortOut& port) = 0;
};

class SDLAudioOut final : public AudioOutBackend {
public:
    std::unique_ptr<PortBackend> Open(PortOut& port) override;
};

class OpenALAudioOut final : public AudioOutBackend {
public:
    std::unique_ptr<PortBackend> Open(PortOut& port) override;
};

} // namespace Libraries::AudioOut
