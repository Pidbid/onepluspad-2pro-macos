// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

struct ShadowSample {
    uint64_t ns, shown;
    unsigned long long busy, submits, low;
};

// machdep.sm8750_gpu_busy: reject changes of format instead of mixing up units.
static bool readBusy(const char *s, struct ShadowSample *p)
{
    unsigned long long lowBusy, bursts;
    int end = 0;
    if (strchr(s, '-') || sscanf(s, "busy_us %llu low_busy_us %llu submits %llu bursts %llu low_submits %llu %n",
                                 &p->busy, &lowBusy, &p->submits, &bursts, &p->low, &end) != 5)
        return false;
    return end && !s[end] && p->low <= p->submits && lowBusy <= p->busy;
}

struct ShadowRates {
    double seconds, busyPercent, submitsPerSecond, busyUsPerSubmit;
};

static bool shadowRates(struct ShadowSample a, struct ShadowSample b, struct ShadowRates *r)
{
    if (b.ns <= a.ns || b.busy < a.busy || b.shown < a.shown || b.submits <= a.submits ||
        b.low < a.low || b.low - a.low > b.submits - a.submits)
        return false;
    double submits = b.submits - a.submits;
    r->seconds = (b.ns - a.ns) / 1e9;
    r->busyPercent = (b.busy - a.busy) / (r->seconds * 1e4);
    r->submitsPerSecond = submits / r->seconds;
    r->busyUsPerSubmit = (b.busy - a.busy) / submits;
    return true;
}
