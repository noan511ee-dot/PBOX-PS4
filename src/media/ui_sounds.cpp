// SPDX-License-Identifier: GPL-3.0-or-later
// Short, restrained menu feedback: sampled navigation and a synthesized confirm chime.
#include "media/ui_sounds.h"

#include "media/audio_queue.h"
#include "platform/platform.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <numbers>
#include <string>
#include <vector>

namespace xc::media {
namespace {

constexpr size_t kNavigateFrames = AudioQueue::kRate * 52 / 1000;
constexpr size_t kConfirmFrames = AudioQueue::kRate * 96 / 1000;
constexpr size_t kMaxUiCueFrames = AudioQueue::kRate / 10;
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
        const float tone = 0.055f * envelope * (std::sin(phase) + 0.12f * std::sin(phase * 2.0f));
        samples[i * 2] = tone;
        samples[i * 2 + 1] = tone;
    }
    return samples;
}

std::array<float, kConfirmFrames * 2> makeConfirmTone() {
    std::array<float, kConfirmFrames * 2> samples{};
    float phase1 = 0.0f, phase2 = 0.0f, peak = 0.0f;
    constexpr float kFirstHz = 659.25f;   // E5
    constexpr float kSecondHz = 987.77f;  // B5, a clear fifth above
    constexpr float kSecondStart = 0.030f;
    for (size_t i = 0; i < kConfirmFrames; ++i) {
        const float t = static_cast<float>(i) / AudioQueue::kRate;
        phase1 += kTwoPi * kFirstHz / AudioQueue::kRate;
        const float attack1 = std::min(1.0f, t / 0.004f);
        const float first = 0.075f * attack1 * std::exp(-t * 38.0f) *
                            (std::sin(phase1) + 0.10f * std::sin(phase1 * 2.0f));

        float second = 0.0f;
        if (t >= kSecondStart) {
            const float delayed = t - kSecondStart;
            phase2 += kTwoPi * kSecondHz / AudioQueue::kRate;
            const float attack2 = std::min(1.0f, delayed / 0.004f);
            second = 0.062f * attack2 * std::exp(-delayed * 42.0f) *
                     (std::sin(phase2) + 0.08f * std::sin(phase2 * 2.0f));
        }
        const float left = first * 0.88f + second * 0.68f;
        const float right = first * 0.68f + second * 0.88f;
        samples[i * 2] = left;
        samples[i * 2 + 1] = right;
        peak = std::max(peak, std::max(std::abs(left), std::abs(right)));
    }
    if (peak > 0.095f) {
        const float scale = 0.095f / peak;
        for (float& sample : samples) sample *= scale;
    }
    return samples;
}

std::vector<float> loadNavigateSample() {
    const std::string path = platform::assetDir() + "/audio/ui_navigation.f32le";
    FILE* file = std::fopen(path.c_str(), "rb");
    if (!file) return {};
    if (std::fseek(file, 0, SEEK_END) != 0) {
        std::fclose(file);
        return {};
    }
    const long byteCount = std::ftell(file);
    if (byteCount <= 0 || byteCount % static_cast<long>(sizeof(float) * 2) != 0 ||
        static_cast<size_t>(byteCount) / (sizeof(float) * 2) > kMaxUiCueFrames ||
        std::fseek(file, 0, SEEK_SET) != 0) {
        std::fclose(file);
        return {};
    }
    std::vector<float> samples(static_cast<size_t>(byteCount) / sizeof(float));
    const size_t read = std::fread(samples.data(), sizeof(float), samples.size(), file);
    std::fclose(file);
    if (read != samples.size()) return {};
    for (float sample : samples)
        if (!std::isfinite(sample) || std::abs(sample) > 1.0f) return {};
    return samples;
}

}  // namespace

void playUiSound(UiSound sound) {
    static const auto navigate = makeNavigateTone();
    static const auto confirm = makeConfirmTone();
    if (sound == UiSound::Confirm) {
        audioQueue().mixAtFront(confirm.data(), kConfirmFrames);
    } else {
        static const auto suppliedNavigate = loadNavigateSample();
        const float* samples = suppliedNavigate.empty() ? navigate.data() : suppliedNavigate.data();
        const size_t frames = suppliedNavigate.empty() ? kNavigateFrames : suppliedNavigate.size() / 2;
        audioQueue().mixAtFront(samples, frames);
    }
}

}  // namespace xc::media
