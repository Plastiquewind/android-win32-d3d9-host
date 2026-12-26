/* The 64-bit host's waits for the GPU (host64_d3d9.c): Present without the host lock, Direct3D calls of other threads
 * held back until it is done, and the pause between polls of an unfinished query.
 *
 * Desktop, x86-64: the C file includes the host sources, with a native Direct3D stand-in below. Needs cpu64.h and
 * guest_slots64.inc on the include path. Argument "off": the switches are off and Present keeps the lock. */
#define RECOMP_TLS _Thread_local
#include <windows.h>
#include "../host/host64.h"
#include "../host/host64_mem.c"
#include "../host/host64_dispatch.c"
#include "../host/host64_teb.c"
#include "../host/host64_heap.c"
#include "../host/host64_sched.c"
#include "../host/host64_d3d9.c"

static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); failures++; } } while (0)

uint64_t void_handle64_new_thread(struct void_hthread *h) { (void)h; return 0; }
struct void_hthread *void_handle64_thread(uint64_t h) { (void)h; return NULL; }
uint64_t void_d3d9gl64_create9(CPU *c, uint32_t sdk) { (void)c; (void)sdk; return 0; }

/* The native side. Present waits until the other thread has used the host lock, or gives up after half a second. */
static volatile LONG in_present, other_got_lock, overlapped, present_seen;
static uint64_t query_result = 1;
uint64_t void_dxvk64_native_create9(uint32_t sdk) { (void)sdk; return 0; }
uint32_t void_dxvk64_native_addref(void *n) { (void)n; if (in_present) overlapped = 1; return 2; }
uint32_t void_dxvk64_native_release(void *n) { (void)n; return 1; }
uint64_t void_dxvk64_native_call(unsigned kind, void *native, unsigned slot, const uint64_t *a) {
    (void)native; (void)a;
    if (in_present) overlapped = 1;
    if (kind == KIND_DEVICE && slot == 17) {
        in_present = 1; present_seen = 1;
        for (uint64_t end = GetTickCount64() + 500; !other_got_lock && GetTickCount64() < end;) Sleep(1);
        Sleep(30);                                 /* time for the other thread's Direct3D call to arrive */
        in_present = 0;
        return 0;
    }
    return slot == 7 ? query_result : 0;
}

static uint64_t g_device, g_query;
static CPU *g_cpu;
static uint64_t method(CPU *c, uint64_t object, unsigned slot, uint64_t a, uint64_t b, uint64_t d) {
    uint64_t vtable, target, args[4] = { object, a, b, d };
    memcpy(&vtable, void_guest64_mapped(object, 8), 8);
    memcpy(&target, void_guest64_mapped(vtable + 8ull * slot, 8), 8);
    return void_call_guest64(c, target, args, 4, 0);
}
static void other(void *t) {
    void_host64_lock();
    void_thread64_enter((void_thread64_t *)t);
    void_host64_unlock();
    while (!present_seen) Sleep(0);
    void_host64_lock();
    if (in_present) other_got_lock = 1;            /* host code runs while Present waits */
    method(((void_thread64_t *)t)->cpu, g_device, 41, 0, 0, 0);   /* BeginScene: not before Present is done */
    void_host64_unlock();
    InterlockedExchange(&present_seen, 2);
}

int main(int argc, char **argv) {
    int on = !(argc > 1 && !strcmp(argv[1], "off"));
    _putenv(on ? "VOID_DXVK_PANVK=1" : "VOID_DXVK_PANVK=0");
    _putenv(on ? "VOID_DXVK_QUERY_WAIT_US=1000" : "VOID_DXVK_QUERY_WAIT_US=0");
    CHECK(void_guest64_reserve(1ull << 32) == 0);
    void_vm64_set_arena(0x10000000, 0xF0000000);
    void_sched64_init();                           /* the host lock is held from here on */
    void_d3d9_64_register();
    void_thread64_t *t = void_thread64_create(0x100000, 5), *t2 = void_thread64_create(0x100000, 9);
    CHECK(t && t2);
    void_thread64_enter(t);
    g_cpu = t->cpu;
    static int native_device, native_query;
    g_device = void_dxvk64_wrap_native(KIND_DEVICE, &native_device);
    g_query = void_dxvk64_wrap_native((unsigned)query_kind_of(), &native_query);
    CHECK(g_device && g_query);

    CHECK(h_spawn(other, t2, 1 << 20) == 0);
    CHECK(method(g_cpu, g_device, 17, 0, 0, 0) == 0);
    void_host64_unlock_all();
    while (present_seen != 2) Sleep(1);
    void_host64_lock();
    CHECK(other_got_lock == on);
    CHECK(!overlapped);

    /* 8 polls at full speed, then a pause each; not without the flush flag, and not once the result is there. */
    uint64_t t0 = void_host64_now_ns();
    for (int i = 0; i < 28; i++) CHECK(method(g_cpu, g_query, 7, 0, 0, 1) == 1);
    uint64_t flushed = void_host64_now_ns() - t0;
    CHECK(on ? flushed >= 19000000ull : flushed < 15000000ull);
    t0 = void_host64_now_ns();
    for (int i = 0; i < 28; i++) CHECK(method(g_cpu, g_query, 7, 0, 0, 0) == 1);
    CHECK(void_host64_now_ns() - t0 < 15000000ull);
    query_result = 0;
    CHECK(method(g_cpu, g_query, 7, 0, 0, 1) == 0);
    printf("%s: %s\n", on ? "on" : "off", failures ? "FAILED" : "ok");
    return failures != 0;
}
