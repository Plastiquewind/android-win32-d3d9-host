/* Stuck-query timeout (production host/dxvk_query_stall.inc, used by d3d9_dxvk.c): a query that answers S_FALSE to
 * FLUSH polls times out after the limit, and only then; another query, another answer or a poll without FLUSH
 * starts over; after a timeout the clock starts again; after a timeout, queries ended before it or polled within
 * 2 s of it time out at their first S_FALSE, later ones after the full limit; limit 0 never times out; VOID_DXVK_QUERY_TIMEOUT_MS parses.
 * Needs nothing from the host. Build for the device with the NDK's clang, e.g.
 *   clang --target=aarch64-linux-android29 -O2 -Wall -Wextra -Werror tests/test_dxvk_query_stall.c -o test_dxvk_query_stall
 * then run it there (adb push, adb shell). */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include "../host/dxvk_query_stall.inc"

#define MS 1000000ull
#define S_FALSE_ 1u
#define FLUSH 1u

int main(void)
{
    dxvk_query_stall s = {0};
    uint32_t polls = 0; uint64_t stuck = 0;
    const uint64_t limit = 1000 * MS;

    /* Stuck query: no timeout before the limit, one at it, with the polls and time counted. */
    for (uint64_t t = 0; t < 1000; t += 10)
        assert(!dxvk_query_stall_note(&s, 0x100, S_FALSE_, FLUSH, 0, 5000 * MS + t * MS, limit, &polls, &stuck));
    assert(dxvk_query_stall_note(&s, 0x100, S_FALSE_, FLUSH, 0, 6000 * MS, limit, &polls, &stuck));
    assert(polls == 101 && stuck == 1000 * MS);
    /* The clock starts again after a timeout: at the first S_FALSE within the 2 s window from it (6000 ms), the full limit after
     * the window; a full-limit timeout opens a new window. */
    assert(dxvk_query_stall_note(&s, 0x100, S_FALSE_, FLUSH, 0, 6004 * MS, limit, &polls, &stuck));
    assert(polls == 1 && stuck == 4 * MS);
    assert(dxvk_query_stall_note(&s, 0x100, S_FALSE_, FLUSH, 0, 6004 * MS, limit, &polls, &stuck));
    assert(polls == 1 && stuck == 0);
    /* 8000 ms on: past the window, the first S_FALSE no longer does; the full limit does and opens a new window. */
    dxvk_query_stall r = {0};
    r.timed_out_ns = 6000 * MS;
    assert(!dxvk_query_stall_note(&r, 0x100, S_FALSE_, FLUSH, 0, 8000 * MS, limit, &polls, &stuck));
    assert(dxvk_query_stall_note(&r, 0x100, S_FALSE_, FLUSH, 0, 9000 * MS, limit, &polls, &stuck));
    assert(stuck == 1000 * MS && r.timed_out_ns == 9000 * MS);
    assert(dxvk_query_stall_note(&r, 0x100, S_FALSE_, FLUSH, 0, 9001 * MS, limit, &polls, &stuck));
    assert(stuck == 1 * MS);

    /* Each of these starts over: an answer (D3D_OK), a poll without FLUSH, another query, a null query. */
    const struct { uint32_t query, result, flags; } breaks[] = {
        {0x100, 0u, FLUSH}, {0x100, S_FALSE_, 0u}, {0x200, S_FALSE_, FLUSH}, {0, S_FALSE_, FLUSH},
        {0x100, 0x8876086Cu, FLUSH},
    };
    for (size_t i = 0; i < sizeof breaks / sizeof *breaks; ++i) {
        dxvk_query_stall b = {0};
        assert(!dxvk_query_stall_note(&b, 0x100, S_FALSE_, FLUSH, 0, 0, limit, NULL, NULL));
        assert(!dxvk_query_stall_note(&b, breaks[i].query, breaks[i].result, breaks[i].flags, 0, 900 * MS, limit, NULL, NULL));
        /* 0x100 again at 1500 ms: stuck 600 ms at most (or since 900 ms), not 1500. */
        assert(!dxvk_query_stall_note(&b, 0x100, S_FALSE_, FLUSH, 0, 1500 * MS, limit, NULL, NULL));
    }

    /* Two queries polled in turn never time out each other (UE3 polls one at a time; this is the record's limit). */
    dxvk_query_stall a = {0};
    for (uint64_t t = 0; t < 5000; t += 10)
        assert(!dxvk_query_stall_note(&a, (t / 10) % 2 ? 0x100 : 0x200, S_FALSE_, FLUSH, 0, t * MS, limit, NULL, NULL));

    /* A lost batch: once one query has timed out, the others ended before it go at their first S_FALSE, also when polled again;
     * a query ended after the timeout gets the full limit. */
    dxvk_query_stall l = {0};
    assert(!dxvk_query_stall_note(&l, 0x100, S_FALSE_, FLUSH, 50 * MS, 100 * MS, limit, NULL, NULL));
    assert(dxvk_query_stall_note(&l, 0x100, S_FALSE_, FLUSH, 50 * MS, 1100 * MS, limit, &polls, &stuck));
    assert(stuck == 1000 * MS);
    assert(dxvk_query_stall_note(&l, 0x200, S_FALSE_, FLUSH, 60 * MS, 1101 * MS, limit, &polls, &stuck));
    assert(polls == 1 && stuck == 0);
    assert(dxvk_query_stall_note(&l, 0x100, S_FALSE_, FLUSH, 50 * MS, 1107 * MS, limit, NULL, NULL));
    /* Within 2 s of the timeout (at 1100 ms) a query ended after it goes at its first S_FALSE too. */
    assert(dxvk_query_stall_note(&l, 0x300, S_FALSE_, FLUSH, 1200 * MS, 1300 * MS, limit, NULL, NULL));
    /* After the window: the full limit for a query ended after the timeout, or of unknown end time (0). */
    assert(!dxvk_query_stall_note(&l, 0x400, S_FALSE_, FLUSH, 3200 * MS, 3200 * MS, limit, NULL, NULL));
    assert(!dxvk_query_stall_note(&l, 0x400, S_FALSE_, FLUSH, 3200 * MS, 4199 * MS, limit, NULL, NULL));
    assert(dxvk_query_stall_note(&l, 0x400, S_FALSE_, FLUSH, 3200 * MS, 4200 * MS, limit, NULL, NULL));
    assert(!dxvk_query_stall_note(&l, 0x500, S_FALSE_, FLUSH, 0, 6300 * MS, limit, NULL, NULL));
    assert(!dxvk_query_stall_note(&l, 0x500, S_FALSE_, FLUSH, 0, 7299 * MS, limit, NULL, NULL));
    assert(dxvk_query_stall_note(&l, 0x500, S_FALSE_, FLUSH, 0, 7300 * MS, limit, NULL, NULL));

    /* Limit 0 never times out. */
    dxvk_query_stall z = {0};
    for (uint64_t t = 0; t < 100000; t += 1000)
        assert(!dxvk_query_stall_note(&z, 0x100, S_FALSE_, FLUSH, 0, t * MS, 0, NULL, NULL));

    /* VOID_DXVK_QUERY_TIMEOUT_MS. */
    assert(dxvk_query_stall_limit_ns(NULL) == 1000 * MS);
    assert(dxvk_query_stall_limit_ns("") == 1000 * MS);
    assert(dxvk_query_stall_limit_ns("250") == 250 * MS);
    assert(dxvk_query_stall_limit_ns("0") == 0);
    assert(dxvk_query_stall_limit_ns("60000") == 60000 * MS);
    assert(dxvk_query_stall_limit_ns("60001") == 1000 * MS);
    assert(dxvk_query_stall_limit_ns("12x") == 1000 * MS);

    puts("test_dxvk_query_stall: OK");
    return 0;
}
