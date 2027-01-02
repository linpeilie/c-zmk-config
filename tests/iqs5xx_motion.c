/*
 * SPDX-License-Identifier: MIT
 *
 * Host test: cc -std=c11 tests/iqs5xx_motion.c -o test_motion && ./test_motion
 */

#include <assert.h>

#include "../drivers/input/iqs5xx_motion.h"

static const struct iqs5xx_motion_config pointer = {
    .gain_min = 40, .gain_max = 90, .speed_min = 500, .speed_max = 8000,
    .divisor = 1, .curve_strength = 50,
};

static int32_t first_speed(int16_t x, int16_t y) {
    struct iqs5xx_motion_state state = {0};
    iqs5xx_motion_apply(&pointer, &state, 0, 15, &x, &y);
    return state.speed;
}

static void test_direction(void) {
    assert(first_speed(104, 0) == 6933);
    assert(first_speed(96, 40) == 6933);
    assert(first_speed(-40, 96) == 6933);
    assert(first_speed(-1, -1) == 94);
    assert(first_speed(INT16_MIN, INT16_MIN) == 3089396);

    // The second finger travels 104 units despite having a larger octagonal estimate.
    struct iqs5xx_finger prev[] = {{true, 0, 0}, {true, 0, 0}};
    const struct iqs5xx_finger cur[] = {{true, 105, 0}, {true, 96, 40}};
    int16_t x, y;
    iqs5xx_motion_track_fingers(prev, cur, &x, &y);
    assert(x == 105 && y == 0);
}

static void test_gain(void) {
    struct iqs5xx_motion_config cfg = pointer;
    assert(iqs5xx_motion_gain(&cfg, 0) == 40);
    assert(iqs5xx_motion_gain(&cfg, 2000) == 47);
    assert(iqs5xx_motion_gain(&cfg, 4250) == 65);
    assert(iqs5xx_motion_gain(&cfg, 6000) == 78);
    assert(iqs5xx_motion_gain(&cfg, 6933) == 85);
    assert(iqs5xx_motion_gain(&cfg, 9000) == 90);

    // Check the fixed-point implementation against exact fractions for the Futaba range.
    const int64_t span = cfg.speed_max - cfg.speed_min;
    for (int weight = 0; weight <= 100; weight += 50) {
        cfg.curve_strength = weight;
        for (int64_t x = 0; x <= span; x++) {
            int64_t linear = x * span * span;
            int64_t smooth = x * x * (3 * span - 2 * x);
            int64_t mixed = (100 - weight) * linear + weight * smooth;
            int expected = 40 + 50 * mixed / (100 * span * span * span);
            assert(iqs5xx_motion_gain(&cfg, cfg.speed_min + x) == expected);
        }
    }
}

int main(void) {
    test_direction();
    test_gain();
    return 0;
}
