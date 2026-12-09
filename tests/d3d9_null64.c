/* A null Direct3D 9 backend for the desktop runner: it stands where bridge64.cpp (native DXVK) stands on Android, so
 * the guest's COM layer (host64_d3d9.c) can be exercised without a GPU. Every call succeeds and draws nothing;
 * objects a method creates are made, locks hand out guest scratch memory, and the adapter reports a plausible modern
 * GPU. Nothing here is the behaviour of a real driver: it exists to see what the game asks of Direct3D. */
#include "../host/host64.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "d3d9_null64_slots.inc"   /* made by gen_d3d9_null64.py */

extern uint64_t void_dxvk64_wrap_native(unsigned kind, void *native);
extern void *void_dxvk64_guest_memory(uint64_t va, uint64_t bytes, int write);
extern uint64_t void_dxvk64_guest_alloc(uint64_t bytes);

enum { K_D3D = 1, K_DEVICE = 2, K_VB = 10, K_IB = 11, K_TEX = 5, K_CUBE = 6, K_SURFACE = 9, K_QUERY = 16, K_SWAP = 17 };

typedef struct null_obj {
    int refs;
    unsigned kind;
    uint32_t width, height, size;
    uint64_t mem;                  /* guest scratch: a buffer's contents, a texture's locked bytes */
} null_obj;

static null_obj *g_d3d, *g_device, *g_backbuffer, *g_depth, *g_swap;
static unsigned long long g_calls, g_draws;

static null_obj *new_obj(unsigned kind) {
    null_obj *o = (null_obj *)calloc(1, sizeof *o);
    o->refs = 1; o->kind = kind;
    return o;
}
static uint64_t give(unsigned kind, null_obj *o) {     /* hand out one more reference, as a native getter does */
    o->refs++;
    return void_dxvk64_wrap_native(kind, o);
}
static void nul_put32(uint64_t va, uint32_t v) { uint32_t *p = (uint32_t *)void_guest64_mapped(va, 4); if (p) *p = v; }
static void nul_put64(uint64_t va, uint64_t v) { uint64_t *p = (uint64_t *)void_guest64_mapped(va, 8); if (p) *p = v; }

static void fill_caps(uint64_t va) {                   /* D3DCAPS9, 304 bytes on x64 */
    uint32_t *p = (uint32_t *)void_guest64_mapped(va, 304);
    if (!p) return;
    memset(p, 0, 304);
    float f;
    p[0] = 1;                                          /* DeviceType HAL */
    p[2] = 0x20000; p[3] = 0x20000000u | 0x00010000u;   /* Caps, Caps2: dynamic textures, can auto-generate mipmaps */
    p[4] = 0x00000320; p[5] = 0x0000000F;              /* Caps3, PresentationIntervals */
    p[7] = 0x001BEEF0; p[8] = 0x000DFFF2;              /* DevCaps, PrimitiveMiscCaps */
    p[9] = 0x07732191; p[10] = p[11] = p[12] = 0xFF;   /* RasterCaps, Z, SrcBlend, DestBlend */
    p[11] = p[12] = 0x3FFF; p[13] = 0xFF; p[14] = 0x0E; /* AlphaCmp, ShadeCaps */
    p[15] = 0x0001E4C5; p[16] = p[17] = p[18] = 0x07030700u;   /* min/mag/mip point+linear, anisotropic */
    p[19] = p[20] = 0x3F; p[21] = 0x3;                 /* TextureAddress, VolumeTextureAddress, LineCaps */
    p[22] = p[23] = 16384; p[24] = 2048; p[25] = 8192; p[26] = 16384; p[27] = 16;
    f = 1e10f; memcpy(&p[28], &f, 4);
    f = -1e10f; memcpy(&p[29], &f, 4); memcpy(&p[30], &f, 4); f = 1e10f; memcpy(&p[31], &f, 4); memcpy(&p[32], &f, 4);
    p[33] = 7; p[34] = 0xFF; p[35] = 0x0008FFFF;       /* ExtentsAdjust, StencilCaps, FVFCaps */
    p[36] = 0x03FFFFFF; p[37] = 8; p[38] = 8;          /* TextureOpCaps, MaxTextureBlendStages, MaxSimultaneousTextures */
    p[39] = 0x0000037B; p[40] = 8; p[41] = 8;          /* VertexProcessingCaps, MaxActiveLights, MaxUserClipPlanes */
    p[42] = 4; p[43] = 255;
    f = 8192.0f; memcpy(&p[44], &f, 4);
    p[45] = 0x00FFFFFF; p[46] = 0xFFFFFF; p[47] = 16; p[48] = 508;       /* MaxPrimitiveCount, MaxVertexIndex, MaxStreams, MaxStreamStride */
    p[49] = 0xFFFE0300; p[50] = 256; p[51] = 0xFFFF0300;                 /* VertexShaderVersion, MaxVertexShaderConst, PixelShaderVersion */
    f = 1e10f; memcpy(&p[52], &f, 4);
    p[53] = 0x0000001B;                                /* DevCaps2 */
    f = 1.0f; memcpy(&p[54], &f, 4);
    p[59] = 0x0000030F;                                /* DeclTypes */
    p[60] = 4; p[61] = 0x03000700u;                    /* NumSimultaneousRTs, StretchRectFilterCaps */
    p[62] = 1; p[63] = 32; p[64] = 32; p[65] = 4;      /* VS20Caps: caps, dynamic flow depth, temps, static flow depth */
    p[66] = 1; p[67] = 4; p[68] = 32; p[69] = 32; p[70] = 512;  /* PS20Caps */
    p[71] = 0x03000700u; p[72] = 512; p[73] = 512;     /* VertexTextureFilterCaps, MaxVShaderInstructionsExecuted, MaxPShader... */
}

static uint64_t surface_memory(null_obj *o, uint32_t *pitch) {
    uint32_t w = o->width ? o->width : 1, h = o->height ? o->height : 1;
    *pitch = w * 4;
    uint64_t need = (uint64_t)w * 4 * h + 64;
    if (!o->mem) { o->mem = void_dxvk64_guest_alloc(need); o->size = (uint32_t)need; }
    return o->mem;
}

uint32_t void_dxvk64_native_addref(void *p) { return (uint32_t)++((null_obj *)p)->refs; }
uint32_t void_dxvk64_native_release(void *p) {
    null_obj *o = (null_obj *)p;
    int r = --o->refs;
    if (r <= 0 && o != g_d3d && o != g_device && o != g_backbuffer && o != g_depth) free(o);
    return (uint32_t)(r < 0 ? 0 : r);
}

uint64_t void_dxvk64_native_create9(uint32_t sdk) {
    (void)sdk;
    g_d3d = new_obj(K_D3D);
    return void_dxvk64_wrap_native(K_D3D, g_d3d);
}

uint64_t void_dxvk64_native_call(unsigned kind, void *native, unsigned slot, const uint64_t *a) {
    null_obj *o = (null_obj *)native;
    const null_method *m = &null_interfaces[kind].methods[slot];
    const char *name = m->name;
    g_calls++;
    if (!strcmp(name, "Release") || !strcmp(name, "AddRef")) return 0;
    if (kind == K_D3D) {
        if (!strcmp(name, "GetAdapterCount")) return 1;
        if (!strcmp(name, "GetAdapterModeCount")) return 1;
        if (!strcmp(name, "EnumAdapterModes") || !strcmp(name, "GetAdapterDisplayMode")) {
            uint64_t pm = a[!strcmp(name, "EnumAdapterModes") ? 3 : 1];
            uint32_t *p = (uint32_t *)void_guest64_mapped(pm, 16);
            if (p) { p[0] = 1920; p[1] = 1080; p[2] = 60; p[3] = 22; }      /* D3DFMT_X8R8G8B8 */
            return 0;
        }
        if (!strcmp(name, "GetAdapterIdentifier")) {
            uint8_t *p = (uint8_t *)void_guest64_mapped(a[2], 1104);
            if (!p) return 0x8876086C;
            memset(p, 0, 1104);
            strcpy((char *)p, "null64.dll");
            strcpy((char *)p + 512, "Null Direct3D 9 backend");
            strcpy((char *)p + 1024, "\\\\.\\DISPLAY1");
            uint32_t *q = (uint32_t *)(p + 1064);
            q[0] = 0x10DE; q[1] = 0x2204; q[2] = 0; q[3] = 1;               /* vendor, device, subsystem, revision */
            return 0;
        }
        if (!strcmp(name, "CheckDeviceMultiSampleType")) { nul_put32(a[5], 1); return 0; }
        if (!strcmp(name, "GetDeviceCaps")) { fill_caps(a[2]); return 0; }
        if (!strcmp(name, "GetAdapterMonitor")) return 0x70001;
        if (!strcmp(name, "CreateDevice")) {
            if (!g_device) { g_device = new_obj(K_DEVICE); g_device->refs = 0; }
            nul_put64(a[5], give(K_DEVICE, g_device));
            const uint32_t *pp = (const uint32_t *)void_guest64_mapped(a[4], 64);
            if (pp && !g_backbuffer) {
                g_backbuffer = new_obj(K_SURFACE); g_backbuffer->width = pp[0] ? pp[0] : 1280; g_backbuffer->height = pp[1] ? pp[1] : 720;
                g_depth = new_obj(K_SURFACE); g_depth->width = g_backbuffer->width; g_depth->height = g_backbuffer->height;
            }
            fprintf(stderr, "[d3d9-null] CreateDevice %ux%u\n", pp ? pp[0] : 0, pp ? pp[1] : 0);
            return 0;
        }
        return 0;
    }
    if (kind == K_SWAP) {
        if (!strcmp(name, "GetBackBuffer")) { nul_put64(a[2], g_backbuffer ? give(K_SURFACE, g_backbuffer) : 0); return 0; }   /* index, type, out */
        if (!strcmp(name, "GetDevice")) { nul_put64(a[0], g_device ? give(K_DEVICE, g_device) : 0); return 0; }
        if (!strcmp(name, "GetPresentParameters")) {
            uint32_t *p = (uint32_t *)void_guest64_mapped(a[0], 64);
            if (p) { memset(p, 0, 64); p[0] = g_backbuffer ? g_backbuffer->width : 1280; p[1] = g_backbuffer ? g_backbuffer->height : 720; p[2] = 22; p[3] = 1; }
            return 0;
        }
        return 0;
    }
    if (kind == K_DEVICE) {
        if (!strcmp(name, "GetDeviceCaps")) { fill_caps(a[0]); return 0; }
        if (!strcmp(name, "GetDisplayMode")) {
            uint32_t *p = (uint32_t *)void_guest64_mapped(a[1], 16);
            if (p) { p[0] = 1920; p[1] = 1080; p[2] = 60; p[3] = 22; }
            return 0;
        }
        if (!strcmp(name, "GetDirect3D")) { nul_put64(a[0], g_d3d ? give(K_D3D, g_d3d) : 0); return 0; }
        if (!strcmp(name, "GetSwapChain")) {                           /* iSwapChain, ppSwapChain: the implicit chain */
            if (!g_swap) { g_swap = new_obj(K_SWAP); g_swap->refs = 0; }
            nul_put64(a[1], give(K_SWAP, g_swap));
            return 0;
        }
        if (!strcmp(name, "GetBackBuffer")) { nul_put64(a[3], g_backbuffer ? give(K_SURFACE, g_backbuffer) : 0); return 0; }
        if (!strcmp(name, "GetRenderTarget")) { nul_put64(a[1], g_backbuffer ? give(K_SURFACE, g_backbuffer) : 0); return 0; }
        if (!strcmp(name, "GetDepthStencilSurface")) { nul_put64(a[0], g_depth ? give(K_SURFACE, g_depth) : 0); return 0; }
        if (!strcmp(name, "GetAvailableTextureMem")) return 2048u << 20;
        if (!strcmp(name, "GetNumberOfSwapChains")) return 1;
        if (!strcmp(name, "GetSoftwareVertexProcessing")) return 0;
        if (!strcmp(name, "TestCooperativeLevel")) return 0;
        if (!strcmp(name, "GetNPatchMode")) { float z = 0.0f; uint32_t b; memcpy(&b, &z, 4); return b; }
        if (!strcmp(name, "DrawPrimitive") || !strcmp(name, "DrawIndexedPrimitive") || !strcmp(name, "DrawPrimitiveUP") || !strcmp(name, "DrawIndexedPrimitiveUP")) g_draws++;
        if (!strcmp(name, "Present") && (g_draws || 1)) {
            static unsigned frames;
            if (!(frames++ % 60)) fprintf(stderr, "[d3d9-null] Present #%u (%llu draws, %llu calls)\n", frames, g_draws, g_calls);
        }
    }
    if (!strcmp(name, "GetSurfaceLevel") || !strcmp(name, "GetCubeMapSurface")) {      /* a level of a texture: its own surface */
        int cube = name[3] == 'C';
        uint32_t level = (uint32_t)a[cube ? 1 : 0];
        null_obj *s = new_obj(K_SURFACE);
        s->width = o->width >> level ? o->width >> level : 1; s->height = o->height >> level ? o->height >> level : 1;
        nul_put64(a[cube ? 2 : 1], void_dxvk64_wrap_native(K_SURFACE, s));
        return 0;
    }
    if (m->out_arg >= 0 && strncmp(name, "Get", 3) != 0) {            /* a method that creates an object */
        null_obj *n = new_obj((unsigned)m->out_kind);
        if (!strcmp(name, "CreateTexture")) { n->width = (uint32_t)a[0]; n->height = (uint32_t)a[1]; }
        else if (!strcmp(name, "CreateCubeTexture")) { n->width = n->height = (uint32_t)a[0]; }
        else if (!strcmp(name, "CreateVertexBuffer") || !strcmp(name, "CreateIndexBuffer")) n->size = (uint32_t)a[0];
        else if (!strcmp(name, "CreateRenderTarget") || !strcmp(name, "CreateDepthStencilSurface")) { n->width = (uint32_t)a[0]; n->height = (uint32_t)a[1]; }
        else if (!strcmp(name, "CreateOffscreenPlainSurface")) { n->width = (uint32_t)a[0]; n->height = (uint32_t)a[1]; }
        nul_put64(a[m->out_arg], void_dxvk64_wrap_native((unsigned)m->out_kind, n));
        return 0;
    }
    if (m->out_arg >= 0) { nul_put64(a[m->out_arg], 0); return 0; }       /* a getter of an object nothing was bound to */
    if (!strcmp(name, "Lock")) {                                       /* vertex / index buffer: offset, size, ppbData, flags */
        if (!o->mem) { o->mem = void_dxvk64_guest_alloc(o->size ? o->size : 1); }
        nul_put64(a[2], o->mem + (uint32_t)a[0]);
        return 0;
    }
    if (!strcmp(name, "LockRect")) {                                   /* texture: level, rect*, ...; surface: rect*, ... */
        unsigned shift = kind == K_TEX ? 1u : kind == K_CUBE ? 2u : 0u;
        uint32_t pitch;
        uint64_t mem = surface_memory(o, &pitch);
        uint32_t *lr = (uint32_t *)void_guest64_mapped(a[shift], 16);
        if (!lr) return 0x8876086C;
        lr[0] = pitch; lr[1] = 0;
        memcpy(lr + 2, &mem, 8);
        return 0;
    }
    if (!strcmp(name, "GetData")) {                                    /* query: pData, size, flags */
        uint32_t size = (uint32_t)a[1];
        uint8_t *p = (uint8_t *)void_guest64_mapped(a[0], size ? size : 1);
        if (p && size >= 4) { uint32_t v = size == 4 ? 100000u : 1u; memcpy(p, &v, 4); if (size >= 8) memset(p + 4, 0, size - 4); }
        return 0;
    }
    if (!strcmp(name, "GetType")) return kind == K_TEX ? 3 : kind == K_CUBE ? 5 : kind == K_VB ? 6 : kind == K_IB ? 7 : kind == K_SURFACE ? 1 : 0;
    return 0;
}
