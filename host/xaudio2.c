/* XAudio2 2.2 (the August 2008 DirectX SDK's runtime, xaudio2_2.dll) on the host's software mixer.
 *
 * A game that sets PORT_XAUDIO2 in port_game.h gets the class from CoCreateInstance (system.c); without it the
 * class stays unregistered, as before. The engine runs XAudio2's own model: an engine thread processes 10 ms
 * passes. Each pass calls the engine callbacks, then for every source voice OnVoiceProcessingPassStart, reads and
 * resamples its queued buffers (OnBufferStart, OnLoopEnd, OnBufferEnd, OnStreamEnd as they happen) and sends the
 * result through its output matrices into submix voices (by processing stage) and the mastering voice. The
 * mastering voice's stereo output goes through a short ring into the DirectSound mixer's output (dsound.c), so
 * both APIs share the one device.
 *
 * Voice state is guarded by the host lock: the methods run under it (thunk gates) and so does the pass, which drops
 * it only while guest callbacks run (void_call_guest). DestroyVoice and the engine's last Release called on another
 * thread during such a callback wait for the pass to end, as XAudio2 does. Operation sets apply at once. Effects
 * are accepted and bypassed; filters are stored and not applied. Formats: PCM (8, 16, 24, 32 bits) and IEEE float,
 * plain or WAVE_FORMAT_EXTENSIBLE; other formats play silence at the right pace. */
#define _GNU_SOURCE
#include "com.h"
#include <math.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

#ifndef PORT_XAUDIO2
#define PORT_XAUDIO2 0
#endif

#define XA_RATE 48000u
#define XA_QUANTUM 480u                    /* 10 ms at XA_RATE */
#define XA_MAX_CHANNELS 8u
#define XA_MAX_QUEUED 64u
#define XA_MAX_SENDS 8u
#define XA_MAX_EFFECTS 16u
#define XA_LOOP_INFINITE 255u
#define XA_END_OF_STREAM 0x40u
#define XA_E_INVALID_CALL 0x88960001u
#define RING_FRAMES 4096u
#define RING_TARGET (2u * XA_QUANTUM)

/* CLSID_XAudio2 of version 2.2 {B802058A-464A-42DB-BC10-B650D6F2586A}. */
static const uint8_t CLSID_XAudio2_22[16] = {0x8A,0x05,0x02,0xB8,0x4A,0x46,0xDB,0x42,0xBC,0x10,0xB6,0x50,0xD6,0xF2,0x58,0x6A};
/* IID_IXAudio2 of versions 2.0 to 2.7 {8BCF1F58-9FE7-4583-8AC6-E2ADC465C8BB}. */
static const uint8_t IID_IXAudio2[16] = {0x58,0x1F,0xCF,0x8B,0xE7,0x9F,0x83,0x45,0x8A,0xC6,0xE2,0xAD,0xC4,0x65,0xC8,0xBB};
static const uint8_t IID_IUnknown_[16] = {0,0,0,0,0,0,0,0,0xC0,0,0,0,0,0,0,0x46};

enum { KIND_SOURCE, KIND_SUBMIX, KIND_MASTER };
/* IXAudio2VoiceCallback slots (no IUnknown): 0 pass start, 1 pass end, 2 stream end, 3 buffer start, 4 buffer end,
 * 5 loop end, 6 voice error. */
enum { EV_STREAM_END = 2, EV_BUFFER_START = 3, EV_BUFFER_END = 4, EV_LOOP_END = 5 };

typedef struct xa_engine xa_engine;
typedef struct xa_voice xa_voice;

typedef struct {
    uint32_t flags, bytes, data, play_begin, play_length, loop_begin, loop_length, loop_count, context;
    uint32_t pos, end, loop_end, loops_left;
    int started;
} xa_buffer;

typedef struct {
    xa_voice *voice;
    int has_matrix;
    float matrix[XA_MAX_CHANNELS * XA_MAX_CHANNELS];   /* [dest channel * source channels + source channel] */
} xa_send;

struct xa_voice {
    void_com_object com;
    xa_engine *engine;
    int kind, dead;
    uint32_t flags, channels, rate, stage;
    float volume, channel_volume[XA_MAX_CHANNELS];
    uint32_t filter[3];
    uint32_t effect_count, effect_enabled;
    int default_sends;
    uint32_t send_count;
    xa_send sends[XA_MAX_SENDS];
    float accumulator[XA_QUANTUM * XA_MAX_CHANNELS];
    /* Source voices. */
    uint32_t callback;
    uint32_t format, bits, block, source_channels;
    float max_ratio, ratio;
    int playing;
    xa_buffer queue[XA_MAX_QUEUED];
    uint32_t queued;
    uint32_t flushed[XA_MAX_QUEUED], flushed_count;   /* contexts whose OnBufferEnd the next pass reports */
    uint64_t samples_played;
    double frac;
    float s0[XA_MAX_CHANNELS], s1[XA_MAX_CHANNELS];
    int primed, drained;
    xa_voice *next;
};

struct xa_engine {
    void_com_object com;
    int started, dead;
    uint32_t callbacks[16], callback_count;
    xa_voice *voices;
    xa_voice *master;
    xa_engine *next;
};

static void_com_class engine_class, source_class, submix_class, master_class;
static xa_engine *engines;
static xa_voice *graveyard;             /* voices destroyed while a pass held pointers to them */
static int pass_active;
static uint64_t pass_generation;
static pthread_t engine_thread;
static int engine_thread_started;
static pthread_mutex_t idle_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t idle_cond = PTHREAD_COND_INITIALIZER;

/* The ring from the engine thread to the mixer: stereo float frames. */
static float ring[RING_FRAMES * 2];
static uint32_t ring_read, ring_write;   /* frame counters; the difference is the fill */
static pthread_mutex_t ring_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t ring_cond = PTHREAD_COND_INITIALIZER;
static uint64_t underruns;

static float as_float(uint32_t bits) { float value; memcpy(&value, &bits, 4); return value; }
static uint32_t as_bits(float value) { uint32_t bits; memcpy(&bits, &value, 4); return bits; }

/* ------------------------------------------------------------ output */
extern void void_audio_add_input(void (*input)(float *mix, uint32_t frames));

static void mixer_input(float *mix, uint32_t frames)
{
    pthread_mutex_lock(&ring_lock);
    uint32_t fill = ring_write - ring_read, take = fill < frames ? fill : frames;
    for (uint32_t i = 0; i < take; ++i) {
        uint32_t at = (ring_read + i) % RING_FRAMES;
        mix[2 * i] += ring[2 * at];
        mix[2 * i + 1] += ring[2 * at + 1];
    }
    ring_read += take;
    if (take < frames && engines) ++underruns;
    pthread_cond_signal(&ring_cond);
    pthread_mutex_unlock(&ring_lock);
}

/* -------------------------------------------------------------- formats */
static float sample(const xa_voice *v, uint32_t data, uint32_t frame, uint32_t channel)
{
    uint32_t at = data + frame * v->block + channel * (v->bits / 8);
    if (v->format == 3) return as_float(MEM32(at));
    switch (v->bits) {
    case 8: return ((float)MEM8(at) - 128.0f) / 128.0f;
    case 16: return (float)(int16_t)MEM16(at) / 32768.0f;
    case 24: return (float)((int32_t)((uint32_t)MEM8(at) << 8 | (uint32_t)MEM8(at + 1) << 16 | (uint32_t)MEM8(at + 2) << 24) >> 8) / 8388608.0f;
    case 32: return (float)(int32_t)MEM32(at) / 2147483648.0f;
    default: return 0.0f;
    }
}

/* XAudio2's default matrix from `in` to `out` channels (speaker order FL FR FC LFE BL BR SL SR). */
static void default_matrix(float *m, uint32_t in, uint32_t out)
{
    memset(m, 0, sizeof(float) * in * out);
    if (in == out) { for (uint32_t c = 0; c < in; ++c) m[c * in + c] = 1.0f; return; }
    if (in == 1) { for (uint32_t d = 0; d < out && d < 2; ++d) m[d] = 1.0f; return; }
    if (out == 1) { for (uint32_t s = 0; s < in; ++s) m[s] = 1.0f / (float)in; return; }
    if (out == 2) {
        static const float left[8] = {1, 0, 0.7071f, 0, 0.7071f, 0, 0.7071f, 0};
        static const float right[8] = {0, 1, 0.7071f, 0, 0, 0.7071f, 0, 0.7071f};
        for (uint32_t s = 0; s < in && s < 8; ++s) { m[s] = left[s]; m[in + s] = right[s]; }
        return;
    }
    for (uint32_t c = 0; c < in && c < out; ++c) m[c * in + c] = 1.0f;
}

/* -------------------------------------------------------------- callbacks */
static pthread_t pass_thread;
/* The thread running the current pass (the engine thread, or a test): its callbacks may destroy voices at once. */
static int on_engine_thread(void) { return pass_active && pthread_equal(pthread_self(), pass_thread); }

/* Call slot `slot` of a guest callback interface (no IUnknown; stdcall, `this` first). The host lock is dropped
 * for the call; the voice may be destroyed meanwhile (its dead flag is checked again by the caller). */
static void callback(uint32_t object, unsigned slot, int nargs, uint32_t a1, uint32_t a2)
{
    if (!object) return;
    uint32_t args[3] = {object, a1, a2};
    void_call_guest(MEM32(MEM32(object) + 4u * slot), nargs, args, 1);
}

static void voice_callback(xa_voice *v, unsigned slot, int nargs, uint32_t a1, uint32_t a2)
{
    if (!v->dead && v->callback) callback(v->callback, slot, nargs, a1, a2);
}

/* Wait, from a guest thread, until the engine thread's current pass ends (DestroyVoice, the last Release). */
static void wait_for_pass(void)
{
    if (!pass_active || on_engine_thread()) return;
    uint64_t generation = pass_generation;
    void_blocking_begin();
    pthread_mutex_lock(&idle_lock);
    while (__atomic_load_n(&pass_active, __ATOMIC_ACQUIRE) && __atomic_load_n(&pass_generation, __ATOMIC_ACQUIRE) == generation)
        pthread_cond_wait(&idle_cond, &idle_lock);
    pthread_mutex_unlock(&idle_lock);
    void_blocking_end();
}

/* ---------------------------------------------------------------- pass */
static int source_frame(xa_voice *v, float *out, uint32_t *events, uint32_t *event_count)
{
    while (v->queued) {
        xa_buffer *b = &v->queue[0];
        if (!b->started) {
            b->started = 1;
            b->pos = b->play_begin;
            if (*event_count < 64) { events[2 * *event_count] = EV_BUFFER_START; events[2 * *event_count + 1] = b->context; ++*event_count; }
        }
        if (b->pos < b->end) {
            for (uint32_t c = 0; c < v->channels; ++c)
                out[c] = v->format == 1 || v->format == 3 ? sample(v, b->data, b->pos, c) : 0.0f;
            ++b->pos;
            if (b->loops_left && b->pos >= b->loop_end) {
                if (*event_count < 64) { events[2 * *event_count] = EV_LOOP_END; events[2 * *event_count + 1] = b->context; ++*event_count; }
                b->pos = b->loop_begin;
                if (b->loops_left != XA_LOOP_INFINITE) --b->loops_left;
            }
            ++v->samples_played;
            return 1;
        }
        uint32_t context = b->context, end_of_stream = b->flags & XA_END_OF_STREAM;
        memmove(&v->queue[0], &v->queue[1], sizeof(xa_buffer) * --v->queued);
        if (*event_count < 63) {
            events[2 * *event_count] = EV_BUFFER_END; events[2 * *event_count + 1] = context; ++*event_count;
            if (end_of_stream) { events[2 * *event_count] = EV_STREAM_END; events[2 * *event_count + 1] = 0; ++*event_count; }
        }
    }
    return 0;
}

static uint32_t frames_queued(const xa_voice *v)
{
    uint64_t total = 0;
    for (uint32_t i = 0; i < v->queued; ++i) {
        const xa_buffer *b = &v->queue[i];
        uint32_t pos = b->started ? b->pos : b->play_begin;
        if (b->loops_left) return 0xFFFFFFFFu;
        total += b->end > pos ? b->end - pos : 0;
    }
    return total > 0xFFFFFFFFu ? 0xFFFFFFFFu : (uint32_t)total;
}

static void send_out(xa_voice *v, const float *input)
{
    for (uint32_t s = 0; s < v->send_count; ++s) {
        xa_voice *d = v->sends[s].voice;
        if (!d || d->dead) continue;
        float m[XA_MAX_CHANNELS * XA_MAX_CHANNELS];
        if (v->sends[s].has_matrix) memcpy(m, v->sends[s].matrix, sizeof(float) * v->channels * d->channels);
        else default_matrix(m, v->channels, d->channels);
        for (uint32_t f = 0; f < XA_QUANTUM; ++f)
            for (uint32_t o = 0; o < d->channels; ++o) {
                float sum = 0.0f;
                for (uint32_t i = 0; i < v->channels; ++i) sum += m[o * v->channels + i] * input[f * v->channels + i];
                d->accumulator[f * d->channels + o] += sum;
            }
    }
}

static void apply_volume(xa_voice *v, float *data)
{
    for (uint32_t f = 0; f < XA_QUANTUM; ++f)
        for (uint32_t c = 0; c < v->channels; ++c) data[f * v->channels + c] *= v->volume * v->channel_volume[c];
}

static void process_source(xa_voice *v)
{
    if (!v->playing || v->dead) return;
    double step = (double)v->ratio * v->rate / XA_RATE;
    if (v->callback) {
        uint64_t needed = (uint64_t)ceil(step * XA_QUANTUM) + 2, have = frames_queued(v);
        voice_callback(v, 0, 2, needed > have ? (uint32_t)((needed - have) * v->block) : 0, 0);
        if (v->dead || !v->playing) return;
    }
    uint32_t events[128], event_count = 0;
    float input[XA_QUANTUM * XA_MAX_CHANNELS];
    /* Linear interpolation between s0 and s1; when the queue runs dry, the last frame still plays once and the
     * voice then outputs silence until a buffer arrives (and primes it again). */
    if (!v->primed && source_frame(v, v->s0, events, &event_count)) {
        v->drained = !source_frame(v, v->s1, events, &event_count);
        if (v->drained) memcpy(v->s1, v->s0, sizeof v->s1);
        v->frac = 0.0;
        v->primed = 1;
    }
    for (uint32_t f = 0; f < XA_QUANTUM; ++f) {
        if (!v->primed) { memset(&input[f * v->channels], 0, sizeof(float) * v->channels * (XA_QUANTUM - f)); break; }
        for (uint32_t c = 0; c < v->channels; ++c)
            input[f * v->channels + c] = v->s0[c] + (v->s1[c] - v->s0[c]) * (float)v->frac;
        v->frac += step;
        while (v->frac >= 1.0 && v->primed) {
            v->frac -= 1.0;
            if (v->drained) { v->primed = 0; v->frac = 0.0; break; }
            memcpy(v->s0, v->s1, sizeof v->s0);
            if (!source_frame(v, v->s1, events, &event_count)) { memcpy(v->s1, v->s0, sizeof v->s1); v->drained = 1; }
        }
    }
    apply_volume(v, input);
    send_out(v, input);
    for (uint32_t i = 0; i < event_count; ++i)
        voice_callback(v, events[2 * i], events[2 * i] == EV_STREAM_END ? 1 : 2, events[2 * i + 1], 0);
    if (v->callback) voice_callback(v, 1, 1, 0, 0);
}

static void report_flushed(xa_voice *v)
{
    while (v->flushed_count && !v->dead) {
        uint32_t context = v->flushed[0];
        memmove(&v->flushed[0], &v->flushed[1], sizeof(uint32_t) * --v->flushed_count);
        voice_callback(v, EV_BUFFER_END, 2, context, 0);
    }
}

static int stage_order(const void *a, const void *b)
{
    const xa_voice *x = *(xa_voice *const *)a, *y = *(xa_voice *const *)b;
    return x->stage < y->stage ? -1 : x->stage > y->stage;
}

/* One pass of every started engine; adds the mastering output (stereo) to `out`. Runs under the host lock. */
static void run_pass(float *out)
{
    pass_thread = pthread_self();
    pass_active = 1;
    __atomic_add_fetch(&pass_generation, 1, __ATOMIC_ACQ_REL);
    for (xa_engine *e = engines; e; e = e->next) {
        if (!e->started || e->dead) continue;
        for (uint32_t i = 0; i < e->callback_count && !e->dead; ++i) callback(e->callbacks[i], 0, 1, 0, 0);
        xa_voice *list[512];
        uint32_t count = 0;
        for (xa_voice *v = e->voices; v && count < 512; v = v->next) list[count++] = v;
        for (uint32_t i = 0; i < count; ++i) memset(list[i]->accumulator, 0, sizeof(float) * XA_QUANTUM * list[i]->channels);
        for (uint32_t i = 0; i < count; ++i) if (list[i]->kind == KIND_SOURCE) report_flushed(list[i]);
        for (uint32_t i = 0; i < count; ++i) if (list[i]->kind == KIND_SOURCE) process_source(list[i]);
        xa_voice *submixes[512];
        uint32_t submix_count = 0;
        for (uint32_t i = 0; i < count; ++i) if (list[i]->kind == KIND_SUBMIX && !list[i]->dead) submixes[submix_count++] = list[i];
        qsort(submixes, submix_count, sizeof submixes[0], stage_order);
        for (uint32_t i = 0; i < submix_count; ++i) {
            apply_volume(submixes[i], submixes[i]->accumulator);
            send_out(submixes[i], submixes[i]->accumulator);
        }
        xa_voice *m = e->master;
        if (m && !m->dead) {
            apply_volume(m, m->accumulator);
            float matrix[XA_MAX_CHANNELS * 2];
            default_matrix(matrix, m->channels, 2);
            for (uint32_t f = 0; f < XA_QUANTUM; ++f)
                for (uint32_t o = 0; o < 2; ++o) {
                    float sum = 0.0f;
                    for (uint32_t i = 0; i < m->channels; ++i) sum += matrix[o * m->channels + i] * m->accumulator[f * m->channels + i];
                    out[2 * f + o] += sum;
                }
        }
        for (uint32_t i = 0; i < e->callback_count && !e->dead; ++i) callback(e->callbacks[i], 1, 1, 0, 0);
    }
    while (graveyard) { xa_voice *v = graveyard; graveyard = v->next; free(v); }
    for (xa_engine **p = &engines; *p;) {
        xa_engine *e = *p;
        if (e->dead) { *p = e->next; free(e); } else p = &e->next;
    }
    pthread_mutex_lock(&idle_lock);
    __atomic_store_n(&pass_active, 0, __ATOMIC_RELEASE);
    pthread_cond_broadcast(&idle_cond);
    pthread_mutex_unlock(&idle_lock);
}

static int any_started(void)
{
    for (xa_engine *e = engines; e; e = e->next) if (e->started && !e->dead) return 1;
    return 0;
}

static void *engine_main(void *arg)
{
    (void)arg;
    setpriority(PRIO_PROCESS, (id_t)gettid(), -16);
    float out[XA_QUANTUM * 2];
    for (;;) {
        pthread_mutex_lock(&ring_lock);
        while (ring_write - ring_read > RING_TARGET) pthread_cond_wait(&ring_cond, &ring_lock);
        pthread_mutex_unlock(&ring_lock);
        memset(out, 0, sizeof out);
        void_machine_enter();
        int active = any_started();
        if (active) run_pass(out);
        void_machine_leave();
        if (!active) { usleep(10000); continue; }
        pthread_mutex_lock(&ring_lock);
        for (uint32_t f = 0; f < XA_QUANTUM; ++f) {
            uint32_t at = (ring_write + f) % RING_FRAMES;
            ring[2 * at] = out[2 * f];
            ring[2 * at + 1] = out[2 * f + 1];
        }
        ring_write += XA_QUANTUM;
        pthread_mutex_unlock(&ring_lock);
    }
    return NULL;
}

static void start_engine_thread(void)
{
#ifdef VOID_XAUDIO2_NO_THREAD
    return;   /* tests/test_xaudio2.c runs passes itself */
#endif
    if (engine_thread_started) return;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 8u << 20);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    int failed = pthread_create(&engine_thread, &attr, engine_main, NULL);
    pthread_attr_destroy(&attr);
    if (failed) { void_log("[xaudio2] engine thread not started: error %d", failed); return; }
    engine_thread_started = 1;
    void_audio_add_input(mixer_input);
}

/* --------------------------------------------------------------- voices */
static xa_voice *voice_of(uint32_t guest) { return (xa_voice *)void_com_host(guest); }

static void voice_free(void_com_object *object)
{
    xa_voice *v = (xa_voice *)object;
    if (pass_active) { v->next = graveyard; graveyard = v; }
    else free(v);
}

static void unlink_voice(xa_voice *v)
{
    for (xa_voice **p = &v->engine->voices; *p; p = &(*p)->next)
        if (*p == v) { *p = v->next; break; }
    for (xa_voice *o = v->engine->voices; o; o = o->next)
        for (uint32_t s = 0; s < o->send_count; ++s) if (o->sends[s].voice == v) o->sends[s].voice = NULL;
    if (v->engine->master == v) v->engine->master = NULL;
}

static void destroy_voice(xa_voice *v)
{
    if (v->dead) return;
    wait_for_pass();
    v->dead = 1;
    unlink_voice(v);
    void_com_release(&v->com);
}

/* XAUDIO2_VOICE_SENDS of 2.0 to 2.3: {UINT32 OutputCount; IXAudio2Voice **pOutputVoices}. */
static uint32_t set_sends(xa_voice *v, uint32_t sends)
{
    if (!sends) {
        v->default_sends = 1;
        v->send_count = v->engine->master && v->kind != KIND_MASTER ? 1 : 0;
        v->sends[0].voice = v->engine->master;
        v->sends[0].has_matrix = 0;
        return S_OK_;
    }
    uint32_t count = MEM32(sends), list = MEM32(sends + 4);
    if (count > XA_MAX_SENDS || (count && !list)) return E_INVALIDARG_;
    v->default_sends = 0;
    v->send_count = count;
    for (uint32_t i = 0; i < count; ++i) {
        v->sends[i].voice = voice_of(MEM32(list + 4 * i));
        v->sends[i].has_matrix = 0;
    }
    return S_OK_;
}

static xa_voice *new_voice(xa_engine *e, int kind, uint32_t channels, uint32_t rate, uint32_t flags)
{
    xa_voice *v = (xa_voice *)calloc(1, sizeof *v);
    v->engine = e;
    v->kind = kind;
    v->channels = channels;
    v->rate = rate;
    v->flags = flags;
    v->volume = 1.0f;
    for (uint32_t c = 0; c < XA_MAX_CHANNELS; ++c) v->channel_volume[c] = 1.0f;
    v->filter[1] = as_bits(1.0f);
    v->filter[2] = as_bits(1.0f);
    v->ratio = 1.0f;
    v->com.destroy = voice_free;
    void_com_wrap(&v->com, kind == KIND_SOURCE ? &source_class : kind == KIND_SUBMIX ? &submix_class : &master_class, 0);
    v->next = e->voices;
    e->voices = v;
    return v;
}

static uint32_t effect_chain(xa_voice *v, uint32_t chain)
{
    v->effect_count = chain ? MEM32(chain) : 0;
    if (v->effect_count > XA_MAX_EFFECTS) return E_INVALIDARG_;
    v->effect_enabled = 0;
    for (uint32_t i = 0; i < v->effect_count; ++i)
        if (MEM32(MEM32(chain + 4) + 12 * i + 4)) v->effect_enabled |= 1u << i;
    return S_OK_;
}

#define V voice_of(THIS_)
COM_METHOD(xv, GetVoiceDetails, 2)
{
    xa_voice *v = V;
    uint32_t out = ARG(1);
    MEM32(out) = v->flags; MEM32(out + 4) = v->channels; MEM32(out + 8) = v->rate;
    return 0;
}
COM_METHOD(xv, SetOutputVoices, 2) { return set_sends(V, ARG(1)); }
COM_METHOD(xv, SetEffectChain, 2) { return effect_chain(V, ARG(1)); }
COM_METHOD(xv, EnableEffect, 3)
{
    xa_voice *v = V;
    if (ARG(1) >= v->effect_count) return E_INVALIDARG_;
    v->effect_enabled |= 1u << ARG(1);
    return S_OK_;
}
COM_METHOD(xv, DisableEffect, 3)
{
    xa_voice *v = V;
    if (ARG(1) >= v->effect_count) return E_INVALIDARG_;
    v->effect_enabled &= ~(1u << ARG(1));
    return S_OK_;
}
COM_METHOD(xv, GetEffectState, 3)
{
    xa_voice *v = V;
    if (ARG(2)) MEM32(ARG(2)) = ARG(1) < v->effect_count && (v->effect_enabled >> ARG(1) & 1u);
    return 0;
}
COM_METHOD(xv, SetEffectParameters, 5) { return ARG(1) < V->effect_count ? S_OK_ : E_INVALIDARG_; }
COM_METHOD(xv, GetEffectParameters, 4) { return ARG(1) < V->effect_count ? S_OK_ : E_INVALIDARG_; }
COM_METHOD(xv, SetFilterParameters, 3)
{
    xa_voice *v = V;
    if (!ARG(1)) return E_INVALIDARG_;
    for (int i = 0; i < 3; ++i) v->filter[i] = MEM32(ARG(1) + 4u * (uint32_t)i);
    return S_OK_;
}
COM_METHOD(xv, GetFilterParameters, 2)
{
    xa_voice *v = V;
    if (ARG(1)) for (int i = 0; i < 3; ++i) MEM32(ARG(1) + 4u * (uint32_t)i) = v->filter[i];
    return 0;
}
COM_METHOD(xv, SetVolume, 3) { V->volume = as_float(ARG(1)); return S_OK_; }
COM_METHOD(xv, GetVolume, 2) { if (ARG(1)) MEM32(ARG(1)) = as_bits(V->volume); return 0; }
COM_METHOD(xv, SetChannelVolumes, 4)
{
    xa_voice *v = V;
    if (ARG(1) != v->channels || !ARG(2)) return E_INVALIDARG_;
    for (uint32_t c = 0; c < v->channels; ++c) v->channel_volume[c] = as_float(MEM32(ARG(2) + 4 * c));
    return S_OK_;
}
COM_METHOD(xv, GetChannelVolumes, 3)
{
    xa_voice *v = V;
    for (uint32_t c = 0; c < ARG(1) && c < v->channels && ARG(2); ++c) MEM32(ARG(2) + 4 * c) = as_bits(v->channel_volume[c]);
    return 0;
}
static xa_send *send_for(xa_voice *v, uint32_t destination)
{
    if (!destination) return v->send_count == 1 ? &v->sends[0] : NULL;
    xa_voice *d = voice_of(destination);
    for (uint32_t s = 0; s < v->send_count; ++s) if (v->sends[s].voice == d) return &v->sends[s];
    return NULL;
}
COM_METHOD(xv, SetOutputMatrix, 6)
{
    xa_voice *v = V;
    xa_send *s = send_for(v, ARG(1));
    uint32_t in = ARG(2), out = ARG(3), levels = ARG(4);
    if (!s || !s->voice || in != v->channels || out != s->voice->channels || !levels) return E_INVALIDARG_;
    for (uint32_t i = 0; i < in * out; ++i) s->matrix[i] = as_float(MEM32(levels + 4 * i));
    s->has_matrix = 1;
    return S_OK_;
}
COM_METHOD(xv, GetOutputMatrix, 5)
{
    xa_voice *v = V;
    xa_send *s = send_for(v, ARG(1));
    uint32_t in = ARG(2), out = ARG(3), levels = ARG(4);
    if (!s || !s->voice || in != v->channels || out != s->voice->channels || !levels) return E_INVALIDARG_;
    float m[XA_MAX_CHANNELS * XA_MAX_CHANNELS];
    if (s->has_matrix) memcpy(m, s->matrix, sizeof(float) * in * out);
    else default_matrix(m, in, out);
    for (uint32_t i = 0; i < in * out; ++i) MEM32(levels + 4 * i) = as_bits(m[i]);
    return S_OK_;
}
COM_METHOD(xv, DestroyVoice, 1) { destroy_voice(V); return 0; }

COM_METHOD(xs, Start, 3) { V->playing = 1; return S_OK_; }
COM_METHOD(xs, Stop, 3) { V->playing = 0; return S_OK_; }
COM_METHOD(xs, SubmitSourceBuffer, 3)
{
    xa_voice *v = V;
    uint32_t b = ARG(1);
    if (!b) return E_INVALIDARG_;
    if (v->queued >= XA_MAX_QUEUED) return XA_E_INVALID_CALL;
    xa_buffer *q = &v->queue[v->queued];
    memset(q, 0, sizeof *q);
    q->flags = MEM32(b); q->bytes = MEM32(b + 4); q->data = MEM32(b + 8);
    q->play_begin = MEM32(b + 12); q->play_length = MEM32(b + 16);
    q->loop_begin = MEM32(b + 20); q->loop_length = MEM32(b + 24); q->loop_count = MEM32(b + 28);
    q->context = MEM32(b + 32);
    uint32_t total = v->block ? q->bytes / v->block : 0;
    if (!q->data || q->play_begin > total) return E_INVALIDARG_;
    q->end = q->play_length ? q->play_begin + q->play_length : total;
    if (q->end > total) return E_INVALIDARG_;
    if (q->loop_count) {
        q->loop_end = q->loop_length ? q->loop_begin + q->loop_length : q->end;
        if (q->loop_begin >= q->loop_end || q->loop_end > q->end) return E_INVALIDARG_;
        q->loops_left = q->loop_count;
    }
    ++v->queued;
    return S_OK_;
}
COM_METHOD(xs, FlushSourceBuffers, 1)
{
    xa_voice *v = V;
    uint32_t keep = v->playing && v->queued && v->queue[0].started ? 1 : 0;
    for (uint32_t i = keep; i < v->queued && v->flushed_count < XA_MAX_QUEUED; ++i) v->flushed[v->flushed_count++] = v->queue[i].context;
    v->queued = keep;
    if (!keep) v->primed = 0;
    return S_OK_;
}
COM_METHOD(xs, Discontinuity, 1)
{
    xa_voice *v = V;
    if (v->queued) v->queue[v->queued - 1].flags |= XA_END_OF_STREAM;
    return S_OK_;
}
COM_METHOD(xs, ExitLoop, 2)
{
    xa_voice *v = V;
    if (v->queued) v->queue[0].loops_left = 0;
    return S_OK_;
}
/* XAUDIO2_VOICE_STATE: {void *pCurrentBufferContext; UINT32 BuffersQueued; UINT64 SamplesPlayed}. */
COM_METHOD(xs, GetState, 2)
{
    xa_voice *v = V;
    uint32_t out = ARG(1);
    if (!out) return 0;
    MEM32(out) = v->queued ? v->queue[0].context : 0;
    MEM32(out + 4) = v->queued;
    MEM32(out + 8) = (uint32_t)v->samples_played;
    MEM32(out + 12) = (uint32_t)(v->samples_played >> 32);
    return 0;
}
COM_METHOD(xs, SetFrequencyRatio, 3)
{
    xa_voice *v = V;
    float ratio = as_float(ARG(1));
    if (ratio < 1.0f / 1024.0f) ratio = 1.0f / 1024.0f;
    if (ratio > v->max_ratio) ratio = v->max_ratio;
    v->ratio = ratio;
    return S_OK_;
}
COM_METHOD(xs, GetFrequencyRatio, 2) { if (ARG(1)) MEM32(ARG(1)) = as_bits(V->ratio); return 0; }
#undef V

#define VOICE_METHODS xv_GetVoiceDetails, xv_SetOutputVoices, xv_SetEffectChain, xv_EnableEffect, xv_DisableEffect, \
    xv_GetEffectState, xv_SetEffectParameters, xv_GetEffectParameters, xv_SetFilterParameters, xv_GetFilterParameters, \
    xv_SetVolume, xv_GetVolume, xv_SetChannelVolumes, xv_GetChannelVolumes, xv_SetOutputMatrix, xv_GetOutputMatrix, \
    xv_DestroyVoice
static const void_fn source_methods[] = { VOICE_METHODS, xs_Start, xs_Stop, xs_SubmitSourceBuffer, xs_FlushSourceBuffers,
    xs_Discontinuity, xs_ExitLoop, xs_GetState, xs_SetFrequencyRatio, xs_GetFrequencyRatio };
static const void_fn voice_methods[] = { VOICE_METHODS };
static void_com_class source_class = { "IXAudio2SourceVoice", sizeof source_methods / sizeof source_methods[0], source_methods, 0 };
static void_com_class submix_class = { "IXAudio2SubmixVoice", sizeof voice_methods / sizeof voice_methods[0], voice_methods, 0 };
static void_com_class master_class = { "IXAudio2MasteringVoice", sizeof voice_methods / sizeof voice_methods[0], voice_methods, 0 };

/* --------------------------------------------------------------- engine */
static xa_engine *engine_of(uint32_t guest) { return (xa_engine *)void_com_host(guest); }

static void engine_free(void_com_object *object)
{
    xa_engine *e = (xa_engine *)object;
    e->dead = 1;
    while (e->voices) { xa_voice *v = e->voices; v->dead = 1; unlink_voice(v); void_com_release(&v->com); }
    if (!pass_active) {
        for (xa_engine **p = &engines; *p; p = &(*p)->next) if (*p == e) { *p = e->next; break; }
        free(e);
    }
}

#define E engine_of(THIS_)
COM_METHOD(xe, QueryInterface, 3)
{
    uint32_t out = ARG(2);
    if (!out) return E_POINTER_;
    if (void_guid_equal(ARG(1), IID_IXAudio2) || void_guid_equal(ARG(1), IID_IUnknown_)) {
        void_com_addref(&E->com);
        MEM32(out) = THIS_;
        return S_OK_;
    }
    MEM32(out) = 0;
    return E_NOINTERFACE_;
}
COM_METHOD(xe, AddRef, 1) { return void_com_addref(&E->com); }
COM_METHOD(xe, Release, 1)
{
    xa_engine *e = E;
    if (e->com.refs == 1) wait_for_pass();
    return void_com_release(&e->com);
}
COM_METHOD(xe, GetDeviceCount, 2) { if (ARG(1)) MEM32(ARG(1)) = 1; return S_OK_; }
/* XAUDIO2_DEVICE_DETAILS: DeviceID[256], DisplayName[256] (WCHAR), Role, WAVEFORMATEXTENSIBLE OutputFormat. */
COM_METHOD(xe, GetDeviceDetails, 3)
{
    uint32_t out = ARG(2);
    if (ARG(1) != 0 || !out) return E_INVALIDARG_;
    memset(GPTR(out), 0, 1024 + 4 + 40);
    void_utf8_to_gw("Android audio output", out, 256);
    void_utf8_to_gw("Android audio output", out + 512, 256);
    MEM32(out + 1024) = 0xFu;                          /* GlobalDefaultDevice */
    uint32_t f = out + 1028;
    MEM16(f) = 0xFFFEu; MEM16(f + 2) = 2; MEM32(f + 4) = XA_RATE; MEM32(f + 8) = XA_RATE * 8u;
    MEM16(f + 12) = 8; MEM16(f + 14) = 32; MEM16(f + 16) = 22; MEM16(f + 18) = 32; MEM32(f + 20) = 3;   /* FL FR */
    static const uint8_t ieee_float[16] = {3,0,0,0,0,0,0x10,0,0x80,0,0,0xAA,0,0x38,0x9B,0x71};
    memcpy(GPTR(f + 24), ieee_float, 16);
    return S_OK_;
}
COM_METHOD(xe, Initialize, 3) { return S_OK_; }
COM_METHOD(xe, RegisterForCallbacks, 2)
{
    xa_engine *e = E;
    if (!ARG(1)) return E_INVALIDARG_;
    for (uint32_t i = 0; i < e->callback_count; ++i) if (e->callbacks[i] == ARG(1)) return S_OK_;
    if (e->callback_count >= 16) return E_INVALIDARG_;
    e->callbacks[e->callback_count++] = ARG(1);
    return S_OK_;
}
COM_METHOD(xe, UnregisterForCallbacks, 2)
{
    xa_engine *e = E;
    for (uint32_t i = 0; i < e->callback_count; ++i)
        if (e->callbacks[i] == ARG(1)) { e->callbacks[i] = e->callbacks[--e->callback_count]; break; }
    return 0;
}
static uint32_t wave_format(xa_voice *v, uint32_t wf)
{
    uint32_t tag = MEM16(wf), channels = MEM16(wf + 2), rate = MEM32(wf + 4), block = MEM16(wf + 12), bits = MEM16(wf + 14);
    if (tag == 0xFFFEu && MEM16(wf + 16) >= 22) tag = MEM32(wf + 24);    /* the subformat's first dword */
    if (!channels || channels > XA_MAX_CHANNELS || !rate || !block) return E_INVALIDARG_;
    if (tag != 1 && tag != 3) void_log("[xaudio2] source format %04X plays as silence", tag);
    v->format = tag; v->channels = channels; v->rate = rate; v->block = block; v->bits = bits;
    return S_OK_;
}
COM_METHOD(xe, CreateSourceVoice, 8)
{
    xa_engine *e = E;
    uint32_t out = ARG(1), wf = ARG(2);
    if (!out || !wf) return E_INVALIDARG_;
    if (!e->master) return XA_E_INVALID_CALL;
    xa_voice *v = new_voice(e, KIND_SOURCE, 1, 1, ARG(3));
    uint32_t hr = wave_format(v, wf);
    float max_ratio = as_float(ARG(4));
    v->max_ratio = max_ratio >= 1.0f / 1024.0f ? max_ratio : 2.0f;
    v->callback = ARG(5);
    if (!hr) hr = set_sends(v, ARG(6));
    if (!hr) hr = effect_chain(v, ARG(7));
    if (hr) { destroy_voice(v); MEM32(out) = 0; return hr; }
    MEM32(out) = v->com.guest;
    return S_OK_;
}
COM_METHOD(xe, CreateSubmixVoice, 8)
{
    xa_engine *e = E;
    uint32_t out = ARG(1), channels = ARG(2), rate = ARG(3);
    if (!out || !channels || channels > XA_MAX_CHANNELS || !rate) return E_INVALIDARG_;
    if (!e->master) return XA_E_INVALID_CALL;
    xa_voice *v = new_voice(e, KIND_SUBMIX, channels, rate, ARG(4));
    v->stage = ARG(5);
    uint32_t hr = set_sends(v, ARG(6));
    if (!hr) hr = effect_chain(v, ARG(7));
    if (hr) { destroy_voice(v); MEM32(out) = 0; return hr; }
    MEM32(out) = v->com.guest;
    return S_OK_;
}
COM_METHOD(xe, CreateMasteringVoice, 7)
{
    xa_engine *e = E;
    uint32_t out = ARG(1), channels = ARG(2) ? ARG(2) : 2, rate = ARG(3) ? ARG(3) : XA_RATE;
    if (!out || channels > XA_MAX_CHANNELS || ARG(5) != 0) return E_INVALIDARG_;
    if (e->master) return XA_E_INVALID_CALL;
    xa_voice *v = new_voice(e, KIND_MASTER, channels, rate, ARG(4));
    uint32_t hr = effect_chain(v, ARG(6));
    if (hr) { destroy_voice(v); MEM32(out) = 0; return hr; }
    e->master = v;
    for (xa_voice *o = e->voices; o; o = o->next)
        if (o != v && o->default_sends) set_sends(o, 0);
    MEM32(out) = v->com.guest;
    void_log("[xaudio2] mastering voice: %u channels at %u Hz", channels, rate);
    return S_OK_;
}
COM_METHOD(xe, StartEngine, 1) { E->started = 1; return S_OK_; }
COM_METHOD(xe, StopEngine, 1) { E->started = 0; return 0; }
COM_METHOD(xe, CommitChanges, 2) { return S_OK_; }
/* XAUDIO2_PERFORMANCE_DATA of 2.0 to 2.7: two UINT64 and ten UINT32. */
COM_METHOD(xe, GetPerformanceData, 2)
{
    xa_engine *e = E;
    uint32_t out = ARG(1);
    if (!out) return 0;
    memset(GPTR(out), 0, 56);
    uint32_t active = 0, total = 0, submix = 0;
    for (xa_voice *v = e->voices; v; v = v->next) {
        if (v->kind == KIND_SOURCE) { ++total; active += v->playing; }
        else if (v->kind == KIND_SUBMIX) ++submix;
    }
    MEM32(out + 16) = XA_QUANTUM; MEM32(out + 20) = XA_QUANTUM;
    MEM32(out + 28) = RING_TARGET;
    MEM32(out + 32) = (uint32_t)underruns;
    MEM32(out + 36) = active; MEM32(out + 40) = total; MEM32(out + 44) = submix; MEM32(out + 48) = submix;
    return 0;
}
COM_METHOD(xe, SetDebugConfiguration, 3) { return 0; }
#undef E

static const void_fn engine_methods[] = { xe_QueryInterface, xe_AddRef, xe_Release, xe_GetDeviceCount,
    xe_GetDeviceDetails, xe_Initialize, xe_RegisterForCallbacks, xe_UnregisterForCallbacks, xe_CreateSourceVoice,
    xe_CreateSubmixVoice, xe_CreateMasteringVoice, xe_StartEngine, xe_StopEngine, xe_CommitChanges,
    xe_GetPerformanceData, xe_SetDebugConfiguration };
static void_com_class engine_class = { "IXAudio2", sizeof engine_methods / sizeof engine_methods[0], engine_methods, 0 };

/* CoCreateInstance (system.c): 0 when `clsid` is not an XAudio2 class this host provides. */
int void_xaudio2_create(uint32_t clsid, uint32_t iid, uint32_t out, uint32_t *result)
{
    if (!PORT_XAUDIO2 || !void_guid_equal(clsid, CLSID_XAudio2_22)) return 0;
    if (!out) { *result = E_POINTER_; return 1; }
    if (!void_guid_equal(iid, IID_IXAudio2) && !void_guid_equal(iid, IID_IUnknown_)) {
        MEM32(out) = 0;
        *result = E_NOINTERFACE_;
        return 1;
    }
    xa_engine *e = (xa_engine *)calloc(1, sizeof *e);
    e->com.destroy = engine_free;
    e->started = 1;
    MEM32(out) = void_com_wrap(&e->com, &engine_class, 0);
    e->next = engines;
    engines = e;
    start_engine_thread();
    *result = S_OK_;
    void_log("[xaudio2] engine %08X (2.2)", MEM32(out));
    return 1;
}

void void_xaudio2_log_stats(void)
{
    if (engine_thread_started) void_log("[xaudio2] stats underruns=%llu", (unsigned long long)underruns);
}
