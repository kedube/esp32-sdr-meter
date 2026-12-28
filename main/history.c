/* SPDX-License-Identifier: Apache-2.0 */
#include "history.h"

void history_start(history_t *h, uint32_t slot, uint32_t reading)
{
    h->slot = slot;
    h->before = reading;
    for (int i = 0; i < HISTORY_SLOTS; i++) {
        h->values[i] = HISTORY_NOTHING;
    }
    h->values[slot % HISTORY_SLOTS] = reading;
}

void history_add(history_t *h, uint32_t slot, uint32_t reading)
{
    if (slot + 1 == h->slot) {
        slot = h->slot; /* the clock was set back a little */
    }
    if (slot < h->slot || slot - h->slot >= HISTORY_SLOTS) {
        /* A day of silence, or the clock was set for the first time. */
        history_start(h, slot, reading);
        return;
    }
    while (h->slot < slot) {
        uint32_t *oldest = &h->values[++h->slot % HISTORY_SLOTS];
        if (*oldest != HISTORY_NOTHING) {
            h->before = *oldest;
        }
        *oldest = HISTORY_NOTHING;
    }
    h->values[slot % HISTORY_SLOTS] = reading;
}

bool history_get(const history_t *h, uint32_t now, uint32_t out[HISTORY_SLOTS + 1])
{
    if (now + 1 == h->slot) {
        now = h->slot;
    }
    if (now < h->slot || now - h->slot >= HISTORY_SLOTS) {
        return false;
    }
    out[0] = h->before;
    for (uint32_t slot = h->slot - HISTORY_SLOTS + 1; slot <= now - HISTORY_SLOTS; slot++) {
        if (h->values[slot % HISTORY_SLOTS] != HISTORY_NOTHING) {
            out[0] = h->values[slot % HISTORY_SLOTS];
        }
    }
    for (uint32_t i = 1; i <= HISTORY_SLOTS; i++) {
        uint32_t slot = now - HISTORY_SLOTS + i;
        out[i] = slot <= h->slot ? h->values[slot % HISTORY_SLOTS] : HISTORY_NOTHING;
    }
    return true;
}

bool history_take(history_kept_t *kept, int *count, uint32_t protocol, uint32_t id, uint32_t origin, history_t *out)
{
    for (int i = 0; i < *count; i++) {
        if (kept[i].id == id && kept[i].protocol == protocol && kept[i].origin == origin) {
            *out = kept[i].history;
            kept[i] = kept[--*count];
            return true;
        }
    }
    return false;
}
