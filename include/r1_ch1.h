/* SPDX-License-Identifier: BSL-1.0
 * Copyright (c) 2026 even-r1-esp32s3 contributors. */
#pragma once
#include <stdbool.h>
#include "r1_legacy.h"

/* Per connection. Only a NimBLE subscription event changes subscribed.
 * Never override a cancellation, even after another 0x88 or 0x85. */
struct r1_ch1 {
    bool subscribed;
    bool cccd_seen;
    bool pair_seen;
    bool touch_seen;
};

/* Only call for parsed requests accepted on the glasses link. The first
 * setup request starts compatibility, independent of 0x85's enable bit. */
static inline bool r1_ch1_setup_seen(const struct r1_ch1 *ch) {
    return ch->pair_seen || ch->touch_seen;
}

static inline bool r1_ch1_observe(struct r1_ch1 *ch, enum r1_legacy_action action) {
    bool first = !r1_ch1_setup_seen(ch);
    if (action == R1_LEGACY_PAIR_GLASSES) ch->pair_seen = true;
    else if (action == R1_LEGACY_TOUCH_ENABLE) ch->touch_seen = true;
    else return false;
    return first;
}

static inline void r1_ch1_subscription(struct r1_ch1 *ch, bool enabled) {
    ch->cccd_seen = true;
    ch->subscribed = enabled;
}

enum r1_ch1_route { R1_CH1_BLOCKED, R1_CH1_SUBSCRIBED, R1_CH1_COMPAT };

static inline enum r1_ch1_route r1_ch1_route(const struct r1_ch1 *ch, bool compat,
                                            bool glasses, bool ch2, int target) {
    if (ch->subscribed) return R1_CH1_SUBSCRIBED;
    if (compat && glasses && !ch2 && r1_ch1_setup_seen(ch) &&
        !ch->cccd_seen && (target == 0 || target == 1)) return R1_CH1_COMPAT;
    return R1_CH1_BLOCKED;
}
