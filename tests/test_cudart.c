/* cudart32_41_22.dll as a machine without a GPU: device calls fail with cudaErrorNoDevice (100), frees succeed,
 * cudaCreateChannelDesc fills the hidden result struct and returns its address. cdecl: the caller pops, so the
 * stack is unchanged after each call. */
#include "../host/cudart.c"
#include <assert.h>

static uint32_t api(const char *name, unsigned count, const uint32_t *args)
{
    const void_shim *shim = void_shim_find("cudart32_41_22.dll", name, 0);
    assert(shim);
    uint32_t before = g_esp;
    uint32_t result = void_call_guest(void_thunk(shim->fn, name), count, args, 1);
    assert(g_esp == before);
    return result;
}

int main(void)
{
    assert(void_guest_reserve()); void_threads_init(); void_dispatch_init(); void_machine_enter();

    uint32_t out = void_galloc(32);
    memset(GPTR(out), 0xEE, 32);
    uint32_t desc[6] = { out, 32, 0, 0, 0, 1 };
    assert(api("cudaCreateChannelDesc", 6, desc) == out);
    assert(MEM32(out) == 32 && MEM32(out + 4) == 0 && MEM32(out + 16) == 1);
    assert(MEM32(out + 20) == 0xEEEEEEEEu);

    uint32_t none[1] = { 0 };
    assert(api("cudaGetLastError", 0, none) == 100);
    uint32_t alloc[2] = { 0, 1024 };
    assert(api("cudaMalloc", 2, alloc) == 100);
    uint32_t sync[0] = { 0 };
    assert(api("cudaThreadSynchronize", 0, sync) == 100);
    uint32_t props[2] = { 0, 0 };
    assert(api("cudaGetDeviceProperties", 2, props) == 100);
    uint32_t freed[1] = { 0 };
    assert(api("cudaFree", 1, freed) == 0);
    uint32_t err[1] = { 100 };
    uint32_t text = api("cudaGetErrorString", 1, err);
    assert(text && strcmp(GPTR(text), "no CUDA-capable device is detected") == 0);
    uint32_t reg[1] = { 0 };
    assert(api("__cudaRegisterFatBinary", 1, reg) != 0);

    puts("test_cudart: ok");
    return 0;
}
