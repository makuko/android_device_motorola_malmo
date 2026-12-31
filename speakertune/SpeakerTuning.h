/*
 * SPDX-FileCopyrightText: 2026 Markus Schmidt
 * SPDX-License-Identifier: Apache-2.0
 */

/* All sound settings of the speaker correction. This is the only file to edit when tuning. */

#pragma once

struct Band {
    float hz;
    float q;
    float db;
};

/* Takes away bass the speakers cannot play, 24 dB per octave. */
static const float kLowCutHz[2] = {123.0f, 129.0f};

/*
 * Step 1: make both speakers sound alike. "Left" and "right" are the physical speakers that play
 * these channels while the phone is upright. Fitted to the speaker curves of the stock firmware.
 */
static const Band kSpeakerBands[2][5] = {
        /* left */
        {{120, 0.70f, -3.5f}, {451, 1.16f, -2.3f}, {683, 1.81f, -4.4f},
         {3990, 4.00f, -3.6f}, {4821, 3.83f, -5.7f}},
        /* right */
        {{195, 0.44f, -1.6f}, {630, 1.52f, -2.6f}, {851, 2.03f, -5.4f},
         {4286, 2.68f, -4.9f}, {5193, 2.51f, -4.6f}},
};

/* Step 2: the overall sound, the same for both speakers. {Hz, Q, dB}; 0 dB does nothing. */
static const Band kEqBands[] = {
        {250, 0.9f, 0.0f},
        {600, 0.9f, 0.0f},
        {1500, 0.9f, 0.0f},
        {4000, 0.9f, 0.0f},
        {10000, 0.9f, 0.0f},
};

/*
 * Step 3: wider stereo while the phone is held sideways, 0 (off) to 100. Only the difference
 * between the two channels is processed, so voices and everything else in the middle stay as they
 * are.
 */
static const int kWidth = 50;

/*
 * Step 4: virtual bass, 0 (off) to 100. The ear hears a deep note even when only its overtones are
 * there, so this adds overtones of the bass that the speakers cannot play.
 */
static const int kBass = 50;

/* Makes up for the level lost to the cuts above. */
static const float kGainDb = 3.0f;

/* Step 5: peaks never get louder than this. */
static const float kLimitDb = -1.0f;
static const float kLimitReleaseMs = 80.0f;
