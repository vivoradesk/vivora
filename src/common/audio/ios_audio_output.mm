// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

// iOS audio playback for the viewer (VIV-37): a RemoteIO unit fed from a small
// ring, the same shape as the macOS output.  What differs is the session: iOS
// needs an AVAudioSession category before anything plays, and the system may
// interrupt the unit (a call, Siri) and expects the app to restart it.

#if defined(VIVORA_IOS)

#include "common/audio/audio_output.h"
#include "common/utils/log.h"

#import <AVFoundation/AVFoundation.h>
#import <AudioToolbox/AudioToolbox.h>

#include <atomic>
#include <cstring>
#include <mutex>
#include <vector>

namespace vivora::audio {

namespace {

constexpr const char* TAG = "IOS_AUDIO_OUT";

// Producer (write) and consumer (render callback) share a mutex; the
// callback holds it for a memcpy-sized moment.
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

class IosAudioOutput : public AudioOutput {
public:
    ~IosAudioOutput() override { stop(); }

    bool start(uint32_t sample_rate, uint16_t channels) override {
        if (unit_) return true;
        sample_rate_ = sample_rate;
        channels_ = channels;
        ring_.reset(static_cast<size_t>(sample_rate) * channels * 40 / 1000);   // ~40 ms

        // Playback that mixes with other apps: a remote session should not
        // silence the user's music, and should keep playing with the
        // silent switch on, like a video call does.
        AVAudioSession* session = [AVAudioSession sharedInstance];
        NSError* err = nil;
        [session setCategory:AVAudioSessionCategoryPlayback
                        mode:AVAudioSessionModeDefault
                     options:AVAudioSessionCategoryOptionMixWithOthers
                       error:&err];
        if (err) log::warn(TAG, "setCategory: %s", err.localizedDescription.UTF8String);
        err = nil;
        [session setActive:YES error:&err];
        if (err) log::warn(TAG, "setActive: %s", err.localizedDescription.UTF8String);

        if (!build_unit()) return false;

        // Restart after an interruption ends; RemoteIO stays stopped otherwise.
        interruption_observer_ = [[NSNotificationCenter defaultCenter]
            addObserverForName:AVAudioSessionInterruptionNotification
                        object:nil
                         queue:nil
                    usingBlock:^(NSNotification* note) {
                const auto type = static_cast<AVAudioSessionInterruptionType>(
                    [note.userInfo[AVAudioSessionInterruptionTypeKey] unsignedIntegerValue]);
                if (type == AVAudioSessionInterruptionTypeEnded && unit_) {
                    [[AVAudioSession sharedInstance] setActive:YES error:nil];
                    const OSStatus st = AudioOutputUnitStart(unit_);
                    log::info(TAG, "interruption ended — restart %s",
                              st == noErr ? "ok" : "failed");
                }
            }];
        log::info(TAG, "Audio output started: %u Hz, %u ch", sample_rate, channels);
        return true;
    }

    void stop() override {
        if (interruption_observer_) {
            [[NSNotificationCenter defaultCenter] removeObserver:interruption_observer_];
            interruption_observer_ = nil;
        }
        if (!unit_) return;
        AudioOutputUnitStop(unit_);
        AudioUnitUninitialize(unit_);
        AudioComponentInstanceDispose(unit_);
        unit_ = nullptr;
    }

    uint32_t write(const float* samples, uint32_t frames) override {
        if (!unit_ || channels_ == 0) return 0;
        return static_cast<uint32_t>(ring_.write(samples, static_cast<size_t>(frames) * channels_)
                                     / channels_);
    }

    uint32_t sample_rate() const override { return sample_rate_; }
    uint16_t channels()    const override { return channels_; }

private:
    static OSStatus render_cb(void* refcon, AudioUnitRenderActionFlags*, const AudioTimeStamp*,
                              UInt32, UInt32 frames, AudioBufferList* data) {
        auto* self = static_cast<IosAudioOutput*>(refcon);
        if (!data || data->mNumberBuffers == 0) return noErr;
        self->ring_.read_padded(static_cast<float*>(data->mBuffers[0].mData),
                                static_cast<size_t>(frames) * self->channels_);
        return noErr;
    }

    bool build_unit() {
        AudioComponentDescription desc = {};
        desc.componentType         = kAudioUnitType_Output;
        desc.componentSubType      = kAudioUnitSubType_RemoteIO;
        desc.componentManufacturer = kAudioUnitManufacturer_Apple;
        AudioComponent comp = AudioComponentFindNext(nullptr, &desc);
        if (!comp || AudioComponentInstanceNew(comp, &unit_) != noErr) {
            log::error(TAG, "RemoteIO not available");
            unit_ = nullptr;
            return false;
        }
        // Interleaved float32 in; the unit converts to the hardware format.
        AudioStreamBasicDescription asbd = {};
        asbd.mSampleRate       = sample_rate_;
        asbd.mFormatID         = kAudioFormatLinearPCM;
        asbd.mFormatFlags      = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
        asbd.mChannelsPerFrame = channels_;
        asbd.mBitsPerChannel   = 32;
        asbd.mBytesPerFrame    = 4 * channels_;
        asbd.mFramesPerPacket  = 1;
        asbd.mBytesPerPacket   = asbd.mBytesPerFrame;
        OSStatus st = AudioUnitSetProperty(unit_, kAudioUnitProperty_StreamFormat,
                                           kAudioUnitScope_Input, 0, &asbd, sizeof(asbd));
        AURenderCallbackStruct cb = {render_cb, this};
        if (st == noErr)
            st = AudioUnitSetProperty(unit_, kAudioUnitProperty_SetRenderCallback,
                                      kAudioUnitScope_Input, 0, &cb, sizeof(cb));
        if (st == noErr) st = AudioUnitInitialize(unit_);
        if (st == noErr) st = AudioOutputUnitStart(unit_);
        if (st != noErr) {
            log::error(TAG, "RemoteIO setup failed: %d", static_cast<int>(st));
            AudioComponentInstanceDispose(unit_);
            unit_ = nullptr;
            return false;
        }
        return true;
    }

    AudioComponentInstance unit_ = nullptr;
    uint32_t sample_rate_ = 0;
    uint16_t channels_ = 0;
    FloatRing ring_;
    id interruption_observer_ = nil;
};

std::unique_ptr<AudioOutput> create_default_audio_output() {
    return std::make_unique<IosAudioOutput>();
}

} // namespace vivora::audio

#endif // VIVORA_IOS
