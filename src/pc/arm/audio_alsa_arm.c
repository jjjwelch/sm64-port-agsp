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
#include <pthread.h>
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

/* The sound device is written by its own thread. The game thread only copies into a ring, so a stall in the device
 * (the 50-90 ms "sound" slow frames in the logs) no longer holds the picture up; the ring is what absorbs it. */
#define RING_FRAMES 8192
static int16_t sRing[RING_FRAMES * 2];
static unsigned sHead, sCount;                  /* frames */
static pthread_mutex_t sMu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t sData = PTHREAD_COND_INITIALIZER, sSpace = PTHREAD_COND_INITIALIZER;
static volatile int sDevFill;                   /* frames in the device, as the writer last saw them */
static int sThread;

static void write_dev(const int16_t *buf, long frames) {
    long r = p_writei(sPcm, buf, frames);
    if (r < 0) {
        p_recover(sPcm, (int)r, 1);
        r = p_writei(sPcm, buf, frames);
        if (r < 0) p_recover(sPcm, (int)r, 1);
    }
}

static void *writer(void *arg) {
    static int16_t chunk[544 * 2];
    (void)arg;
    for (;;) {
        unsigned n, i;
        long d = 0;
        pthread_mutex_lock(&sMu);
        while (sCount == 0) pthread_cond_wait(&sData, &sMu);
        n = sCount > 544 ? 544 : sCount;
        for (i = 0; i < n; i++) {
            unsigned k = (sHead + i) % RING_FRAMES;
            chunk[i * 2] = sRing[k * 2]; chunk[i * 2 + 1] = sRing[k * 2 + 1];
        }
        sHead = (sHead + n) % RING_FRAMES; sCount -= n;
        pthread_cond_signal(&sSpace);
        pthread_mutex_unlock(&sMu);
        if (sPcm) {
            write_dev(chunk, (long)n);
            sDevFill = (p_delay && p_delay(sPcm, &d) >= 0 && d > 0) ? (int)d : 0;
        }
    }
    return NULL;
}

static int audio_alsa_buffered(void) {
    int n;
    pthread_mutex_lock(&sMu);
    n = (int)sCount;
    pthread_mutex_unlock(&sMu);
    return n + sDevFill;
}

static int audio_alsa_get_desired_buffered(void) {
    return sDesired;
}

static void audio_alsa_play(const uint8_t *buf, size_t len) {
    unsigned frames = (unsigned)(len / 4), i;
    const int16_t *src = (const int16_t *)buf;
    if (!sPcm) {
        uint64_t now = arm_now_ms();
        if (now >= sNextTry) { sNextTry = now + 1000; try_open(); }
        if (!sPcm) { usleep(len / 4 * 1000000 / 32000); return; }       /* no device: keep the game's pace */
    }
    if (!sThread) {
        pthread_t t;
        sThread = 1;
        if (pthread_create(&t, NULL, writer, NULL) == 0) pthread_detach(t);
        else sThread = -1;
    }
    if (sThread < 0) { write_dev(src, (long)frames); return; }
    pthread_mutex_lock(&sMu);
    while (RING_FRAMES - sCount < frames) {         /* full: the device is far behind; wait for it */
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 100000000;
        if (ts.tv_nsec >= 1000000000) { ts.tv_sec++; ts.tv_nsec -= 1000000000; }
        if (pthread_cond_timedwait(&sSpace, &sMu, &ts) != 0) { sHead = 0; sCount = 0; break; }
    }
    for (i = 0; i < frames; i++) {
        unsigned k = (sHead + sCount + i) % RING_FRAMES;
        sRing[k * 2] = src[i * 2]; sRing[k * 2 + 1] = src[i * 2 + 1];
    }
    sCount += frames;
    pthread_cond_signal(&sData);
    pthread_mutex_unlock(&sMu);
}

struct AudioAPI audio_alsa = { audio_alsa_init, audio_alsa_buffered, audio_alsa_get_desired_buffered, audio_alsa_play };
#endif
