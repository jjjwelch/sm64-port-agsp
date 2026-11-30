/* audio_alsa_arm.c -- sound on the console: ALSA, opened by dlopen (the console has libasound.so.2; the static SDL
 * has no audio driver of its own).  "default" first, then plughw:0,0 and hw:0,0, retried for a few seconds because
 * the frontend that launched the game can still hold the device for a moment.  Replaces src/pc/audio/audio_alsa.c. */
#ifdef TARGET_ARM
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <unistd.h>
#include <time.h>
#include "../audio/audio_api.h"
#include "arm_platform.h"

typedef struct snd_pcm snd_pcm_t;
static int (*p_open)(snd_pcm_t **, const char *, int, int);
static int (*p_set_params)(snd_pcm_t *, int fmt, int access, unsigned ch, unsigned rate, int resample, unsigned latency);
static long (*p_writei)(snd_pcm_t *, const void *, unsigned long);
static int (*p_recover)(snd_pcm_t *, int err, int silent);
static int (*p_close)(snd_pcm_t *);
static int (*p_delay)(snd_pcm_t *, long *);

static snd_pcm_t *sPcm;
static unsigned sLatencyUs = 160000;
static int sDesired = 2400;       /* frames the game keeps queued: a late frame must not run the device dry */
static int sFails;
static uint64_t sNextTry;

static int try_open(void) {
    static const char *names[] = { "default", "plughw:0,0", "hw:0,0" };
    static void *lib;
    int i;

    if (!lib) {
        lib = dlopen("libasound.so.2", RTLD_NOW);
        if (!lib) lib = dlopen("libasound.so", RTLD_NOW);
        if (!lib) { arm_log("audio: libasound not found\n"); return -1; }
        *(void **)&p_open = dlsym(lib, "snd_pcm_open");
        *(void **)&p_set_params = dlsym(lib, "snd_pcm_set_params");
        *(void **)&p_writei = dlsym(lib, "snd_pcm_writei");
        *(void **)&p_recover = dlsym(lib, "snd_pcm_recover");
        *(void **)&p_close = dlsym(lib, "snd_pcm_close");
        *(void **)&p_delay = dlsym(lib, "snd_pcm_delay");
    }
    if (!p_open || !p_set_params || !p_writei || !p_recover) return -1;
    for (i = 0; i < 3; i++) {
        snd_pcm_t *h = NULL;
        /* SND_PCM_STREAM_PLAYBACK 0, mode 0; format S16_LE 2, access RW_INTERLEAVED 3 */
        if (p_open(&h, names[i], 0, 0) < 0 || h == NULL) {
            if (sFails < 3) arm_log("audio: cannot open \"%s\"\n", names[i]);
            sFails++;
            continue;
        }
        if (p_set_params(h, 2, 3, 2, 32000, 1, sLatencyUs) < 0) {
            arm_log("audio: \"%s\" refused 32000 Hz stereo\n", names[i]);
            if (p_close) p_close(h);
            continue;
        }
        sPcm = h;
        {   /* start with some silence queued, so the first late frame does not underrun */
            static int16_t sil[1600 * 2];
            int n;
            for (n = 0; n < 3 && p_writei(sPcm, sil, 1600) > 0; n++) {}
        }
        arm_log("audio: opened \"%s\" at 32000 Hz\n", names[i]);
        return 0;
    }
    return -1;
}

static bool audio_alsa_init(void) {
    int tries;
    sLatencyUs = (unsigned)arm_cfg_int("audiolatency", 160000);
    sDesired = arm_cfg_int("audiobuffer", 2400);
    if (sDesired < 1100) sDesired = 1100;
    for (tries = 0; tries < 4; tries++) {
        if (try_open() == 0) return true;
        usleep(250000);
    }
    arm_log("audio: no ALSA device, trying again while the game runs\n");
    return true;                        /* keep going silently; play() keeps trying */
}

static int audio_alsa_buffered(void) {
    long d = 0;
    if (!sPcm || !p_delay || p_delay(sPcm, &d) < 0 || d < 0) return 0;
    return (int)d;
}

static int audio_alsa_get_desired_buffered(void) {
    return sDesired;
}

static void audio_alsa_play(const uint8_t *buf, size_t len) {
    long frames = (long)(len / 4), r;
    if (!sPcm) {
        uint64_t now = arm_now_ms();
        if (now >= sNextTry) { sNextTry = now + 1000; try_open(); }
        if (!sPcm) { usleep(len / 4 * 1000000 / 32000); return; }       /* no device: keep the game's pace */
    }
    r = p_writei(sPcm, buf, frames);
    if (r < 0) {
        p_recover(sPcm, (int)r, 1);
        r = p_writei(sPcm, buf, frames);
        if (r < 0) p_recover(sPcm, (int)r, 1);
    }
}

struct AudioAPI audio_alsa = { audio_alsa_init, audio_alsa_buffered, audio_alsa_get_desired_buffered, audio_alsa_play };
#endif
