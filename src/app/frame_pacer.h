// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 RafaelNGP
#pragma once

#include <algorithm>
#include <cstdint>

namespace xc::app {

// A local output gate only: it never discards decoder input/reference updates.
// FPS=60 is deliberately uncapped to preserve the existing presentation path.
class FramePacer {
public:
    explicit FramePacer(int fps = 60) { setFps(fps); }

    void setFps(int fps) { fps_ = std::clamp(fps, 1, 60); reset(); }
    int fps() const { return fps_; }
    void reset() { hasPresented_ = false; lastPresentedUs_ = 0; }

    bool shouldPresent(uint64_t nowUs) {
        if (fps_ >= 60) return true;
        const uint64_t intervalUs = 1000000u / static_cast<uint64_t>(fps_);
        if (hasPresented_ && nowUs >= lastPresentedUs_ && nowUs - lastPresentedUs_ < intervalUs) return false;
        hasPresented_ = true;
        lastPresentedUs_ = nowUs;
        return true;
    }

private:
    int fps_ = 60;
    uint64_t lastPresentedUs_ = 0;
    bool hasPresented_ = false;
};

}  // namespace xc::app
