/* SPDX-License-Identifier: MIT */
/* FAILURE-MODES-vsync-schedule.md V2, V3, V7, V9: the CRTC_VSYNC one-shot
 * schedule decision, and the overlap of an older timer callback with a newer
 * swap-completion re-phase in both orders.  Values are performance-counter
 * ticks at 10 MHz, 120 Hz (period 83333), re-phase = period + 0.75 ms. */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "agxw_vsync_schedule.h"

#define FREQ INT64_C(10000000)
#define PERIOD INT64_C(83333)
#define REPHASE (PERIOD + INT64_C(7500))

static int failures;

static void check(int condition, const char *message)
{
    if (!condition) {
        fprintf(stderr, "agxw-vsync-schedule: FAIL: %s\n", message);
        failures++;
    }
}

/* The driver's serialized arm paths, reduced to the stored due point: the
 * last stored value is the armed one (the lock orders store and ExSetTimer). */
struct model {
    int64_t stored;
};

static void rephase(struct model *m, int64_t now)
{
    m->stored = now + REPHASE;
}

static void callback(struct model *m, int64_t now)
{
    int64_t next = 0;

    if (agxw_vsync_callback_next_due(m->stored, now, PERIOD, &next))
        m->stored = next;
}

int main(void)
{
    int64_t next = 0;
    struct model m;
    const int64_t due0 = INT64_C(1000000);
    const int64_t completion = due0 + INT64_C(2000);

    /* V2/V3: an on-time or slightly late tick advances by exactly one period. */
    check(agxw_vsync_callback_next_due(due0, due0, PERIOD, &next) == 1 &&
              next == due0 + PERIOD, "on-time tick advances one period");
    check(agxw_vsync_callback_next_due(due0, due0 + 900, PERIOD, &next) == 1 &&
              next == due0 + PERIOD, "late tick keeps the absolute schedule");
    /* V3: a tick later than a whole period skips past periods, into the future. */
    check(agxw_vsync_callback_next_due(due0, due0 + 2 * PERIOD + 10, PERIOD, &next) == 1 &&
              next == due0 + 3 * PERIOD && next > due0 + 2 * PERIOD + 10,
          "very late tick skips whole periods");
    /* Unset (0) or stale schedule restarts one period from now. */
    check(agxw_vsync_callback_next_due(0, due0, PERIOD, &next) == 1 &&
              next == due0 + PERIOD, "unset schedule restarts from now");
    /* V9: an early expiry re-arms the same due point; it is never consumed. */
    check(agxw_vsync_callback_next_due(due0, due0 - 1000, PERIOD, &next) == 1 &&
              next == due0, "early expiry keeps its due point");
    /* V7: a stored due point anywhere in the future is owed, not consumed. */
    check(agxw_vsync_callback_next_due(due0 + PERIOD, due0, PERIOD, &next) == 1 &&
              next == due0 + PERIOD, "newer arm a period ahead is kept");
    check(agxw_vsync_callback_next_due(due0 + 1, due0, PERIOD, &next) == 1 &&
              next == due0 + 1, "newer arm one tick ahead is kept");
    check(agxw_vsync_callback_next_due(due0, due0, 0, &next) == 0, "zero period never arms");

    /* V7, the reported orders: the old tick fired at due0; its callback is
     * delayed; the completion re-phases (deadline 90,833 ticks later); the
     * callback resumes at several points before that deadline, including
     * either side of half a period (review of d5b2d96f: 49,166 / 49,167,
     * and 50,000).  The re-phase deadline must survive every time. */
    {
        static const int64_t resume[] = {
            500, 41666, 41667, 49166, 49167, 50000, 90000, REPHASE - 1,
        };
        for (size_t i = 0; i < sizeof(resume) / sizeof(resume[0]); i++) {
            m.stored = due0;
            rephase(&m, completion);
            callback(&m, completion + resume[i]);
            if (m.stored != completion + REPHASE) {
                fprintf(stderr, "agxw-vsync-schedule: resume at +%lld moved the deadline to +%lld\n",
                        (long long)resume[i], (long long)(m.stored - completion));
            }
            check(m.stored == completion + REPHASE,
                  "callback after re-phase keeps the re-phase deadline");
        }
    }

    /* V7, the other order: the callback runs before the completion, then the
     * re-phase arms; the re-phase deadline must be the armed one. */
    m.stored = due0;
    callback(&m, due0 + 100);
    check(m.stored == due0 + PERIOD, "callback first advances one period");
    rephase(&m, completion);
    check(m.stored == completion + REPHASE,
          "re-phase after callback replaces the callback's arm");

    /* The schedule keeps running after either order: the re-phase tick fires
     * and advances one period from the re-phase deadline. */
    callback(&m, completion + REPHASE + 50);
    check(m.stored == completion + REPHASE + PERIOD,
          "next tick advances from the re-phase deadline");

    /* Long run: 10000 ticks, each up to 0.3 ms late, never drift. */
    m.stored = due0;
    for (int i = 0; i < 10000; i++)
        callback(&m, m.stored + (int64_t)((i * 37) % 3000));
    check(m.stored == due0 + INT64_C(10000) * PERIOD, "no drift over 10000 late ticks");

    (void)FREQ;
    if (failures != 0)
        return 1;
    printf("agxw-vsync-schedule: OK\n");
    return 0;
}
