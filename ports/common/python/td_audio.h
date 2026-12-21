/*
 * td_audio.h - sound output for the `audio` Python module (td_py_audio.c).
 *
 * The module's synthesizer mixes mono 16-bit samples; a backend plays
 * them. A backend runs its own thread (or the system's) and asks for
 * samples with fill(). td_audio_host.c has the PC backends (Windows
 * waveOut, macOS AudioQueue, Linux ALSA); a board without one gets none
 * and the module keeps time silently.
 */
#ifndef TD_AUDIO_H
#define TD_AUDIO_H

#include <stdint.h>

typedef void (*td_audio_fill_fn)(int16_t *out, int frames);

typedef struct td_audio_backend
{
    const char *name;
    /* Starts playing at `rate` samples a second, calling fill() for more.
     * *latency: frames between fill() and the speaker. 0 on success. */
    int (*open)(int rate, td_audio_fill_fn fill, int *latency);
    void (*close)(void); /* stops; fill() is not called after it returns */
} td_audio_backend_t;

/* The system's backend, or NULL (none, or TD_AUDIO=off in the environment). */
const td_audio_backend_t *td_audio_backend(void);

/* fill() runs with this lock held; the module takes it to change voices. */
void td_audio_lock(void);
void td_audio_unlock(void);

#endif
