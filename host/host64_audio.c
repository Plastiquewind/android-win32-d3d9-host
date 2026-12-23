/* Sound output for the 64-bit host: the Windows audio endpoint API (WASAPI: IMMDeviceEnumerator, IMMDevice,
 * IPropertyStore, IAudioClient, IAudioRenderClient, IAudioClock) over AAudio on Android, so that a lifted audio
 * library (FMOD, Wwise and the like) mixes in guest code and its output is heard. Also the small winmm and msacm32
 * functions such a library imports.
 *
 * There is one render device, the default output, with a shared-mode mix format of 32-bit float stereo at 48 kHz.
 * A client may initialise with another rate, channel count or PCM width: its frames are converted to float stereo
 * when it releases a buffer, and AAudio resamples. Frames wait in a single-producer, single-consumer ring between
 * the guest (ReleaseBuffer) and the AAudio callback, whose fill level is what GetCurrentPadding reports. In event
 * mode the callback signals the client's event after each burst, as the Windows audio engine does after each period.
 * Without AAudio (the desktop harness) a host thread consumes the ring at the stream's rate and signals instead.
 *
 * Objects are 16 bytes of guest memory, [vtable][index | magic], with the state and reference count on the host.
 * Methods are hostcom shims: `this` in rcx, then rdx, r8, r9 and the stack (argument k at rsp + 8 + 8k). Include it
 * after host64_files.c. */
#include "host64.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef __ANDROID__
#include <aaudio/AAudio.h>
#include <android/log.h>
#define AU_LOG(...) __android_log_print(ANDROID_LOG_INFO, "host64", __VA_ARGS__)
#else
#define AU_LOG(...) (fprintf(stderr, __VA_ARGS__), fputc('\n', stderr))
#endif

#define AU_S_OK 0u
#define AU_S_FALSE 1u
#define AU_E_NOTIMPL 0x80004001u
#define AU_E_NOINTERFACE 0x80004002u
#define AU_E_POINTER 0x80004003u
#define AU_E_FAIL 0x80004005u
#define AU_E_OUTOFMEMORY 0x8007000Eu
#define AU_E_INVALIDARG 0x80070057u
#define AU_E_NOTFOUND 0x80070490u
#define AUDCLNT_E_NOT_INITIALIZED 0x88890001u
#define AUDCLNT_E_ALREADY_INITIALIZED 0x88890002u
#define AUDCLNT_E_NOT_STOPPED 0x88890005u
#define AUDCLNT_E_BUFFER_TOO_LARGE 0x88890006u
#define AUDCLNT_E_OUT_OF_ORDER 0x88890007u
#define AUDCLNT_E_UNSUPPORTED_FORMAT 0x88890008u
#define AUDCLNT_E_INVALID_SIZE 0x88890009u
#define AUDCLNT_E_EVENTHANDLE_NOT_SET 0x88890014u
#define AUDCLNT_E_DEVICE_INVALIDATED 0x88890004u
#define AUDCLNT_STREAMFLAGS_EVENTCALLBACK 0x00040000u
#define AUDCLNT_BUFFERFLAGS_SILENT 0x2u

#define AU_RATE 48000u
#define AU_MAGIC 0xA0D1000000000000ull

/* ---- the guest's arguments and memory ---- */
static uint64_t au_arg(CPU *c, int k) { const uint64_t *p = (const uint64_t *)void_guest64_mapped(c->rsp + 8 + 8ull * (uint64_t)k, 8); return p ? *p : 0; }
static int au_put32(uint64_t va, uint32_t v) { uint32_t *p = (uint32_t *)void_guest64_mapped(va, 4); if (!p) return 0; *p = v; return 1; }
static int au_put64(uint64_t va, uint64_t v) { uint64_t *p = (uint64_t *)void_guest64_mapped(va, 8); if (!p) return 0; *p = v; return 1; }
static uint64_t au_wstr(const char *s) {                         /* a CoTaskMem UTF-16 copy of ASCII text */
    size_t n = strlen(s) + 1;
    uint64_t va = void_heap64_alloc(2 * n, 0);
    uint16_t *w = va ? (uint16_t *)void_guest64_mapped(va, 2 * n) : NULL;
    if (!w) return 0;
    for (size_t i = 0; i < n; i++) w[i] = (uint8_t)s[i];
    return va;
}
static void au_guid_text(const uint8_t *g, char *s, size_t cap) {
    uint32_t d1; uint16_t d2, d3;
    memcpy(&d1, g, 4); memcpy(&d2, g + 4, 2); memcpy(&d3, g + 6, 2);
    snprintf(s, cap, "{%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}", d1, d2, d3, g[8], g[9], g[10], g[11], g[12], g[13], g[14], g[15]);
}
/* GUIDs as text order: the first three fields little-endian in memory. */
#define AU_GUID(a, b, c, d0, d1, d2, d3, d4, d5, d6, d7) \
    { (uint8_t)(a), (uint8_t)((a) >> 8), (uint8_t)((a) >> 16), (uint8_t)((a) >> 24), (uint8_t)(b), (uint8_t)((b) >> 8), \
      (uint8_t)(c), (uint8_t)((c) >> 8), d0, d1, d2, d3, d4, d5, d6, d7 }
static const uint8_t IID_IUnknown_[16] = AU_GUID(0x00000000u, 0x0000, 0x0000, 0xC0,0x00,0x00,0x00,0x00,0x00,0x00,0x46);
static const uint8_t CLSID_MMDeviceEnumerator_[16] = AU_GUID(0xBCDE0395u, 0xE52F, 0x467C, 0x8E,0x3D,0xC4,0x57,0x92,0x91,0x69,0x2E);
static const uint8_t IID_IMMDeviceEnumerator_[16] = AU_GUID(0xA95664D2u, 0x9614, 0x4F35, 0xA7,0x46,0xDE,0x8D,0xB6,0x36,0x17,0xE6);
static const uint8_t IID_IMMDeviceCollection_[16] = AU_GUID(0x0BD7A1BEu, 0x7A1A, 0x44DB, 0x83,0x97,0xCC,0x53,0x92,0x38,0x7B,0x5E);
static const uint8_t IID_IMMDevice_[16] = AU_GUID(0xD666063Fu, 0x1587, 0x4E43, 0x81,0xF1,0xB9,0x48,0xE8,0x07,0x36,0x3F);
static const uint8_t IID_IMMEndpoint_[16] = AU_GUID(0x1BE09788u, 0x6894, 0x4089, 0x85,0x86,0x9A,0x2A,0x6C,0x26,0x5A,0xC5);
static const uint8_t IID_IPropertyStore_[16] = AU_GUID(0x886D8EEBu, 0x8CF2, 0x4446, 0x8D,0x02,0xCD,0xBA,0x1D,0xBD,0xCF,0x99);
static const uint8_t IID_IAudioClient_[16] = AU_GUID(0x1CB9AD4Cu, 0xDBFA, 0x4C32, 0xB1,0x78,0xC2,0xF5,0x68,0xA7,0x03,0xB2);
static const uint8_t IID_IAudioClient2_[16] = AU_GUID(0x726778CDu, 0xF60A, 0x4EDA, 0x82,0xDE,0xE4,0x76,0x10,0xCD,0x78,0xAA);
static const uint8_t IID_IAudioRenderClient_[16] = AU_GUID(0xF294ACFCu, 0x3146, 0x4483, 0xA7,0xBF,0xAD,0xDC,0xA7,0xC2,0x60,0xE2);
static const uint8_t IID_IAudioClock_[16] = AU_GUID(0xCD63314Fu, 0x3FBA, 0x4A1B, 0x81,0x2C,0xEF,0x96,0x35,0x87,0x28,0xE7);
static const uint8_t KSDATAFORMAT_SUBTYPE_PCM_[16] = AU_GUID(0x00000001u, 0x0000, 0x0010, 0x80,0x00,0x00,0xAA,0x00,0x38,0x9B,0x71);
static const uint8_t KSDATAFORMAT_SUBTYPE_FLOAT_[16] = AU_GUID(0x00000003u, 0x0000, 0x0010, 0x80,0x00,0x00,0xAA,0x00,0x38,0x9B,0x71);
/* property keys: format id and property id */
static const uint8_t PKEY_DeviceFriendly_[16] = AU_GUID(0xA45C254Eu, 0xDF1C, 0x4EFD, 0x80,0x20,0x67,0xD1,0x46,0xA8,0x50,0xE0);   /* 14 name, 2 description */
static const uint8_t PKEY_InterfaceFriendly_[16] = AU_GUID(0x026E516Eu, 0xB814, 0x414B, 0x83,0xCD,0x85,0x6D,0x6F,0xEF,0x48,0x22); /* 2 */
static const uint8_t PKEY_EngineFormat_[16] = AU_GUID(0xF19F064Du, 0x082C, 0x4E27, 0xBC,0x73,0x68,0x82,0xA1,0xBB,0x8E,0x4C);     /* 0 */
static const uint8_t PKEY_AudioEndpoint_[16] = AU_GUID(0x1DA5D803u, 0xD492, 0x4EDD, 0x8C,0x23,0xE0,0xC0,0xFF,0xEE,0x7F,0x0E);    /* 0 form factor, 3 speakers */

/* ---- the mix format: WAVEFORMATEXTENSIBLE, float stereo ---- */
static void au_mix_format(uint8_t f[40]) {
    memset(f, 0, 40);
    uint16_t tag = 0xFFFE, ch = 2, block = 8, bits = 32, cb = 22, valid = 32;
    uint32_t rate = AU_RATE, bytes = AU_RATE * 8, mask = 3;
    memcpy(f, &tag, 2); memcpy(f + 2, &ch, 2); memcpy(f + 4, &rate, 4); memcpy(f + 8, &bytes, 4);
    memcpy(f + 12, &block, 2); memcpy(f + 14, &bits, 2); memcpy(f + 16, &cb, 2); memcpy(f + 18, &valid, 2);
    memcpy(f + 20, &mask, 4); memcpy(f + 24, KSDATAFORMAT_SUBTYPE_FLOAT_, 16);
}
enum { AU_PCM16 = 1, AU_PCM24, AU_PCM32, AU_FLOAT };
/* The sample kind of a WAVEFORMATEX(TENSIBLE), 0 when unsupported. */
static int au_parse_format(uint64_t va, uint32_t *rate, uint32_t *ch, uint32_t *block) {
    const uint8_t *f = (const uint8_t *)void_guest64_mapped(va, 18);
    if (!f) return 0;
    uint16_t tag, nch, blk, bits, cb; uint32_t r;
    memcpy(&tag, f, 2); memcpy(&nch, f + 2, 2); memcpy(&r, f + 4, 4); memcpy(&blk, f + 12, 2); memcpy(&bits, f + 14, 2); memcpy(&cb, f + 16, 2);
    if (tag == 0xFFFE) {
        const uint8_t *x = cb >= 22 ? (const uint8_t *)void_guest64_mapped(va, 40) : NULL;
        if (!x) return 0;
        tag = !memcmp(x + 24, KSDATAFORMAT_SUBTYPE_FLOAT_, 16) ? 3 : !memcmp(x + 24, KSDATAFORMAT_SUBTYPE_PCM_, 16) ? 1 : 0;
    }
    if (!nch || nch > 8 || r < 8000 || r > 192000 || blk != nch * (bits / 8)) return 0;
    *rate = r; *ch = nch; *block = blk;
    if (tag == 3 && bits == 32) return AU_FLOAT;
    if (tag == 1 && bits == 16) return AU_PCM16;
    if (tag == 1 && bits == 24) return AU_PCM24;
    if (tag == 1 && bits == 32) return AU_PCM32;
    return 0;
}

/* ---- a device: an output pulling float stereo frames from its owner ---- */
typedef void (*au_pull_fn)(void *user, float *out, uint32_t n);   /* out is NULL when nobody listens (desktop) */
typedef struct au_dev {
    au_pull_fn pull;
    void *user;
    uint32_t rate;
    int wanted, playing;            /* the guest started it; it runs (wanted, and the host does not pause the sound) */
    struct au_dev *next;            /* g_au_devs */
    volatile int running, closing, done;
#ifdef __ANDROID__
    AAudioStream *as;
#endif
} au_dev;

#ifdef __ANDROID__
static aaudio_data_callback_result_t au_callback(AAudioStream *as, void *user, void *data, int32_t n) {
    au_dev *d = (au_dev *)user;
    (void)as;
    d->pull(d->user, (float *)data, (uint32_t)n);
    return AAUDIO_CALLBACK_RESULT_CONTINUE;
}
static void au_error(AAudioStream *as, void *user, aaudio_result_t e) { (void)as; (void)user; AU_LOG("[audio] stream error %d", (int)e); }
static au_dev *au_out_open(uint32_t rate, au_pull_fn pull, void *user) {
    au_dev *d = (au_dev *)calloc(1, sizeof *d);
    AAudioStreamBuilder *b;
    if (!d) return NULL;
    d->pull = pull; d->user = user; d->rate = rate;
    if (AAudio_createStreamBuilder(&b) != AAUDIO_OK) { free(d); return NULL; }
    AAudioStreamBuilder_setDirection(b, AAUDIO_DIRECTION_OUTPUT);
    AAudioStreamBuilder_setSharingMode(b, AAUDIO_SHARING_MODE_SHARED);
    AAudioStreamBuilder_setPerformanceMode(b, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
    AAudioStreamBuilder_setFormat(b, AAUDIO_FORMAT_PCM_FLOAT);
    AAudioStreamBuilder_setChannelCount(b, 2);
    AAudioStreamBuilder_setSampleRate(b, (int32_t)rate);
    AAudioStreamBuilder_setUsage(b, AAUDIO_USAGE_GAME);
    AAudioStreamBuilder_setContentType(b, AAUDIO_CONTENT_TYPE_SONIFICATION);
    AAudioStreamBuilder_setDataCallback(b, au_callback, d);
    AAudioStreamBuilder_setErrorCallback(b, au_error, d);
    aaudio_result_t e = AAudioStreamBuilder_openStream(b, &d->as);
    AAudioStreamBuilder_delete(b);
    if (e != AAUDIO_OK) { AU_LOG("[audio] AAudio open failed: %s", AAudio_convertResultToText(e)); free(d); return NULL; }
    AU_LOG("[audio] AAudio stream %d Hz (asked %u Hz), burst %d frames",
           (int)AAudioStream_getSampleRate(d->as), rate, (int)AAudioStream_getFramesPerBurst(d->as));
    return d;
}
static void au_out_run(au_dev *d, int on) { if (on) AAudioStream_requestStart(d->as); else AAudioStream_requestPause(d->as); }
static void au_out_close(au_dev *d) {                /* returns once the callback is no longer running */
    AAudioStream_requestStop(d->as);
    AAudioStream_close(d->as);
    free(d);
}
#else
/* Desktop: a host thread plays the part of the device, consuming in real time. */
static void au_sleep_ms(unsigned ms) {
#ifdef _WIN32
    Sleep(ms);
#else
    struct timespec t = { 0, (long)ms * 1000000L }; nanosleep(&t, NULL);
#endif
}
static void au_sink(void *p) {
    au_dev *d = (au_dev *)p;
    uint64_t last = now_ms(), due = 0;
    while (!d->closing) {
        au_sleep_ms(10);
        uint64_t t = now_ms();
        due += (t - last) * d->rate; last = t;
        uint32_t n = (uint32_t)(due / 1000); due %= 1000;
        if (d->running && n) d->pull(d->user, NULL, n);
    }
    __atomic_store_n(&d->done, 1, __ATOMIC_RELEASE);
}
static au_dev *au_out_open(uint32_t rate, au_pull_fn pull, void *user) {
    au_dev *d = (au_dev *)calloc(1, sizeof *d);
    if (!d) return NULL;
    d->pull = pull; d->user = user; d->rate = rate;
    if (h_spawn(au_sink, d, 256u << 10)) { free(d); return NULL; }
    return d;
}
static void au_out_run(au_dev *d, int on) { d->running = on; }
static void au_out_close(au_dev *d) {
    d->closing = 1;
    while (!__atomic_load_n(&d->done, __ATOMIC_ACQUIRE)) au_sleep_ms(1);
    free(d);
}
#endif

/* The devices, and the host's pause over all of them (void_audio64_pause): the guest's start and stop are remembered
 * meanwhile. A paused device takes no frames, so the buffer stays as full as it was and the library's mixer waits. */
static hmutex g_au_m;
static au_dev *g_au_devs;
static int g_au_ready, g_au_paused;
static void au_dev_update(au_dev *d) {               /* g_au_m held */
    int on = d->wanted && !__atomic_load_n(&g_au_paused, __ATOMIC_ACQUIRE);
    if (on != d->playing) { d->playing = on; au_out_run(d, on); }
}
static void au_dev_want(au_dev *d, int on) {
    if (!d) return;
    hm_lock(&g_au_m); d->wanted = on; au_dev_update(d); hm_unlock(&g_au_m);
}
static void au_dev_start(au_dev *d) { au_dev_want(d, 1); }
static void au_dev_stop(au_dev *d) { au_dev_want(d, 0); }
static au_dev *au_dev_open(uint32_t rate, au_pull_fn pull, void *user) {
    au_dev *d = au_out_open(rate, pull, user);
    if (d) { hm_lock(&g_au_m); d->next = g_au_devs; g_au_devs = d; hm_unlock(&g_au_m); }
    return d;
}
static void au_dev_close(au_dev *d) {
    if (!d) return;
    hm_lock(&g_au_m);
    for (au_dev **p = &g_au_devs; *p; p = &(*p)->next) if (*p == d) { *p = d->next; break; }
    hm_unlock(&g_au_m);
    au_out_close(d);
}
void void_audio64_pause(int paused) {
    __atomic_store_n(&g_au_paused, paused != 0, __ATOMIC_RELEASE);
    if (!__atomic_load_n(&g_au_ready, __ATOMIC_ACQUIRE)) return;      /* before the game: the first device sees the flag */
    hm_lock(&g_au_m);
    for (au_dev *d = g_au_devs; d; d = d->next) au_dev_update(d);
    hm_unlock(&g_au_m);
}

/* ---- a stream: what IAudioClient, IAudioRenderClient and IAudioClock share ---- */
typedef struct au_stream {
    int refs;                       /* the objects using it */
    int inited, event_mode;
    volatile int started;
    int kind;                       /* AU_PCM16 ... */
    uint32_t rate, ch, block;       /* the client's format */
    uint32_t frames;                /* the buffer size, the ring's capacity */
    uint64_t scratch;               /* guest memory GetBuffer hands out */
    uint32_t granted;               /* frames of the outstanding GetBuffer, 0 when none */
    volatile uint64_t event;        /* the client's event handle */
    float *ring;                    /* stereo frames */
    uint64_t w, r;                  /* frames written by the guest, read by the device (atomic) */
    au_dev *dev;
} au_stream;

static void au_stream_unref(au_stream *s) {
    if (--s->refs) return;
    au_dev_close(s->dev);
    free(s->ring);
    free(s);
}
static uint32_t au_padding(au_stream *s) { return (uint32_t)(__atomic_load_n(&s->w, __ATOMIC_RELAXED) - __atomic_load_n(&s->r, __ATOMIC_ACQUIRE)); }

/* Hand up to n stereo frames to the device; the rest is silence. Then tell an event-mode client to refill. */
static void au_consume(void *user, float *out, uint32_t n) {
    au_stream *s = (au_stream *)user;
    uint64_t r = __atomic_load_n(&s->r, __ATOMIC_RELAXED), w = __atomic_load_n(&s->w, __ATOMIC_ACQUIRE);
    uint32_t k = w - r < n ? (uint32_t)(w - r) : n;
    for (uint32_t i = 0; i < k && out; i++) {
        uint32_t at = (uint32_t)((r + i) % s->frames);
        out[2 * i] = s->ring[2 * at]; out[2 * i + 1] = s->ring[2 * at + 1];
    }
    if (out && k < n) memset(out + 2 * k, 0, 8ull * (n - k));
    __atomic_store_n(&s->r, r + k, __ATOMIC_RELEASE);
    uint64_t ev = s->event;
    if (ev && s->started) void_files64_set_event_async(ev);
}

/* ---- objects ---- */
enum { K_ENUM, K_COLL, K_DEV, K_PROPS, K_CLIENT, K_RENDER, K_CLOCK, K_NKINDS };
typedef struct { int kind, refs; uint64_t guest; au_stream *s; uint32_t count; } au_obj;
#define AU_MAX_OBJ 256
static au_obj g_au[AU_MAX_OBJ];
static uint64_t g_au_vt[K_NKINDS];

static au_obj *au_get(uint64_t guest, int kind) {
    const uint64_t *o = (const uint64_t *)void_guest64_mapped(guest, 16);
    if (!o || (o[1] & 0xFFFF000000000000ull) != AU_MAGIC) return NULL;
    uint64_t i = o[1] & 0xFFFF;
    if (i >= AU_MAX_OBJ || !g_au[i].refs || g_au[i].guest != guest || (kind >= 0 && g_au[i].kind != kind)) return NULL;
    return &g_au[i];
}
static uint64_t au_vtable(int kind);
static uint64_t au_new(int kind, au_stream *s) {
    uint64_t vt = au_vtable(kind);
    if (!vt) return 0;
    for (int i = 0; i < AU_MAX_OBJ; i++) {
        if (g_au[i].refs) continue;
        uint64_t va = void_heap64_alloc(16, 1);
        uint64_t *o = va ? (uint64_t *)void_guest64_mapped(va, 16) : NULL;
        if (!o) return 0;
        o[0] = vt; o[1] = AU_MAGIC | (uint64_t)i;
        memset(&g_au[i], 0, sizeof g_au[i]);
        g_au[i].kind = kind; g_au[i].refs = 1; g_au[i].guest = va; g_au[i].s = s;
        if (s) s->refs++;
        return va;
    }
    AU_LOG("[audio] out of objects");
    return 0;
}
static void au_destroy(au_obj *o) {
    au_stream *s = o->s;
    if (s && o->kind == K_CLIENT) { s->started = 0; s->event = 0; au_dev_close(s->dev); s->dev = NULL; }
    uint64_t *g = (uint64_t *)void_guest64_mapped(o->guest, 16);
    if (g) g[1] = 0;
    void_heap64_free(o->guest);
    memset(o, 0, sizeof *o);
    if (s) au_stream_unref(s);
}

static int au_accepts(int kind, const uint8_t *iid) {
    if (!memcmp(iid, IID_IUnknown_, 16)) return 1;
    switch (kind) {
    case K_ENUM: return !memcmp(iid, IID_IMMDeviceEnumerator_, 16);
    case K_COLL: return !memcmp(iid, IID_IMMDeviceCollection_, 16);
    case K_DEV: return !memcmp(iid, IID_IMMDevice_, 16);
    case K_PROPS: return !memcmp(iid, IID_IPropertyStore_, 16);
    case K_CLIENT: return !memcmp(iid, IID_IAudioClient_, 16) || !memcmp(iid, IID_IAudioClient2_, 16);
    case K_RENDER: return !memcmp(iid, IID_IAudioRenderClient_, 16);
    case K_CLOCK: return !memcmp(iid, IID_IAudioClock_, 16);
    }
    return 0;
}
static void au_log_iid(const char *what, const uint8_t *iid) {
    char t[40];
    if (!iid) { AU_LOG("[audio] %s: no IID", what); return; }
    au_guid_text(iid, t, sizeof t);
    AU_LOG("[audio] %s %s: not offered", what, t);
}
static void u_QueryInterface(CPU *c) {
    au_obj *o = au_get(c->rcx, -1);
    const uint8_t *iid = (const uint8_t *)void_guest64_mapped(c->rdx, 16);
    uint64_t *pv = (uint64_t *)void_guest64_mapped(c->r8, 8);
    if (!pv) { c->rax = AU_E_POINTER; return; }
    if (o && iid && au_accepts(o->kind, iid)) { o->refs++; *pv = o->guest; c->rax = AU_S_OK; return; }
    *pv = 0;
    au_log_iid("QueryInterface", iid);
    c->rax = AU_E_NOINTERFACE;
}
static void u_AddRef(CPU *c) { au_obj *o = au_get(c->rcx, -1); c->rax = o ? (uint32_t)++o->refs : 0; }
static void u_Release(CPU *c) {
    au_obj *o = au_get(c->rcx, -1);
    if (!o) { c->rax = 0; return; }
    int left = --o->refs;
    if (!left) au_destroy(o);
    c->rax = (uint32_t)left;
}
static void u_Ok(CPU *c) { c->rax = AU_S_OK; }
static void u_NotImpl(CPU *c) { c->rax = AU_E_NOTIMPL; }

/* ---- IMMDeviceEnumerator ---- */
static void en_EnumAudioEndpoints(CPU *c) {                      /* dataFlow, stateMask, ppDevices */
    if (!void_guest64_mapped(c->r9, 8)) { c->rax = AU_E_POINTER; return; }
    uint64_t col = au_new(K_COLL, NULL);
    if (!col) { c->rax = AU_E_OUTOFMEMORY; return; }
    au_get(col, K_COLL)->count = ((uint32_t)c->rdx != 1 && ((uint32_t)c->r8 & 1)) ? 1 : 0;   /* eRender or eAll, ACTIVE */
    au_put64(c->r9, col);
    c->rax = AU_S_OK;
}
static void en_GetDefaultAudioEndpoint(CPU *c) {                 /* dataFlow, role, ppEndpoint */
    if (!au_put64(c->r9, 0)) { c->rax = AU_E_POINTER; return; }
    if ((uint32_t)c->rdx != 0) { c->rax = AU_E_NOTFOUND; return; }   /* no capture device */
    uint64_t d = au_new(K_DEV, NULL);
    au_put64(c->r9, d);
    c->rax = d ? AU_S_OK : AU_E_OUTOFMEMORY;
}
static void en_GetDevice(CPU *c) {                               /* pwstrId, ppDevice */
    if (!au_put64(c->r8, 0)) { c->rax = AU_E_POINTER; return; }
    uint64_t d = au_new(K_DEV, NULL);
    au_put64(c->r8, d);
    c->rax = d ? AU_S_OK : AU_E_OUTOFMEMORY;
}

/* ---- IMMDeviceCollection ---- */
static void co_GetCount(CPU *c) { au_obj *o = au_get(c->rcx, K_COLL); c->rax = o && au_put32(c->rdx, o->count) ? AU_S_OK : AU_E_POINTER; }
static void co_Item(CPU *c) {                                    /* nDevice, ppDevice */
    au_obj *o = au_get(c->rcx, K_COLL);
    if (!au_put64(c->r8, 0)) { c->rax = AU_E_POINTER; return; }
    if (!o || (uint32_t)c->rdx >= o->count) { c->rax = AU_E_INVALIDARG; return; }
    uint64_t d = au_new(K_DEV, NULL);
    au_put64(c->r8, d);
    c->rax = d ? AU_S_OK : AU_E_OUTOFMEMORY;
}

/* ---- IMMDevice ---- */
static void dv_Activate(CPU *c) {                                /* iid, dwClsCtx, pActivationParams, ppInterface */
    const uint8_t *iid = (const uint8_t *)void_guest64_mapped(c->rdx, 16);
    uint64_t pp = au_arg(c, 4);
    if (!au_put64(pp, 0)) { c->rax = AU_E_POINTER; return; }
    if (!iid || (memcmp(iid, IID_IAudioClient_, 16) && memcmp(iid, IID_IAudioClient2_, 16))) {
        au_log_iid("IMMDevice::Activate", iid);
        c->rax = AU_E_NOINTERFACE;
        return;
    }
    au_stream *s = (au_stream *)calloc(1, sizeof *s);
    if (!s) { c->rax = AU_E_OUTOFMEMORY; return; }
    s->refs = 1;
    uint64_t cl = au_new(K_CLIENT, s);
    au_stream_unref(s);                                          /* the client holds it now */
    au_put64(pp, cl);
    c->rax = cl ? AU_S_OK : AU_E_OUTOFMEMORY;
}
static void dv_OpenPropertyStore(CPU *c) {                       /* stgmAccess, ppProperties */
    if (!au_put64(c->r8, 0)) { c->rax = AU_E_POINTER; return; }
    uint64_t p = au_new(K_PROPS, NULL);
    au_put64(c->r8, p);
    c->rax = p ? AU_S_OK : AU_E_OUTOFMEMORY;
}
static void dv_GetId(CPU *c) {
    uint64_t w = au_wstr("{0.0.0.00000000}.{host-default-output}");
    if (!w) { c->rax = AU_E_OUTOFMEMORY; return; }
    c->rax = au_put64(c->rdx, w) ? AU_S_OK : AU_E_POINTER;
}
static void dv_GetState(CPU *c) { c->rax = au_put32(c->rdx, 1) ? AU_S_OK : AU_E_POINTER; }   /* DEVICE_STATE_ACTIVE */

/* ---- IPropertyStore ---- */
static void ps_GetCount(CPU *c) { c->rax = au_put32(c->rdx, 0) ? AU_S_OK : AU_E_POINTER; }
static void ps_GetValue(CPU *c) {                                /* PROPERTYKEY *, PROPVARIANT * (24 bytes) */
    const uint8_t *k = (const uint8_t *)void_guest64_mapped(c->rdx, 20);
    uint8_t *v = (uint8_t *)void_guest64_mapped(c->r8, 24);
    if (!k || !v) { c->rax = AU_E_POINTER; return; }
    memset(v, 0, 24);                                            /* VT_EMPTY for what this device does not have */
    uint32_t pid; memcpy(&pid, k + 16, 4);
    const char *text = NULL;
    if (!memcmp(k, PKEY_DeviceFriendly_, 16) && pid == 14) text = "Speakers (Host Audio)";
    else if (!memcmp(k, PKEY_DeviceFriendly_, 16) && pid == 2) text = "Speakers";
    else if (!memcmp(k, PKEY_InterfaceFriendly_, 16) && pid == 2) text = "Host Audio";
    if (text) {
        uint64_t w = au_wstr(text);
        if (!w) { c->rax = AU_E_OUTOFMEMORY; return; }
        uint16_t vt = 31; memcpy(v, &vt, 2); memcpy(v + 8, &w, 8);               /* VT_LPWSTR */
    } else if (!memcmp(k, PKEY_EngineFormat_, 16) && pid == 0) {
        uint64_t b = void_heap64_alloc(40, 0);
        uint8_t *f = b ? (uint8_t *)void_guest64_mapped(b, 40) : NULL;
        if (!f) { c->rax = AU_E_OUTOFMEMORY; return; }
        au_mix_format(f);
        uint16_t vt = 65; uint32_t n = 40; memcpy(v, &vt, 2); memcpy(v + 8, &n, 4); memcpy(v + 16, &b, 8);   /* VT_BLOB */
    } else if (!memcmp(k, PKEY_AudioEndpoint_, 16) && (pid == 0 || pid == 3)) {
        uint16_t vt = 19; uint32_t n = pid == 0 ? 1u : 3u; memcpy(v, &vt, 2); memcpy(v + 8, &n, 4);   /* VT_UI4: Speakers, front L+R */
    }
    c->rax = AU_S_OK;
}

/* ---- IAudioClient ---- */
#define CLIENT(o, s) au_obj *o = au_get(c->rcx, K_CLIENT); au_stream *s = o ? o->s : NULL; if (!s) { c->rax = AU_E_INVALIDARG; return; }
static void cl_Initialize(CPU *c) {                              /* ShareMode, StreamFlags, hnsBufferDuration, hnsPeriodicity, pFormat, guid */
    CLIENT(o, s)
    if (s->inited) { c->rax = AUDCLNT_E_ALREADY_INITIALIZED; return; }
    uint32_t share = (uint32_t)c->rdx, flags = (uint32_t)c->r8;
    int64_t dur = (int64_t)c->r9;
    uint32_t rate, ch, block;
    int kind = au_parse_format(au_arg(c, 5), &rate, &ch, &block);
    if (share != 0 || !kind) { AU_LOG("[audio] Initialize: unsupported (share %u, format %d)", share, kind); c->rax = AUDCLNT_E_UNSUPPORTED_FORMAT; return; }
    uint64_t frames = dur > 0 ? (uint64_t)dur * rate / 10000000u : 0;
    if (frames < rate / 50) frames = rate / 50;                  /* at least 20 ms */
    if (frames > rate) frames = rate;
    s->kind = kind; s->rate = rate; s->ch = ch; s->block = block; s->frames = (uint32_t)frames;
    s->event_mode = (flags & AUDCLNT_STREAMFLAGS_EVENTCALLBACK) != 0;
    s->ring = (float *)calloc(2ull * frames, sizeof(float));
    s->scratch = void_heap64_alloc(frames * block, 1);
    if (!s->ring || !s->scratch) { c->rax = AU_E_OUTOFMEMORY; return; }
    AU_LOG("[audio] Initialize: %u Hz, %u channels, kind %d, %u frames, flags %#x", rate, ch, kind, s->frames, flags);
    if (!(s->dev = au_dev_open(rate, au_consume, s))) { c->rax = AUDCLNT_E_DEVICE_INVALIDATED; return; }
    s->inited = 1;
    c->rax = AU_S_OK;
}
static void cl_GetBufferSize(CPU *c) { CLIENT(o, s) if (!s->inited) { c->rax = AUDCLNT_E_NOT_INITIALIZED; return; } c->rax = au_put32(c->rdx, s->frames) ? AU_S_OK : AU_E_POINTER; }
static void cl_GetStreamLatency(CPU *c) { CLIENT(o, s) if (!s->inited) { c->rax = AUDCLNT_E_NOT_INITIALIZED; return; } c->rax = au_put64(c->rdx, 100000) ? AU_S_OK : AU_E_POINTER; }   /* 10 ms */
static void cl_GetCurrentPadding(CPU *c) { CLIENT(o, s) if (!s->inited) { c->rax = AUDCLNT_E_NOT_INITIALIZED; return; } c->rax = au_put32(c->rdx, au_padding(s)) ? AU_S_OK : AU_E_POINTER; }
static void cl_IsFormatSupported(CPU *c) {                       /* ShareMode, pFormat, ppClosestMatch */
    uint32_t rate, ch, block;
    if (c->r9) au_put64(c->r9, 0);
    c->rax = (uint32_t)c->rdx == 0 && au_parse_format(c->r8, &rate, &ch, &block) ? AU_S_OK : AUDCLNT_E_UNSUPPORTED_FORMAT;
}
static void cl_GetMixFormat(CPU *c) {
    uint64_t b = void_heap64_alloc(40, 0);
    uint8_t *f = b ? (uint8_t *)void_guest64_mapped(b, 40) : NULL;
    if (!f) { c->rax = AU_E_OUTOFMEMORY; return; }
    au_mix_format(f);
    c->rax = au_put64(c->rdx, b) ? AU_S_OK : AU_E_POINTER;
}
static void cl_GetDevicePeriod(CPU *c) {                         /* default, minimum: 10 ms and 3 ms */
    if (c->rdx) au_put64(c->rdx, 100000);
    if (c->r8) au_put64(c->r8, 30000);
    c->rax = AU_S_OK;
}
static void cl_Start(CPU *c) {
    CLIENT(o, s)
    if (!s->inited) { c->rax = AUDCLNT_E_NOT_INITIALIZED; return; }
    if (s->started) { c->rax = AUDCLNT_E_NOT_STOPPED; return; }
    if (s->event_mode && !s->event) { c->rax = AUDCLNT_E_EVENTHANDLE_NOT_SET; return; }
    s->started = 1;
    au_dev_start(s->dev);
    c->rax = AU_S_OK;
}
static void cl_Stop(CPU *c) {
    CLIENT(o, s)
    if (!s->inited) { c->rax = AUDCLNT_E_NOT_INITIALIZED; return; }
    if (!s->started) { c->rax = AU_S_FALSE; return; }
    s->started = 0;
    au_dev_stop(s->dev);
    c->rax = AU_S_OK;
}
static void cl_Reset(CPU *c) {                                   /* drops what is queued; only while stopped */
    CLIENT(o, s)
    if (!s->inited) { c->rax = AUDCLNT_E_NOT_INITIALIZED; return; }
    if (s->started) { c->rax = AUDCLNT_E_NOT_STOPPED; return; }
    __atomic_store_n(&s->r, __atomic_load_n(&s->w, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
    c->rax = AU_S_OK;
}
static void cl_SetEventHandle(CPU *c) {
    CLIENT(o, s)
    if (!s->event_mode) { c->rax = 0x88890013u; return; }        /* AUDCLNT_E_EVENTHANDLE_NOT_EXPECTED */
    s->event = c->rdx;
    c->rax = AU_S_OK;
}
static void cl_GetService(CPU *c) {                              /* riid, ppv */
    CLIENT(o, s)
    const uint8_t *iid = (const uint8_t *)void_guest64_mapped(c->rdx, 16);
    if (!au_put64(c->r8, 0)) { c->rax = AU_E_POINTER; return; }
    if (!s->inited) { c->rax = AUDCLNT_E_NOT_INITIALIZED; return; }
    int kind = iid && !memcmp(iid, IID_IAudioRenderClient_, 16) ? K_RENDER : iid && !memcmp(iid, IID_IAudioClock_, 16) ? K_CLOCK : -1;
    if (kind < 0) { au_log_iid("IAudioClient::GetService", iid); c->rax = AU_E_NOINTERFACE; return; }
    uint64_t v = au_new(kind, s);
    au_put64(c->r8, v);
    c->rax = v ? AU_S_OK : AU_E_OUTOFMEMORY;
}
static void cl_IsOffloadCapable(CPU *c) { c->rax = au_put32(c->r8, 0) ? AU_S_OK : AU_E_POINTER; }

/* ---- IAudioRenderClient ---- */
static void rc_GetBuffer(CPU *c) {                               /* NumFramesRequested, ppData */
    au_obj *o = au_get(c->rcx, K_RENDER);
    au_stream *s = o ? o->s : NULL;
    uint32_t n = (uint32_t)c->rdx;
    if (!s) { c->rax = AU_E_INVALIDARG; return; }
    if (!au_put64(c->r8, 0)) { c->rax = AU_E_POINTER; return; }
    if (s->granted) { c->rax = AUDCLNT_E_OUT_OF_ORDER; return; }
    if (n > s->frames - au_padding(s)) { c->rax = AUDCLNT_E_BUFFER_TOO_LARGE; return; }
    if (!n) { c->rax = AU_S_OK; return; }
    s->granted = n;
    au_put64(c->r8, s->scratch);
    c->rax = AU_S_OK;
}
static float au_sample(const uint8_t *p, int kind) {
    switch (kind) {
    case AU_PCM16: { int16_t v; memcpy(&v, p, 2); return (float)v * (1.0f / 32768.0f); }
    case AU_PCM24: { int32_t v = (int32_t)((uint32_t)p[0] << 8 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 24); return (float)v * (1.0f / 2147483648.0f); }
    case AU_PCM32: { int32_t v; memcpy(&v, p, 4); return (float)v * (1.0f / 2147483648.0f); }
    default: { float v; memcpy(&v, p, 4); return v; }
    }
}
static void rc_ReleaseBuffer(CPU *c) {                           /* NumFramesWritten, dwFlags */
    au_obj *o = au_get(c->rcx, K_RENDER);
    au_stream *s = o ? o->s : NULL;
    uint32_t n = (uint32_t)c->rdx, flags = (uint32_t)c->r8;
    if (!s) { c->rax = AU_E_INVALIDARG; return; }
    if (n > s->granted) { c->rax = s->granted ? AUDCLNT_E_INVALID_SIZE : (n ? AUDCLNT_E_OUT_OF_ORDER : AU_S_OK); s->granted = 0; return; }
    s->granted = 0;
    const uint8_t *src = (const uint8_t *)void_guest64_mapped(s->scratch, (uint64_t)n * s->block);
    uint64_t w = __atomic_load_n(&s->w, __ATOMIC_RELAXED);
    uint32_t sz = s->block / s->ch;
    for (uint32_t i = 0; i < n; i++) {
        float l = 0, r = 0;
        if (src && !(flags & AUDCLNT_BUFFERFLAGS_SILENT)) {
            const uint8_t *f = src + (uint64_t)i * s->block;
            if (s->ch == 1) l = r = au_sample(f, s->kind);
            else {
                l = au_sample(f, s->kind); r = au_sample(f + sz, s->kind);
                /* more channels in the WAVEFORMATEXTENSIBLE order FL FR FC LFE BL BR SL SR: fold them down */
                if (s->ch >= 3) { float m = 0.7071f * au_sample(f + 2 * sz, s->kind); l += m; r += m; }
                if (s->ch >= 6) { l += 0.7071f * au_sample(f + 4 * sz, s->kind); r += 0.7071f * au_sample(f + 5 * sz, s->kind); }
                if (s->ch >= 8) { l += 0.7071f * au_sample(f + 6 * sz, s->kind); r += 0.7071f * au_sample(f + 7 * sz, s->kind); }
            }
        }
        uint32_t at = (uint32_t)((w + i) % s->frames);
        s->ring[2 * at] = l; s->ring[2 * at + 1] = r;
    }
    __atomic_store_n(&s->w, w + n, __ATOMIC_RELEASE);
    c->rax = AU_S_OK;
}

/* ---- IAudioClock: positions in frames ---- */
static void ck_GetFrequency(CPU *c) { au_obj *o = au_get(c->rcx, K_CLOCK); c->rax = o && au_put64(c->rdx, o->s->rate) ? AU_S_OK : AU_E_POINTER; }
static void ck_GetPosition(CPU *c) {                             /* pu64Position, pu64QPCPosition (100 ns) */
    au_obj *o = au_get(c->rcx, K_CLOCK);
    if (!o || !au_put64(c->rdx, __atomic_load_n(&o->s->r, __ATOMIC_ACQUIRE))) { c->rax = AU_E_POINTER; return; }
    if (c->r8) au_put64(c->r8, now_ms() * 10000u);
    c->rax = AU_S_OK;
}
static void ck_GetCharacteristics(CPU *c) { c->rax = au_put32(c->rdx, 0) ? AU_S_OK : AU_E_POINTER; }

static uint64_t au_vtable(int kind) {
    if (g_au_vt[kind]) return g_au_vt[kind];
    static const void_shim64_fn enm[] = { u_QueryInterface, u_AddRef, u_Release, en_EnumAudioEndpoints, en_GetDefaultAudioEndpoint, en_GetDevice, u_Ok, u_Ok };
    static const void_shim64_fn col[] = { u_QueryInterface, u_AddRef, u_Release, co_GetCount, co_Item };
    static const void_shim64_fn dev[] = { u_QueryInterface, u_AddRef, u_Release, dv_Activate, dv_OpenPropertyStore, dv_GetId, dv_GetState };
    static const void_shim64_fn ps[] = { u_QueryInterface, u_AddRef, u_Release, ps_GetCount, u_NotImpl, ps_GetValue, u_NotImpl, u_NotImpl };
    static const void_shim64_fn cli[] = { u_QueryInterface, u_AddRef, u_Release, cl_Initialize, cl_GetBufferSize, cl_GetStreamLatency,
                                          cl_GetCurrentPadding, cl_IsFormatSupported, cl_GetMixFormat, cl_GetDevicePeriod, cl_Start, cl_Stop,
                                          cl_Reset, cl_SetEventHandle, cl_GetService, cl_IsOffloadCapable, u_Ok, u_NotImpl };
    static const void_shim64_fn ren[] = { u_QueryInterface, u_AddRef, u_Release, rc_GetBuffer, rc_ReleaseBuffer };
    static const void_shim64_fn clk[] = { u_QueryInterface, u_AddRef, u_Release, ck_GetFrequency, ck_GetPosition, ck_GetCharacteristics };
    static const struct { const char *tag; const void_shim64_fn *fns; int n; } t[K_NKINDS] = {
        { "IMMDeviceEnumerator", enm, 8 }, { "IMMDeviceCollection", col, 5 }, { "IMMDevice", dev, 7 }, { "IPropertyStore", ps, 8 },
        { "IAudioClient", cli, 18 }, { "IAudioRenderClient", ren, 5 }, { "IAudioClock", clk, 6 },
    };
    uint64_t vt = void_heap64_alloc(8ull * (uint64_t)t[kind].n, 1);
    uint64_t *v = vt ? (uint64_t *)void_guest64_mapped(vt, 8ull * (uint64_t)t[kind].n) : NULL;
    if (!v) return 0;
    for (int i = 0; i < t[kind].n; i++) {
        char *name = (char *)malloc(48);
        if (!name) return 0;
        snprintf(name, 48, "%s.%d", t[kind].tag, i);
        void_shim64_register("hostcom", name, t[kind].fns[i]);
        v[i] = void_hle64_dynamic("hostcom", name);
    }
    return g_au_vt[kind] = vt;
}

uint64_t void_audio64_enumerator(void) { return au_new(K_ENUM, NULL); }
int void_audio64_is_enumerator(const uint8_t *clsid) { return clsid && !memcmp(clsid, CLSID_MMDeviceEnumerator_, 16); }

/* ---- winmm waveOut: a queue of the guest's WAVEHDRs played in order ----
 * A video library plays its sound this way: it prepares headers, writes them and polls their WHDR_DONE flag (or
 * waits for an event). The device callback reads the guest's buffers directly, converts them and marks each header
 * done when it is used up. WAVEHDR (64-bit): lpData +0, dwBufferLength +8, dwFlags +24. */
#define WHDR_DONE_ 0x1u
#define WHDR_PREPARED_ 0x2u
#define WHDR_INQUEUE_ 0x10u
#define WO_QUEUE 64
#define WO_MAX 8
#define WO_HANDLE 0xA0D20000u
typedef struct {
    int used, kind, paused;
    uint32_t rate, ch, block;
    uint64_t event;                 /* CALLBACK_EVENT */
    float gain_l, gain_r;
    char lock;
    uint64_t q[WO_QUEUE];
    uint32_t head, tail, off;       /* queued headers [head, tail), bytes of q[head] already played */
    au_dev *dev;
} au_wo;
static au_wo g_wo[WO_MAX];
static void wo_lock(au_wo *w) { while (__atomic_test_and_set(&w->lock, __ATOMIC_ACQUIRE)) { } }
static void wo_unlock(au_wo *w) { __atomic_clear(&w->lock, __ATOMIC_RELEASE); }
static au_wo *wo_get(uint64_t h) {
    uint64_t i = h - WO_HANDLE;
    return i < WO_MAX && g_wo[i].used ? &g_wo[i] : NULL;
}
static void wo_done(uint64_t hdr) {                              /* host thread or guest: flags only */
    uint32_t *f = (uint32_t *)void_guest64_mapped(hdr + 24, 4);
    if (f) __atomic_store_n(f, (__atomic_load_n(f, __ATOMIC_RELAXED) & ~WHDR_INQUEUE_) | WHDR_DONE_, __ATOMIC_RELEASE);
}
static void wo_pull(void *user, float *out, uint32_t n) {
    au_wo *w = (au_wo *)user;
    uint32_t got = 0;
    int finished = 0;
    wo_lock(w);
    while (!w->paused && got < n && w->head != w->tail) {
        uint64_t hdr = w->q[w->head % WO_QUEUE];
        const uint64_t *h = (const uint64_t *)void_guest64_mapped(hdr, 16);
        uint64_t data = h ? h[0] : 0;
        uint32_t len = h ? (uint32_t)h[1] : 0;
        const uint8_t *src = data && len ? (const uint8_t *)void_guest64_mapped(data, len) : NULL;
        uint32_t sz = w->block / w->ch;
        while (src && got < n && w->off + w->block <= len) {
            const uint8_t *f = src + w->off;
            float l = au_sample(f, w->kind), r = w->ch > 1 ? au_sample(f + sz, w->kind) : l;
            if (out) { out[2 * got] = l * w->gain_l; out[2 * got + 1] = r * w->gain_r; }
            got++; w->off += w->block;
        }
        if (!src || w->off + w->block > len) { wo_done(hdr); w->head++; w->off = 0; finished = 1; }
    }
    wo_unlock(w);
    if (out && got < n) memset(out + 2 * got, 0, 8ull * (n - got));
    if (finished && w->event) void_files64_set_event_async(w->event);
}
static void wo_Open(CPU *c) {                                    /* phwo, uDeviceID, pwfx, dwCallback, dwInstance, fdwOpen */
    uint32_t flags = (uint32_t)au_arg(c, 5), rate, ch, block;
    int kind = au_parse_format(c->r8, &rate, &ch, &block);
    if (!kind || ch > 2 || kind == AU_PCM24) { c->rax = 32; return; }        /* WAVERR_BADFORMAT */
    if (flags & 1) { c->rax = 0; return; }                                     /* WAVE_FORMAT_QUERY */
    if (!void_guest64_mapped(c->rcx, 8)) { c->rax = 11; return; }             /* MMSYSERR_INVALPARAM */
    for (int i = 0; i < WO_MAX; i++) {
        au_wo *w = &g_wo[i];
        if (w->used) continue;
        memset(w, 0, sizeof *w);
        w->used = 1; w->kind = kind; w->rate = rate; w->ch = ch; w->block = block; w->gain_l = w->gain_r = 1.0f;
        uint32_t how = flags & 0x70000u;
        if (how == 0x50000u) w->event = c->r9;                                /* CALLBACK_EVENT */
        else if (how) AU_LOG("[audio] waveOutOpen: callback kind %#x not delivered; the caller must poll", how);
        if (!(w->dev = au_dev_open(rate, wo_pull, w))) { w->used = 0; c->rax = 1; return; }   /* MMSYSERR_ERROR */
        au_dev_start(w->dev);
        AU_LOG("[audio] waveOutOpen: %u Hz, %u channels, kind %d", rate, ch, kind);
        au_put64(c->rcx, WO_HANDLE + (uint64_t)i);
        if (w->event) void_files64_set_event_async(w->event);              /* WOM_OPEN */
        c->rax = 0;
        return;
    }
    c->rax = 4;                                                                /* MMSYSERR_ALLOCATED */
}
static void wo_Close(CPU *c) {
    au_wo *w = wo_get(c->rcx);
    if (!w) { c->rax = 5; return; }                                            /* MMSYSERR_INVALHANDLE */
    if (w->head != w->tail) { c->rax = 33; return; }                           /* WAVERR_STILLPLAYING */
    au_dev_close(w->dev);
    if (w->event) void_files64_set_event_async(w->event);                    /* WOM_CLOSE */
    memset(w, 0, sizeof *w);
    c->rax = 0;
}
static void wo_PrepareHeader(CPU *c) {
    uint32_t *f = (uint32_t *)void_guest64_mapped(c->rdx + 24, 4);
    if (!wo_get(c->rcx)) { c->rax = 5; return; }
    if (!f) { c->rax = 11; return; }
    *f |= WHDR_PREPARED_;
    c->rax = 0;
}
static void wo_UnprepareHeader(CPU *c) {
    uint32_t *f = (uint32_t *)void_guest64_mapped(c->rdx + 24, 4);
    if (!wo_get(c->rcx)) { c->rax = 5; return; }
    if (!f) { c->rax = 11; return; }
    if (__atomic_load_n(f, __ATOMIC_ACQUIRE) & WHDR_INQUEUE_) { c->rax = 33; return; }
    *f &= ~WHDR_PREPARED_;
    c->rax = 0;
}
static void wo_Write(CPU *c) {                                   /* hwo, pwh, cbwh */
    au_wo *w = wo_get(c->rcx);
    uint32_t *f = (uint32_t *)void_guest64_mapped(c->rdx + 24, 4);
    if (!w) { c->rax = 5; return; }
    if (!f) { c->rax = 11; return; }
    if (!(*f & WHDR_PREPARED_)) { c->rax = 34; return; }                       /* WAVERR_UNPREPARED */
    wo_lock(w);
    if (w->tail - w->head >= WO_QUEUE) { wo_unlock(w); c->rax = 7; return; }   /* MMSYSERR_NOMEM */
    __atomic_store_n(f, (*f & ~WHDR_DONE_) | WHDR_INQUEUE_, __ATOMIC_RELEASE);
    w->q[w->tail % WO_QUEUE] = c->rdx;
    w->tail++;
    wo_unlock(w);
    c->rax = 0;
}
static void wo_Reset(CPU *c) {                                   /* every queued header comes back done */
    au_wo *w = wo_get(c->rcx);
    if (!w) { c->rax = 5; return; }
    wo_lock(w);
    for (; w->head != w->tail; w->head++) wo_done(w->q[w->head % WO_QUEUE]);
    w->off = 0;
    wo_unlock(w);
    if (w->event) void_files64_set_event_async(w->event);
    c->rax = 0;
}
static void wo_Pause(CPU *c) { au_wo *w = wo_get(c->rcx); if (w) w->paused = 1; c->rax = w ? 0 : 5; }
static void wo_Restart(CPU *c) { au_wo *w = wo_get(c->rcx); if (w) w->paused = 0; c->rax = w ? 0 : 5; }
static void wo_SetVolume(CPU *c) {                               /* low word left, high word right */
    au_wo *w = wo_get(c->rcx);
    uint32_t v = (uint32_t)c->rdx;
    if (w) { w->gain_l = (float)(v & 0xFFFF) / 65535.0f; w->gain_r = (float)(v >> 16) / 65535.0f; }
    c->rax = w ? 0 : 5;
}

/* ---- winmm, msacm32 ---- */
static void au_timeGetTime(CPU *c) { c->rax = (uint32_t)now_ms(); }
static void au_timePeriod(CPU *c) { c->rax = 0; }        /* TIMERR_NOERROR: timers are as fine as they get */
static void au_acm_fail(CPU *c) { c->rax = 512; }               /* ACMERR_NOTPOSSIBLE: no codecs; the library decodes itself */

void void_audio64_register(void) {
    if (!g_au_ready) { hm_init(&g_au_m); __atomic_store_n(&g_au_ready, 1, __ATOMIC_RELEASE); }
    static const struct { const char *dll, *name; void_shim64_fn fn; } t[] = {
        {"winmm.dll", "timeGetTime", au_timeGetTime},
        {"winmm.dll", "timeBeginPeriod", au_timePeriod}, {"winmm.dll", "timeEndPeriod", au_timePeriod},
        {"winmm.dll", "waveOutOpen", wo_Open}, {"winmm.dll", "waveOutClose", wo_Close},
        {"winmm.dll", "waveOutPrepareHeader", wo_PrepareHeader}, {"winmm.dll", "waveOutUnprepareHeader", wo_UnprepareHeader},
        {"winmm.dll", "waveOutWrite", wo_Write}, {"winmm.dll", "waveOutReset", wo_Reset},
        {"winmm.dll", "waveOutPause", wo_Pause}, {"winmm.dll", "waveOutRestart", wo_Restart},
        {"winmm.dll", "waveOutSetVolume", wo_SetVolume},
        {"msacm32.dll", "acmStreamOpen", au_acm_fail}, {"msacm32.dll", "acmStreamSize", au_acm_fail},
        {"msacm32.dll", "acmStreamConvert", au_acm_fail}, {"msacm32.dll", "acmStreamPrepareHeader", au_acm_fail},
        {"msacm32.dll", "acmStreamUnprepareHeader", au_acm_fail}, {"msacm32.dll", "acmFormatSuggest", au_acm_fail},
    };
    for (size_t i = 0; i < sizeof t / sizeof *t; i++) void_shim64_register(t[i].dll, t[i].name, t[i].fn);
}
