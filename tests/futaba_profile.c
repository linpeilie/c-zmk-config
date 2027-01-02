/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include "../drivers/input/futaba_profile.h"

static const struct ft_profile factory = {
    .value = {40, 90, 500, 8000, 50, 55, 200, 100, 24, 1, 2, 1, 1, 1, 1},
    .name = "Futaba",
};

static void bounds(void) {
    uint32_t n;
    assert(!ft_number("", &n) && !ft_number("-1", &n));
    assert(!ft_number("7x", &n) && !ft_number("4294967296", &n));
    assert(ft_number("4294967295", &n) && n == UINT32_MAX);
    assert(ft_valid(&factory));
    for (int i = 0; i < FT_FIELDS; i++) {
        struct ft_profile bad = factory;
        bad.value[i] = ft_ranges[i].max + 1;
        assert(!ft_valid(&bad));
        if (ft_ranges[i].step > 1) {
            bad.value[i] = ft_ranges[i].min + 1;
            assert(!ft_valid(&bad));
        }
    }
    struct ft_profile p = factory;
    p.value[FT_LO] = 70;
    assert(!ft_valid(&p));
    p.value[FT_DRAG] = 75;
    assert(ft_valid(&p));
    p.value[FT_HI] = 60;
    assert(!ft_valid(&p));
    char name[FT_NAME_BYTES] = "\xe6\x97\xa5\xe5\xb8\xb8";
    assert(ft_valid_name(name));
    name[1] = 0;
    assert(!ft_valid_name(name));
    memset(name, 'x', sizeof(name));
    assert(ft_valid_name(name));
    name[23] = '\xc2';
    assert(!ft_valid_name(name));
    memset(name, 0, sizeof(name));
    assert(!ft_valid_name(name));
}

static void presets(void) {
    struct ft_bank bank = {0}, staged;
    struct ft_state s = {0};
    for (int i = 0; i < FT_SLOTS; i++) {
        bank.slot[i] = factory;
    }
    ft_load(&s, &bank);
    uint32_t rev = s.revision;
    assert(ft_matches(&s, 0, rev));
    s.draft[0].value[FT_HI] = 75;
    ft_select(&s, 4);
    s.draft[4].value[FT_HI] = 120;
    ft_select(&s, 0);
    assert(!ft_matches(&s, 0, rev)); // switched away and back
    assert(s.draft[0].value[FT_HI] == 75);
    ft_select(&s, FT_SLOTS);
    assert(s.active == 0);
    ft_prepare_save(&s, &staged);
    assert(s.saved.slot[0].value[FT_HI] == 90); // failed write keeps saved values
    assert(staged.slot[4].value[FT_HI] == 90);
    assert(staged.slot[0].value[FT_HI] == 75);
    ft_select(&s, 4);
    s.saved = staged; // flash completed after a key press
    assert(s.active == 4 && s.draft[4].value[FT_HI] == 120);
    ft_load(&s, &staged);
    assert(s.active == 0 && s.draft[0].value[FT_HI] == 75 && s.draft[4].value[FT_HI] == 90);
    ft_select(&s, 2);
    ft_prepare_save(&s, &staged);
    ft_load(&s, &staged);
    assert(s.active == 2 && s.draft[0].value[FT_HI] == 75);
}

int main(void) {
    bounds();
    presets();
    return 0;
}
