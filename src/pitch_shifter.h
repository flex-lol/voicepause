// Low-latency pitch shifter for voice (mono, 48 kHz).
//
// Input goes into a ring buffer and is read back faster or slower, which changes the
// pitch. The read position therefore drifts towards or away from the newest input; when
// it gets too close or too far it jumps by a whole number of voice periods, found by
// correlation, and crossfades so the jump is not heard. Delay stays between 6 and 26 ms.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

class PitchShifter {
public:
    static constexpr float kMaxSemitones = 12.0f;

    PitchShifter() { pos_ = static_cast<double>(written_) - (kMinDelay + kMaxDelay) / 2.0; }

    void Push(float sample) { ring_[written_++ & kMask] = sample; }

    // Normally called once per Push. Calling it slightly more or less often is fine: the
    // jumps absorb the difference, which is used to follow the output device's clock.
    float Pull(float semitones) {
        semitones = std::min(kMaxSemitones, std::max(-kMaxSemitones, semitones));
        if (semitones != semitones_) {
            semitones_ = semitones;
            target_ = std::exp2(semitones / 12.0);
        }
        rate_ += (target_ - rate_) * 0.001;  // glide, so moving the slider does not click

        if (fade_ == 0) {
            double delay = static_cast<double>(written_) - pos_;
            if (delay > kMaxDelay) Jump(+1);
            else if (delay < kMinDelay) Jump(-1);
        }
        float out = Read(pos_);
        if (fade_ > 0) {
            float old = static_cast<float>(fade_) / kFade;
            old = old * old * (3 - 2 * old);
            out += (Read(oldPos_) - out) * old;
            oldPos_ += rate_;
            --fade_;
        }
        pos_ += rate_;
        return out;
    }

private:
    static constexpr int kSize = 8192, kMask = kSize - 1;
    static constexpr int kFade = 256;
    static constexpr int kMinLag = 240, kMaxLag = 900;  // covers voices down to about 73 Hz
    // While fading out, the old position may approach the newest input by kFade samples.
    static constexpr int kMinDelay = kFade + 16;
    static constexpr int kMaxDelay = kMinDelay + kMaxLag + 64;

    float At(int64_t i) const { return ring_[i & kMask]; }

    float Read(double p) const {  // 4-point Hermite interpolation
        int64_t i = static_cast<int64_t>(p);
        float t = static_cast<float>(p - static_cast<double>(i));
        float a = At(i - 1), b = At(i), c = At(i + 1), d = At(i + 2);
        float c1 = 0.5f * (c - a), c2 = a - 2.5f * b + 2 * c - 0.5f * d, c3 = 0.5f * (d - a) + 1.5f * (b - c);
        return ((c3 * t + c2) * t + c1) * t + b;
    }

    void Jump(int direction) {
        int64_t from = static_cast<int64_t>(pos_);
        int best = kMinLag;
        float bestScore = -1e30f;
        for (int lag = kMinLag; lag <= kMaxLag; ++lag) {
            int64_t to = from + direction * lag;
            float dot = 0, energy = 1e-9f;
            for (int i = -kFade; i < kFade; ++i) {
                float b = At(to + i);
                dot += At(from + i) * b;
                energy += b * b;
            }
            float score = dot / std::sqrt(energy);
            if (score > bestScore) {
                bestScore = score;
                best = lag;
            }
        }
        oldPos_ = pos_;
        pos_ += direction * best;
        fade_ = kFade;
    }

    float ring_[kSize] = {};
    int64_t written_ = kSize;
    double pos_ = 0, oldPos_ = 0;
    double rate_ = 1, target_ = 1;
    float semitones_ = 0;
    int fade_ = 0;
};
