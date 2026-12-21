/*
 * td_audio_host.c - the PC programs' sound for the `audio` module
 * (td_audio.h): Windows waveOut, macOS AudioQueue, Linux ALSA (libasound,
 * loaded when first used, so TinyDesk runs without it). Elsewhere, or with
 * TD_AUDIO=off in the environment (the simulator's default), there is none.
 * TD_AUDIO=wav:FILE writes the sound to a WAV file instead, in real time:
 * for tests, which check what would have played.
 */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#include <windows.h>
#endif

#include "td_audio.h"

static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;

void td_audio_lock(void)
{
    pthread_mutex_lock(&s_lock);
}

void td_audio_unlock(void)
{
    pthread_mutex_unlock(&s_lock);
}

#define FRAMES 1024 /* a buffer: 23 ms at 44.1 kHz */

/* ------------------------------------------------------------- Windows */
#if defined(_WIN32)
#include <windows.h>
#include <mmsystem.h>

#define BUFFERS 4

static HWAVEOUT s_out;
static HANDLE s_event, s_thread;
static WAVEHDR s_hdr[BUFFERS];
static int16_t s_buf[BUFFERS][FRAMES];
static volatile LONG s_quit;
static td_audio_fill_fn s_fill;

static DWORD WINAPI wave_thread(LPVOID arg)
{
    (void)arg;
    while (!s_quit)
    {
        WaitForSingleObject(s_event, 100);
        for (int i = 0; i < BUFFERS && !s_quit; i++)
            if (s_hdr[i].dwFlags & WHDR_DONE)
            {
                s_fill(s_buf[i], FRAMES);
                s_hdr[i].dwFlags &= ~(DWORD)WHDR_DONE;
                waveOutWrite(s_out, &s_hdr[i], sizeof(WAVEHDR));
            }
    }
    return 0;
}

static int wave_open(int rate, td_audio_fill_fn fill, int *latency)
{
    WAVEFORMATEX fmt;
    memset(&fmt, 0, sizeof(fmt));
    fmt.wFormatTag = WAVE_FORMAT_PCM;
    fmt.nChannels = 1;
    fmt.nSamplesPerSec = (DWORD)rate;
    fmt.wBitsPerSample = 16;
    fmt.nBlockAlign = 2;
    fmt.nAvgBytesPerSec = (DWORD)rate * 2;
    s_event = CreateEvent(NULL, FALSE, FALSE, NULL);
    if (!s_event)
        return -1;
    if (waveOutOpen(&s_out, WAVE_MAPPER, &fmt, (DWORD_PTR)s_event, 0, CALLBACK_EVENT) != MMSYSERR_NOERROR)
    {
        CloseHandle(s_event);
        return -1;
    }
    s_fill = fill;
    s_quit = 0;
    for (int i = 0; i < BUFFERS; i++)
    {
        memset(&s_hdr[i], 0, sizeof(WAVEHDR));
        s_hdr[i].lpData = (LPSTR)s_buf[i];
        s_hdr[i].dwBufferLength = FRAMES * sizeof(int16_t);
        waveOutPrepareHeader(s_out, &s_hdr[i], sizeof(WAVEHDR));
        fill(s_buf[i], FRAMES);
        waveOutWrite(s_out, &s_hdr[i], sizeof(WAVEHDR));
    }
    s_thread = CreateThread(NULL, 0, wave_thread, NULL, 0, NULL);
    if (!s_thread)
    {
        waveOutReset(s_out);
        waveOutClose(s_out);
        CloseHandle(s_event);
        return -1;
    }
    SetThreadPriority(s_thread, THREAD_PRIORITY_TIME_CRITICAL);
    *latency = BUFFERS * FRAMES;
    return 0;
}

static void wave_close(void)
{
    InterlockedExchange(&s_quit, 1);
    SetEvent(s_event);
    WaitForSingleObject(s_thread, INFINITE);
    CloseHandle(s_thread);
    waveOutReset(s_out);
    for (int i = 0; i < BUFFERS; i++)
        waveOutUnprepareHeader(s_out, &s_hdr[i], sizeof(WAVEHDR));
    waveOutClose(s_out);
    CloseHandle(s_event);
}

static const td_audio_backend_t s_backend = {"waveOut", wave_open, wave_close};

/* --------------------------------------------------------------- macOS */
#elif defined(__APPLE__)
#include <AudioToolbox/AudioToolbox.h>

#define BUFFERS 3

static AudioQueueRef s_queue;
static td_audio_fill_fn s_fill;

static void queue_callback(void *data, AudioQueueRef q, AudioQueueBufferRef b)
{
    (void)data;
    s_fill((int16_t *)b->mAudioData, FRAMES);
    b->mAudioDataByteSize = FRAMES * sizeof(int16_t);
    AudioQueueEnqueueBuffer(q, b, 0, NULL);
}

static int queue_open(int rate, td_audio_fill_fn fill, int *latency)
{
    AudioStreamBasicDescription fmt;
    memset(&fmt, 0, sizeof(fmt));
    fmt.mSampleRate = rate;
    fmt.mFormatID = kAudioFormatLinearPCM;
    fmt.mFormatFlags = kLinearPCMFormatFlagIsSignedInteger | kLinearPCMFormatFlagIsPacked;
    fmt.mBytesPerPacket = 2;
    fmt.mFramesPerPacket = 1;
    fmt.mBytesPerFrame = 2;
    fmt.mChannelsPerFrame = 1;
    fmt.mBitsPerChannel = 16;
    s_fill = fill;
    /* no run loop: the queue calls back on its own thread */
    if (AudioQueueNewOutput(&fmt, queue_callback, NULL, NULL, NULL, 0, &s_queue) != noErr)
        return -1;
    for (int i = 0; i < BUFFERS; i++)
    {
        AudioQueueBufferRef b;
        if (AudioQueueAllocateBuffer(s_queue, FRAMES * sizeof(int16_t), &b) != noErr)
        {
            AudioQueueDispose(s_queue, true);
            return -1;
        }
        queue_callback(NULL, s_queue, b);
    }
    if (AudioQueueStart(s_queue, NULL) != noErr)
    {
        AudioQueueDispose(s_queue, true);
        return -1;
    }
    *latency = BUFFERS * FRAMES;
    return 0;
}

static void queue_close(void)
{
    AudioQueueStop(s_queue, true);
    AudioQueueDispose(s_queue, true);
}

static const td_audio_backend_t s_backend = {"AudioQueue", queue_open, queue_close};

/* --------------------------------------------------------------- Linux */
#elif defined(__linux__)
#include <dlfcn.h>

typedef struct snd_pcm snd_pcm_t;
#define PCM_PLAYBACK          0
#define PCM_FORMAT_S16_LE     2
#define PCM_ACCESS_RW_INTERLV 3
#define LATENCY_US            70000

static struct
{
    void *lib;
    int (*open)(snd_pcm_t **, const char *, int, int);
    int (*set_params)(snd_pcm_t *, int, int, unsigned, unsigned, int, unsigned);
    long (*writei)(snd_pcm_t *, const void *, unsigned long);
    int (*recover)(snd_pcm_t *, int, int);
    int (*drop)(snd_pcm_t *);
    int (*close)(snd_pcm_t *);
} s_alsa;

/* ALSA prints its errors to stderr, over TinyDesk's screen: not with this. */
static void alsa_quiet(const char *file, int line, const char *function, int err, const char *fmt, ...)
{
    (void)file, (void)line, (void)function, (void)err, (void)fmt;
}

static snd_pcm_t *s_pcm;
static pthread_t s_thread;
static volatile int s_quit;
static td_audio_fill_fn s_fill;

static int alsa_load(void)
{
    if (s_alsa.lib)
        return 0;
    void *lib = dlopen("libasound.so.2", RTLD_NOW);
    if (!lib)
        return -1;
    *(void **)&s_alsa.open = dlsym(lib, "snd_pcm_open");
    *(void **)&s_alsa.set_params = dlsym(lib, "snd_pcm_set_params");
    *(void **)&s_alsa.writei = dlsym(lib, "snd_pcm_writei");
    *(void **)&s_alsa.recover = dlsym(lib, "snd_pcm_recover");
    *(void **)&s_alsa.drop = dlsym(lib, "snd_pcm_drop");
    *(void **)&s_alsa.close = dlsym(lib, "snd_pcm_close");
    int (*set_handler)(void (*)(const char *, int, const char *, int, const char *, ...));
    *(void **)&set_handler = dlsym(lib, "snd_lib_error_set_handler");
    if (set_handler)
        set_handler(alsa_quiet);
    if (!s_alsa.open || !s_alsa.set_params || !s_alsa.writei || !s_alsa.recover || !s_alsa.drop || !s_alsa.close)
    {
        dlclose(lib);
        return -1;
    }
    s_alsa.lib = lib;
    return 0;
}

static void *alsa_thread(void *arg)
{
    (void)arg;
    static int16_t buf[FRAMES / 2];
    while (!s_quit)
    {
        s_fill(buf, FRAMES / 2);
        long n = s_alsa.writei(s_pcm, buf, FRAMES / 2);
        if (n < 0 && s_alsa.recover(s_pcm, (int)n, 1) < 0)
            break;
    }
    return NULL;
}

static int alsa_open(int rate, td_audio_fill_fn fill, int *latency)
{
    if (alsa_load() != 0 || s_alsa.open(&s_pcm, "default", PCM_PLAYBACK, 0) < 0)
        return -1;
    if (s_alsa.set_params(s_pcm, PCM_FORMAT_S16_LE, PCM_ACCESS_RW_INTERLV, 1, (unsigned)rate, 1, LATENCY_US) < 0)
    {
        s_alsa.close(s_pcm);
        return -1;
    }
    s_fill = fill;
    s_quit = 0;
    if (pthread_create(&s_thread, NULL, alsa_thread, NULL) != 0)
    {
        s_alsa.close(s_pcm);
        return -1;
    }
    *latency = (int)((long)rate * LATENCY_US / 1000000) + FRAMES / 2;
    return 0;
}

static void alsa_close(void)
{
    s_quit = 1;
    pthread_join(s_thread, NULL);
    s_alsa.drop(s_pcm);
    s_alsa.close(s_pcm);
}

static const td_audio_backend_t s_backend = {"ALSA", alsa_open, alsa_close};

#define HAVE_BACKEND 1
#endif

#if defined(_WIN32) || defined(__APPLE__)
#define HAVE_BACKEND 1
#endif

/* ------------------------------------------- TD_AUDIO=wav:FILE, tests */

static FILE *s_wav;
static pthread_t s_wav_thread;
static volatile int s_wav_quit;
static td_audio_fill_fn s_wav_fill;
static uint32_t s_wav_frames;
static int s_wav_rate;

static void wav_header(uint32_t frames)
{
    uint8_t h[44];
    uint32_t bytes = frames * 2, rate = (uint32_t)s_wav_rate, v[] = {36 + bytes, 16, rate, rate * 2, bytes};
    memcpy(h, "RIFF\0\0\0\0WAVEfmt \0\0\0\0\1\0\1\0\0\0\0\0\0\0\0\0\2\0\20\0data\0\0\0\0", 44);
    const int at[] = {4, 16, 24, 28, 40};
    for (int i = 0; i < 5; i++)
        for (int b = 0; b < 4; b++)
            h[at[i] + b] = (uint8_t)(v[i] >> (8 * b));
    fseek(s_wav, 0, SEEK_SET);
    fwrite(h, 1, sizeof(h), s_wav);
    fseek(s_wav, 0, SEEK_END);
}

static void *wav_thread(void *arg)
{
    (void)arg;
    int16_t buf[FRAMES];
    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    while (!s_wav_quit)
    {
        /* as many frames as a sound card would have taken by now */
        struct timespec t;
        clock_gettime(CLOCK_MONOTONIC, &t);
        double secs = (double)(t.tv_sec - t0.tv_sec) + (double)(t.tv_nsec - t0.tv_nsec) / 1e9;
        while ((double)s_wav_frames + FRAMES <= secs * s_wav_rate)
        {
            s_wav_fill(buf, FRAMES);
            fwrite(buf, sizeof(int16_t), FRAMES, s_wav);
            s_wav_frames += FRAMES;
        }
#ifdef _WIN32
        Sleep(5);
#else
        struct timespec nap = {0, 5000000};
        nanosleep(&nap, NULL);
#endif
    }
    return NULL;
}

static int wav_open(int rate, td_audio_fill_fn fill, int *latency)
{
    const char *path = getenv("TD_AUDIO") + 4;
    s_wav = fopen(path, "wb");
    if (!s_wav)
        return -1;
    s_wav_rate = rate;
    s_wav_fill = fill;
    s_wav_frames = 0;
    s_wav_quit = 0;
    wav_header(0);
    if (pthread_create(&s_wav_thread, NULL, wav_thread, NULL) != 0)
    {
        fclose(s_wav);
        return -1;
    }
    *latency = FRAMES;
    return 0;
}

static void wav_close(void)
{
    s_wav_quit = 1;
    pthread_join(s_wav_thread, NULL);
    wav_header(s_wav_frames);
    fclose(s_wav);
}

static const td_audio_backend_t s_wav_backend = {"WAV file", wav_open, wav_close};

const td_audio_backend_t *td_audio_backend(void)
{
    const char *e = getenv("TD_AUDIO");
    if (e && strncmp(e, "wav:", 4) == 0 && e[4])
        return &s_wav_backend;
    if (e && (strcmp(e, "off") == 0 || strcmp(e, "0") == 0))
        return NULL;
#ifdef HAVE_BACKEND
    return &s_backend;
#else
    return NULL;
#endif
}
