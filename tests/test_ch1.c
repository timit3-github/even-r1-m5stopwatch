/* SPDX-License-Identifier: BSL-1.0
 * Copyright (c) 2026 even-r1-esp32s3 contributors. */
#include "r1_ch1.h"
#include "r1_config.h"
#include <assert.h>
#include <stdio.h>

static void check_setup(const uint8_t *request, size_t len, bool pair_first) {
    struct r1_ch1 ch = {0};
    struct r1_legacy_plan plan;
    assert(r1_legacy_parse(request,len,&plan));
    assert(r1_ch1_observe(&ch,plan.action));
    assert(ch.pair_seen == pair_first && ch.touch_seen == !pair_first);
    assert(!ch.cccd_seen && !ch.subscribed);
    assert(r1_ch1_route(&ch,true,true,false,1) == R1_CH1_COMPAT);
    assert(r1_ch1_route(&ch,true,true,false,0) == R1_CH1_COMPAT);
    assert(r1_ch1_route(&ch,false,true,false,1) == R1_CH1_BLOCKED);
    assert(r1_ch1_route(&ch,true,false,false,1) == R1_CH1_BLOCKED);
    assert(r1_ch1_route(&ch,true,true,true,1) == R1_CH1_BLOCKED);
    assert(r1_ch1_route(&ch,true,true,false,-1) == R1_CH1_BLOCKED);
    assert(r1_ch1_route(&ch,true,true,false,-2) == R1_CH1_BLOCKED);

    /* Retries and the second setup command must not restart initialization. */
    assert(!r1_ch1_observe(&ch,plan.action));
    assert(!r1_ch1_observe(&ch,pair_first ? R1_LEGACY_TOUCH_ENABLE : R1_LEGACY_PAIR_GLASSES));
    assert(ch.pair_seen && ch.touch_seen);
    assert(r1_ch1_route(&ch,true,true,false,1) == R1_CH1_COMPAT);

    /* An explicit unsubscribe wins, even if setup commands are repeated. */
    r1_ch1_subscription(&ch,true);
    assert(r1_ch1_route(&ch,true,true,false,1) == R1_CH1_SUBSCRIBED);
    assert(r1_ch1_route(&ch,false,true,false,-2) == R1_CH1_SUBSCRIBED);
    r1_ch1_subscription(&ch,false);
    r1_ch1_observe(&ch,R1_LEGACY_TOUCH_ENABLE);
    r1_ch1_observe(&ch,R1_LEGACY_PAIR_GLASSES);
    assert(r1_ch1_route(&ch,true,true,false,1) == R1_CH1_BLOCKED);
    r1_ch1_subscription(&ch,true);
    assert(r1_ch1_route(&ch,true,true,false,1) == R1_CH1_SUBSCRIBED);

    /* Handle reuse starts with zeroed per-connection state. */
    ch = (struct r1_ch1){0};
    assert(r1_ch1_route(&ch,true,true,false,1) == R1_CH1_BLOCKED);
    r1_ch1_subscription(&ch,true);
    assert(r1_ch1_route(&ch,false,true,false,-1) == R1_CH1_SUBSCRIBED);
}

int main(void) {
    const uint8_t pair[] = {0,0x35,0x88,0};
    const uint8_t enable[] = {0,0x1a,0x85,1,0,0,0,0};
    const uint8_t disable[] = {0,0x1a,0x85,1,0xff,0,0,0};
    check_setup(pair,sizeof(pair),true);
    check_setup(enable,sizeof(enable),false);
    check_setup(disable,sizeof(disable),false);
    struct r1_legacy_plan plan;
    assert(r1_legacy_parse(disable,sizeof(disable),&plan) && !plan.enabled && plan.response_len==7);
    assert(!r1_legacy_parse(enable,sizeof(enable)-1,&plan));
    assert(!r1_legacy_parse(pair,sizeof(pair)-1,&plan));
    struct r1_ch1 ch = {0};
    assert(!r1_ch1_observe(&ch,R1_LEGACY_UNSUPPORTED));
    assert(!r1_ch1_observe(&ch,R1_LEGACY_HEARTBEAT));
    assert(!r1_ch1_observe(&ch,R1_LEGACY_GLASSES_STATUS));
    assert(!r1_ch1_observe(&ch,R1_LEGACY_HOLD_TIME));
    assert(r1_ch1_route(&ch,true,true,false,1) == R1_CH1_BLOCKED);
    printf("channel 1 tests passed: %s (R1_G2_DIAG=%d)\n", R1_FIRMWARE_VERSION, R1_G2_DIAG);
}
