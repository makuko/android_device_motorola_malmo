/*
 * SPDX-FileCopyrightText: 2026 Markus Schmidt
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Corrects the sound of the built-in speakers. Every other output passes through unchanged.
 *
 * To compare while something plays: adb shell setprop debug.speakertune.mode <n>
 *   0: everything (default)   1: off   2: without the matching of the two speakers
 * To try another stereo width (0 to 100, -1 for the built-in value) while the phone is sideways:
 *   adb shell setprop debug.speakertune.width <n>
 * The same for the virtual bass, in any position:
 *   adb shell setprop debug.speakertune.bass <n>
 */

#pragma once

#include <math.h>
#include <stddef.h>
#include <stdint.h>

#include <algorithm>
#include <atomic>
#include <iterator>
#include <vector>

#include <cutils/properties.h>

#include "SpeakerTuning.h"

namespace speakertune {

constexpr size_t kChannels = 2;
constexpr uint32_t kSampleRate = 48000;
constexpr float kFadeMs = 5.0f;
constexpr float kLookaheadMs = 1.5f;
/* Silence after a change, until the first sound has passed the limiter and the filters settled. */
constexpr float kSettleMs = 5.0f;

inline float dbToGain(float db) {
    return powf(10.0f, db / 20.0f);
}

struct Biquad {
    float b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0;
    float z1 = 0, z2 = 0;

    void set(double nb0, double nb1, double nb2, double na0, double na1, double na2) {
        b0 = nb0 / na0;
        b1 = nb1 / na0;
        b2 = nb2 / na0;
        a1 = na1 / na0;
        a2 = na2 / na0;
    }

    void setPeak(const Band& band, float rate) {
        const double a = pow(10.0, band.db / 40.0);
        const double w = 2.0 * M_PI * band.hz / rate;
        const double alpha = sin(w) / (2.0 * band.q);
        const double c = cos(w);
        set(1 + alpha * a, -2 * c, 1 - alpha * a, 1 + alpha / a, -2 * c, 1 - alpha / a);
    }

    void setLowPass(float hz, float q, float rate) {
        const double w = 2.0 * M_PI * hz / rate;
        const double alpha = sin(w) / (2.0 * q);
        const double c = cos(w);
        set((1 - c) / 2, 1 - c, (1 - c) / 2, 1 + alpha, -2 * c, 1 - alpha);
    }

    void setHighPass(float hz, float q, float rate) {
        const double w = 2.0 * M_PI * hz / rate;
        const double alpha = sin(w) / (2.0 * q);
        const double c = cos(w);
        set((1 + c) / 2, -(1 + c), (1 + c) / 2, 1 + alpha, -2 * c, 1 - alpha);
    }

    float run(float x) {
        const float y = b0 * x + z1;
        z1 = b1 * x - a1 * y + z2;
        z2 = b2 * x - a2 * y;
        return y;
    }

    void reset() { z1 = z2 = 0; }

    void flush() {
        if (!(fabsf(z1) > 1e-15f)) z1 = 0;
        if (!(fabsf(z2) > 1e-15f)) z2 = 0;
    }
};

/*
 * Makes the stereo image wider than the phone. Each ear hears both speakers, which pulls everything
 * towards the middle. This feeds the difference between the channels back with the delay that the
 * sound needs from one ear to the other, and so cancels part of what reaches the wrong ear.
 */
class Widener {
  public:
    void configure(int width, float rate) {
        mGain = 0.8f * std::clamp(width, 0, 100) / 100.0f;
        /* Head shadow: less high treble reaches the far ear. Adds about 27 us of delay. */
        mShadow = 1.0f - expf(-2.0f * (float)M_PI * 6000.0f / rate);
        /* Leaves the bass alone, which has no direction but would cost a lot of level. */
        mBass = 1.0f - expf(-2.0f * (float)M_PI * 250.0f / rate);
        std::fill(std::begin(mDelay), std::end(mDelay), 0.0f);
        mPos = 0;
        mShadowState = mBassState = 0;
    }

    void run(float* frame) {
        if (mGain <= 0) return;
        const float side = 0.5f * (frame[0] - frame[1]);
        mShadowState += mShadow * (mDelay[mPos] - mShadowState);
        const float echo = mGain * mShadowState;
        mDelay[mPos] = side + echo;
        mPos = mPos + 1 == std::size(mDelay) ? 0 : mPos + 1;
        mBassState += mBass * (echo - mBassState);
        const float added = echo - mBassState;
        frame[0] += added;
        frame[1] -= added;
    }

    void flush() {
        if (!(fabsf(mShadowState) > 1e-15f)) mShadowState = 0;
        if (!(fabsf(mBassState) > 1e-15f)) mBassState = 0;
        for (float& d : mDelay) {
            if (!(fabsf(d) > 1e-15f)) d = 0;
        }
    }

  private:
    float mGain = 0;
    float mShadow = 1;
    float mBass = 1;
    float mShadowState = 0;
    float mBassState = 0;
    float mDelay[4] = {}; /* 83 us at 48 kHz */
    size_t mPos = 0;
};

/* Adds overtones of the deep bass, which make the ear hear the missing notes themselves. */
class VirtualBass {
  public:
    void configure(int amount, float rate) {
        /* 50 adds the overtones 10 dB below the bass they stand for. */
        mGain = 0.632f * std::clamp(amount, 0, 100) / 100.0f;
        mRelease = expf(-1000.0f / (rate * 30.0f));
        for (size_t i = 0; i < std::size(kRanges); i++) {
            Range& r = mRanges[i];
            r = Range();
            r.filters[0].setHighPass(kRanges[i].low, 0.707f, rate);
            r.filters[1].setLowPass(kRanges[i].high, 0.541f, rate);
            r.filters[2].setLowPass(kRanges[i].high, 1.307f, rate);
            /* All-pass that turns the middle of the range by 90 degrees. */
            const float t = tanf((float)M_PI * sqrtf(kRanges[i].low * kRanges[i].high) / rate);
            r.turn = (t - 1.0f) / (t + 1.0f);
        }
        /* Only where the speakers are able to play, and no rough edges from sudden attacks. */
        mOutput[0] = Biquad();
        mOutput[0].setHighPass(140.0f, 0.707f, rate);
        mOutput[1] = Biquad();
        mOutput[1].setLowPass(500.0f, 0.707f, rate);
    }

    /* Returns what has to be added to both channels. */
    float run(const float* frame) {
        if (mGain <= 0) return 0;
        const float bass = 0.5f * (frame[0] + frame[1]);
        float sum = 0;
        for (size_t i = 0; i < std::size(kRanges); i++) {
            Range& r = mRanges[i];
            float x = bass;
            for (auto& f : r.filters) x = f.run(x);

            /* The current level of the note, from the wave and a copy turned by 90 degrees. */
            const float turned = r.turn * x + r.state;
            r.state = x - r.turn * turned;
            r.level = std::max(sqrtf(x * x + turned * turned), r.level * mRelease);
            if (r.level < 1e-5f) continue;

            /* Chebyshev polynomials turn a full-scale sine into exactly one overtone each. */
            const float u = std::clamp(x / r.level, -1.0f, 1.0f);
            const float u2 = u * u;
            const float h2 = 2 * u2 - 1;
            const float h3 = u * (4 * u2 - 3);
            const float h4 = 8 * u2 * (u2 - 1) + 1;
            sum += r.level * (kRanges[i].h2 * h2 + kRanges[i].h3 * h3 + kRanges[i].h4 * h4);
        }
        for (auto& f : mOutput) sum = f.run(sum);
        return sum * mGain;
    }

    void flush() {
        for (Range& r : mRanges) {
            for (auto& f : r.filters) f.flush();
            if (!(fabsf(r.state) > 1e-15f)) r.state = 0;
            if (!(r.level > 1e-15f)) r.level = 0;
        }
        for (auto& f : mOutput) f.flush();
    }

  private:
    /* Two ranges, so that a bass drum and a bass guitar disturb each other less. */
    static constexpr struct {
        float low, high;    /* Hz */
        float h2, h3, h4;   /* share of the second to fourth harmonic */
    } kRanges[] = {
            {35, 65, 0.0f, 0.7f, 0.7f},
            {65, 115, 0.8f, 0.6f, 0.0f},
    };

    struct Range {
        Biquad filters[3];
        float turn = 0;
        float state = 0;
        float level = 0;
    };

    float mGain = 0;
    float mRelease = 0;
    Range mRanges[std::size(kRanges)];
    Biquad mOutput[2];
};

/* Peak limiter for both channels together, so that the stereo image stays in place. */
class Limiter {
  public:
    void configure(float rate) {
        mSize = std::max<size_t>(1, lroundf(rate * kLookaheadMs / 1000.0f));
        mCeiling = dbToGain(kLimitDb);
        mRelease = 1.0f - expf(-1000.0f / (rate * kLimitReleaseMs));
        mDelay.assign(mSize * kChannels, 0.0f);
        mNeeded.assign(mSize, 1.0f);
        mSmooth.assign(mSize, 1.0f);
        reset();
    }

    void reset() {
        std::fill(mDelay.begin(), mDelay.end(), 0.0f);
        std::fill(mNeeded.begin(), mNeeded.end(), 1.0f);
        std::fill(mSmooth.begin(), mSmooth.end(), 1.0f);
        mPos = 0;
        mLowest = mEnvelope = 1.0f;
        mSum = mSize;
    }

    void run(float* frame) {
        const float peak = std::max(fabsf(frame[0]), fabsf(frame[1]));
        const float needed = peak > mCeiling ? mCeiling / peak : 1.0f;
        const float expired = mNeeded[mPos];
        mNeeded[mPos] = needed;
        if (needed <= mLowest) {
            mLowest = needed;
        } else if (expired <= mLowest) {
            mLowest = *std::min_element(mNeeded.begin(), mNeeded.end());
        }
        mEnvelope = std::min(mLowest, mEnvelope + (1.0f - mEnvelope) * mRelease);
        mSum += (double)mEnvelope - mSmooth[mPos];
        mSmooth[mPos] = mEnvelope;

        /* The slot after the newest one holds the oldest frame: a delay of mSize - 1. */
        std::copy_n(frame, kChannels, &mDelay[mPos * kChannels]);
        mPos = mPos + 1 == mSize ? 0 : mPos + 1;
        const float gain = mSum / mSize;
        for (size_t c = 0; c < kChannels; c++) {
            frame[c] = std::clamp(mDelay[mPos * kChannels + c] * gain, -mCeiling, mCeiling);
        }
    }

  private:
    size_t mSize = 1;
    size_t mPos = 0;
    float mCeiling = 1;
    float mRelease = 1;
    float mLowest = 1;
    float mEnvelope = 1;
    double mSum = 1;
    std::vector<float> mDelay;
    std::vector<float> mNeeded;
    std::vector<float> mSmooth;
};

/* What the sound currently depends on. A change is hidden in a short fade. */
struct State {
    bool active = false;
    bool match = true;
    bool swapped = false;
    int width = 0;
    int bass = 0;

    bool operator==(const State& o) const {
        return active == o.active && match == o.match && swapped == o.swapped &&
               width == o.width && bass == o.bass;
    }
};

/* One per output stream: 16 bit, 48 kHz, stereo. */
class SpeakerTune {
  public:
    /* How far the screen is turned, in degrees. */
    static inline std::atomic<int> sRotation{0};

    const State& state() const { return mState; }

    /* Call before the first process() after the stream was stopped. */
    void start() { mStarted = false; }

    /* Returns the frames to play: either the input itself or a corrected copy of it. */
    const int16_t* process(const int16_t* in, size_t frames, bool speaker) {
        if (!mStarted || mFramesToModeCheck <= frames) {
            mMode = property_get_int32("debug.speakertune.mode", 0);
            mWidth = percent("debug.speakertune.width", kWidth);
            mBass = percent("debug.speakertune.bass", kBass);
            mFramesToModeCheck = kSampleRate / 4;
        } else {
            mFramesToModeCheck -= frames;
        }

        State target;
        target.active = speaker && mMode != 1;
        target.match = mMode != 2;
        target.bass = mBass;
        const int rotation = sRotation.load(std::memory_order_relaxed);
        /* The stock HAL swaps the two channels at 270 degrees, after this correction. */
        target.swapped = rotation == 270;
        target.width = rotation == 90 || rotation == 270 ? mWidth : 0;
        if (!mStarted) {
            /* Playback begins, so nothing has to be faded. */
            mStarted = true;
            mFade = 1;
            apply(target);
        }
        if (!target.active && !mState.active && mFade >= 1) return in;

        mOut.resize(frames * kChannels);
        for (size_t i = 0; i < frames; i++) {
            float x[kChannels] = {in[i * kChannels] / 32768.0f, in[i * kChannels + 1] / 32768.0f};
            if (mState.active) correct(x);

            if (!(mState == target)) {
                mFade -= kFadeStep;
                if (mFade <= 0) {
                    mFade = -kSettleMs / kFadeMs;
                    apply(target);
                }
            } else if (mFade < 1) {
                mFade = std::min(1.0f, mFade + kFadeStep);
            }

            for (size_t c = 0; c < kChannels; c++) {
                const long y = lrintf(x[c] * std::max(0.0f, mFade) * 32768.0f);
                mOut[i * kChannels + c] = std::clamp<long>(y, INT16_MIN, INT16_MAX);
            }
        }
        mWidener.flush();
        mVirtualBass.flush();
        for (size_t c = 0; c < kChannels; c++) {
            for (auto& f : mLowCut[c]) f.flush();
            for (auto& f : mSpeaker[c]) f.flush();
            for (auto& f : mEq[c]) f.flush();
        }
        return mOut.data();
    }

  private:
    static constexpr float kFadeStep = 1000.0f / (kSampleRate * kFadeMs);

    static int percent(const char* property, int builtIn) {
        const int value = property_get_int32(property, -1);
        return value < 0 ? builtIn : std::min(value, 100);
    }

    void correct(float* x) {
        const float bass = mVirtualBass.run(x);
        mWidener.run(x);
        for (size_t c = 0; c < kChannels; c++) x[c] += bass;
        for (size_t c = 0; c < kChannels; c++) {
            float y = x[c] * mGain;
            for (auto& f : mLowCut[c]) y = f.run(y);
            for (auto& f : mSpeaker[c]) y = f.run(y);
            for (auto& f : mEq[c]) y = f.run(y);
            x[c] = y;
        }
        mLimiter.run(x);
    }

    void apply(const State& next) {
        mState = next;
        mGain = dbToGain(kGainDb);
        mWidener.configure(next.width, kSampleRate);
        mVirtualBass.configure(next.bass, kSampleRate);
        for (size_t c = 0; c < kChannels; c++) {
            const size_t side = next.swapped ? 1 - c : c;
            mLowCut[c][0].setHighPass(kLowCutHz[side], 0.541f, kSampleRate);
            mLowCut[c][1].setHighPass(kLowCutHz[side], 1.307f, kSampleRate);
            for (size_t i = 0; i < std::size(kSpeakerBands[0]); i++) {
                Band band = kSpeakerBands[side][i];
                if (!next.match) band.db = 0;
                mSpeaker[c][i].setPeak(band, kSampleRate);
            }
            for (size_t i = 0; i < std::size(kEqBands); i++) {
                mEq[c][i].setPeak(kEqBands[i], kSampleRate);
            }
            for (auto& f : mLowCut[c]) f.reset();
            for (auto& f : mSpeaker[c]) f.reset();
            for (auto& f : mEq[c]) f.reset();
        }
        mLimiter.configure(kSampleRate);
    }

    bool mStarted = false;
    int mMode = 0;
    int mWidth = 0;
    int mBass = 0;
    size_t mFramesToModeCheck = 0;
    State mState;
    float mFade = 1;
    float mGain = 1;
    Widener mWidener;
    VirtualBass mVirtualBass;
    Biquad mLowCut[kChannels][2];
    Biquad mSpeaker[kChannels][std::size(kSpeakerBands[0])];
    Biquad mEq[kChannels][std::size(kEqBands)];
    Limiter mLimiter;
    std::vector<int16_t> mOut;
};

}  // namespace speakertune
