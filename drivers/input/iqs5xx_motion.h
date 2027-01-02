/*
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

// Frame intervals outside this range are stalls or timer jitter, not real finger speed.
#define IQS5XX_MOTION_MIN_DT_MS 5
#define IQS5XX_MOTION_MAX_DT_MS 50

struct iqs5xx_motion_config {
    // Gain in percent at or below speed_min and at or above speed_max.
    uint16_t gain_min;
    uint16_t gain_max;
    // Finger speed in trackpad units per second.
    uint16_t speed_min;
    uint16_t speed_max;
    uint16_t divisor;
    uint8_t curve_strength; // Smoothstep weight in percent.
};

struct iqs5xx_motion_state {
    bool active;
    uint32_t last_ms;
    int32_t speed;
    int32_t rem_x;
    int32_t rem_y;
};

static inline void iqs5xx_motion_reset(struct iqs5xx_motion_state *state) {
    *state = (struct iqs5xx_motion_state){0};
}

static inline uint64_t iqs5xx_motion_length_squared(int32_t x, int32_t y) {
    return (uint64_t)((int64_t)x * x) + (uint64_t)((int64_t)y * y);
}

static inline uint32_t iqs5xx_motion_length(int32_t x, int32_t y) {
    if (x == 0 || y == 0) {
        int64_t axis = x == 0 ? y : x;
        return (uint32_t)(axis < 0 ? -axis : axis);
    }

    // Build the integer square root from the most significant bit down.
    uint64_t squared = iqs5xx_motion_length_squared(x, y);
    uint32_t length = 0;
    for (uint32_t bit = 1U << 31; bit != 0; bit >>= 1) {
        uint32_t trial = length | bit;
        if ((uint64_t)trial * trial <= squared) {
            length = trial;
        }
    }
    return length;
}

static inline int32_t iqs5xx_motion_gain(const struct iqs5xx_motion_config *cfg, int32_t speed) {
    if (speed <= cfg->speed_min || cfg->speed_max <= cfg->speed_min) {
        return cfg->gain_min;
    }
    if (speed >= cfg->speed_max) {
        return cfg->gain_max;
    }

    uint32_t offset = speed - cfg->speed_min;
    uint32_t span = cfg->speed_max - cfg->speed_min;
    int64_t delta = (int32_t)cfg->gain_max - cfg->gain_min;
    uint32_t strength = cfg->curve_strength;
    if (strength == 0) {
        return cfg->gain_min + delta * offset / span;
    }

    // Blend linear t with smoothstep t²(3 - 2t). Q20 keeps the cubic within 64 bits.
    const uint32_t one = 1U << 20;
    uint32_t t = ((uint64_t)offset << 20) / span;
    uint32_t smooth = ((uint64_t)t * t * (3 * one - 2 * t)) >> 40;
    uint32_t blended = (100 - strength) * t + strength * smooth;
    return cfg->gain_min + delta * blended / (100 * one);
}

static inline int16_t iqs5xx_motion_scale(int32_t delta, int32_t gain, int32_t scale,
                                          int32_t *rem) {
    int32_t total = delta * gain + *rem;
    int32_t out = total / scale;

    *rem = total - out * scale;
    return (int16_t)(out > INT16_MAX ? INT16_MAX : out < INT16_MIN ? INT16_MIN : out);
}

// Return the interval used for this sample so debug logs can distinguish it from the raw times.
static inline uint32_t iqs5xx_motion_apply(const struct iqs5xx_motion_config *cfg,
                                           struct iqs5xx_motion_state *state, uint32_t now_ms,
                                           uint16_t first_dt_ms, int16_t *x, int16_t *y) {
    uint32_t dt = state->active ? now_ms - state->last_ms : first_dt_ms;
    // A long gap breaks velocity continuity, but not the sub-counts of the same touch.
    bool continuous = state->active && dt <= IQS5XX_MOTION_MAX_DT_MS;
    int32_t scale = 100 * (cfg->divisor ? cfg->divisor : 1);

    if (dt < IQS5XX_MOTION_MIN_DT_MS) {
        dt = IQS5XX_MOTION_MIN_DT_MS;
    } else if (dt > IQS5XX_MOTION_MAX_DT_MS) {
        dt = IQS5XX_MOTION_MAX_DT_MS;
    }

    // Scale before taking the root to retain fractional lengths on short diagonal moves.
    int32_t speed = iqs5xx_motion_length((int32_t)*x * 1000, (int32_t)*y * 1000) / dt;

    if (!continuous || state->speed == 0) {
        // Initial contact often reports zero. Seed the filter with the first actual movement.
        state->speed = speed;
    } else if (speed < state->speed) {
        // Give fine corrections after a flick more weight than the preceding fast samples.
        state->speed = (state->speed + 3 * speed) / 4;
    } else {
        state->speed = (state->speed + speed) / 2;
    }
    state->last_ms = now_ms;
    state->active = true;

    int32_t gain = iqs5xx_motion_gain(cfg, state->speed);

    *x = iqs5xx_motion_scale(*x, gain, scale, &state->rem_x);
    *y = iqs5xx_motion_scale(*y, gain, scale, &state->rem_y);
    return dt;
}

#define IQS5XX_DRAG_FINGERS 2

struct iqs5xx_finger {
    bool valid;
    int16_t x;
    int16_t y;
};

// Relative motion is only available for a single finger. With more fingers down, follow whichever
// tracked finger moved furthest, so one can rest while the other slides.
static inline void iqs5xx_motion_track_fingers(struct iqs5xx_finger *prev,
                                               const struct iqs5xx_finger *cur, int16_t *x,
                                               int16_t *y) {
    uint64_t best_squared = 0;

    *x = 0;
    *y = 0;
    for (int i = 0; i < IQS5XX_DRAG_FINGERS; i++) {
        if (prev[i].valid && cur[i].valid) {
            int32_t dx = cur[i].x - prev[i].x;
            int32_t dy = cur[i].y - prev[i].y;
            uint64_t squared = iqs5xx_motion_length_squared(dx, dy);

            if (squared > best_squared) {
                best_squared = squared;
                *x = (int16_t)dx;
                *y = (int16_t)dy;
            }
        }
        prev[i] = cur[i];
    }
}
