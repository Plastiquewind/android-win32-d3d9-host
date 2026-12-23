/* The production hold (host/game_hold.c) against a thread that presents: it stops, keeps the host lock free, lets
 * frames through for a new surface, and goes on. Builds alone, for any Android ABI. */
#define VOID_HOST_H   /* host.h is ARM64 only and wants a game: the few declarations the hold uses stand here */
int void_host_gate_owned(void);
void void_blocking_begin(void);
void void_blocking_end(void);
#include "../host/game_hold.c"
#include <assert.h>
#include <stdio.h>
#include <unistd.h>

static int follows, quit, frames, waiting, owned = 1;
int void_host_gate_owned(void) { return owned; }
void void_blocking_begin(void) { __atomic_store_n(&waiting, 1, __ATOMIC_SEQ_CST); }
void void_blocking_end(void) { __atomic_store_n(&waiting, 0, __ATOMIC_SEQ_CST); }

static void *game(void *unused)
{
    (void)unused;
    while (!__atomic_load_n(&quit, __ATOMIC_SEQ_CST)) {
        __atomic_add_fetch(&frames, 1, __ATOMIC_SEQ_CST);
        void_game_hold_wait(follows);
        usleep(1000);
    }
    return NULL;
}
static int now(void) { return __atomic_load_n(&frames, __ATOMIC_SEQ_CST); }
/* Frames made in the next 200 ms. */
static int made(void) { int before = now(); usleep(200000); return now() - before; }
/* The game goes on: 20 frames more, however slow the device is, within 10 s. */
static int runs(void)
{
    int before = now();
    for (int i = 0; i < 1000 && now() - before < 20; ++i) usleep(10000);
    return now() - before >= 20;
}
/* Exactly n frames are let through, and then no more. */
static int passes(int before, int n)
{
    for (int i = 0; i < 1000 && now() - before < n; ++i) usleep(10000);
    return !made() && now() - before == n;
}

static void run(int renderer_follows)
{
    pthread_t thread;
    follows = renderer_follows; quit = 0;
    void_game_hold_surface(1);
    assert(!pthread_create(&thread, NULL, game, NULL));
    assert(runs() && !void_game_hold_resumed());
    void_game_hold(1); usleep(300000);
    assert(void_game_held() && !made() && __atomic_load_n(&waiting, __ATOMIC_SEQ_CST) == owned);
    void_game_hold(1); assert(!made());                         /* again: nothing changes */
    int before = now();
    void_game_hold_surface(0);
    assert(passes(before, follows ? 2 : 0));     /* the surface goes: only OpenGL ES lets go of it */
    before = now();
    void_game_hold_surface(1);
    assert(passes(before, 3));                     /* a new one: drawn again, then still */
    void_game_hold(0);
    assert(runs() && !__atomic_load_n(&waiting, __ATOMIC_SEQ_CST));
    assert(void_game_hold_resumed() && !void_game_hold_resumed());
    void_game_hold_surface(0); void_game_hold(1); usleep(300000);
    assert(!made());                                            /* frames due from before the hold do not count */
    void_game_hold(0);
    __atomic_store_n(&quit, 1, __ATOMIC_SEQ_CST);
    assert(!pthread_join(thread, NULL));
    (void)void_game_hold_resumed();                             /* the last hold's, not the next run's */
}

int main(void)
{
    run(1);
    run(0);
    owned = 0; run(1);
    assert(!waiting);
    puts("game hold PASS: stops after a present, follows the surface, goes on, gives up the host lock only if held");
    return 0;
}
