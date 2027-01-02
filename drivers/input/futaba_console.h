/* SPDX-License-Identifier: MIT */
#pragma once

#include "futaba_profile.h"

struct iqs5xx_config;

struct ft_sample {
    uint32_t ms;
    int32_t speed;
    int16_t dx, dy, out_x, out_y;
    uint16_t x[2], y[2];
    uint8_t fingers, cycle, dt, flags;
};

void futaba_defaults(const struct iqs5xx_config *config);
void futaba_read_profile(struct ft_profile *profile);
int futaba_trace_mode(void);
void futaba_sample(int mode, const struct ft_sample *sample);
void futaba_resolution(uint16_t x, uint16_t y);
int futaba_stack_remaining(void);
void futaba_pad_status(int status[4]);
