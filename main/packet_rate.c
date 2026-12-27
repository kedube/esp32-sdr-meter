/* SPDX-License-Identifier: Apache-2.0 */
#include "packet_rate.h"

#include <string.h>

/* Makes room up to and including step `now`. */
static void move_to(packet_rate_t *r, uint32_t now)
{
    if (now > r->step && now - r->step >= RATE_STEPS) {
        memset(r->counts, 0, sizeof(r->counts));
        r->step = now;
    }
    while (r->step < now) {
        memset(r->counts[++r->step % RATE_STEPS], 0, sizeof(r->counts[0]));
    }
}

void packet_rate_add(packet_rate_t *r, uint32_t step, amr_protocol_t protocol)
{
    move_to(r, step);
    r->counts[r->step % RATE_STEPS][protocol]++;
    r->total[protocol]++;
}

int packet_rate_get(packet_rate_t *r, uint32_t now, amr_protocol_t protocol, uint16_t out[RATE_STEPS])
{
    move_to(r, now);
    int count = r->step + 1 < RATE_STEPS ? (int)r->step + 1 : RATE_STEPS;
    for (int i = 0; i < count; i++) {
        out[i] = r->counts[(r->step - count + 1 + i) % RATE_STEPS][protocol];
    }
    return count;
}
