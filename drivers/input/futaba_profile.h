/* SPDX-License-Identifier: MIT */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define FT_SLOTS 5
#define FT_NAME_BYTES 24
#define FT_KEYS 49

// Field order and units are part of FT1 and the futaba/v1 settings record.
enum ft_field {
    FT_LO, FT_HI, FT_KNEE, FT_TOP, FT_MIX, FT_DRAG, FT_TIME, FT_RELEASE,
    FT_DIV, FT_ONE, FT_TWO, FT_HOLD, FT_SCROLL, FT_X, FT_Y, FT_FIELDS
};

struct ft_range {
    uint16_t min, max, step;
};

static const struct ft_range ft_ranges[FT_FIELDS] = {
    {10, 80, 1}, {50, 140, 1}, {0, 3500, 100}, {4000, 10000, 100}, {0, 100, 1},
    {15, 110, 1}, {80, 400, 10}, {20, 300, 10}, {4, 60, 1}, {0, 3, 1},
    {0, 3, 1}, {0, 1, 1}, {0, 1, 1}, {0, 1, 1}, {0, 1, 1},
};

struct ft_profile {
    uint16_t value[FT_FIELDS];
    char name[FT_NAME_BYTES];
};

struct ft_bank {
    uint16_t boot;
    struct ft_profile slot[FT_SLOTS];
};

struct ft_state {
    struct ft_bank saved;
    struct ft_profile draft[FT_SLOTS];
    uint32_t revision;
    uint16_t active;
};

static inline bool ft_number(const char *str, uint32_t *out) {
    if (!str || !*str) {
        return false;
    }
    uint32_t n = 0;
    for (; *str; str++) {
        unsigned d = *str - '0';
        if (d > 9 || n > (UINT32_MAX - d) / 10) {
            return false;
        }
        n = n * 10 + d;
    }
    *out = n;
    return true;
}

static inline bool ft_valid_name(const char *name) {
    // Zero-padded UTF-8. Reject overlong sequences, surrogates and embedded NULs.
    bool nonblank = false;
    for (int i = 0; i < FT_NAME_BYTES;) {
        unsigned c = (uint8_t)name[i++];
        if (!c) {
            while (i < FT_NAME_BYTES) {
                if (name[i++]) {
                    return false;
                }
            }
            break;
        }
        if (c < 32 || c == 127 || (c >= 128 && c < 194) || c > 244) {
            return false;
        }
        nonblank |= c != ' ';
        if (c < 128) {
            continue;
        }
        int count = c < 224 ? 1 : c < 240 ? 2 : 3;
        if (i + count > FT_NAME_BYTES) {
            return false;
        }
        unsigned next = (uint8_t)name[i];
        if ((c == 224 && next < 160) || (c == 237 && next >= 160) ||
            (c == 240 && next < 144) || (c == 244 && next >= 144)) {
            return false;
        }
        while (count--) {
            if ((name[i++] & 0xc0) != 0x80) {
                return false;
            }
        }
    }
    return nonblank;
}

static inline bool ft_valid(const struct ft_profile *p) {
    const uint16_t *v = p->value;
    for (int i = 0; i < FT_FIELDS; i++) {
        const struct ft_range *r = &ft_ranges[i];
        if (v[i] < r->min || v[i] > r->max || (v[i] - r->min) % r->step) {
            return false;
        }
    }
    return v[FT_LO] <= v[FT_HI] && v[FT_LO] <= v[FT_DRAG] && ft_valid_name(p->name);
}

static inline void ft_load(struct ft_state *s, const struct ft_bank *bank) {
    s->saved = *bank;
    memcpy(s->draft, bank->slot, sizeof(s->draft));
    s->active = bank->boot;
    s->revision++;
}

static inline void ft_select(struct ft_state *s, unsigned slot) {
    if (slot < FT_SLOTS && slot != s->active) {
        s->active = slot;
        s->revision++;
    }
}

static inline bool ft_matches(const struct ft_state *s, uint32_t slot, uint32_t revision) {
    return s->active == slot && s->revision == revision;
}

static inline void ft_prepare_save(const struct ft_state *s, struct ft_bank *bank) {
    *bank = s->saved;
    bank->boot = s->active;
    bank->slot[s->active] = s->draft[s->active];
}
