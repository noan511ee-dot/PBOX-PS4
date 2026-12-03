// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 RafaelNGP
#include "stream/h264_receiver.h"

#include "stream/rtcp_reporter.h"

#include "platform/platform.h"
#include "util/log.h"

#include <algorithm>
#include <cstring>

namespace xc::stream {

namespace {
void raiseMax(std::atomic<uint64_t>& a, uint64_t v) {
    uint64_t cur = a.load(std::memory_order_relaxed);
    while (v > cur && !a.compare_exchange_weak(cur, v, std::memory_order_relaxed)) {
    }
}
}  // namespace

namespace {

// How long a hole may wait for its retransmission (a couple of RTTs), how
// often a NACK is repeated, and how many times.
constexpr uint64_t kRenackMs = 50;
constexpr int kMaxNacks = 5;
constexpr size_t kRingSizeForGap = 2048;  // = H264Receiver::kRingSize (private)
constexpr size_t kMaxBuffered = 1800;      // packets (within 2048-slot ring)
// Do not let a retransmission/network burst monopolize libdatachannel's
// callback thread while every complete access unit is assembled and copied.
// Any remaining complete frames stay in the ring and drain on the next RTP
// callback (or an empty incoming() tick).
constexpr size_t kMaxFramesPerDrain = 16;
// Safety net against a wedged decoder or a nearly overrun ring: the widest
// sequence-number gap allowed between highest_ and nextSeq_ before the ring
// is flushed. The former 512 (100-170 ms of video) flushed too readily during
// ordinary repair bursts; 1536 tolerates those bursts while retaining headroom
// in the 2048-slot ring. At 40-60 Mbps a 450 ms loss wait represents roughly
// 1350-2250 packets, so the packet-count guard below remains the final bound
// when the highest rate exceeds the gap budget. A loss too wide to NACK
// (noteGap(), 512) is handled there without flushing.
constexpr size_t kMaxGap = kRingSizeForGap * 3 / 4;
// Minimum spacing of key frame requests while one is still awaited, by how
// many were already sent without one arriving. A key frame at high motion is
// hundreds of packets that need longer than 300 ms to arrive and be
// repaired; asking again at 300 ms made the server start another one before
// the first had finished (an IDR storm: each is several times a P frame, on
// a link that is already losing packets).
constexpr uint64_t kKeyframeAskSpacingMs[] = {300, 600, 1000, 1500};
// How long to wait, at the start of a resync nobody has asked for yet, before
// asking: the server's own first key frame is normally already on its way,
// and at high motion on a slower link it takes a few hundred ms to arrive.
// Asking at the first packet makes the server send a second one right behind
// it, doubling the burst on a link that has only just started carrying video,
// and the retransmissions for everything queued behind it arrive late. Later
// asks (after any loss, flush or outage, once one has been sent) are not
// delayed: they follow kKeyframeAskSpacingMs.
constexpr uint64_t kFirstIdrGraceMs = 400;

constexpr uint8_t kStartCode[] = {0, 0, 0, 1};

// Only an IDR slice restores references after loss. SPS (type 7) describes
// decoder parameters but does not make following P-frames independently safe.
bool isKeyNal(uint8_t type) { return type == 5; }

void put16(std::vector<uint8_t>& b, uint16_t v) {
    b.push_back(static_cast<uint8_t>(v >> 8));
    b.push_back(static_cast<uint8_t>(v));
}
void put32(std::vector<uint8_t>& b, uint32_t v) {
    for (int s = 24; s >= 0; s -= 8) b.push_back(static_cast<uint8_t>(v >> s));
}

const std::byte* asBytes(const std::vector<uint8_t>& v) { return reinterpret_cast<const std::byte*>(v.data()); }

}  // namespace

H264Receiver::H264Receiver(std::function<void()> onKeyframeNeeded, VideoReceiveStats& stats, uint64_t waitMs)
    : onKeyframeNeeded_(std::move(onKeyframeNeeded)),
      stats_(stats),
      waitMs_(waitMs),
      ring_(std::make_unique<PacketSlot[]>(kRingSize)) {
    clearRing();
}

void H264Receiver::putPacket(int64_t s, uint32_t ts, bool marker, const uint8_t* data, size_t len) {
    size_t idx = static_cast<size_t>(s) & kRingMask;
    if (ring_[idx].seq == -1) {
        ++packetCount_;
    }
    ring_[idx].seq = s;
    ring_[idx].timestamp = ts;
    ring_[idx].marker = marker;
    ring_[idx].length = static_cast<uint16_t>(std::min(len, kMaxPayload));  // accept() refuses larger ones
    if (ring_[idx].length > 0 && data) {
        std::memcpy(ring_[idx].payload, data, ring_[idx].length);
    }
}

void H264Receiver::erasePacket(int64_t s) {
    size_t idx = static_cast<size_t>(s) & kRingMask;
    if (ring_[idx].seq == s) {
        ring_[idx].seq = -1;
        ring_[idx].length = 0;
        if (packetCount_ > 0) --packetCount_;
    }
}

void H264Receiver::clearRing() {
    for (size_t i = 0; i < kRingSize; ++i) {
        ring_[i].seq = -1;
        ring_[i].length = 0;
    }
    packetCount_ = 0;
}

int64_t H264Receiver::unwrap(uint16_t seq) {
    if (highest_ < 0) return seq;
    int64_t base = highest_ & ~int64_t(0xFFFF);
    int64_t candidate = base | seq;
    // Pick the value closest to the highest seen (handles both wrap directions).
    if (candidate - highest_ > 0x8000) candidate -= 0x10000;
    else if (highest_ - candidate > 0x8000) candidate += 0x10000;
    return candidate;
}

void H264Receiver::sendNack(const std::vector<int64_t>& seqs, const rtc::message_callback& send) {
    if (seqs.empty() || !mediaSsrc_) return;
    // Generic NACK (RFC 4585 6.2.1): FCI = PID + bitmask of the next 16.
    std::vector<std::pair<uint16_t, uint16_t>> fci;
    for (size_t i = 0; i < seqs.size();) {
        int64_t pid = seqs[i];
        uint16_t blp = 0;
        size_t j = i + 1;
        while (j < seqs.size() && seqs[j] - pid <= 16) {
            blp |= static_cast<uint16_t>(1u << (seqs[j] - pid - 1));
            ++j;
        }
        fci.emplace_back(static_cast<uint16_t>(pid), blp);
        i = j;
    }
    std::vector<uint8_t> b;
    b.push_back(0x81);  // V=2, FMT=1
    b.push_back(205);   // RTPFB
    put16(b, static_cast<uint16_t>(2 + fci.size()));
    put32(b, kReceiverSsrc);
    put32(b, mediaSsrc_);
    for (auto [pid, blp] : fci) {
        put16(b, pid);
        put16(b, blp);
    }
    send(rtc::make_message(asBytes(b), asBytes(b) + b.size(), rtc::Message::Control));
    ++stats_.nacks;
    if (simulatedLoss_ > 0)
        for (int64_t s : seqs) {
            auto h = held_.find(static_cast<uint16_t>(s));
            if (h == held_.end()) continue;
            redeliver_.emplace_back(platform::nowMs() + 30, std::move(h->second));
            held_.erase(h);
        }
}

void H264Receiver::sendPli(const rtc::message_callback& send) {
    if (!mediaSsrc_) return;
    std::vector<uint8_t> b;
    b.push_back(0x81);  // V=2, FMT=1
    b.push_back(206);   // PSFB
    put16(b, 2);
    put32(b, kReceiverSsrc);
    put32(b, mediaSsrc_);
    send(rtc::make_message(asBytes(b), asBytes(b) + b.size(), rtc::Message::Control));
}

void H264Receiver::askKeyframe(const rtc::message_callback& send) {
    waitingKeyframe_ = true;
    uint64_t now = platform::nowMs();
    const size_t step = std::min<size_t>(keyframeAsks_, std::size(kKeyframeAskSpacingMs) - 1);
    if (now - lastKeyframeRequestMs_ < kKeyframeAskSpacingMs[step]) return;  // one request per burst
    lastKeyframeRequestMs_ = now;
    ++keyframeAsks_;
    ++stats_.keyframeRequests;
    sendPli(send);
    if (onKeyframeNeeded_) onKeyframeNeeded_();
}

void H264Receiver::noteGap(int64_t from, int64_t to, uint64_t now, const rtc::message_callback& send) {
    if (to - from > 512) {  // a huge jump: not worth NACKing, resynchronise
        stats_.lost += static_cast<uint64_t>(to - from);
        // Frames already complete before the hole still go out; drain() then
        // reaches `from`, finds its wait already used up (and no NACK left to
        // send) and drops the damaged frames at once, asking for a key frame,
        // instead of idling for lossWaitMs() first or flushing the whole ring.
        const uint64_t wait = lossWaitMs();
        missing_[from] = Missing{now >= wait ? now - wait : 0, now, kMaxNacks};
        return;
    }
    std::vector<int64_t> seqs;
    for (int64_t s = from; s < to; ++s) {
        missing_[s] = Missing{now, now, 1};
        seqs.push_back(s);
    }
    stats_.lost += seqs.size();
    sendNack(seqs, send);
}

void H264Receiver::resendNacks(uint64_t now, const rtc::message_callback& send) {
    std::vector<int64_t> seqs;
    for (auto& [s, m] : missing_)
        if (m.nacks < kMaxNacks && now - m.lastNackMs >= renackMs()) {
            m.lastNackMs = now;
            ++m.nacks;
            seqs.push_back(s);
        }
    sendNack(seqs, send);
}

bool H264Receiver::assemble(int64_t first, int64_t last, std::vector<uint8_t>& out, bool& keyframe) const {
    out.clear();
    keyframe = false;
    for (int64_t s = first; s <= last; ++s) {
        const auto* slot = getPacket(s);
        if (!slot) return false;
        if (slot->length == 0) continue;  // padding only: nothing to add, the frame goes on
        const uint8_t* p = slot->payload;
        size_t pLen = slot->length;
        uint8_t type = p[0] & 0x1F;
        if (type >= 1 && type <= 23) {  // single NAL unit
            out.insert(out.end(), kStartCode, kStartCode + 4);
            out.insert(out.end(), p, p + pLen);
            keyframe |= isKeyNal(type);
        } else if (type == 24) {  // STAP-A
            size_t i = 1;
            while (i + 2 <= pLen) {
                size_t n = (static_cast<size_t>(p[i]) << 8) | p[i + 1];
                i += 2;
                if (n == 0 || i + n > pLen) break;
                out.insert(out.end(), kStartCode, kStartCode + 4);
                out.insert(out.end(), p + i, p + i + n);
                keyframe |= isKeyNal(p[i] & 0x1F);
                i += n;
            }
        } else if (type == 28 && pLen > 2) {  // FU-A
            bool start = (p[1] & 0x80) != 0;
            if (start) {
                out.insert(out.end(), kStartCode, kStartCode + 4);
                out.push_back(static_cast<uint8_t>((p[0] & 0xE0) | (p[1] & 0x1F)));
                keyframe |= isKeyNal(p[1] & 0x1F);
            }
            out.insert(out.end(), p + 2, p + pLen);
        }
    }
    return !out.empty();
}

bool H264Receiver::resync(rtc::message_vector& out) {
    // Find a frame boundary followed by a complete key frame. A missing
    // predecessor is also a boundary during resync: after loss, a complete IDR
    // is the recovery point even when the damaged frame's final packet was lost.
    int64_t startSeq = std::max<int64_t>(0, highest_ - static_cast<int64_t>(kRingSize - 1));
    for (int64_t s = startSeq; s <= highest_; ++s) {
        const auto* cur = getPacket(s);
        if (!cur) continue;
        const auto* prev = getPacket(s - 1);
        if (prev && !prev->marker && prev->timestamp == cur->timestamp) continue;

        // Walk to the marker of this frame.
        int64_t end = s;
        bool complete = false;
        while (end <= highest_) {
            const auto* p = getPacket(end);
            if (!p) break;
            if (p->marker) {
                complete = true;
                break;
            }
            ++end;
        }
        if (!complete) continue;

        // frameBuf_ is reused (not a fresh std::vector) so resync, which can
        // walk several candidate frames before finding a complete key frame,
        // doesn't allocate once per candidate.
        bool key = false;
        if (assemble(s, end, frameBuf_, key) && key) {
            nextSeq_ = s;
            for (int64_t e = startSeq; e < nextSeq_; ++e) erasePacket(e);
            for (auto e = missing_.begin(); e != missing_.end() && e->first < nextSeq_;) {
                e = missing_.erase(e);
            }
            (void)out;
            return true;
        }
    }
    return false;
}

void H264Receiver::drain(uint64_t now, rtc::message_vector& out, const rtc::message_callback& send) {
    size_t emitted = 0;
    while (emitted < kMaxFramesPerDrain) {
        if (nextSeq_ < 0) {
            if (!resync(out)) return;
        }
        // Collect the frame starting at nextSeq_.
        int64_t s = nextSeq_;
        const auto* it = getPacket(s);
        int64_t hole = -1;
        if (!it) {
            hole = s;
        } else {
            while (true) {
                const auto* p = getPacket(s);
                if (!p) {
                    hole = s;
                    break;
                }
                if (p->marker) break;
                ++s;
            }
        }
        if (hole >= 0) {
            if (hole > highest_) return;  // just not here yet
            auto m = missing_.find(hole);
            uint64_t since = m != missing_.end() ? m->second.sinceMs : now;
            if (m == missing_.end()) missing_[hole] = Missing{now, now, 0};
            if (now - since < lossWaitMs()) return;  // give the retransmission time
            // Lost for good: drop what we have of this frame and resync on
            // the next key frame.
            ++stats_.framesDropped;
            for (int64_t e = nextSeq_; e <= hole; ++e) erasePacket(e);
            for (auto e = missing_.begin(); e != missing_.end() && e->first <= hole;) e = missing_.erase(e);
            nextSeq_ = -1;
            askKeyframe(send);
            continue;
        }
        // frameBuf_ is a member reused across calls (assemble() only
        // clear()s it): at a steady 60 fps this keeps the hot path of
        // drain() allocation-free past the first few frames, instead of
        // malloc/free'ing a fresh access-unit buffer every ~16 ms. The
        // bytes are copied out into the rtc::message right below, so
        // reusing the buffer on the next iteration is safe.
        bool key = false;
        bool ok = assemble(nextSeq_, s, frameBuf_, key);
        const auto* markerPkt = getPacket(s);
        uint32_t ts = markerPkt ? markerPkt->timestamp : 0;
        for (int64_t e = nextSeq_; e <= s; ++e) erasePacket(e);
        for (auto e = missing_.begin(); e != missing_.end() && e->first <= s;) e = missing_.erase(e);
        nextSeq_ = s + 1;
        if (!ok) continue;
        if (waitingKeyframe_ && !key) {
            ++stats_.framesDropped;  // would decode against lost references
            continue;
        }
        if (key) {
            waitingKeyframe_ = false;
            keyframeAsks_ = 0;  // answered: the next loss starts with the short spacing
        }
        ++stats_.framesOut;
        if (lastFrameMs_) {
            const int64_t late = static_cast<int64_t>(now - lastFrameMs_) - static_cast<int32_t>(ts - lastFrameTs_) / 90;
            if (late > 0) raiseMax(stats_.maxLateMs, static_cast<uint64_t>(late));
        }
        lastFrameMs_ = now, lastFrameTs_ = ts;
        out.push_back(rtc::make_message(asBytes(frameBuf_), asBytes(frameBuf_) + frameBuf_.size(),
                                         std::make_shared<rtc::FrameInfo>(ts)));
        ++emitted;
    }
}

void H264Receiver::accept(const uint8_t* d, size_t n, uint64_t now, const rtc::message_callback& send) {
    if (n < 12 || (d[0] >> 6) != 2) return;
    uint16_t rawSeq = static_cast<uint16_t>((d[2] << 8) | d[3]);
    if (simulatedLoss_ > 0) {
        lossState_ = lossState_ * 1103515245u + 12345u;
        if ((lossState_ >> 16) % 100 < static_cast<uint32_t>(simulatedLoss_) && !held_.count(rawSeq)) {
            held_[rawSeq].assign(d, d + n);
            if (held_.size() > 2000) held_.erase(held_.begin());
            return;
        }
    }
    size_t off = 12 + 4u * (d[0] & 0x0F);
    if (d[0] & 0x10) {  // header extension
        if (off + 4 > n) return;
        off += 4 + 4u * ((static_cast<size_t>(d[off + 2]) << 8) | d[off + 3]);
    }
    size_t end = n;
    if (d[0] & 0x20) {  // padding
        if (d[n - 1] > n) return;
        end -= d[n - 1];
    }
    if (off > end) return;
    mediaSsrc_ = (uint32_t(d[8]) << 24) | (uint32_t(d[9]) << 16) | (uint32_t(d[10]) << 8) | d[11];
    ++stats_.packets;

    int64_t seq = unwrap(rawSeq);
    if (nextSeq_ >= 0 && seq < nextSeq_) return;  // too late or duplicate
    if (hasPacket(seq)) return;
    // A frame's first packet (the first with its timestamp): when it came.
    const uint32_t ts = (uint32_t(d[4]) << 24) | (uint32_t(d[5]) << 16) | (uint32_t(d[6]) << 8) | d[7];
    if (!anyTs_ || ts != lastNewTs_) {
        bool known = false;
        for (const auto& f : firstPacket_) known |= f.second && f.first == ts;
        if (!known) {
            firstPacket_[firstPacketNext_++ % kFirstPacketRing] = {ts, platform::nowUs()};
            lastNewTs_ = ts, anyTs_ = true;
        }
    }
    if (end - off > kMaxPayload) {
        // Larger than a slot: cut short it would corrupt the NAL unit. Left
        // as a hole instead, NACKed when the next packet shows it (and
        // still missing if it was), then the frame dropped and a key frame
        // asked for, like any loss.
        if (oversized_++ == 0)
            XC_LOGW("video: RTP payload of %zu bytes is larger than %zu, treated as lost", end - off,
                    kMaxPayload);
        return;
    }
    if (missing_.erase(seq)) ++stats_.recovered;

    bool marker = (d[1] & 0x80) != 0;
    putPacket(seq, ts, marker, d + off, end - off);

    if (highest_ >= 0 && seq > highest_ + 1) noteGap(highest_ + 1, seq, now, send);
    if (seq > highest_) highest_ = seq;
}

void H264Receiver::incoming(rtc::message_vector& messages, const rtc::message_callback& send) {
    // outBuf_ is reused (swapped with `messages` at the end, so the two
    // vectors' buffers trade places) instead of a new vector per call: no
    // allocation per incoming() once the capacities have settled.
    rtc::message_vector& out = outBuf_;
    out.clear();
    uint64_t now = platform::nowMs();
    // The session-level watchdog (StreamSession::tick(), a different thread)
    // saw no frame for a while although RTP is arriving. Note incoming() only
    // runs when packets arrive: there is no timer, so with no RTP at all this
    // is never reached (the watchdog's control-channel request and, in the
    // end, a reconnect cover that case).
    //  - In sync (nextSeq_ >= 0) yet no frame is coming out: wedged on a hole
    //    or a stale partial frame. Start over: clear the ring and the NACK
    //    list and wait for a key frame.
    //  - Already waiting for a key frame (nextSeq_ < 0): the ring holds the
    //    key frame being received and repaired right now. Clearing it would
    //    throw that work away, and at high motion an IDR is hundreds of
    //    packets that take a while to complete, so a repeated flush could
    //    keep it from ever completing. Only the request is repeated.
    // Either way lastKeyframeRequestMs_ is reset first so the 300 ms
    // rate-limiter cannot swallow this PLI.
    if (forceResync_.exchange(false, std::memory_order_relaxed)) {
        if (nextSeq_ >= 0) {
            clearRing();
            missing_.clear();
            nextSeq_ = -1;
        }
        lastKeyframeRequestMs_ = 0;
        askKeyframe(send);
    }
    for (auto it = redeliver_.begin(); it != redeliver_.end();) {
        if (it->first > now) {
            ++it;
            continue;
        }
        std::vector<uint8_t> packet = std::move(it->second);
        it = redeliver_.erase(it);
        accept(packet.data(), packet.size(), now, send);
    }
    for (auto& message : messages) {
        if (message->type == rtc::Message::Control) continue;  // RTCP: handled down the chain
        if (lastPacketMs_) raiseMax(stats_.maxGapMs, now - lastPacketMs_);
        lastPacketMs_ = now;
        accept(reinterpret_cast<const uint8_t*>(message->data()), message->size(), now, send);
    }
    resendNacks(now, send);
    drain(now, out, send);
    raiseMax(stats_.maxBurst, out.size());
    // Still without a key frame: ask again (askKeyframe applies adaptive
    // spacing), as the request or key frame itself may have been lost;
    // otherwise the picture stays frozen until the buffer overflows (seconds).
    if (nextSeq_ < 0 && packetCount_ > 0) {
        if (!resyncSinceMs_) resyncSinceMs_ = now;
        // The grace is only for the very first resync of the session. Once any
        // key frame has been requested (stats_.keyframeRequests counts the
        // ones actually sent), later asks follow askKeyframe's own spacing:
        // delaying them as well would stretch every repeated loss event.
        if (stats_.keyframeRequests.load() > 0 || now - resyncSinceMs_ >= kFirstIdrGraceMs) askKeyframe(send);
    } else {
        resyncSinceMs_ = 0;
    }
    // Two independent stuck conditions with separate thresholds:
    // 1. Total buffered packets exceeded (ring nearly full -> decoder not consuming).
    // 2. The gap nextSeq_..highest_ is too wide (retransmission storm, decoder wedged).
    //    Uses kMaxGap (1536) so burst NACK delivery after a brief pause does not
    //    falsely clear the ring; the noteGap() huge-jump guard uses the same value.
    // Fix C: reset lastKeyframeRequestMs_ before askKeyframe so the 300 ms
    // rate-limiter does not suppress the PLI that must follow clearRing().
    if (packetCount_ > kMaxBuffered ||
        (nextSeq_ >= 0 && highest_ - nextSeq_ > static_cast<int64_t>(kMaxGap))) {  // stuck: start over
        clearRing();
        missing_.clear();
        nextSeq_ = -1;
        lastKeyframeRequestMs_ = 0;  // allow immediate PLI after a forced reset
        askKeyframe(send);
    }
    messages.swap(out);
    out.clear();  // the RTP packets just handled: release them now
}

uint64_t H264Receiver::firstPacketUs(uint32_t rtpTimestamp) const {
    for (const auto& f : firstPacket_)
        if (f.second && f.first == rtpTimestamp) return f.second;
    return 0;
}

uint64_t H264Receiver::lossWaitMs() const {
    const int rtt = rttMs_;
    if (rtt <= 0) return waitMs_;
    // Capped at 450 ms (was 300): waiting for a retransmission is cheaper than
    // dropping the frame, because the alternative is a key frame, which costs
    // at least a full round trip plus the time to send it. With the old cap
    // a path above ~135 ms RTT only ever got one NACK retry before the frame
    // was given up on.
    return std::clamp<uint64_t>(static_cast<uint64_t>(rtt) * 2 + 30, waitMs_, 450);
}

uint64_t H264Receiver::renackMs() const {
    const int rtt = rttMs_;
    if (rtt <= 0) return kRenackMs;
    return std::clamp<uint64_t>(static_cast<uint64_t>(rtt) + 10, kRenackMs, 250);
}

}  // namespace xc::stream
