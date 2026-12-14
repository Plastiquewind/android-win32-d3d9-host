/* Stuck Direct3D 9 queries under DXVK: a query whose GetData with D3DGETDATA_FLUSH keeps answering S_FALSE.
 *
 * Seen on a Galaxy S23+ (Adreno 740, Turnip): UE3's render thread polled one query in its GetData loop for
 * minutes while DXVK's CS, submit and queue threads slept with no GPU work left, so the game drew no frame
 * again. DXVK answers S_FALSE without end for a query it holds begun, or one whose results never arrive.
 * Windows drivers answer every ended query eventually.
 *
 * The render thread keeps one record: the query it polls, when that query first answered S_FALSE to a FLUSH
 * poll, and how many polls since. Another query, another answer or a poll without FLUSH starts over. Once
 * one query has answered S_FALSE for the limit (1 s by default, VOID_DXVK_QUERY_TIMEOUT_MS, 0 = never), the
 * caller logs it and answers "done, visible" in its place, as for the queries DXVK rejects (d3d9_dxvk.c).
 * The clock then starts again, so a query the game keeps polling is answered once per limit, not per poll.
 *
 * The results go missing for a whole batch at once: on the S23+ some 24 queries ended in one frame never answered,
 * and at 1 s each (several polled twice) that frame took 110 s; queries ended in the next frames went missing too.
 * So once a query has timed out, a query ended before that moment, or any query within DXVK_QUERY_STALL_WINDOW_NS
 * of it, is answered at its first S_FALSE (DXVK_QUERY_STALL_SHORT_NS); later queries get the full limit again.
 * At 5 ms each, the two or three frames of lost queries (some 600 a frame) still cost the S23+ about 5 s.
 *
 * Plain C with no host dependencies: tests/test_dxvk_query_stall.c runs it as it is. */
typedef struct dxvk_query_stall {
    uint32_t query;             /* guest query being polled, 0 none */
    uint64_t since_ns;          /* its first S_FALSE to a FLUSH poll */
    uint32_t polls;             /* S_FALSE FLUSH polls since */
    uint64_t timed_out_ns;      /* when a query last timed out, 0 never */
} dxvk_query_stall;

#define DXVK_QUERY_STALL_SHORT_NS 0ull            /* the first S_FALSE */
#define DXVK_QUERY_STALL_WINDOW_NS 2000000000ull  /* 2 s */

/* Returns 1 when the query has been stuck for limit_ns or longer (the caller answers for it), else 0.
 * result is what DXVK answered, flags GetData's flags, ended_ns when the query's last Issue ran (0 unknown).
 * limit_ns 0 never times out. */
static int dxvk_query_stall_note(dxvk_query_stall *s, uint32_t query, uint32_t result, uint32_t flags,
                                 uint64_t ended_ns, uint64_t now_ns, uint64_t limit_ns,
                                 uint32_t *polls, uint64_t *stuck_ns)
{
    /* S_FALSE is 1; D3DGETDATA_FLUSH is bit 0. */
    if (result != 1u || !(flags & 1u) || !query) { s->query = 0; s->polls = 0; return 0; }
    if (s->query != query) { s->query = query; s->since_ns = now_ns; s->polls = 0; }
    ++s->polls;
    if (!limit_ns) return 0;
    int lost = s->timed_out_ns && ((ended_ns && ended_ns <= s->timed_out_ns) ||
                                   now_ns - s->timed_out_ns < DXVK_QUERY_STALL_WINDOW_NS);
    uint64_t limit = lost && DXVK_QUERY_STALL_SHORT_NS < limit_ns ? DXVK_QUERY_STALL_SHORT_NS : limit_ns;
    if (now_ns - s->since_ns < limit) return 0;
    if (polls) *polls = s->polls;
    if (stuck_ns) *stuck_ns = now_ns - s->since_ns;
    if (limit == limit_ns) s->timed_out_ns = now_ns;
    s->since_ns = now_ns; s->polls = 0;
    return 1;
}

/* VOID_DXVK_QUERY_TIMEOUT_MS: milliseconds, 0 turns the timeout off; default 1000, at most 60000. */
static uint64_t dxvk_query_stall_limit_ns(const char *value)
{
    if (!value || !*value) return 1000000000ull;
    char *end; unsigned long ms = strtoul(value, &end, 10);
    if (*end || ms > 60000ul) return 1000000000ull;
    return (uint64_t)ms * 1000000ull;
}
