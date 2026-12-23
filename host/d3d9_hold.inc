/* Holds the game while the activity shows a menu over it. The guest thread that presents waits after its frame is on
 * the screen, so the last picture stays; a game whose other threads keep pace with its frames stops with it. Threads
 * that do not (loading, sound) run on, and the guest's clocks too: the frame after the hold sees the whole time that
 * passed, as it does after the app was in the background.
 * Both hosts include it (game_hold.c, host64_hold.c), with void_host_gate_owned and void_blocking_begin/end theirs. */
#include <pthread.h>

/* A leaf lock: nothing else is taken under it, so the activity may call in while it holds its window lock. */
static pthread_mutex_t hold_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t hold_cond = PTHREAD_COND_INITIALIZER;
static int held, surface_alive, frames_due, resumed;

int void_game_held(void) { return __atomic_load_n(&held, __ATOMIC_ACQUIRE); }

/* Whether a hold ended (or let a frame through) since the last call: that frame's time is not the game's. */
int void_game_hold_resumed(void)
{
    return __atomic_load_n(&resumed, __ATOMIC_RELAXED) && __atomic_exchange_n(&resumed, 0, __ATOMIC_ACQ_REL);
}

void void_game_hold(int on)
{
    pthread_mutex_lock(&hold_lock);
    if (on && !held) frames_due = 0;
    __atomic_store_n(&held, on != 0, __ATOMIC_RELEASE);
    pthread_cond_broadcast(&hold_cond);
    pthread_mutex_unlock(&hold_lock);
}

/* The activity's surface came or went. A new one is empty until the game presents into it, so a held game may make a
 * few frames (Vulkan builds its swapchain anew on the first). One that went must be let go of by the OpenGL ES
 * renderer, which does that in its next presents and then waits for the new surface itself. */
void void_game_hold_surface(int alive)
{
    pthread_mutex_lock(&hold_lock);
    surface_alive = alive;
    if (held) frames_due = alive ? 3 : 2;
    pthread_cond_broadcast(&hold_cond);
    pthread_mutex_unlock(&hold_lock);
}

/* After a present, by the guest thread that made it, without the Direct3D lock. follows_surface: the renderer lets go
 * of a lost surface in its next present. The host lock is given up while waiting. */
void void_game_hold_wait(int follows_surface)
{
    if (!void_game_held()) return;
    int owned = void_host_gate_owned();
    if (owned) void_blocking_begin();
    pthread_mutex_lock(&hold_lock);
    while (held) {
        if (frames_due && (surface_alive || follows_surface)) { --frames_due; break; }
        pthread_cond_wait(&hold_cond, &hold_lock);
    }
    __atomic_store_n(&resumed, 1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&hold_lock);
    if (owned) void_blocking_end();
}
