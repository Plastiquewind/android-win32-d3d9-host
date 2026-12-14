/* Production GetThreadTimes: pseudo handle, real handle, error codes and CPU time that advances. */
#include "../host/threads.c"
#include <assert.h>

void void_process_exit(uint32_t code, int detach)
{
    (void)detach;
    _exit((int)code);
}

static uint32_t api(const char *name, int count, const uint32_t *args)
{
    const void_shim *shim = void_shim_find("kernel32.dll", name, 0);
    assert(shim);
    uint32_t before = g_esp;
    uint32_t result = void_call_guest(void_thunk(shim->fn, name), count, args, 1);
    assert(g_esp == before);
    return result;
}

static uint64_t read64(uint32_t address)
{
    return (uint64_t)MEM32(address) | ((uint64_t)MEM32(address + 4) << 32);
}

static void burn_cpu(unsigned milliseconds)
{
    struct timespec until;
    clock_gettime(CLOCK_MONOTONIC, &until);
    until.tv_nsec += (long)milliseconds * 1000000L;
    until.tv_sec += until.tv_nsec / 1000000000L;
    until.tv_nsec %= 1000000000L;
    volatile uint64_t sink = 0;
    for (;;) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        if (now.tv_sec > until.tv_sec || (now.tv_sec == until.tv_sec && now.tv_nsec >= until.tv_nsec)) break;
        for (int i = 0; i < 10000; ++i) sink += (uint64_t)i * 2654435761u;
    }
}

int main(void)
{
    assert(void_guest_reserve()); void_threads_init(); void_dispatch_init(); void_machine_enter();
    uint32_t storage = void_galloc(64);
    uint32_t creation = storage, exit_time = storage + 8, kernel = storage + 16, user = storage + 24;

    /* Invalid handle: 0 with ERROR_INVALID_HANDLE (6). */
    uint32_t bad[5] = { 0x12345678u, creation, exit_time, kernel, user };
    assert(api("GetThreadTimes", 5, bad) == 0 && void_get_last_error() == 6);

    /* A null or unwritable output: Windows faults writing the pointer (tests/get_thread_times_windows_oracle.py);
     * the host returns 0 with ERROR_NOACCESS (998) instead, which is the one deliberate difference. */
    uint32_t nulled[5] = { 0xFFFFFFFEu, creation, 0, kernel, user };
    assert(api("GetThreadTimes", 5, nulled) == 0 && void_get_last_error() == 998);
    uint32_t unmapped[5] = { 0xFFFFFFFEu, creation, exit_time, kernel, 0x10u };
    assert(api("GetThreadTimes", 5, unmapped) == 0 && void_get_last_error() == 998);

    /* The current thread's pseudo handle: running, so the exit time is zero. */
    void_set_last_error(0x1234);
    uint32_t current[5] = { 0xFFFFFFFEu, creation, exit_time, kernel, user };
    assert(api("GetThreadTimes", 5, current) == 1 && void_get_last_error() == 0x1234);
    uint64_t created = read64(creation);
    assert(created > 0 && created <= void_now_100ns());
    assert(read64(exit_time) == 0);
    uint64_t kernel_before = read64(kernel), user_before = read64(user);
    burn_cpu(300);
    assert(api("GetThreadTimes", 5, current) == 1);
    assert(read64(creation) == created && read64(exit_time) == 0);
    /* At least 100 ms of CPU must show up in user time; the tick is 10 ms and the host is busy. */
    assert(read64(user) - user_before >= 1000000ull);
    assert(read64(kernel) >= kernel_before);
    puts("test_thread_times: ok");
    return 0;
}
