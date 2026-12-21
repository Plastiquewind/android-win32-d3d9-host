/* XAudio2 2.2: class registration, voice graph, buffer callbacks, loops, matrices and the mixed output level. */
#define PORT_XAUDIO2 1
#define VOID_XAUDIO2_NO_THREAD 1
#include "../host/xaudio2.c"
#include <assert.h>

void void_process_exit(uint32_t code, int detach) { (void)detach; _exit((int)code); }
void void_audio_add_input(void (*input)(float *mix, uint32_t frames)) { (void)input; }

static uint32_t guid(const uint8_t bytes[16]) { uint32_t g = void_galloc(16); memcpy(GPTR(g), bytes, 16); return g; }
static uint32_t call(uint32_t object, unsigned slot, int nargs, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4,
                     uint32_t a5, uint32_t a6, uint32_t a7)
{
    uint32_t args[8] = {object, a1, a2, a3, a4, a5, a6, a7}, before = g_esp;
    uint32_t result = void_call_guest(MEM32(MEM32(object) + 4u * slot), nargs, args, 1);
    assert(before == g_esp);
    return result;
}
#define C(o, slot, n, ...) call(o, slot, n, __VA_ARGS__)

/* A voice callback object: counts each event and records the last context. Each method pops its return address
 * and its arguments (this included), as a stdcall guest function does. */
static unsigned pass_starts, pass_ends, stream_ends, buffer_starts, buffer_ends, loop_ends;
static uint32_t last_context, last_bytes_required;
static uint32_t destroy_on_stream_end;
static void cb_pass_start(void) { ++pass_starts; last_bytes_required = ARG(1); g_esp += 12; }
static void cb_pass_end(void) { ++pass_ends; g_esp += 8; }
static void cb_stream_end(void)
{
    ++stream_ends; g_esp += 8;
    if (destroy_on_stream_end) { uint32_t v = destroy_on_stream_end; destroy_on_stream_end = 0; C(v, 16, 1, 0, 0, 0, 0, 0, 0, 0); }
}
static void cb_buffer_start(void) { ++buffer_starts; last_context = ARG(1); g_esp += 12; }
static void cb_buffer_end(void) { ++buffer_ends; last_context = ARG(1); g_esp += 12; }
static void cb_loop_end(void) { ++loop_ends; g_esp += 12; }
static void cb_error(void) { assert(0); }
static unsigned engine_starts, engine_ends;
static void ecb_start(void) { ++engine_starts; g_esp += 8; }
static void ecb_end(void) { ++engine_ends; g_esp += 8; }
static void ecb_error(void) { assert(0); }

static uint32_t object(const void_fn *methods, int count)
{
    uint32_t vt = void_galloc(4u * (uint32_t)count), o = void_galloc(4);
    for (int i = 0; i < count; ++i) MEM32(vt + 4u * (uint32_t)i) = void_thunk(methods[i], "test-callback");
    MEM32(o) = vt;
    return o;
}
static uint32_t float_bits(float f) { return as_bits(f); }
static void reset(void) { pass_starts = pass_ends = stream_ends = buffer_starts = buffer_ends = loop_ends = 0; last_context = 0; }
static void pass(float *out) { memset(out, 0, sizeof(float) * XA_QUANTUM * 2); run_pass(out); }

int main(void)
{
    assert(void_guest_reserve()); void_threads_init(); void_dispatch_init(); void_machine_enter();
    uint32_t clsid = guid(CLSID_XAudio2_22), iid = guid(IID_IXAudio2), out = void_galloc(4), hr = 0;
    static const uint8_t other[16] = {1};
    assert(!void_xaudio2_create(guid(other), iid, out, &hr));
    assert(void_xaudio2_create(clsid, iid, out, &hr) && hr == S_OK_);
    uint32_t xa = MEM32(out);
    assert(C(xa, 5, 3, 0, 0, 0, 0, 0, 0, 0) == S_OK_);                                  /* Initialize */
    uint32_t count = void_galloc(4);
    assert(C(xa, 3, 2, count, 0, 0, 0, 0, 0, 0) == S_OK_ && MEM32(count) == 1);       /* GetDeviceCount */
    uint32_t details = void_galloc(1068);
    assert(C(xa, 4, 3, 0, details, 0, 0, 0, 0, 0) == S_OK_);
    assert(MEM16(details + 1028) == 0xFFFE && MEM16(details + 1030) == 2 && MEM32(details + 1032) == XA_RATE);
    assert(MEM32(details + 1048) == 3);                                                 /* dwChannelMask */

    static const void_fn engine_cb[] = {ecb_start, ecb_end, ecb_error};
    assert(C(xa, 6, 2, object(engine_cb, 3), 0, 0, 0, 0, 0, 0) == S_OK_);

    /* No mastering voice yet: sources and submixes are refused. */
    uint32_t wf = void_galloc(18);
    MEM16(wf) = 1; MEM16(wf + 2) = 1; MEM32(wf + 4) = XA_RATE; MEM32(wf + 8) = XA_RATE * 2; MEM16(wf + 12) = 2; MEM16(wf + 14) = 16; MEM16(wf + 16) = 0;
    uint32_t source_out = void_galloc(4);
    assert(C(xa, 8, 8, source_out, wf, 0, float_bits(2.0f), 0, 0, 0) == XA_E_INVALID_CALL);
    uint32_t master_out = void_galloc(4);
    assert(C(xa, 10, 7, master_out, 0, 0, 0, 0, 0, 0) == S_OK_);
    uint32_t master = MEM32(master_out), vd = void_galloc(12);
    C(master, 0, 2, vd, 0, 0, 0, 0, 0, 0);
    assert(MEM32(vd + 4) == 2 && MEM32(vd + 8) == XA_RATE);
    assert(C(xa, 10, 7, master_out, 0, 0, 0, 0, 0, 0) == XA_E_INVALID_CALL);          /* only one */

    static const void_fn voice_cb[] = {cb_pass_start, cb_pass_end, cb_stream_end, cb_buffer_start, cb_buffer_end, cb_loop_end, cb_error};
    uint32_t cb = object(voice_cb, 7);
    assert(C(xa, 8, 8, source_out, wf, 0, float_bits(2.0f), cb, 0, 0) == S_OK_);
    uint32_t source = MEM32(source_out);

    /* 960 frames of 0.5, end of stream: two passes of output, then the buffer and stream end. */
    uint32_t pcm = void_galloc(2 * 960);
    for (uint32_t i = 0; i < 960; ++i) MEM16(pcm + 2 * i) = 16384;
    uint32_t buffer = void_galloc(36);
    memset(GPTR(buffer), 0, 36);
    MEM32(buffer) = XA_END_OF_STREAM; MEM32(buffer + 4) = 2 * 960; MEM32(buffer + 8) = pcm; MEM32(buffer + 32) = 0x1234;
    assert(C(source, 19, 3, buffer, 0, 0, 0, 0, 0, 0) == S_OK_);
    uint32_t state = void_galloc(16);
    C(source, 23, 2, state, 0, 0, 0, 0, 0, 0);
    assert(MEM32(state) == 0x1234 && MEM32(state + 4) == 1 && MEM32(state + 8) == 0);
    float mix[XA_QUANTUM * 2];
    reset();
    pass(mix);
    assert(engine_starts == 1 && engine_ends == 1);
    assert(pass_starts == 0 && buffer_starts == 0);                                     /* not started */
    assert(mix[0] == 0.0f);
    assert(C(source, 17, 3, 0, 0, 0, 0, 0, 0, 0) == S_OK_);                            /* Start */
    pass(mix);
    assert(pass_starts == 1 && pass_ends == 1 && buffer_starts == 1 && last_context == 0x1234);
    assert(fabsf(mix[0] - 0.5f) < 1e-4f && fabsf(mix[1] - 0.5f) < 1e-4f && fabsf(mix[2 * XA_QUANTUM - 1] - 0.5f) < 1e-4f);
    pass(mix);
    assert(buffer_ends == 1 && stream_ends == 1 && last_context == 0x1234);
    assert(fabsf(mix[2 * (XA_QUANTUM - 3)] - 0.5f) < 1e-4f);
    C(source, 23, 2, state, 0, 0, 0, 0, 0, 0);
    assert(MEM32(state) == 0 && MEM32(state + 4) == 0 && MEM32(state + 8) == 960);
    pass(mix);
    assert(mix[0] == 0.0f && buffer_ends == 1);
    assert(last_bytes_required > 0);                                                    /* starving */

    /* Loops: 100 frames played three times (LoopCount 2), each loop reported. */
    reset();
    MEM32(buffer) = 0; MEM32(buffer + 4) = 200; MEM32(buffer + 28) = 2; MEM32(buffer + 32) = 0x77;
    assert(C(source, 19, 3, buffer, 0, 0, 0, 0, 0, 0) == S_OK_);
    pass(mix);
    assert(loop_ends == 2 && buffer_ends == 1 && last_context == 0x77);
    C(source, 23, 2, state, 0, 0, 0, 0, 0, 0);
    assert(MEM32(state + 8) == 960 + 300);
    MEM32(buffer + 28) = 0;

    /* Volume and an output matrix: left only at 0.5 * 0.5. */
    assert(C(source, 10, 3, float_bits(0.5f), 0, 0, 0, 0, 0, 0) == S_OK_);
    uint32_t matrix = void_galloc(8);
    MEM32(matrix) = float_bits(1.0f); MEM32(matrix + 4) = float_bits(0.0f);
    assert(C(source, 14, 6, master, 1, 2, matrix, 0, 0, 0) == S_OK_);
    assert(C(source, 14, 6, master, 2, 2, matrix, 0, 0, 0) == E_INVALIDARG_);
    MEM32(buffer + 4) = 2 * 960;
    assert(C(source, 19, 3, buffer, 0, 0, 0, 0, 0, 0) == S_OK_);
    pass(mix);
    assert(fabsf(mix[0] - 0.25f) < 1e-4f && fabsf(mix[1]) < 1e-6f);

    /* A stereo submix at stage 1 between source and master, with its own volume. */
    uint32_t submix_out = void_galloc(4), sends = void_galloc(8), list = void_galloc(4);
    assert(C(xa, 9, 8, submix_out, 2, 44100, 0, 1, 0, 0) == S_OK_);
    uint32_t submix = MEM32(submix_out);
    assert(C(submix, 10, 3, float_bits(0.5f), 0, 0, 0, 0, 0, 0) == S_OK_);
    MEM32(sends) = 1; MEM32(sends + 4) = list; MEM32(list) = submix;
    assert(C(source, 1, 2, sends, 0, 0, 0, 0, 0, 0) == S_OK_);                         /* SetOutputVoices */
    pass(mix);
    assert(fabsf(mix[0] - 0.125f) < 1e-4f && fabsf(mix[1] - 0.125f) < 1e-4f);          /* default mono->stereo */

    /* Flush reports the dropped buffers in the next pass; a voice may destroy itself from its callback. */
    reset();
    C(source, 18, 3, 0, 0, 0, 0, 0, 0, 0);                                              /* Stop */
    MEM32(buffer + 32) = 0x99;
    assert(C(source, 19, 3, buffer, 0, 0, 0, 0, 0, 0) == S_OK_);
    assert(C(source, 20, 1, 0, 0, 0, 0, 0, 0, 0) == S_OK_);
    C(source, 23, 2, state, 0, 0, 0, 0, 0, 0);
    assert(MEM32(state + 4) == 0);
    pass(mix);
    assert(buffer_ends >= 1 && last_context == 0x99);
    MEM32(buffer) = XA_END_OF_STREAM; MEM32(buffer + 4) = 2 * 10;
    assert(C(source, 19, 3, buffer, 0, 0, 0, 0, 0, 0) == S_OK_);
    C(source, 17, 3, 0, 0, 0, 0, 0, 0, 0);
    destroy_on_stream_end = source;
    pass(mix);
    assert(!destroy_on_stream_end && graveyard == NULL);
    pass(mix);

    /* The last Release frees the engine and its voices. */
    assert(C(xa, 2, 1, 0, 0, 0, 0, 0, 0, 0) == 0);
    assert(engines == NULL);
    printf("test_xaudio2: ok\n");
    return 0;
}
