/* CreateSolidBrush: each call returns a new nonzero handle, outside the stock-object range; DeleteObject still
 * succeeds on it. The stock objects keep their own handles. */
#include "../host/system.c"
#include <assert.h>

static uint32_t api(const char *dll, const char *name, unsigned count, const uint32_t *args)
{
    const void_shim *shim = void_shim_find(dll, name, 0);
    assert(shim);
    uint32_t before = g_esp;
    uint32_t result = void_call_guest(void_thunk(shim->fn, name), count, args, 1);
    assert(g_esp == before);
    return result;
}

int main(void)
{
    assert(void_guest_reserve()); void_threads_init(); void_dispatch_init(); void_machine_enter();
    uint32_t red[1] = { 0x000000FFu }, blue[1] = { 0x00FF0000u };
    uint32_t a = api("gdi32.dll", "CreateSolidBrush", 1, red);
    uint32_t b = api("gdi32.dll", "CreateSolidBrush", 1, blue);
    assert(a != 0 && b != 0 && a != b);
    assert((a & 0xFFFF0000u) == 0x00060000u && (b & 0xFFFF0000u) == 0x00060000u);
    uint32_t stock[1] = { 0 };
    uint32_t white = api("gdi32.dll", "GetStockObject", 1, stock);
    assert(white != a && white != b);
    uint32_t del[1] = { a };
    assert(api("gdi32.dll", "DeleteObject", 1, del) == 1);
    puts("test_create_solid_brush: ok");
    return 0;
}
