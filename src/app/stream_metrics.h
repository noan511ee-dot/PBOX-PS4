// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 RafaelNGP
#pragma once

#include <cstdint>

namespace xc::app {

// Receiver counters restart from zero when a new RTP session is created.
// Do not let unsigned subtraction turn that reset into a huge fake delta.
inline uint64_t counterDelta(uint64_t current, uint64_t previous) noexcept {
    return current >= previous ? current - previous : 0;
}

// Treat repeated local drops/late frames or work exceeding a 60 Hz frame
// budget as pipeline pressure; a single transient miss is not enough.
inline bool localVideoOverloaded(uint64_t droppedDelta, uint64_t lateDelta,
                                 uint64_t decodeAvgUs, uint64_t drawAvgUs) noexcept {
    constexpr uint64_t kFrameBudgetUs = 16667;
    return droppedDelta >= 3 || lateDelta >= 3 || decodeAvgUs > kFrameBudgetUs || drawAvgUs > kFrameBudgetUs;
}

// Before the first successful decode, the decoder watchdog starts from the
// first access unit, not from session setup. This avoids charging ICE/game
// startup time against a decoder that has not received video yet.
inline uint64_t videoDecodeWatchAgeMs(bool hasDecoded, bool hasFirstAccessUnit,
                                      uint64_t nowMs, uint64_t lastDecodeMs,
                                      uint64_t firstAccessUnitMs) noexcept {
    if (!hasDecoded && !hasFirstAccessUnit) return 0;
    const uint64_t startMs = hasDecoded ? lastDecodeMs : firstAccessUnitMs;
    return nowMs >= startMs ? nowMs - startMs : 0;
}

inline bool videoDecoderStalled(bool hasAccessUnits, uint64_t accessUnitAgeMs,
                                uint64_t decodeAgeMs, uint64_t recentMs,
                                uint64_t suspectMs) noexcept {
    return hasAccessUnits && accessUnitAgeMs < recentMs && decodeAgeMs >= suspectMs;
}

// RTP packet counters include retransmissions in `received` and count a gap
// once in `lost`; subtract recovered packets from both outstanding loss and
// the expected-packet denominator to avoid double-counting them.
inline double packetLossPercent(uint64_t received, uint64_t lost, uint64_t recovered) noexcept {
    const uint64_t outstanding = lost > recovered ? lost - recovered : 0;
    const double expected = static_cast<double>(received) + static_cast<double>(outstanding);
    return expected > 0.0 ? 100.0 * static_cast<double>(outstanding) / expected : 0.0;
}

// The UI's FPS is a presentation metric: count frames confirmed shown by the
// display, not decoded frames or calls to present().
inline double shownFps(uint64_t currentShown, uint64_t previousShown, double elapsedSeconds) noexcept {
    if (currentShown < previousShown || !(elapsedSeconds >= 0.05)) return 0.0;
    return static_cast<double>(currentShown - previousShown) / elapsedSeconds;
}

}  // namespace xc::app
