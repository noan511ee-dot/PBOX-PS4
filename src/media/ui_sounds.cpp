// SPDX-License-Identifier: GPL-3.0-or-later
// Original, lightweight menu feedback tones; no sampled console UI audio.
#include "media/ui_sounds.h"

#include "media/audio_queue.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <numbers>

namespace xc::media {
namespace {

constexpr size_t kNavigateFrames = AudioQueue::kRate * 52 / 1000;
constexpr size_t kConfirmFrames = AudioQueue::kRate * 88 / 1000;
constexpr float kTwoPi = 2.0f * std::numbers::pi_v<float>;

std::array<float, kNavigateFrames * 2> makeNavigateTone() {
    std::array<float, kNavigateFrames * 2> samples{};
    float phase = 0.0f;
    for (size_t i = 0; i < kNavigateFrames; ++i) {
        const float t = static_cast<float>(i) / AudioQueue::kRate;
        const float attack = std::min(1.0f, t / 0.003f);
        const float envelope = attack * std::exp(-t * 62.0f);
        const float frequency = 980.0f - 210.0f * (t / (kNavigateFrames / static_cast<float>(AudioQueue::kRate)));
        phase += kTwoPi * frequency / AudioQueue::kRate;
        const float tone = 0.085f * envelope * (std::sin(phase) + 0.12f * std::sin(phase * 2.0f));
        samples[i * 2] = tone;
        samples[i * 2 + 1] = tone;
    }
    return samples;
}

std::array<float, kConfirmFrames * 2> makeConfirmTone() {
    std::array<float, kConfirmFrames * 2> samples{};
    float phase = 0.0f;
    for (size_t i = 0; i < kConfirmFrames; ++i) {
        const float t = static_cast<float>(i) / AudioQueue::kRate;
        const float duration = kConfirmFrames / static_cast<float>(AudioQueue::kRate);
        const float attack = std::min(1.0f, t / 0.005f);
        const float envelope = attack * std::exp(-t * 24.0f);
        const float frequency = t < duration * 0.48f ? 620.0f : 890.0f;
        phase += kTwoPi * frequency / AudioQueue::kRate;
        const float tone = 0.14f * envelope * (std::sin(phase) + 0.08f * std::sin(phase * 2.0f));
        samples[i * 2] = tone;
        samples[i * 2 + 1] = tone;
    }
    return samples;
}

}  // namespace

void playUiSound(UiSound sound) {
    static const auto navigate = makeNavigateTone();
    static const auto confirm = makeConfirmTone();
    if (sound == UiSound::Confirm) {
        audioQueue().mixAtFront(confirm.data(), kConfirmFrames);
    } else {
        audioQueue().mixAtFront(navigate.data(), kNavigateFrames);
    }
}

}  // namespace xc::media
