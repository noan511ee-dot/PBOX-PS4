// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 RafaelNGP
#include "stream/rtcp_reporter.h"
#include "util/log.h"

#include <algorithm>
#include <chrono>
#include <vector>

namespace xc::stream {

namespace {

constexpr uint64_t kReportIntervalUs = 500000;
constexpr uint32_t kMinBitrate = 6000000;
// Loss is only treated as a congestion signal when the interval saw enough
// packets for the fraction to mean something: on a near-static picture an
// interval can hold a handful of packets, and one lost packet out of three
// reads as 33% and would needlessly cut the bitrate (blur, macroblocking).
constexpr uint32_t kMinLossSample = 24;
// Loss thresholds, as in libwebrtc's loss-based controller: above 10% cut
// at once; 5-10% is tolerated for one report (a burst NACK may already have
// repaired) but backs off gently if it persists, so a link that sits at
// moderate loss at the ceiling cannot stay there forever; under 2% climb.
constexpr double kHeavyLoss = 0.10;
constexpr double kModerateLoss = 0.05;
constexpr double kClimbLoss = 0.02;
// Reports (500 ms each) to wait after a cut before climbing again: the sender
// needs about an RTT to apply it and the bottleneck queue a moment to drain,
// so the very next clean-looking report proves little. One report is enough
// for that; waiting longer only stretches a brief dip into a visibly soft
// picture.
constexpr unsigned kClimbHoldReports = 1;
// After a cut the estimate remembers what the link was recently seen to carry
// cleanly (the receive rate of the last report with under 2% loss, plus 10%
// of headroom, and never above 90% of the level that was just cut). Below
// that it climbs fast, +50% per report: a brief dip is then repaired in two or
// three reports instead of creeping back, and the target is something the link
// actually delivered, not just a number that was once offered. At or above it
// it only probes, +5% of the ceiling per report, so finding the real limit
// again doesn't overshoot it.
constexpr unsigned kProbeDivisor = 20;

uint64_t nowUs() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch())
                                     .count());
}

uint16_t get16(const uint8_t* p) { return static_cast<uint16_t>((p[0] << 8) | p[1]); }
uint32_t get32(const uint8_t* p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
}
void put16(std::vector<uint8_t>& b, uint16_t v) {
    b.push_back(static_cast<uint8_t>(v >> 8));
    b.push_back(static_cast<uint8_t>(v));
}
void put32(std::vector<uint8_t>& b, uint32_t v) {
    for (int s = 24; s >= 0; s -= 8) b.push_back(static_cast<uint8_t>(v >> s));
}

}  // namespace

RtcpReporter::RtcpReporter(uint32_t clockRate, uint32_t maxBitrate)
    : clockRate_(clockRate), maxBitrate_(maxBitrate) {
    estimate_ = maxBitrate;
}

void RtcpReporter::onRtp(const uint8_t* d, size_t n, uint64_t now) {
    uint32_t ssrc = get32(d + 8);
    uint16_t seq = get16(d + 2);
    if (!started_ || ssrc != mediaSsrc_) {  // RFC 3550 A.1, without probation
        started_ = true;
        mediaSsrc_ = ssrc;
        baseSeq_ = seq;
        maxSeq_ = seq;
        cycles_ = 0;
        received_ = expectedPrior_ = receivedPrior_ = 0;
        haveTransit_ = false;
        jitter_ = 0;
    } else {
        uint16_t delta = static_cast<uint16_t>(seq - maxSeq_);
        if (delta < 0x8000) {  // in order, maybe with a gap
            if (seq < maxSeq_) cycles_ += 0x10000;
            maxSeq_ = seq;
        }
        // Older packets (reordered, retransmitted) only count as received.
    }
    ++received_;
    bytesSinceReport_ += n;

    // Interarrival jitter (A.8), in RTP clock units. Like libwebrtc, only
    // the first packet of each frame counts: the packets of one frame share a
    // timestamp but are sent over several milliseconds.
    uint32_t ts = get32(d + 4);
    if (haveTransit_ && ts == lastTimestamp_) return;
    int64_t arrival = static_cast<int64_t>(now * clockRate_ / 1000000u);
    int64_t transit = arrival - static_cast<int64_t>(ts);
    if (haveTransit_) {
        int64_t dt = transit - lastTransit_;
        if (dt < 0) dt = -dt;
        if (dt < static_cast<int64_t>(clockRate_)) jitter_ += (static_cast<double>(dt) - jitter_) / 16.0;
    }
    lastTransit_ = transit;
    lastTimestamp_ = ts;
    haveTransit_ = true;
}

void RtcpReporter::onRtcp(const uint8_t* d, size_t n, uint64_t now) {
    // A compound packet: walk it for the sender report.
    for (size_t off = 0; off + 4 <= n;) {
        uint8_t pt = d[off + 1];
        size_t len = (static_cast<size_t>(get16(d + off + 2)) + 1) * 4;
        if (off + len > n) break;
        if (pt == 200 && len >= 28) {
            lastSr_ = (get32(d + off + 8) << 16) | (get32(d + off + 12) >> 16);
            lastSrArrivalUs_ = now;
        }
        // The server's report on what we send it (the microphone), every
        // 10 s in the log (issue #187): its loss and jitter as it sees them.
        if ((pt == 200 || pt == 201) && clockRate_ == 48000 && now - lastSendReportLogUs_ >= 10000000) {
            const size_t blocks = d[off] & 0x1F, first = pt == 200 ? 28 : 8;
            for (size_t b = 0; b < blocks && first + (b + 1) * 24 <= len; ++b) {
                const uint8_t* r = d + off + first + b * 24;
                if (get32(r) != kMicSsrc) continue;
                const uint32_t cumulative = get32(r + 4) & 0xFFFFFF;
                XC_LOGI("mic, as the server gets it: %.1f%% lost lately, %u in all, jitter %.1f ms",
                        r[4] * 100.0 / 256.0, cumulative, get32(r + 12) / 48.0);
                lastSendReportLogUs_ = now;
            }
        }
        off += len;
    }
}

void RtcpReporter::report(uint64_t now, const rtc::message_callback& send) {
    uint64_t intervalUs = lastReportUs_ ? now - lastReportUs_ : kReportIntervalUs;
    lastReportUs_ = now;

    uint32_t extMax = cycles_ + maxSeq_;
    uint32_t expected = extMax - baseSeq_ + 1;
    int64_t lost = static_cast<int64_t>(expected) - received_;
    lost = std::clamp<int64_t>(lost, -0x800000, 0x7FFFFF);
    uint32_t expectedInterval = expected - expectedPrior_;
    uint32_t receivedInterval = received_ - receivedPrior_;
    expectedPrior_ = expected;
    receivedPrior_ = received_;
    int64_t lostInterval = static_cast<int64_t>(expectedInterval) - receivedInterval;
    uint8_t fraction = 0;
    if (expectedInterval > 0 && lostInterval > 0)
        fraction = static_cast<uint8_t>(std::min<int64_t>(255, (lostInterval << 8) / expectedInterval));
    uint32_t dlsr = 0;
    if (lastSrArrivalUs_) dlsr = static_cast<uint32_t>((now - lastSrArrivalUs_) * 65536 / 1000000);

    std::vector<uint8_t> b;
    b.reserve(64);
    b.push_back(0x81);  // V=2, one report block
    b.push_back(201);   // RR
    put16(b, 7);
    put32(b, kReceiverSsrc);
    put32(b, mediaSsrc_);
    put32(b, (uint32_t(fraction) << 24) | (static_cast<uint32_t>(lost) & 0xFFFFFF));
    put32(b, extMax);
    put32(b, static_cast<uint32_t>(jitter_));
    put32(b, lastSr_);
    put32(b, lastSr_ ? dlsr : 0);

    if (maxBitrate_) {
        uint32_t rate = intervalUs ? static_cast<uint32_t>(bytesSinceReport_ * 8 * 1000000 / intervalUs) : 0;
        receiveRate_ = rate;
        // Like a receive-side estimator, much simplified: back off below
        // what arrives when the network drops packets, otherwise climb back
        // to the ceiling.
        const bool meaningful = expectedInterval >= kMinLossSample;
        const double loss = meaningful ? fraction / 256.0 : 0.0;
        const uint32_t prev = estimate_;
        uint32_t est = prev;
        if (loss > kHeavyLoss) {
            // Cut now: waiting a report here is exactly when the queue fills.
            // Never above the previous estimate: the measured rate can exceed
            // it (the sender is still on an older, higher one).
            const uint32_t cut =
                std::max<uint32_t>(kMinBitrate, static_cast<uint32_t>(rate * (1.0 - 0.5 * loss)));
            est = std::min(cut, std::max(prev, kMinBitrate));
            // Repeated cuts ratchet this down: each one is taken from a level
            // that has just failed, and cleanRate_ only follows clean reports.
            recoverTo_ = std::max<uint32_t>(
                est, static_cast<uint32_t>(std::min<uint64_t>(uint64_t(std::max(prev, kMinBitrate)) * 9 / 10,
                                                              uint64_t(cleanRate_) * 11 / 10)));
            moderateStreak_ = 0;
            climbHold_ = kClimbHoldReports;
        } else if (loss > kModerateLoss) {
            if (++moderateStreak_ >= 2) {  // persistent: -10% per report until it clears
                est = std::max<uint32_t>(kMinBitrate, static_cast<uint32_t>(prev * 0.9));
                est = std::min(est, std::max(prev, kMinBitrate));
                recoverTo_ = est;  // sustained moderate loss: nothing to snap back to
                climbHold_ = kClimbHoldReports;
            }
        } else {
            moderateStreak_ = 0;
            if (loss < kClimbLoss) {
                if (meaningful) cleanRate_ = rate;
                if (climbHold_ > 0)
                    --climbHold_;
                else if (est < recoverTo_) {
                    const uint32_t base = std::max<uint32_t>(est, kMinBitrate);
                    est = std::min<uint32_t>(recoverTo_, base + std::max<uint32_t>(base / 2, maxBitrate_ / 10));
                } else {
                    recoverTo_ = 0;  // back at the old level: probe gently from here
                    est = std::min<uint32_t>(maxBitrate_, std::max<uint32_t>(est, kMinBitrate) + maxBitrate_ / kProbeDivisor);
                }
            }
        }
        // The high-loss branch's safety floor must not override the user's
        // configured ceiling (for example, a 5 Mbps cap below kMinBitrate).
        est = std::min(est, maxBitrate_);
        estimate_ = est;

        uint8_t exp = 0;
        uint32_t mantissa = est;
        while (mantissa >= (1u << 18)) {
            mantissa >>= 1;
            ++exp;
        }
        b.push_back(0x8F);  // V=2, FMT=15 (application layer feedback)
        b.push_back(206);   // PSFB
        put16(b, 5);
        put32(b, kReceiverSsrc);
        put32(b, 0);
        b.insert(b.end(), {'R', 'E', 'M', 'B'});
        put32(b, (1u << 24) | (uint32_t(exp) << 18) | mantissa);
        put32(b, mediaSsrc_);
    }
    bytesSinceReport_ = 0;

    auto* p = reinterpret_cast<const std::byte*>(b.data());
    send(rtc::make_message(p, p + b.size(), rtc::Message::Control));
}

void RtcpReporter::incoming(rtc::message_vector& messages, const rtc::message_callback& send) {
    uint64_t now = nowUs();
    rtc::message_vector rtp;
    for (auto& message : messages) {
        const auto* d = reinterpret_cast<const uint8_t*>(message->data());
        size_t n = message->size();
        if (message->type == rtc::Message::Control) {
            onRtcp(d, n, now);
        } else if (message->type == rtc::Message::Binary && n >= 12 && (d[0] >> 6) == 2) {
            onRtp(d, n, now);
            rtp.push_back(std::move(message));
        }
    }
    messages.swap(rtp);
    if (started_ && now - lastReportUs_ >= kReportIntervalUs) report(now, send);
}

}  // namespace xc::stream
