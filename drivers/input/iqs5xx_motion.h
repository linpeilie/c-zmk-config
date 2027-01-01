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

// Octagonal approximation of sqrt(x^2 + y^2), within about 7%.
static inline int32_t iqs5xx_motion_length(int32_t x, int32_t y) {
    x = x < 0 ? -x : x;
    y = y < 0 ? -y : y;

    int32_t major = x > y ? x : y;
    int32_t minor = x > y ? y : x;

    return major + (minor * 3) / 8;
}

static inline int32_t iqs5xx_motion_gain(const struct iqs5xx_motion_config *cfg, int32_t speed) {
    if (speed <= cfg->speed_min || cfg->speed_max <= cfg->speed_min) {
        return cfg->gain_min;
    }
    if (speed >= cfg->speed_max) {
        return cfg->gain_max;
    }

    return cfg->gain_min + ((int32_t)cfg->gain_max - cfg->gain_min) * (speed - cfg->speed_min) /
                               (cfg->speed_max - cfg->speed_min);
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

    int32_t speed = iqs5xx_motion_length(*x, *y) * 1000 / (int32_t)dt;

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
    int32_t best = 0;

    *x = 0;
    *y = 0;
    for (int i = 0; i < IQS5XX_DRAG_FINGERS; i++) {
        if (prev[i].valid && cur[i].valid) {
            int32_t dx = cur[i].x - prev[i].x;
            int32_t dy = cur[i].y - prev[i].y;
            int32_t length = iqs5xx_motion_length(dx, dy);

            if (length > best) {
                best = length;
                *x = (int16_t)dx;
                *y = (int16_t)dy;
            }
        }
        prev[i] = cur[i];
    }
}
