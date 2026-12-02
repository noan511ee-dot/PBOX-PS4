// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 RafaelNGP
#include "media/menu_music.h"

#include "media/audio_out.h"
#include "media/audio_queue.h"
#include "platform/platform.h"
#include "util/log.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/mem.h>
#include <libswresample/swresample.h>
}

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace xc::media {
namespace {

std::atomic<bool> g_musicWanted{false};
std::atomic<bool> g_musicFailed{false};
std::mutex g_musicLifecycle;
std::thread g_musicThread;

std::string errorText(int error) {
    std::array<char, AV_ERROR_MAX_STRING_SIZE> text{};
    av_strerror(error, text.data(), text.size());
    return text.data();
}

struct Decoder {
    const AVCodec* codec = nullptr;
    AVCodecContext* context = nullptr;
    AVCodecParserContext* parser = nullptr;
    AVFrame* frame = nullptr;
    AVPacket* packet = nullptr;
    SwrContext* resampler = nullptr;
    std::vector<float> output;
    int resampleRate = 0;
    int resampleChannels = 0;
    AVSampleFormat resampleFormat = AV_SAMPLE_FMT_NONE;

    ~Decoder() {
        swr_free(&resampler);
        av_packet_free(&packet);
        av_frame_free(&frame);
        if (parser) av_parser_close(parser);
        avcodec_free_context(&context);
    }

    bool init() {
        codec = avcodec_find_decoder(AV_CODEC_ID_AAC);
        if (!codec) return false;
        context = avcodec_alloc_context3(codec);
        parser = av_parser_init(AV_CODEC_ID_AAC);
        frame = av_frame_alloc();
        packet = av_packet_alloc();
        if (!context || !parser || !frame || !packet) return false;
        context->thread_count = 1;
        const int rc = avcodec_open2(context, codec, nullptr);
        if (rc < 0) {
            XC_LOGE("menu music: AAC decoder init failed: %s", errorText(rc).c_str());
            return false;
        }
        return true;
    }
};

bool enqueue(const float* samples, size_t frames) {
    constexpr size_t kChunkFrames = 480;  // 10 ms at the shared 48 kHz output rate
    constexpr size_t kQueueTarget = AudioQueue::kRate * 100 / 1000;
    size_t offset = 0;
    while (offset < frames && g_musicWanted.load(std::memory_order_relaxed)) {
        while (g_musicWanted.load(std::memory_order_relaxed) &&
               audioQueue().queuedFrames() >= kQueueTarget) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        if (!g_musicWanted.load(std::memory_order_relaxed)) return false;
        const size_t count = std::min(kChunkFrames, frames - offset);
        audioPush(samples + offset * 2, count);
        offset += count;
    }
    return g_musicWanted.load(std::memory_order_relaxed);
}

bool ensureResampler(Decoder& decoder) {
    const AVFrame* frame = decoder.frame;
    const int channels = frame->ch_layout.nb_channels > 0 ? frame->ch_layout.nb_channels : 2;
    const auto format = static_cast<AVSampleFormat>(frame->format);
    if (decoder.resampler && decoder.resampleRate == frame->sample_rate &&
        decoder.resampleChannels == channels && decoder.resampleFormat == format) return true;

    swr_free(&decoder.resampler);
    AVChannelLayout inputLayout{};
    if (frame->ch_layout.nb_channels > 0) {
        if (av_channel_layout_copy(&inputLayout, &frame->ch_layout) < 0) return false;
    } else {
        av_channel_layout_default(&inputLayout, channels);
    }
    AVChannelLayout outputLayout{};
    av_channel_layout_default(&outputLayout, 2);
    const int rc = swr_alloc_set_opts2(&decoder.resampler, &outputLayout, AV_SAMPLE_FMT_FLT,
                                       AudioQueue::kRate, &inputLayout, format,
                                       frame->sample_rate, 0, nullptr);
    av_channel_layout_uninit(&inputLayout);
    av_channel_layout_uninit(&outputLayout);
    if (rc < 0 || !decoder.resampler) {
        XC_LOGE("menu music: resampler setup failed: %s", errorText(rc).c_str());
        return false;
    }
    const int initRc = swr_init(decoder.resampler);
    if (initRc < 0) {
        XC_LOGE("menu music: resampler init failed: %s", errorText(initRc).c_str());
        swr_free(&decoder.resampler);
        return false;
    }
    decoder.resampleRate = frame->sample_rate;
    decoder.resampleChannels = channels;
    decoder.resampleFormat = format;
    return true;
}

bool consumeFrames(Decoder& decoder) {
    for (;;) {
        const int rc = avcodec_receive_frame(decoder.context, decoder.frame);
        if (rc == AVERROR(EAGAIN) || rc == AVERROR_EOF) return true;
        if (rc < 0) {
            XC_LOGE("menu music: AAC decode failed: %s", errorText(rc).c_str());
            return false;
        }
        if (!g_musicWanted.load(std::memory_order_relaxed)) {
            av_frame_unref(decoder.frame);
            return false;
        }
        if (!ensureResampler(decoder)) {
            av_frame_unref(decoder.frame);
            return false;
        }
        const int capacity = swr_get_out_samples(decoder.resampler, decoder.frame->nb_samples);
        if (capacity < 0) {
            av_frame_unref(decoder.frame);
            return false;
        }
        decoder.output.resize(static_cast<size_t>(capacity) * 2);
        uint8_t* outputPlanes[] = {reinterpret_cast<uint8_t*>(decoder.output.data())};
        const int converted = swr_convert(decoder.resampler, outputPlanes, capacity,
                                          const_cast<const uint8_t**>(decoder.frame->extended_data),
                                          decoder.frame->nb_samples);
        av_frame_unref(decoder.frame);
        if (converted < 0) {
            XC_LOGE("menu music: resample failed: %s", errorText(converted).c_str());
            return false;
        }
        // Keep menu playback gentle, without changing the shared game-volume setting.
        constexpr float kMenuGain = 0.28f;
        const size_t values = static_cast<size_t>(converted) * 2;
        for (size_t i = 0; i < values; ++i) decoder.output[i] *= kMenuGain;
        if (!enqueue(decoder.output.data(), static_cast<size_t>(converted))) return false;
    }
}

bool sendPacket(Decoder& decoder, const uint8_t* data, int size) {
    if (!data || size <= 0) return true;
    av_packet_unref(decoder.packet);
    if (av_new_packet(decoder.packet, size) < 0) return false;
    std::memcpy(decoder.packet->data, data, static_cast<size_t>(size));
    int rc = avcodec_send_packet(decoder.context, decoder.packet);
    if (rc == AVERROR(EAGAIN)) {
        if (!consumeFrames(decoder)) return false;
        rc = avcodec_send_packet(decoder.context, decoder.packet);
    }
    av_packet_unref(decoder.packet);
    if (rc < 0 && rc != AVERROR_EOF) {
        XC_LOGE("menu music: AAC packet rejected: %s", errorText(rc).c_str());
        return false;
    }
    return consumeFrames(decoder);
}

bool playOnePass(const std::string& path) {
    FILE* file = std::fopen(path.c_str(), "rb");
    if (!file) {
        XC_LOGE("menu music: cannot open soundtrack asset");
        return false;
    }
    Decoder decoder;
    if (!decoder.init()) {
        XC_LOGE("menu music: AAC decoder unavailable");
        std::fclose(file);
        return false;
    }

    constexpr size_t kReadBytes = 8192;
    std::array<uint8_t, kReadBytes + AV_INPUT_BUFFER_PADDING_SIZE> input{};
    bool ok = true;
    while (g_musicWanted.load(std::memory_order_relaxed)) {
        const size_t read = std::fread(input.data(), 1, kReadBytes, file);
        if (read == 0) break;
        std::memset(input.data() + read, 0, AV_INPUT_BUFFER_PADDING_SIZE);
        uint8_t* data = input.data();
        int remaining = static_cast<int>(read);
        while (remaining > 0 && g_musicWanted.load(std::memory_order_relaxed)) {
            uint8_t* packetData = nullptr;
            int packetSize = 0;
            const int consumed = av_parser_parse2(decoder.parser, decoder.context,
                                                   &packetData, &packetSize, data, remaining,
                                                   AV_NOPTS_VALUE, AV_NOPTS_VALUE, 0);
            if (consumed < 0) {
                XC_LOGE("menu music: AAC framing parse failed");
                ok = false;
                break;
            }
            data += consumed;
            remaining -= consumed;
            if (packetSize > 0 && !sendPacket(decoder, packetData, packetSize)) {
                ok = false;
                break;
            }
            if (consumed == 0 && packetSize == 0) break;
        }
        if (!ok) break;
        if (std::ferror(file)) {
            XC_LOGE("menu music: error reading soundtrack asset");
            ok = false;
            break;
        }
    }

    if (ok && g_musicWanted.load(std::memory_order_relaxed)) {
        uint8_t* packetData = nullptr;
        int packetSize = 0;
        (void)av_parser_parse2(decoder.parser, decoder.context, &packetData, &packetSize,
                               nullptr, 0, AV_NOPTS_VALUE, AV_NOPTS_VALUE, 0);
        if (packetSize > 0) ok = sendPacket(decoder, packetData, packetSize);
        if (ok && avcodec_send_packet(decoder.context, nullptr) >= 0) ok = consumeFrames(decoder);
    }
    std::fclose(file);
    return ok;
}

void musicLoop() {
    const std::string path = platform::assetDir() + "/audio/menu_theme.aac";
    XC_LOGI("menu music: playback started");
    while (g_musicWanted.load(std::memory_order_relaxed)) {
        if (!playOnePass(path)) {
            if (g_musicWanted.load(std::memory_order_relaxed)) {
                XC_LOGE("menu music: stopping after decode/read failure");
                g_musicFailed.store(true, std::memory_order_relaxed);
                g_musicWanted.store(false, std::memory_order_relaxed);
            }
            break;
        }
        if (g_musicWanted.load(std::memory_order_relaxed)) {
            XC_LOGI("menu music: track ended; restarting from beginning");
            // Give the last samples time to leave the output queue before the loop head.
            while (g_musicWanted.load(std::memory_order_relaxed) && audioQueue().queuedFrames() > 0)
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }
    XC_LOGI("menu music: playback stopped");
}

}  // namespace

void menuMusicSetEnabled(bool enabled) {
    std::lock_guard<std::mutex> lock(g_musicLifecycle);
    if (enabled) {
        if (g_musicWanted.load(std::memory_order_relaxed) || g_musicFailed.load(std::memory_order_relaxed)) return;
        if (g_musicThread.joinable()) g_musicThread.join();
        if (!audioStart()) {
            XC_LOGW("menu music: audio output unavailable; continuing without soundtrack");
            g_musicFailed.store(true, std::memory_order_relaxed);
            return;
        }
        audioQueue().clear();
        g_musicWanted.store(true, std::memory_order_relaxed);
        try {
            g_musicThread = std::thread(musicLoop);
        } catch (...) {
            g_musicWanted.store(false, std::memory_order_relaxed);
            g_musicFailed.store(true, std::memory_order_relaxed);
            XC_LOGW("menu music: could not create playback thread; continuing silently");
        }
        return;
    }
    const bool wasEnabled = g_musicWanted.exchange(false, std::memory_order_relaxed);
    if (g_musicThread.joinable()) g_musicThread.join();
    if (wasEnabled) audioQueue().clear();
}

}  // namespace xc::media
