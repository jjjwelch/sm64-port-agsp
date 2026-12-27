#include <stdio.h>
#include <string.h>
#include "lib/src/libultra_internal.h"
#include "macros.h"

#ifdef TARGET_WEB
#include <emscripten.h>
#endif

extern OSMgrArgs piMgrArgs;

u64 osClockRate = 62500000;

s32 osPiStartDma(UNUSED OSIoMesg *mb, UNUSED s32 priority, UNUSED s32 direction,
                 uintptr_t devAddr, void *vAddr, size_t nbytes,
                 UNUSED OSMesgQueue *mq) {
    memcpy(vAddr, (const void *) devAddr, nbytes);
    return 0;
}

void osCreateMesgQueue(OSMesgQueue *mq, OSMesg *msgBuf, s32 count) {
    mq->validCount = 0;
    mq->first = 0;
    mq->msgCount = count;
    mq->msg = msgBuf;
    return;
}

void osSetEventMesg(UNUSED OSEvent e, UNUSED OSMesgQueue *mq, UNUSED OSMesg msg) {
}
s32 osJamMesg(UNUSED OSMesgQueue *mq, UNUSED OSMesg msg, UNUSED s32 flag) {
    return 0;
}
s32 osSendMesg(UNUSED OSMesgQueue *mq, UNUSED OSMesg msg, UNUSED s32 flag) {
#if defined(VERSION_EU) || defined(VERSION_SH)
    s32 index;
    if (mq->validCount >= mq->msgCount) {
        return -1;
    }
    index = (mq->first + mq->validCount) % mq->msgCount;
    mq->msg[index] = msg;
    mq->validCount++;
#endif
    return 0;
}
s32 osRecvMesg(UNUSED OSMesgQueue *mq, UNUSED OSMesg *msg, UNUSED s32 flag) {
#if defined(VERSION_EU) || defined(VERSION_SH)
    if (mq->validCount == 0) {
        return -1;
    }
    if (msg != NULL) {
        *msg = *(mq->first + mq->msg);
    }
    mq->first = (mq->first + 1) % mq->msgCount;
    mq->validCount--;
#endif
    return 0;
}

uintptr_t osVirtualToPhysical(void *addr) {
    return (uintptr_t) addr;
}

void osCreateViManager(UNUSED OSPri pri) {
}
void osViSetMode(UNUSED OSViMode *mode) {
}
void osViSetEvent(UNUSED OSMesgQueue *mq, UNUSED OSMesg msg, UNUSED u32 retraceCount) {
}
void osViBlack(UNUSED u8 active) {
}
void osViSetSpecialFeatures(UNUSED u32 func) {
}
void osViSwapBuffer(UNUSED void *vaddr) {
}

OSTime osGetTime(void) {
    return 0;
}

void osWritebackDCacheAll(void) {
}

void osWritebackDCache(UNUSED void *a, UNUSED size_t b) {
}

void osInvalDCache(UNUSED void *a, UNUSED size_t b) {
}

u32 osGetCount(void) {
    static u32 counter;
    return counter++;
}

s32 osAiSetFrequency(u32 freq) {
    u32 a1;
    s32 a2;
    u32 D_8033491C;

#ifdef VERSION_EU
    D_8033491C = 0x02E6025C;
#else
    D_8033491C = 0x02E6D354;
#endif

    a1 = D_8033491C / (float) freq + .5f;

    if (a1 < 0x84) {
        return -1;
    }

    a2 = (a1 / 66) & 0xff;
    if (a2 > 16) {
        a2 = 16;
    }

    return D_8033491C / (s32) a1;
}

s32 osEepromProbe(UNUSED OSMesgQueue *mq) {
    return 1;
}

#ifdef TARGET_ARM
/* The save file is kept in memory and written by a background thread: a write to the SD card can take longer than a
 * frame (and than the sound buffer), and the game saves in the middle of play and in the pause menu. */
#include <pthread.h>
#include <unistd.h>
#include <fcntl.h>
static u8 sSaveCache[512];
static int sSaveHave, sSavePending, sSaveThread;
static pthread_mutex_t sSaveMu = PTHREAD_MUTEX_INITIALIZER;

static int arm_save_load(u8 *out) {
    int have;
    pthread_mutex_lock(&sSaveMu);
    if (!sSaveHave) {
        FILE *fp = fopen("sm64_save_file.bin", "rb");
        if (fp) {
            if (fread(sSaveCache, 1, 512, fp) == 512) sSaveHave = 1;
            fclose(fp);
        }
    }
    have = sSaveHave;
    if (have) memcpy(out, sSaveCache, 512);
    pthread_mutex_unlock(&sSaveMu);
    return have;
}

/* Written beside the old file, forced out to the card, and only then put in its place: when the power is cut in the
 * middle, either the old save or the new one is there, whole. */
static void arm_save_write(const u8 *content) {
    FILE *fp = fopen("sm64_save_file.tmp", "wb");
    int ok = 0;
    if (fp) {
        ok = fwrite(content, 1, 512, fp) == 512 && fflush(fp) == 0 && fsync(fileno(fp)) == 0;
        if (fclose(fp) != 0) ok = 0;
    }
    if (ok && rename("sm64_save_file.tmp", "sm64_save_file.bin") == 0) {
        int d = open(".", O_RDONLY);
        if (d >= 0) { fsync(d); close(d); }
        return;
    }
    fp = fopen("sm64_save_file.bin", "wb"); /* that did not work: straight into the file, as before */
    if (fp) {
        if (fwrite(content, 1, 512, fp) != 512) fprintf(stderr, "save: the file could not be written\n");
        fflush(fp);
        fsync(fileno(fp));
        fclose(fp);
    } else fprintf(stderr, "save: the file could not be opened for writing\n");
}

static void *arm_save_thread(void *arg) {
    (void)arg;
    for (;;) {
        u8 copy[512];
        pthread_mutex_lock(&sSaveMu);
        if (!sSavePending) { sSaveThread = 0; pthread_mutex_unlock(&sSaveMu); return NULL; }
        sSavePending = 0;
        memcpy(copy, sSaveCache, 512);
        pthread_mutex_unlock(&sSaveMu);
        arm_save_write(copy);
    }
}

static void arm_save_store(const u8 *content) {
    pthread_mutex_lock(&sSaveMu);
    memcpy(sSaveCache, content, 512);
    sSaveHave = 1;
    sSavePending = 1;
    if (!sSaveThread) {
        pthread_t th;
        if (pthread_create(&th, NULL, arm_save_thread, NULL) == 0) { sSaveThread = 1; pthread_detach(th); }
        else { /* no thread: write here */
            sSavePending = 0;
            arm_save_write(sSaveCache);
        }
    }
    pthread_mutex_unlock(&sSaveMu);
}

/* the program is about to exit: let a save in flight finish */
void arm_save_flush(void) {
    int i;
    for (i = 0; i < 200; i++) {
        int busy;
        pthread_mutex_lock(&sSaveMu);
        busy = sSavePending || sSaveThread;
        pthread_mutex_unlock(&sSaveMu);
        if (!busy) break;
        usleep(10000);
    }
}
#endif

s32 osEepromLongRead(UNUSED OSMesgQueue *mq, u8 address, u8 *buffer, int nbytes) {
    u8 content[512];
    s32 ret = -1;

#ifdef TARGET_WEB
    if (EM_ASM_INT({
        var s = localStorage.sm64_save_file;
        if (s && s.length === 684) {
            try {
                var binary = atob(s);
                if (binary.length === 512) {
                    for (var i = 0; i < 512; i++) {
                        HEAPU8[$0 + i] = binary.charCodeAt(i);
                    }
                    return 1;
                }
            } catch (e) {
            }
        }
        return 0;
    }, content)) {
        memcpy(buffer, content + address * 8, nbytes);
        ret = 0;
    }
#elif defined(TARGET_ARM)
    if (!arm_save_load(content)) {
        return -1;
    }
    memcpy(buffer, content + address * 8, nbytes);
    ret = 0;
#else
    FILE *fp = fopen("sm64_save_file.bin", "rb");
    if (fp == NULL) {
        return -1;
    }
    if (fread(content, 1, 512, fp) == 512) {
        memcpy(buffer, content + address * 8, nbytes);
        ret = 0;
    }
    fclose(fp);
#endif
    return ret;
}

s32 osEepromLongWrite(UNUSED OSMesgQueue *mq, u8 address, u8 *buffer, int nbytes) {
    u8 content[512] = {0};
    if (address != 0 || nbytes != 512) {
        osEepromLongRead(mq, 0, content, 512);
    }
    memcpy(content + address * 8, buffer, nbytes);

#ifdef TARGET_WEB
    EM_ASM({
        var str = "";
        for (var i = 0; i < 512; i++) {
            str += String.fromCharCode(HEAPU8[$0 + i]);
        }
        localStorage.sm64_save_file = btoa(str);
    }, content);
    s32 ret = 0;
#elif defined(TARGET_ARM)
    arm_save_store(content);
    s32 ret = 0;
#else
    FILE* fp = fopen("sm64_save_file.bin", "wb");
    if (fp == NULL) {
        return -1;
    }
    s32 ret = fwrite(content, 1, 512, fp) == 512 ? 0 : -1;
    fclose(fp);
#endif
    return ret;
}

s32 gNumVblanks;

s32 osMotorInit(UNUSED OSMesgQueue *mq, UNUSED void *pfs, UNUSED int channel) {
    return 0;
}

s32 osMotorStart(UNUSED void *pfs) {
    return 0;
}

s32 osMotorStop(UNUSED void *pfs) {
    return 0;
}

OSPiHandle *osCartRomInit(void) {
    static OSPiHandle handle;
    return &handle;
}

OSPiHandle *osDriveRomInit(void) {
    static OSPiHandle handle;
    return &handle;
}

s32 osEPiStartDma(UNUSED OSPiHandle *pihandle, OSIoMesg *mb, UNUSED s32 direction) {
    memcpy(mb->dramAddr, (const void *) mb->devAddr, mb->size);
    osSendMesg(mb->hdr.retQueue, mb, OS_MESG_NOBLOCK);
}
