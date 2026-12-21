// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <assert.h>
#include "../ShadowSample.h"

int main(void)
{
    struct ShadowSample a = {.ns = 100, .shown = 30}, b = {.ns = 2000000100, .shown = 108};
    struct ShadowRates r;
    assert(!readBusy("busy_us 100 low_busy_us 0 submits 6 bursts 2", &a));
    assert(!readBusy("busy_us -1 low_busy_us 0 submits 6 bursts 2 low_submits 0", &a));
    assert(!readBusy("busy_us 100 low_busy_us 0 submits 6 bursts 2 low_submits 7", &a));
    assert(readBusy("busy_us 100 low_busy_us 0 submits 6 bursts 2 low_submits 1\n", &a));
    assert(readBusy("busy_us 500100 low_busy_us 30 submits 86 bursts 5 low_submits 3", &b));
    assert(shadowRates(a, b, &r));
    assert(r.busyPercent == 25 && r.submitsPerSecond == 40 && r.busyUsPerSubmit == 6250);
    assert(!shadowRates(a, a, &r));
    b.shown = 29;
    assert(!shadowRates(a, b, &r));
    b.shown = 108;
    b.low = 0;
    assert(!shadowRates(a, b, &r));
    b.low = 3;
    b.busy = 99;
    assert(!shadowRates(a, b, &r));
    return 0;
}
