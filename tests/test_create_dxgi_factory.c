/* DXGI factories follow the Windows oracle: IID_IDXGIFactory1 and IID_IUnknown succeed, other IIDs fail with
 * E_NOINTERFACE, a null output fails with E_POINTER, and QueryInterface on the factory answers the same IIDs.
 * The factory enumerates no adapters, a valid machine-without-DXGI answer, so only IUnknown methods are needed.
 * Oracle: tests/create_dxgi_factory_windows_oracle.py. */
#include "../host/win32_extra.c"
#include <assert.h>

#define S_OK_ 0u
#define E_NOINTERFACE_ 0x80004002u
#define E_POINTER_ 0x80004003u
#define E_NOTIMPL_ 0x80004001u
#define DXGI_ERROR_NOT_FOUND_ 0x887A0002u

static const uint8_t factory_iid[16] = {0xFA,0x77,0xEC,0x54,0x77,0x13,0x6C,0x4E,0x9D,0x32,0x88,0x08,0xED,0x73,0x3F,0x8F};
static const uint8_t invalid_iid[16] = {0x11,0x11,0x11,0x11,0x22,0x22,0x33,0x33,0x44,0x44,0x55,0x55,0x55,0x55,0x55,0x55};

static uint32_t api(const char *name, unsigned count, const uint32_t *args)
{
    const void_shim *shim = void_shim_find("dxgi.dll", name, 0);
    assert(shim);
    uint32_t before = g_esp;
    uint32_t result = void_call_guest(void_thunk(shim->fn, name), count, args, 1);
    assert(g_esp == before);
    return result;
}

static uint32_t com_call(uint32_t object, unsigned slot, unsigned count, uint32_t *args)
{
    args[0] = object;
    uint32_t before = g_esp;
    uint32_t result = void_call_guest(MEM32(MEM32(object) + 4u * slot), count, args, 1);
    assert(g_esp == before);
    return result;
}

static uint32_t make_guid(const uint8_t bytes[16])
{
    uint32_t p = void_galloc(16);
    assert(p);
    memcpy(GPTR(p), bytes, 16);
    return p;
}

int main(void)
{
    assert(void_guest_reserve()); void_threads_init(); void_dispatch_init(); void_machine_enter();
    uint32_t unknown = make_guid(IID_IUnknown), factory1 = make_guid(IID_IDXGIFactory1);
    uint32_t factory = make_guid(factory_iid), invalid = make_guid(invalid_iid);
    uint32_t out = void_galloc(4), found = void_galloc(4);
    assert(out && found);
    uint32_t args[4];

    /* Windows dereferences a null REFIID, but it validates the output pointer. */
    args[0] = factory1; args[1] = 0;
    assert(api("CreateDXGIFactory1", 2, args) == E_POINTER_);
    assert(api("CreateDXGIFactory", 2, args) == E_POINTER_);

    /* The older export answers only IUnknown; the newer one adds IDXGIFactory1. */
    const uint32_t unsupported[] = { factory, factory1, invalid };
    for (unsigned i = 0; i < sizeof unsupported / sizeof *unsupported; ++i) {
        MEM32(out) = 0x1234u;
        args[0] = unsupported[i]; args[1] = out;
        assert(api("CreateDXGIFactory", 2, args) == E_NOINTERFACE_ && MEM32(out) == 0);
    }
    MEM32(out) = 0x1234u;
    args[0] = factory; args[1] = out;
    assert(api("CreateDXGIFactory1", 2, args) == E_NOINTERFACE_ && MEM32(out) == 0);
    args[0] = invalid;
    assert(api("CreateDXGIFactory1", 2, args) == E_NOINTERFACE_ && MEM32(out) == 0);

    for (unsigned newer = 0; newer < 2; ++newer) {
        const char *name = newer ? "CreateDXGIFactory1" : "CreateDXGIFactory";
        args[0] = unknown; args[1] = out;
        assert(api(name, 2, args) == S_OK_);
        uint32_t object = MEM32(out);
        assert(object);
        args[0] = object;
        assert(com_call(object, 13, 1, args) == 1);                 /* IsCurrent */

        MEM32(found) = 0x1234u;
        args[0] = object; args[1] = factory1; args[2] = found;
        uint32_t expected = newer ? S_OK_ : E_NOINTERFACE_;
        assert(com_call(object, 0, 3, args) == expected);
        assert(MEM32(found) == (newer ? object : 0));
        if (newer) {
            uint32_t query[1] = { MEM32(found) };
            assert(com_call(query[0], 2, 1, query) == 1);           /* the extra QueryInterface reference */
        }
        MEM32(found) = 0x1234u;
        args[0] = object; args[1] = unknown; args[2] = found;
        assert(com_call(object, 0, 3, args) == S_OK_ && MEM32(found) == object);
        args[0] = MEM32(found);
        assert(com_call(MEM32(found), 2, 1, args) == 1);

        MEM32(found) = 0x1234u;
        args[0] = object; args[1] = invalid; args[2] = found;
        assert(com_call(object, 0, 3, args) == E_NOINTERFACE_ && MEM32(found) == 0);

        for (unsigned slot = 7; slot <= 12; slot += 5) {            /* EnumAdapters, EnumAdapters1 */
            MEM32(found) = 0x1234u;
            args[0] = object; args[1] = 0; args[2] = found;
            assert(com_call(object, slot, 3, args) == DXGI_ERROR_NOT_FOUND_);
            assert(MEM32(found) == 0);
        }
        args[0] = object; args[1] = 0x1234u;
        assert(com_call(object, 8, 3, args) == S_OK_);              /* MakeWindowAssociation */
        MEM32(found) = 0x1234u;
        args[0] = object; args[1] = found;
        assert(com_call(object, 9, 2, args) == S_OK_ && MEM32(found) == 0);
        args[0] = object; args[1] = 0; args[2] = 0; args[3] = found;
        assert(com_call(object, 10, 4, args) == E_NOTIMPL_ && MEM32(found) == 0);

        args[0] = object;
        assert(com_call(object, 1, 1, args) == 2);                  /* AddRef */
        assert(com_call(object, 2, 1, args) == 1);                  /* Release */
        assert(com_call(object, 2, 1, args) == 0);                  /* final Release */
    }

    /* A released factory is created fresh on the next call. */
    args[0] = factory1; args[1] = out;
    assert(api("CreateDXGIFactory1", 2, args) == S_OK_);
    uint32_t again = MEM32(out);
    assert(again);
    args[0] = again;
    assert(com_call(again, 2, 1, args) == 0);

    void_gfree(invalid); void_gfree(factory); void_gfree(factory1); void_gfree(unknown);
    void_gfree(found); void_gfree(out);
    void_machine_leave();
    puts("test_create_dxgi_factory: ok");
    return 0;
}
