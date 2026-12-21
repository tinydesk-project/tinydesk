/*
 * td_py_audio.c - the `audio` module: a small synthesizer for scripts and
 * tdui apps, played through the system's sound (td_audio.h).
 *
 *   import audio
 *   audio.note(60, 500)                          # middle C, half a second
 *   t = audio.time() + 100                       # the audio clock, in ms
 *   for i, p in enumerate((60, 64, 67, 72)):
 *       audio.note(p, 200, at=t + i * 250, wave='square', vol=0.3)
 *   audio.play(samples, rate=16000)              # 16-bit mono PCM
 *   audio.stop()
 *
 * Notes are scheduled on the audio clock, so they keep time while Python
 * is busy. Waves: sine, triangle, square, saw, noise, and drums kick,
 * snare, hat. Each note has an ADSR envelope (attack, decay, release in
 * ms; sustain 0..1). The sound device opens on the first call and closes
 * when the script ends; without one (a board, the simulator, TD_AUDIO=off)
 * the clock runs silently and audio.available() is False.
 */
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "py/mphal.h"
#include "py/runtime.h"
#include "td_audio.h"
#include "td_py.h"

#ifndef TD_AUDIO_RATE
#define TD_AUDIO_RATE 44100
#endif
#define MAX_VOICES 32 /* sounding at once */
#define MAX_CLIPS  8  /* PCM buffers from play() */
/* Notes waiting for their time: from the C heap while a script uses the
 * module (about 72 bytes each). */
#ifdef ESP_PLATFORM
#define MAX_PENDING 128
#else
#define MAX_PENDING 1024
#endif

enum
{
    W_SINE,
    W_TRIANGLE,
    W_SQUARE,
    W_SAW,
    W_NOISE,
    W_KICK,
    W_SNARE,
    W_HAT,
    W_CLIP
};
static const char *const s_wave_names[] = {"sine", "triangle", "square", "saw", "noise", "kick", "snare", "hat"};

typedef struct
{
    uint64_t start;  /* sample time */
    uint32_t gate;   /* samples held, then the release */
    uint32_t attack, decay, release;
    float sustain, vol, freq, rel_level;
    uint8_t wave, clip;
    /* while sounding */
    uint32_t age;
    float phase, prev, pos, step;
    uint32_t noise;
} voice_t;

typedef struct
{
    int16_t *data;
    uint32_t len;
    int rate;
    uint8_t used, done;
} clip_t;

static voice_t s_voices[MAX_VOICES];
static int s_nvoices;
static voice_t *s_pending; /* MAX_PENDING, latest first: the next one is last */
static int s_npending;
static clip_t s_clips[MAX_CLIPS];
static uint64_t s_now; /* samples mixed */
static float s_master = 0.6f;
static int s_latency;  /* frames */
static const td_audio_backend_t *s_backend;
static bool s_open, s_device;
static mp_uint_t s_ms0; /* the silent clock's start */
static uint32_t s_seed = 22222;

#ifdef ESP_PLATFORM
/* No sound on the boards yet: the clock runs silently. */
const td_audio_backend_t *td_audio_backend(void)
{
    return NULL;
}
void td_audio_lock(void)
{
}
void td_audio_unlock(void)
{
}
#endif

/* ----------------------------------------------------------- the synth */

static float envelope(const voice_t *v, uint32_t age)
{
    if (age < v->attack)
        return (float)age / (float)v->attack;
    age -= v->attack;
    if (age < v->decay)
        return 1.0f - (1.0f - v->sustain) * (float)age / (float)v->decay;
    return v->sustain;
}

static float noise(voice_t *v)
{
    v->noise = v->noise * 1664525u + 1013904223u;
    return (float)(int32_t)v->noise / 2147483648.0f;
}

/* One sample of a voice; false when it has ended. */
static bool voice_sample(voice_t *v, float *out)
{
    uint32_t age = v->age++;
    float env;
    if (age < v->gate)
        env = envelope(v, age);
    else if (age - v->gate < v->release)
        env = v->rel_level * (1.0f - (float)(age - v->gate) / (float)v->release);
    else
        return false;
    float s, dp = v->freq / TD_AUDIO_RATE;
    switch (v->wave)
    {
    case W_SINE:
        s = sinf(6.2831853f * v->phase);
        break;
    case W_TRIANGLE:
        s = 4.0f * fabsf(v->phase - 0.5f) - 1.0f;
        break;
    case W_SQUARE:
        s = v->phase < 0.5f ? 0.7f : -0.7f;
        break;
    case W_SAW:
        s = (2.0f * v->phase - 1.0f) * 0.8f;
        break;
    case W_NOISE:
        s = noise(v);
        break;
    case W_KICK: /* a sine falling from four times its pitch */
        dp *= 1.0f + 3.0f * expf(-(float)age / (0.025f * TD_AUDIO_RATE));
        s = sinf(6.2831853f * v->phase);
        break;
    case W_SNARE:
        s = 0.65f * noise(v) + 0.35f * sinf(6.2831853f * v->phase);
        break;
    case W_HAT: /* noise without its low part */
    {
        float n = noise(v);
        s = (n - v->prev) * 0.5f;
        v->prev = n;
        break;
    }
    default: /* W_CLIP */
    {
        clip_t *c = &s_clips[v->clip];
        uint32_t i = (uint32_t)v->pos;
        if (i + 1 >= c->len)
        {
            c->done = 1;
            return false;
        }
        float f = v->pos - (float)i;
        s = ((float)c->data[i] * (1.0f - f) + (float)c->data[i + 1] * f) / 32768.0f;
        v->pos += v->step;
        *out += s * v->vol * env;
        return true;
    }
    }
    v->phase += dp;
    if (v->phase >= 1.0f)
        v->phase -= (float)(int)v->phase;
    *out += s * v->vol * env;
    return true;
}

static void start_voice(const voice_t *p)
{
    int slot = s_nvoices;
    if (slot == MAX_VOICES)
    {
        /* full: the oldest gives way */
        slot = 0;
        for (int i = 1; i < MAX_VOICES; i++)
            if (s_voices[i].age > s_voices[slot].age)
                slot = i;
        if (s_voices[slot].wave == W_CLIP)
            s_clips[s_voices[slot].clip].done = 1;
    }
    else
        s_nvoices++;
    s_voices[slot] = *p;
}

static void end_voice(int i)
{
    s_voices[i] = s_voices[--s_nvoices];
}

/* The backend's fill(): runs on its thread with the lock held. */
static void mix_locked(int16_t *out, int frames)
{
    for (int f = 0; f < frames; f++)
    {
        uint64_t t = s_now + (uint64_t)f;
        while (s_npending && s_pending[s_npending - 1].start <= t)
            start_voice(&s_pending[--s_npending]);
        float sum = 0;
        for (int i = 0; i < s_nvoices;)
            if (voice_sample(&s_voices[i], &sum))
                i++;
            else
                end_voice(i);
        sum *= s_master;
        if (sum > 1.0f)
            sum = 1.0f;
        else if (sum < -1.0f)
            sum = -1.0f;
        out[f] = (int16_t)(sum * 32767.0f);
    }
    s_now += (uint64_t)frames;
}

static void mix(int16_t *out, int frames)
{
    td_audio_lock();
    mix_locked(out, frames);
    td_audio_unlock();
}

/* -------------------------------------------------------- the device */

/* Without a device, time passes: what would have played is let go. */
static void silent_clock(void)
{
    if (s_device)
        return;
    uint64_t now = (uint64_t)(mp_uint_t)(mp_hal_ticks_ms() - s_ms0) * TD_AUDIO_RATE / 1000;
    if (now <= s_now)
        return;
    while (s_npending && s_pending[s_npending - 1].start <= now)
    {
        voice_t *p = &s_pending[--s_npending];
        p->age = (uint32_t)(now - p->start);
        start_voice(p);
    }
    uint32_t step = (uint32_t)(now - s_now);
    for (int i = 0; i < s_nvoices;)
    {
        voice_t *v = &s_voices[i];
        v->age += step;
        bool over = v->wave == W_CLIP ? (uint32_t)(v->age * v->step) + 1 >= s_clips[v->clip].len
                                      : v->age >= v->gate + v->release;
        if (over)
        {
            if (v->wave == W_CLIP)
                s_clips[v->clip].done = 1;
            end_voice(i);
        }
        else
            i++;
    }
    s_now = now;
}

static void free_clips(bool all)
{
    for (int i = 0; i < MAX_CLIPS; i++)
        if (s_clips[i].used && (all || s_clips[i].done))
        {
            free(s_clips[i].data);
            memset(&s_clips[i], 0, sizeof(s_clips[i]));
        }
}

/* When the script ends: silence, and the device closes. */
static void audio_release(void)
{
    if (!s_open)
        return;
    if (s_device)
        s_backend->close();
    s_device = false;
    s_open = false;
    s_nvoices = 0;
    s_npending = 0;
    free_clips(true);
    free(s_pending);
    s_pending = NULL;
}

static void ensure_open(void)
{
    if (!s_open)
    {
        s_pending = malloc(MAX_PENDING * sizeof(voice_t));
        if (!s_pending)
            mp_raise_msg(&mp_type_MemoryError, MP_ERROR_TEXT("audio: not enough memory"));
        s_open = true;
        s_now = 0;
        s_nvoices = s_npending = 0;
        s_latency = 0;
        s_ms0 = mp_hal_ticks_ms();
        s_backend = td_audio_backend();
        s_device = s_backend && s_backend->open(TD_AUDIO_RATE, mix, &s_latency) == 0;
        td_py_add_cleanup(audio_release);
    }
    td_audio_lock();
    silent_clock();
    td_audio_unlock();
}

/* --------------------------------------------------------- the module */

static float arg_float(mp_obj_t o, float dflt)
{
    return o == MP_OBJ_NULL || o == mp_const_none ? dflt : (float)mp_obj_get_float(o);
}

static float clamp01(float v)
{
    return v < 0 ? 0 : (v > 1 ? 1 : v);
}

static uint32_t ms_to_samples(float ms)
{
    if (ms <= 0)
        return 0;
    if (ms > 600000)
        ms = 600000;
    return (uint32_t)(ms * TD_AUDIO_RATE / 1000.0f);
}

/* A start time in samples from `at` (ms on the audio clock) or now. */
static uint64_t start_time(mp_obj_t at)
{
    if (at == MP_OBJ_NULL || at == mp_const_none)
        return s_now;
    mp_float_t ms = mp_obj_get_float(at);
    if (ms < 0)
        return s_now;
    uint64_t t = (uint64_t)(ms * TD_AUDIO_RATE / 1000) + (uint64_t)s_latency;
    return t < s_now ? s_now : t;
}

static bool schedule(voice_t *v)
{
    if (s_npending == MAX_PENDING)
        return false;
    /* latest first: insert after every later note */
    int lo = 0, hi = s_npending;
    while (lo < hi)
    {
        int mid = (lo + hi) / 2;
        if (s_pending[mid].start > v->start)
            lo = mid + 1;
        else
            hi = mid;
    }
    memmove(&s_pending[lo + 1], &s_pending[lo], (size_t)(s_npending - lo) * sizeof(voice_t));
    s_pending[lo] = *v;
    s_npending++;
    return true;
}

/* note(pitch, ms, at=None, wave='triangle', vol=0.5, attack=5, decay=80,
 * sustain=0.7, release=120) -> True, or False when the queue is full
 * (1024 notes waiting; 128 on a board). */
static mp_obj_t audio_note(size_t n_args, const mp_obj_t *pos_args, mp_map_t *kw_args)
{
    enum
    {
        ARG_pitch,
        ARG_ms,
        ARG_at,
        ARG_wave,
        ARG_vol,
        ARG_attack,
        ARG_decay,
        ARG_sustain,
        ARG_release
    };
    static const mp_arg_t allowed[] = {
        {MP_QSTR_pitch, MP_ARG_REQUIRED | MP_ARG_OBJ, {.u_obj = MP_OBJ_NULL}},
        {MP_QSTR_ms, MP_ARG_REQUIRED | MP_ARG_OBJ, {.u_obj = MP_OBJ_NULL}},
        {MP_QSTR_at, MP_ARG_OBJ, {.u_obj = MP_OBJ_NULL}},
        {MP_QSTR_wave, MP_ARG_OBJ, {.u_obj = MP_OBJ_NULL}},
        {MP_QSTR_vol, MP_ARG_OBJ, {.u_obj = MP_OBJ_NULL}},
        {MP_QSTR_attack, MP_ARG_OBJ, {.u_obj = MP_OBJ_NULL}},
        {MP_QSTR_decay, MP_ARG_OBJ, {.u_obj = MP_OBJ_NULL}},
        {MP_QSTR_sustain, MP_ARG_OBJ, {.u_obj = MP_OBJ_NULL}},
        {MP_QSTR_release, MP_ARG_OBJ, {.u_obj = MP_OBJ_NULL}},
    };
    mp_arg_val_t a[MP_ARRAY_SIZE(allowed)];
    mp_arg_parse_all(n_args, pos_args, kw_args, MP_ARRAY_SIZE(allowed), allowed, a);
    voice_t v;
    memset(&v, 0, sizeof(v));
    v.wave = W_TRIANGLE;
    if (a[ARG_wave].u_obj != MP_OBJ_NULL && a[ARG_wave].u_obj != mp_const_none)
    {
        const char *w = mp_obj_str_get_str(a[ARG_wave].u_obj);
        size_t k = 0;
        while (k < MP_ARRAY_SIZE(s_wave_names) && strcmp(w, s_wave_names[k]) != 0)
            k++;
        if (k == MP_ARRAY_SIZE(s_wave_names))
            mp_raise_msg_varg(&mp_type_ValueError, MP_ERROR_TEXT("audio: unknown wave '%s'"), w);
        v.wave = (uint8_t)k;
    }
    float pitch = arg_float(a[ARG_pitch].u_obj, 60);
    v.freq = 440.0f * powf(2.0f, (pitch - 69.0f) / 12.0f);
    if (v.freq > TD_AUDIO_RATE / 2)
        v.freq = TD_AUDIO_RATE / 2;
    v.gate = ms_to_samples(arg_float(a[ARG_ms].u_obj, 0));
    v.vol = arg_float(a[ARG_vol].u_obj, 0.5f);
    v.vol = clamp01(v.vol);
    v.attack = ms_to_samples(arg_float(a[ARG_attack].u_obj, 5)) + 1;
    v.decay = ms_to_samples(arg_float(a[ARG_decay].u_obj, 80)) + 1;
    v.sustain = arg_float(a[ARG_sustain].u_obj, 0.7f);
    v.sustain = clamp01(v.sustain);
    v.release = ms_to_samples(arg_float(a[ARG_release].u_obj, 120)) + 1;
    v.rel_level = envelope(&v, v.gate);
    ensure_open();
    v.noise = s_seed = s_seed * 69069u + 1u;
    td_audio_lock();
    v.start = start_time(a[ARG_at].u_obj);
    bool ok = schedule(&v);
    td_audio_unlock();
    return mp_obj_new_bool(ok);
}
static MP_DEFINE_CONST_FUN_OBJ_KW(audio_note_obj, 2, audio_note);

/* play(samples, rate=16000, at=None, vol=1.0) -> True, or False when eight
 * play already. samples: array('h'), or bytes of 16-bit little-endian. */
static mp_obj_t audio_play(size_t n_args, const mp_obj_t *pos_args, mp_map_t *kw_args)
{
    enum
    {
        ARG_samples,
        ARG_rate,
        ARG_at,
        ARG_vol
    };
    static const mp_arg_t allowed[] = {
        {MP_QSTR_samples, MP_ARG_REQUIRED | MP_ARG_OBJ, {.u_obj = MP_OBJ_NULL}},
        {MP_QSTR_rate, MP_ARG_INT, {.u_int = 16000}},
        {MP_QSTR_at, MP_ARG_OBJ, {.u_obj = MP_OBJ_NULL}},
        {MP_QSTR_vol, MP_ARG_OBJ, {.u_obj = MP_OBJ_NULL}},
    };
    mp_arg_val_t a[MP_ARRAY_SIZE(allowed)];
    mp_arg_parse_all(n_args, pos_args, kw_args, MP_ARRAY_SIZE(allowed), allowed, a);
    mp_buffer_info_t bi;
    mp_get_buffer_raise(a[ARG_samples].u_obj, &bi, MP_BUFFER_READ);
    mp_int_t rate = a[ARG_rate].u_int;
    if (rate < 1000 || rate > 192000)
        mp_raise_ValueError(MP_ERROR_TEXT("audio: rate must be 1000..192000"));
    uint32_t n = (uint32_t)(bi.len / 2);
    if (n < 2)
        return mp_const_true;
    ensure_open();
    td_audio_lock();
    free_clips(false);
    int k = 0;
    while (k < MAX_CLIPS && s_clips[k].used)
        k++;
    td_audio_unlock();
    if (k == MAX_CLIPS)
        return mp_const_false;
    int16_t *data = malloc(n * sizeof(int16_t));
    if (!data)
        mp_raise_msg(&mp_type_MemoryError, MP_ERROR_TEXT("audio: not enough memory for the samples"));
    memcpy(data, bi.buf, n * sizeof(int16_t));
    voice_t v;
    memset(&v, 0, sizeof(v));
    v.wave = W_CLIP;
    v.clip = (uint8_t)k;
    v.step = (float)rate / TD_AUDIO_RATE;
    v.gate = 0xffffffffu;
    v.attack = v.decay = 1;
    v.sustain = 1;
    v.release = 1;
    v.vol = arg_float(a[ARG_vol].u_obj, 1.0f);
    v.vol = clamp01(v.vol);
    td_audio_lock();
    s_clips[k].data = data;
    s_clips[k].len = n;
    s_clips[k].rate = (int)rate;
    s_clips[k].used = 1;
    v.start = start_time(a[ARG_at].u_obj);
    bool ok = schedule(&v);
    if (!ok)
        s_clips[k].done = 1;
    td_audio_unlock();
    return mp_obj_new_bool(ok);
}
static MP_DEFINE_CONST_FUN_OBJ_KW(audio_play_obj, 1, audio_play);

/* stop(): what waits is dropped, what sounds fades out quickly. */
static mp_obj_t audio_stop(void)
{
    if (!s_open)
        return mp_const_none;
    td_audio_lock();
    for (int i = 0; i < s_npending; i++)
        if (s_pending[i].wave == W_CLIP)
            s_clips[s_pending[i].clip].done = 1;
    s_npending = 0;
    uint32_t fade = TD_AUDIO_RATE / 100;
    for (int i = 0; i < s_nvoices; i++)
    {
        voice_t *v = &s_voices[i];
        if (v->wave == W_CLIP)
        {
            s_clips[v->clip].done = 1;
            s_voices[i--] = s_voices[--s_nvoices];
            continue;
        }
        if (v->age < v->gate)
        {
            v->rel_level = envelope(v, v->age);
            v->gate = v->age;
        }
        else if (v->age - v->gate < v->release)
            v->rel_level *= 1.0f - (float)(v->age - v->gate) / (float)v->release;
        v->gate = v->age;
        v->release = fade;
    }
    free_clips(false);
    td_audio_unlock();
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_0(audio_stop_obj, audio_stop);

/* time() -> ms on the audio clock: what is heard now. */
static mp_obj_t audio_time(void)
{
    ensure_open();
    td_audio_lock();
    uint64_t t = s_now > (uint64_t)s_latency ? s_now - (uint64_t)s_latency : 0;
    td_audio_unlock();
    return mp_obj_new_int((mp_int_t)(t * 1000 / TD_AUDIO_RATE));
}
static MP_DEFINE_CONST_FUN_OBJ_0(audio_time_obj, audio_time);

/* busy() -> notes and sounds playing or waiting. */
static mp_obj_t audio_busy(void)
{
    if (!s_open)
        return MP_OBJ_NEW_SMALL_INT(0);
    ensure_open();
    td_audio_lock();
    int n = s_nvoices + s_npending;
    free_clips(false);
    td_audio_unlock();
    return MP_OBJ_NEW_SMALL_INT(n);
}
static MP_DEFINE_CONST_FUN_OBJ_0(audio_busy_obj, audio_busy);

/* available() -> True when the sound plays on a device. */
static mp_obj_t audio_available(void)
{
    ensure_open();
    return mp_obj_new_bool(s_device);
}
static MP_DEFINE_CONST_FUN_OBJ_0(audio_available_obj, audio_available);

/* volume() -> the master volume; volume(v) sets it (0..1). */
static mp_obj_t audio_volume(size_t n_args, const mp_obj_t *args)
{
    if (n_args)
    {
        float v = (float)mp_obj_get_float(args[0]);
        td_audio_lock();
        s_master = clamp01(v);
        td_audio_unlock();
    }
    return mp_obj_new_float(s_master);
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(audio_volume_obj, 0, 1, audio_volume);

static const mp_rom_map_elem_t audio_globals_table[] = {
    {MP_ROM_QSTR(MP_QSTR___name__), MP_ROM_QSTR(MP_QSTR_audio)},
    {MP_ROM_QSTR(MP_QSTR_note), MP_ROM_PTR(&audio_note_obj)},
    {MP_ROM_QSTR(MP_QSTR_play), MP_ROM_PTR(&audio_play_obj)},
    {MP_ROM_QSTR(MP_QSTR_stop), MP_ROM_PTR(&audio_stop_obj)},
    {MP_ROM_QSTR(MP_QSTR_time), MP_ROM_PTR(&audio_time_obj)},
    {MP_ROM_QSTR(MP_QSTR_busy), MP_ROM_PTR(&audio_busy_obj)},
    {MP_ROM_QSTR(MP_QSTR_available), MP_ROM_PTR(&audio_available_obj)},
    {MP_ROM_QSTR(MP_QSTR_volume), MP_ROM_PTR(&audio_volume_obj)},
    {MP_ROM_QSTR(MP_QSTR_RATE), MP_ROM_INT(TD_AUDIO_RATE)},
};
static MP_DEFINE_CONST_DICT(audio_globals, audio_globals_table);

const mp_obj_module_t td_py_audio_module = {
    .base = {&mp_type_module},
    .globals = (mp_obj_dict_t *)&audio_globals,
};
MP_REGISTER_MODULE(MP_QSTR_audio, td_py_audio_module);
