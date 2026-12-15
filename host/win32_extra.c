/* Win32 imports later games (and their PhysX/CUDA runtimes) use beyond the original host's set. Most are
 * services the device does not have (console, clipboard, dialogs, hot keys, named pipes, the debug-help symbol
 * engine, Direct3D 10/11, CUDA interop): they report failure or do nothing, as on a machine without them. */
#define _GNU_SOURCE
#include "com.h"
#include <unistd.h>

uint32_t void_vm_user_top(void);
uint32_t void_vm_available(void);
void void_process_exit(uint32_t code, int run_detach);

#define K32 "kernel32.dll"
#define U32 "user32.dll"
#define GDI "gdi32.dll"

static void put64(uint32_t va, uint64_t value) { MEM32(va) = (uint32_t)value; MEM32(va + 4) = (uint32_t)(value >> 32); }

/* --------------------------------------------------------------- memory */
WINAPI_EXPORT(K32, GlobalMemoryStatusEx, 1)
{
    uint32_t out = ARG(0);
    if (MEM32(out) < 64) { void_set_last_error(87); return 0; }
    MEM32(out + 4) = 40;                                   /* dwMemoryLoad */
    put64(out + 8, 0x80000000ull);                         /* ullTotalPhys: 2 GB, what the 32-bit game sizes pools by */
    put64(out + 16, 0x60000000ull);                        /* ullAvailPhys */
    put64(out + 24, 0x100000000ull);                       /* ullTotalPageFile */
    put64(out + 32, 0xC0000000ull);                        /* ullAvailPageFile */
    put64(out + 40, (uint64_t)(void_vm_user_top() - GUEST_GRANULARITY));
    put64(out + 48, (uint64_t)void_vm_available());
    put64(out + 56, 0);                                    /* ullAvailExtendedVirtual */
    return 1;
}

/* SLIST_HEADER: Next (4), Depth (2), Sequence (2). One guest thread runs at a time (the machine lock), and the
 * host calls are inside it, so plain updates are atomic for the guest. */
WINAPI_EXPORT(K32, InitializeSListHead, 1) { MEM32(ARG(0)) = 0; MEM32(ARG(0) + 4) = 0; return 0; }
WINAPI_EXPORT(K32, InterlockedPushEntrySList, 2)
{
    uint32_t head = ARG(0), entry = ARG(1), old = MEM32(head);
    MEM32(entry) = old;
    MEM32(head) = entry;
    MEM16(head + 4) = (uint16_t)(MEM16(head + 4) + 1);
    MEM16(head + 6) = (uint16_t)(MEM16(head + 6) + 1);
    return old;
}
WINAPI_EXPORT(K32, InterlockedPopEntrySList, 1)
{
    uint32_t head = ARG(0), first = MEM32(head);
    if (!first) return 0;
    MEM32(head) = MEM32(first);
    MEM16(head + 4) = (uint16_t)(MEM16(head + 4) - 1);
    MEM16(head + 6) = (uint16_t)(MEM16(head + 6) + 1);
    return first;
}
WINAPI_EXPORT(K32, InterlockedFlushSList, 1)
{
    uint32_t head = ARG(0), first = MEM32(head);
    MEM32(head) = 0;
    MEM16(head + 4) = 0;
    return first;
}
WINAPI_EXPORT(K32, HeapWalk, 2) { void_set_last_error(259); return 0; }   /* ERROR_NO_MORE_ITEMS */

/* -------------------------------------------------------------- threads */
WINAPI_EXPORT(K32, WaitForMultipleObjectsEx, 5)
{
    uint32_t count = ARG(0), list[64];
    if (!count || count > 64) { void_set_last_error(87); return WAIT_FAILED_; }
    for (uint32_t i = 0; i < count; ++i) list[i] = MEM32(ARG(1) + 4 * i);
    return void_wait((int)count, list, ARG(2) != 0, ARG(3));
}
WINAPI_EXPORT(K32, SuspendThread, 1) { return 0xFFFFFFFFu; }
WINAPI_EXPORT(K32, GetProcessId, 1) { return (uint32_t)getpid(); }
WINAPI_EXPORT(K32, OpenProcess, 3) { void_set_last_error(5); return 0; }
WINAPI_EXPORT(K32, RtlCaptureStackBackTrace, 4) { if (ARG(3)) MEM32(ARG(3)) = 0; return 0; }
WINAPI_EXPORT(K32, RtlCaptureContext, 1) { return 0; }
WINAPI_EXPORT(K32, DebugBreak, 0) { void_log("[host] DebugBreak ignored"); return 0; }
WINAPI_EXPORT(K32, FatalAppExitA, 2)
{
    char *text = void_astr_utf8(ARG(1));
    void_log("[host] FatalAppExit: %s", text ? text : "");
    free(text);
    void_process_exit(255, 0);
    return 0;
}

/* -------------------------------------------------------------- version */
WINAPI_EXPORT(K32, VerSetConditionMask, 4) { g_edx = ARG(1); return ARG(0) | 1u; }
WINAPI_EXPORT(K32, VerifyVersionInfoW, 4) { return 1; }   /* Windows 7 SP1: every check the game makes passes */

/* -------------------------------------------------------- paths, strings */
WINAPI_EXPORT(K32, GetLongPathNameW, 3)
{
    char *path = void_wstr_utf8(ARG(0));
    if (!path) { void_set_last_error(87); return 0; }
    uint32_t need = (uint32_t)strlen(path) + 1, result = need;
    if (ARG(2) >= need) result = void_utf8_to_gw(path, ARG(1), ARG(2));
    free(path);
    return result;
}
WINAPI_EXPORT(K32, GetSystemWindowsDirectoryW, 2) { return void_utf8_to_gw("C:\\Windows", ARG(0), ARG(1)); }
WINAPI_EXPORT(K32, SetDllDirectoryW, 1) { return 1; }
WINAPI_EXPORT(K32, SetEnvironmentVariableW, 2) { return 1; }
WINAPI_EXPORT(K32, SetLocalTime, 1) { void_set_last_error(1314); return 0; }
WINAPI_EXPORT(K32, Beep, 2) { return 1; }
WINAPI_EXPORT(K32, FormatMessageW, 7)
{
    uint32_t flags = ARG(0), id = ARG(2), out = ARG(4), size = ARG(5);
    char text[64];
    snprintf(text, sizeof text, "Error %u.\r\n", id);
    uint32_t need = (uint32_t)strlen(text) + 1;
    if (flags & 0x100u) {                      /* FORMAT_MESSAGE_ALLOCATE_BUFFER */
        uint32_t block = void_heap_alloc(void_process_heap(), 2 * (need > size ? need : size), 1);
        void_utf8_to_gw(text, block, need);
        MEM32(out) = block;
        return need - 1;
    }
    if (size < need) { void_set_last_error(ERROR_INSUFFICIENT_BUFFER_); return 0; }
    return void_utf8_to_gw(text, out, size);
}

/* ------------------------------------------------- console, named pipes */
WINAPI_EXPORT(K32, AllocConsole, 0) { return 0; }
WINAPI_EXPORT(K32, FreeConsole, 0) { return 1; }
WINAPI_EXPORT(K32, GetConsoleWindow, 0) { return 0; }
WINAPI_EXPORT(K32, SetConsoleTitleW, 1) { return 1; }
WINAPI_EXPORT(K32, SetConsoleTextAttribute, 2) { return 1; }
WINAPI_EXPORT(K32, SetConsoleScreenBufferSize, 2) { return 1; }
WINAPI_EXPORT(K32, GetConsoleScreenBufferInfo, 2) { void_set_last_error(6); return 0; }
WINAPI_EXPORT(K32, SetConsoleCtrlHandler, 2) { return 1; }
WINAPI_EXPORT(K32, SetConsoleMode, 2) { return 1; }
WINAPI_EXPORT(K32, GetNumberOfConsoleInputEvents, 2) { if (ARG(1)) MEM32(ARG(1)) = 0; return 1; }
WINAPI_EXPORT(K32, PeekConsoleInputA, 4) { if (ARG(3)) MEM32(ARG(3)) = 0; return 1; }
WINAPI_EXPORT(K32, ReadConsoleInputA, 4) { if (ARG(3)) MEM32(ARG(3)) = 0; return 0; }
WINAPI_EXPORT(K32, ReadConsoleInputW, 4) { if (ARG(3)) MEM32(ARG(3)) = 0; return 0; }
WINAPI_EXPORT(K32, ReadConsoleA, 5) { if (ARG(3)) MEM32(ARG(3)) = 0; return 0; }
WINAPI_EXPORT(K32, ReadConsoleW, 5) { if (ARG(3)) MEM32(ARG(3)) = 0; return 0; }
WINAPI_EXPORT(K32, CreateNamedPipeA, 8) { void_set_last_error(50); return 0xFFFFFFFFu; }
WINAPI_EXPORT(K32, ConnectNamedPipe, 2) { void_set_last_error(6); return 0; }
WINAPI_EXPORT(K32, DisconnectNamedPipe, 1) { return 0; }
WINAPI_EXPORT(K32, PeekNamedPipe, 6) { void_set_last_error(6); return 0; }
WINAPI_EXPORT(K32, CancelIo, 1) { return 1; }

/* --------------------------------------------------------------- user32 */
/* DISPLAY_DEVICE: cb, DeviceName[32], DeviceString[128], StateFlags, DeviceID[128], DeviceKey[128] (chars). */
static uint32_t display_device(int wide)
{
    uint32_t device = ARG(0), index = ARG(1), out = ARG(2), unit = wide ? 2u : 1u;
    if (index || !out) return 0;
    uint32_t (*put)(const char *, uint32_t, uint32_t) = wide ? void_utf8_to_gw : void_utf8_to_ga;
    put(device ? "\\\\.\\DISPLAY1\\Monitor0" : "\\\\.\\DISPLAY1", out + 4, 32);
    put(device ? "Generic PnP Monitor" : "Qualcomm Adreno 650", out + 4 + 32 * unit, 128);
    MEM32(out + 4 + 160 * unit) = device ? 3u : 5u;        /* active+attached / attached to desktop+primary */
    put(device ? "MONITOR\\Default_Monitor" : "PCI\\VEN_5143&DEV_0650", out + 8 + 160 * unit, 128);
    put("", out + 8 + 288 * unit, 128);
    return 1;
}
WINAPI_EXPORT(U32, EnumDisplayDevicesA, 4) { return display_device(0); }
WINAPI_EXPORT(U32, EnumDisplayDevicesW, 4) { return display_device(1); }
WINAPI_EXPORT(U32, LoadImageW, 6) { return 0; }
WINAPI_EXPORT(U32, BeginPaint, 2) { return 0; }
WINAPI_EXPORT(U32, EndPaint, 2) { return 1; }
WINAPI_EXPORT(U32, DrawStateW, 10) { return 0; }
WINAPI_EXPORT(U32, RegisterHotKey, 4) { return 1; }
WINAPI_EXPORT(U32, UnregisterHotKey, 2) { return 1; }
WINAPI_EXPORT(U32, OpenClipboard, 1) { return 0; }
WINAPI_EXPORT(U32, CloseClipboard, 0) { return 1; }
WINAPI_EXPORT(U32, EmptyClipboard, 0) { return 0; }
WINAPI_EXPORT(U32, GetClipboardData, 1) { return 0; }
WINAPI_EXPORT(U32, SetClipboardData, 2) { return 0; }
WINAPI_EXPORT(U32, SendInput, 3) { return 0; }
WINAPI_EXPORT(U32, DialogBoxParamW, 5) { return 0xFFFFFFFFu; }
WINAPI_EXPORT(U32, EndDialog, 2) { return 1; }
WINAPI_EXPORT(U32, GetDlgItem, 2) { return 0; }
WINAPI_EXPORT(U32, SetDlgItemTextW, 3) { return 0; }

/* ---------------------------------------------------------------- gdi32 */
static uint32_t gdi_handle(void) { static uint32_t next = 0x00060000u; return next += 4; }
WINAPI_EXPORT(GDI, CreateCompatibleDC, 1) { return gdi_handle(); }
WINAPI_EXPORT(GDI, CreateDCA, 4) { return gdi_handle(); }
WINAPI_EXPORT(GDI, DeleteDC, 1) { return 1; }
WINAPI_EXPORT(GDI, CreateBitmap, 5) { return gdi_handle(); }
WINAPI_EXPORT(GDI, CreateFontIndirectW, 1) { return gdi_handle(); }
WINAPI_EXPORT(GDI, GetObjectW, 3) { return 0; }
WINAPI_EXPORT(GDI, TextOutW, 5) { return 1; }
WINAPI_EXPORT(GDI, ExtEscape, 6) { return 0; }

/* ------------------------------------------------------------ the rest */
WINAPI_EXPORT("shell32.dll", ShellExecuteW, 6) { return 2; }   /* SE_ERR_FNF: nothing opens a browser here */
WINAPI_EXPORT("ole32.dll", CoSetProxyBlanket, 8) { return 0; }
WINAPI_EXPORT("ole32.dll", StringFromGUID2, 3)
{
    uint32_t g = ARG(0);
    char text[40];
    snprintf(text, sizeof text, "{%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}", MEM32(g), MEM16(g + 4),
             MEM16(g + 6), MEM8(g + 8), MEM8(g + 9), MEM8(g + 10), MEM8(g + 11), MEM8(g + 12), MEM8(g + 13),
             MEM8(g + 14), MEM8(g + 15));
    if (ARG(2) < 39) return 0;
    void_utf8_to_gw(text, ARG(1), ARG(2));
    return 39;
}
WINAPI_EXPORT("wtsapi32.dll", WTSRegisterSessionNotification, 2) { return 1; }
WINAPI_EXPORT("wtsapi32.dll", WTSUnRegisterSessionNotification, 1) { return 1; }
WINAPI_EXPORT("imm32.dll", ImmAssociateContext, 2) { return 0; }
WINAPI_EXPORT("imm32.dll", ImmReleaseContext, 2) { return 1; }
WINAPI_EXPORT("imm32.dll", ImmDestroyContext, 1) { return 1; }
WINAPI_EXPORT("imm32.dll", ImmGetCompositionStringW, 4) { return 0; }
WINAPI_EXPORT("faultrep.dll", ReportFault, 2) { return 0; }
WINAPI_EXPORT("dbghelp.dll", SymLoadModule64, 7) { return 0; }
WINAPI_EXPORT("dbghelp.dll", SymSetSearchPath, 2) { return 1; }
WINAPI_EXPORT("dbghelp.dll", SymGetSymFromAddr64, 5) { return 0; }
WINAPI_EXPORT("ws2_32.dll", WSASendDisconnect, 2) { return 0xFFFFFFFFu; }
/* No Direct3D 10/11 here: the game keeps its Direct3D 9 renderer. */
WINAPI_EXPORT("d3d11.dll", D3D11CreateDevice, 10) { return 0x80004005u; }
WINAPI_EXPORT("d3dx11_43.dll", D3DX11CheckVersion, 2) { return 0x80004005u; }

/* DXGI factory: the oracle records S_OK for IID_IDXGIFactory1/IID_IUnknown,
 * E_NOINTERFACE for other IIDs, E_POINTER for a null output, and a vtable that
 * answers QueryInterface the same way. The factory has no adapters, which is a
 * valid Windows answer on a machine without a DXGI adapter. */
#define DXGI_S_OK 0u
#define DXGI_E_NOINTERFACE 0x80004002u
#define DXGI_E_POINTER 0x80004003u
#define DXGI_E_NOTIMPL 0x80004001u
#define DXGI_ERROR_NOT_FOUND 0x887A0002u

static const uint8_t IID_IUnknown[16] = {0,0,0,0,0,0,0,0,0xC0,0,0,0,0,0,0,0x46};
static const uint8_t IID_IDXGIFactory1[16] = {0x78,0xAE,0x0A,0x77,0x6F,0xF2,0xBA,0x4D,0xA8,0x29,0x25,0x3C,0x83,0xD1,0xB3,0x87};

typedef struct { void_com_object com; int factory1; } dxgi_factory;
static dxgi_factory g_dxgi_factories[2];

static void dxgi_factory_destroy(void_com_object *object) { object->guest = 0; }

static uint32_t dxgi_factory_supports(uint32_t riid, int factory1)
{
    return void_guid_equal(riid, IID_IUnknown) || (factory1 && void_guid_equal(riid, IID_IDXGIFactory1));
}

#define DXF ((dxgi_factory *)void_com_host(THIS_))
COM_METHOD(dxf, QueryInterface, 3)
{
    uint32_t riid = ARG(1), out = ARG(2);
    if (!out) return DXGI_E_POINTER;
    MEM32(out) = 0;
    if (!dxgi_factory_supports(riid, DXF->factory1)) return DXGI_E_NOINTERFACE;
    void_com_addref(&DXF->com);
    MEM32(out) = THIS_;
    return DXGI_S_OK;
}
COM_METHOD(dxf, AddRef, 1) { return void_com_addref(&DXF->com); }
COM_METHOD(dxf, Release, 1) { return void_com_release(&DXF->com); }
COM_METHOD(dxf, SetPrivateData, 4) { (void)DXF; return DXGI_E_NOTIMPL; }
COM_METHOD(dxf, SetPrivateDataInterface, 3) { (void)DXF; return DXGI_E_NOTIMPL; }
COM_METHOD(dxf, GetPrivateData, 4) { if (ARG(2)) MEM32(ARG(2)) = 0; return DXGI_S_OK; }
COM_METHOD(dxf, GetParent, 3) { if (ARG(2)) MEM32(ARG(2)) = 0; return DXGI_E_NOINTERFACE; }
COM_METHOD(dxf, EnumAdapters, 3) { if (ARG(2)) MEM32(ARG(2)) = 0; return DXGI_ERROR_NOT_FOUND; }
COM_METHOD(dxf, EnumAdapters1, 3) { if (ARG(2)) MEM32(ARG(2)) = 0; return DXGI_ERROR_NOT_FOUND; }
COM_METHOD(dxf, MakeWindowAssociation, 3) { (void)DXF; return DXGI_S_OK; }
COM_METHOD(dxf, GetWindowAssociation, 2) { if (ARG(1)) MEM32(ARG(1)) = 0; return DXGI_S_OK; }
COM_METHOD(dxf, CreateSwapChain, 4) { if (ARG(3)) MEM32(ARG(3)) = 0; return DXGI_E_NOTIMPL; }
COM_METHOD(dxf, CreateSoftwareAdapter, 3) { if (ARG(2)) MEM32(ARG(2)) = 0; return DXGI_E_NOTIMPL; }
COM_METHOD(dxf, IsCurrent, 1) { (void)DXF; return 1; }

static const void_fn dxf_methods[] = {
    dxf_QueryInterface, dxf_AddRef, dxf_Release,
    dxf_SetPrivateData, dxf_SetPrivateDataInterface, dxf_GetPrivateData, dxf_GetParent,
    dxf_EnumAdapters, dxf_MakeWindowAssociation, dxf_GetWindowAssociation,
    dxf_CreateSwapChain, dxf_CreateSoftwareAdapter,
    dxf_EnumAdapters1, dxf_IsCurrent
};
static void_com_class dxf_class = { "dxgi_factory", 14, dxf_methods, 0 };

static uint32_t dxgi_factory_create(uint32_t riid, uint32_t out, int factory1)
{
    if (!out) return DXGI_E_POINTER;
    MEM32(out) = 0;
    if (!dxgi_factory_supports(riid, factory1)) return DXGI_E_NOINTERFACE;
    dxgi_factory *factory = &g_dxgi_factories[factory1 != 0];
    if (!factory->com.guest) {
        factory->com.destroy = dxgi_factory_destroy;
        factory->factory1 = factory1;
        void_com_wrap(&factory->com, &dxf_class, 0);
    } else {
        void_com_addref(&factory->com);
    }
    MEM32(out) = factory->com.guest;
    return DXGI_S_OK;
}

WINAPI_EXPORT("dxgi.dll", CreateDXGIFactory, 2) { return dxgi_factory_create(ARG(0), ARG(1), 0); }
WINAPI_EXPORT("dxgi.dll", CreateDXGIFactory1, 2) { return dxgi_factory_create(ARG(0), ARG(1), 1); }
/* CUDA graphics interop of PhysX's GPU path, which never starts without nvcuda: CUDA_ERROR_UNKNOWN. */
WINAPI_EXPORT("nvcuda.dll", cuGraphicsMapResources, 3) { return 999; }
WINAPI_EXPORT("nvcuda.dll", cuGraphicsUnmapResources, 3) { return 999; }
/* D3DX of the June 2010 SDK: d3dx9_43's own version check; the rest answer from the host's D3DX (pe.c). */
WINAPI_EXPORT("d3dx9_43.dll", D3DXCheckVersion, 2) { return (ARG(0) & 0x7FFFFFFFu) == 32 && ARG(1) == 43; }
