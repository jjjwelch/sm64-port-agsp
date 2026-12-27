/* arm_platform.c -- the console's side of the port: the sm64.ini file, the log, and the way out
 * (Home held for a second). Window and GL context are in gfx_arm.c, pads in controller_arm.c. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <fcntl.h>
#include <unistd.h>
#include <dirent.h>
#include <time.h>
#include <sys/ioctl.h>
#include <linux/input.h>
#include "arm_platform.h"

/* ---- ini: "key=value" lines, '#' comments */
static struct { char key[32]; char val[64]; } sIni[48];
static int sIniN, sIniDone;

static void ini_load(void) {
    FILE *f;
    char line[160];
    if (sIniDone) return;
    sIniDone = 1;
    f = fopen("sm64.ini", "r");
    if (!f) return;
    while (fgets(line, sizeof(line), f) && sIniN < 48) {
        char *eq, *e;
        if (line[0] == '#' || line[0] == ';' || line[0] == '[') continue;
        eq = strchr(line, '=');
        if (!eq) continue;
        *eq++ = 0;
        for (e = eq + strlen(eq); e > eq && (e[-1] == '\n' || e[-1] == '\r' || e[-1] == ' '); ) *--e = 0;
        while (*eq == ' ') eq++;
        snprintf(sIni[sIniN].key, sizeof(sIni[0].key), "%s", line);
        snprintf(sIni[sIniN].val, sizeof(sIni[0].val), "%s", eq);
        sIniN++;
    }
    fclose(f);
}

int arm_cfg_int(const char *key, int def) {
    int i;
    ini_load();
    for (i = 0; i < sIniN; i++)
        if (strcmp(sIni[i].key, key) == 0) return atoi(sIni[i].val);
    return def;
}

/* ---- log: everything the game prints (stdout/stderr) lands in sm64.log; the last run is kept as sm64.prev.log */
static FILE *sLog;

/* ---- crash report: where it died (addresses; the unstripped build resolves them), and what the game was doing */
#include <signal.h>
#include <ucontext.h>
extern short gCurrLevelNum;
extern short gCurrAreaIndex;
extern int main(int, char **);
static void log_flush(int blocking);
static void crash_handler(int sig, siginfo_t *si, void *uc_) {
    ucontext_t *uc = (ucontext_t *)uc_;
    char b[256];
    unsigned long *sp = (unsigned long *)uc->uc_mcontext.arm_sp, *p;
    int n, i = 0;
    log_flush(0);
    n = snprintf(b, sizeof(b), "\nCRASH: signal %d code %d addr %p  level %d area %d\n", sig, si->si_code, si->si_addr, (int)gCurrLevelNum, (int)gCurrAreaIndex);
    write(2, b, n);
    n = snprintf(b, sizeof(b), "CRASH: pc=%08lx lr=%08lx sp=%08lx fp=%08lx cpsr=%08lx main=%p\n", uc->uc_mcontext.arm_pc, uc->uc_mcontext.arm_lr,
                 uc->uc_mcontext.arm_sp, uc->uc_mcontext.arm_fp, uc->uc_mcontext.arm_cpsr, (void *)&main);
    write(2, b, n);
    n = snprintf(b, sizeof(b), "CRASH: r0=%08lx r1=%08lx r2=%08lx r3=%08lx r4=%08lx r5=%08lx r6=%08lx r7=%08lx r8=%08lx r9=%08lx r10=%08lx\n",
                 uc->uc_mcontext.arm_r0, uc->uc_mcontext.arm_r1, uc->uc_mcontext.arm_r2, uc->uc_mcontext.arm_r3, uc->uc_mcontext.arm_r4,
                 uc->uc_mcontext.arm_r5, uc->uc_mcontext.arm_r6, uc->uc_mcontext.arm_r7, uc->uc_mcontext.arm_r8, uc->uc_mcontext.arm_r9, uc->uc_mcontext.arm_r10);
    write(2, b, n);
    /* return-address candidates on the stack: words that point into the program's code */
    n = snprintf(b, sizeof(b), "CRASH: stack:");
    write(2, b, n);
    for (p = sp; p < sp + 2048 && i < 40; p++) {
        unsigned long v = *p;
        if (v >= (unsigned long)&main - 0x400000 && v < (unsigned long)&main + 0x400000 && (v & 1) == 0 && v > 0x10000) {
            n = snprintf(b, sizeof(b), " %08lx", v);
            write(2, b, n);
            i++;
        }
    }
    write(2, "\n", 1);
    _exit(128 + sig);
}

static void crash_install(void) {
    static char altstack[32768];
    stack_t ss;
    struct sigaction sa;
    ss.ss_sp = altstack; ss.ss_size = sizeof(altstack); ss.ss_flags = 0;
    sigaltstack(&ss, NULL);
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = crash_handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigaction(SIGSEGV, &sa, NULL); sigaction(SIGBUS, &sa, NULL); sigaction(SIGILL, &sa, NULL);
    sigaction(SIGFPE, &sa, NULL); sigaction(SIGABRT, &sa, NULL);
}

void arm_log_open(void) {
    if (sLog) return;
    rename("sm64.log", "sm64.prev.log");
    sLog = fopen("sm64.log", "w");
    if (!sLog) return;
    setvbuf(sLog, NULL, _IOLBF, 0);
    dup2(fileno(sLog), 1);
    dup2(fileno(sLog), 2);
    setvbuf(stdout, NULL, _IOLBF, 0);
    arm_log("Super Mario 64 console port\n");
    crash_install();
}

/* The log is written by a background thread: a write to the SD card can take tens of milliseconds, and a frame
 * that logged (a pad press, the fps line) would be a late frame. */
#include <pthread.h>
static char sRing[65536], sOut[65536];
static size_t sRingLen;
static pthread_mutex_t sRingMu = PTHREAD_MUTEX_INITIALIZER;
static int sFlusher;

static void log_flush(int blocking) {
    size_t n;
    if (!sLog) return;
    if (blocking) pthread_mutex_lock(&sRingMu);
    else if (pthread_mutex_trylock(&sRingMu) != 0) return;
    n = sRingLen;
    memcpy(sOut, sRing, n);
    sRingLen = 0;
    pthread_mutex_unlock(&sRingMu);
    if (n) { ssize_t w = write(fileno(sLog), sOut, n); (void)w; }
}

static void *log_thread(void *arg) {
    (void)arg;
    for (;;) { usleep(300000); log_flush(1); }
    return NULL;
}

void arm_log(const char *fmt, ...) {
    char tmp[512];
    int n;
    va_list ap;
    va_start(ap, fmt);
    n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n >= (int)sizeof(tmp)) n = sizeof(tmp) - 1;
    if (!sLog) { fwrite(tmp, 1, n, stderr); return; }
    pthread_mutex_lock(&sRingMu);
    if (sRingLen + n <= sizeof(sRing)) { memcpy(sRing + sRingLen, tmp, n); sRingLen += n; }
    pthread_mutex_unlock(&sRingMu);
    if (!sFlusher) {
        pthread_t th;
        sFlusher = 1;
        if (pthread_create(&th, NULL, log_thread, NULL) == 0) pthread_detach(th);
    }
}

uint64_t arm_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

extern void arm_save_flush(void);
extern void gfx_arm_quit(void);
void arm_exit_now(void) {
    static int quitting;
    if (quitting++) _exit(1);           /* (something went wrong on the way out) */
    gfx_arm_quit();                     /* the picture first: black, and held until RetroArch shows its own (hold_screen.c) */
    arm_log("exit\n");
    arm_save_flush();
    log_flush(1);
    _exit(0);
}

/* ---- Home: every input node with KEY_HOME (the console's button) or a pad's BTN_MODE is read directly */
#define MAX_EV 12
static int sEv[MAX_EV], sEvN, sEvScanned, sHomeDown;
static uint64_t sHomeSince;
volatile uint64_t arm_pad_guide_ms;

static int bit(const unsigned long *a, int n) { return (a[n / (8 * sizeof(long))] >> (n % (8 * sizeof(long)))) & 1; }

static void ev_scan(void) {
    DIR *d;
    struct dirent *de;
    sEvScanned = 1;
    d = opendir("/dev/input");
    if (!d) return;
    while ((de = readdir(d)) != NULL && sEvN < MAX_EV) {
        char path[96];
        unsigned long keys[(KEY_MAX + 8 * sizeof(long)) / (8 * sizeof(long))];
        int fd;
        if (strncmp(de->d_name, "event", 5) != 0) continue;
        snprintf(path, sizeof(path), "/dev/input/%s", de->d_name);
        fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) continue;
        memset(keys, 0, sizeof(keys));
        if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keys)), keys) >= 0 && (bit(keys, KEY_HOME) || bit(keys, BTN_MODE)))
            sEv[sEvN++] = fd;
        else
            close(fd);
    }
    closedir(d);
    arm_log("home: %d input device(s) with a Home/Mode key\n", sEvN);
}

void arm_home_poll(void) {
    static int evHome;
    uint64_t t = arm_now_ms();
    int i, homeNow;
    if (!sEvScanned) ev_scan();
    for (i = 0; i < sEvN; i++) {
        struct input_event ie[16];
        ssize_t n;
        while ((n = read(sEv[i], ie, sizeof(ie))) > 0) {
            int k, cnt = (int)(n / sizeof(ie[0]));
            for (k = 0; k < cnt; k++)
                if (ie[k].type == EV_KEY && (ie[k].code == KEY_HOME || ie[k].code == BTN_MODE)) evHome = ie[k].value ? 1 : 0;
        }
    }
    homeNow = evHome || (arm_pad_guide_ms && t - arm_pad_guide_ms < 150);
    if (homeNow && !sHomeDown) {
        sHomeSince = t;
        arm_log("home down (%s)\n", evHome ? "evdev" : "pad");
    }
    sHomeDown = homeNow;
    if (sHomeDown && t - sHomeSince >= 1000) {
        arm_log("home held: quitting\n");
        arm_exit_now();
    }
}
