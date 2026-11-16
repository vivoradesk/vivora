// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

// Android audio playback for the viewer (VIV-38): an AAudio stream in
// low-latency mode, fed from a small ring by AAudio's own callback thread --
// the same shape as the macOS and iOS outputs.  A disconnected stream
// (headphones unplugged, Bluetooth switched) is reopened on the next write.

#if defined(VIVORA_ANDROID)

#include "common/audio/audio_output.h"
#include "common/utils/log.h"

#include <aaudio/AAudio.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <vector>

namespace vivora::audio {

namespace {

constexpr const char* TAG = "AAUDIO_OUT";

class FloatRing {
public:
    void reset(size_t capacity) {
        std::lock_guard<std::mutex> lk(mu_);
        buf_.assign(capacity, 0.0f);
        read_ = write_ = filled_ = 0;
    }
    size_t write(const float* src, size_t count) {
        std::lock_guard<std::mutex> lk(mu_);
        const size_t cap = buf_.size();
        if (!cap) return 0;
        const size_t n = std::min(count, cap - filled_);
        for (size_t i = 0; i < n; ++i) {
            buf_[write_] = src[i];
            write_ = (write_ + 1) % cap;
        }
        filled_ += n;
        return n;
    }
    void read_padded(float* dst, size_t count) {
        std::lock_guard<std::mutex> lk(mu_);
        const size_t cap = buf_.size();
        const size_t n = std::min(count, filled_);
        for (size_t i = 0; i < n; ++i) {
            dst[i] = buf_[read_];
            read_ = (read_ + 1) % cap;
        }
        if (n < count) std::memset(dst + n, 0, sizeof(float) * (count - n));
        filled_ -= n;
    }

private:
    std::mutex mu_;
    std::vector<float> buf_;
    size_t read_ = 0, write_ = 0, filled_ = 0;
};

} // namespace

class AAudioOutput : public AudioOutput {
public:
    ~AAudioOutput() override { stop(); }

    bool start(uint32_t sample_rate, uint16_t channels) override {
        if (stream_) return true;
        sample_rate_ = sample_rate;
        channels_ = channels;
        ring_.reset(static_cast<size_t>(sample_rate) * channels * 40 / 1000);   // ~40 ms
        if (!open()) return false;
        log::info(TAG, "Audio output started: %u Hz, %u ch", sample_rate, channels);
        return true;
    }

    void stop() override {
        if (!stream_) return;
        AAudioStream_requestStop(stream_);
        AAudioStream_close(stream_);
        stream_ = nullptr;
    }

    uint32_t write(const float* samples, uint32_t frames) override {
        if (channels_ == 0) return 0;
        if (disconnected_.exchange(false)) {
            log::info(TAG, "Output device changed — reopening the stream");
            stop();
            if (!open()) return 0;
        }
        if (!stream_) return 0;
        return static_cast<uint32_t>(ring_.write(samples, static_cast<size_t>(frames) * channels_)
                                     / channels_);
    }

    uint32_t sample_rate() const override { return sample_rate_; }
    uint16_t channels()    const override { return channels_; }

private:
    bool open() {
        AAudioStreamBuilder* b = nullptr;
        if (AAudio_createStreamBuilder(&b) != AAUDIO_OK) return false;
        AAudioStreamBuilder_setDirection(b, AAUDIO_DIRECTION_OUTPUT);
        AAudioStreamBuilder_setFormat(b, AAUDIO_FORMAT_PCM_FLOAT);
        AAudioStreamBuilder_setSampleRate(b, static_cast<int32_t>(sample_rate_));
        AAudioStreamBuilder_setChannelCount(b, channels_);
        AAudioStreamBuilder_setPerformanceMode(b, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
        AAudioStreamBuilder_setSharingMode(b, AAUDIO_SHARING_MODE_SHARED);
        AAudioStreamBuilder_setDataCallback(b, &AAudioOutput::data_cb, this);
        AAudioStreamBuilder_setErrorCallback(b, &AAudioOutput::error_cb, this);
        const aaudio_result_t r = AAudioStreamBuilder_openStream(b, &stream_);
        AAudioStreamBuilder_delete(b);
        if (r != AAUDIO_OK) {
            log::error(TAG, "openStream failed: %s", AAudio_convertResultToText(r));
            stream_ = nullptr;
            return false;
        }
        if (AAudioStream_requestStart(stream_) != AAUDIO_OK) {
            AAudioStream_close(stream_);
            stream_ = nullptr;
            return false;
        }
        return true;
    }

    static aaudio_data_callback_result_t data_cb(AAudioStream*, void* user, void* audio,
                                                 int32_t frames) {
        auto* self = static_cast<AAudioOutput*>(user);
        self->ring_.read_padded(static_cast<float*>(audio),
                                static_cast<size_t>(frames) * self->channels_);
        return AAUDIO_CALLBACK_RESULT_CONTINUE;
    }

    // Runs on an AAudio thread; the stream may not be closed from here.
    static void error_cb(AAudioStream*, void* user, aaudio_result_t error) {
        if (error == AAUDIO_ERROR_DISCONNECTED)
            static_cast<AAudioOutput*>(user)->disconnected_.store(true);
    }

    AAudioStream* stream_ = nullptr;
    uint32_t sample_rate_ = 0;
    uint16_t channels_ = 0;
    FloatRing ring_;
    std::atomic<bool> disconnected_{false};
};

std::unique_ptr<AudioOutput> create_default_audio_output() {
    return std::make_unique<AAudioOutput>();
}

} // namespace vivora::audio

#endif // VIVORA_ANDROID
