/* version.dll without version resources: size and handle lookup, data read and value query all report none. */
#include "../host/version.c"
#include <assert.h>

static uint32_t api(const char *name, unsigned count, const uint32_t *args)
{
    const void_shim *shim = void_shim_find("version.dll", name, 0);
    assert(shim);
    uint32_t before = g_esp;
    uint32_t result = void_call_guest(void_thunk(shim->fn, name), count, args, 1);
    assert(g_esp == before);
    return result;
}

int main(void)
{
    assert(void_guest_reserve()); void_threads_init(); void_dispatch_init(); void_machine_enter();
    uint32_t storage = void_galloc(64), path = void_galloc(64), handle = storage;
    MEM32(handle) = 0xDEADBEEFu;
    void_set_last_error(0x1234);
    uint32_t size_a[2] = { path, handle };
    assert(api("GetFileVersionInfoSizeA", 2, size_a) == 0 && void_get_last_error() == 1812);
    assert(MEM32(handle) == 0);
    MEM32(handle) = 0xDEADBEEFu;
    assert(api("GetFileVersionInfoSizeW", 2, size_a) == 0 && void_get_last_error() == 1812);
    assert(MEM32(handle) == 0);
    /* A null handle pointer is allowed: the call still fails and does not write. */
    uint32_t size_null[2] = { path, 0 };
    assert(api("GetFileVersionInfoSizeW", 2, size_null) == 0 && void_get_last_error() == 1812);
    uint32_t info[4] = { path, 0, 16, storage };
    assert(api("GetFileVersionInfoA", 4, info) == 0 && void_get_last_error() == 1812);
    assert(api("GetFileVersionInfoW", 4, info) == 0 && void_get_last_error() == 1812);
    uint32_t query[4] = { storage, path, storage, storage };
    assert(api("VerQueryValueA", 4, query) == 0);
    assert(api("VerQueryValueW", 4, query) == 0);
    puts("test_version_info: ok");
    return 0;
}
