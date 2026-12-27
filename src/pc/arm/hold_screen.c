/* hold_screen.c -- the first picture and the last one.
 * The television loses its signal when nothing is shown for a few seconds, so a LOADING picture goes up as soon as there is a window. And the
 * process has to be between two pictures when it goes: a page flip or a GPU job that is under way leaves the display driver waiting for it.
 * When the last user of the frame buffer goes, the kernel switches the display off until RetroArch shows something. So: black, the last flip
 * waited for, and a small helper process (this program again, "--hold-screen") that keeps the frame buffer until another program shows its
 * own, and writes down in exit.log what became of it. */
#ifdef TARGET_ARM
#define _GNU_SOURCE
#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <drm/drm.h>
#include <drm/drm_mode.h>
#include <SDL2/SDL.h>
#ifndef SDL_VIDEO_DRIVER_KMSDRM
#define SDL_VIDEO_DRIVER_KMSDRM 1       /* the console's SDL has it; SDL_syswm.h only shows the part when this is set */
#endif
#include <SDL2/SDL_syswm.h>
#include <SDL2/SDL_opengles2.h>
#include "arm_platform.h"
extern char **environ;

void arm_show_loading(SDL_Window *win, int W, int H) {
    static const unsigned char font[7][7] = {   /* 5x7 letters, one byte a row */
        { 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F }, { 0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E }, { 0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11 },
        { 0x1E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x1E }, { 0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E }, { 0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11 },
        { 0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F },
    };
    const int px = H / 90 > 0 ? H / 90 : 1, x0 = (W - (7 * 6 - 1) * px) / 2, y0 = (H + 7 * px) / 2;
    int k, n, r, c;
    for (k = 0; k < 2; k++) {           /* both buffers, so that whichever is shown is right */
        glDisable(GL_SCISSOR_TEST);
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        glEnable(GL_SCISSOR_TEST);
        glClearColor(0.75f, 0.75f, 0.75f, 1);
        for (n = 0; n < 7; n++)
            for (r = 0; r < 7; r++)
                for (c = 0; c < 5; c++)
                    if (font[n][r] >> (4 - c) & 1) {
                        glScissor(x0 + (n * 6 + c) * px, y0 - (r + 1) * px, px, px);
                        glClear(GL_COLOR_BUFFER_BIT);
                    }
        glDisable(GL_SCISSOR_TEST);
        SDL_GL_SwapWindow(win);
    }
    glClearColor(0, 0, 0, 1);
}

static int get_crtc(int fd, unsigned crtc, struct drm_mode_crtc *c) {
    memset(c, 0, sizeof(*c));
    c->crtc_id = crtc;
    return ioctl(fd, DRM_IOCTL_MODE_GETCRTC, c);
}

static int sExitLog = -1;
static void exit_log(uint64_t t0, const char *fmt, ...) {
    char b[300];
    int n = snprintf(b, sizeof(b), "%6.2f s: ", (double)(arm_now_ms() - t0) / 1e3);
    va_list ap;
    va_start(ap, fmt);
    n += vsnprintf(b + n, sizeof(b) - n, fmt, ap);
    va_end(ap);
    if (n > (int)sizeof(b) - 1) n = sizeof(b) - 1;
    if (sExitLog >= 0) { ssize_t w = write(sExitLog, b, n); (void)w; }
}

/* the RetroArch processes there are, with their state (R running, S sleeping, D in the kernel, Z gone); the first one's number */
static int frontends(char *out, size_t size) {
    size_t n = 0;
    int first = 0;
    DIR *d = opendir("/proc");
    struct dirent *e;
    out[0] = 0;
    while (d && (e = readdir(d)) != NULL) {
        char p[64], line[256];
        FILE *f;
        if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
        snprintf(p, sizeof(p), "/proc/%.12s/stat", e->d_name);
        if ((f = fopen(p, "r")) != NULL) {
            if (fgets(line, sizeof(line), f) && strstr(line, "(retroarch)")) {
                const char *st = strrchr(line, ')');
                const char state = st && st[1] ? st[2] : '?';
                if (n < size) n += snprintf(out + n, size - n, " %.12s(%c)", e->d_name, state);
                if (!first && state != 'Z') first = atoi(e->d_name);
            }
            fclose(f);
        }
    }
    if (d) closedir(d);
    if (n == 0) snprintf(out, size, " none");
    return first;
}

static void hold_screen(SDL_Window *win) {
    SDL_SysWMinfo info;
    struct drm_mode_card_res res;
    struct drm_mode_crtc c;
    unsigned crtcs[8], k;
    char a[3][16];
    char *av[6] = { (char *)"sm64-hold", (char *)"--hold-screen", a[0], a[1], a[2], NULL };
    pid_t pid;
    int fd, rc;
    if (!arm_cfg_int("holdscreen", 1)) return;
    SDL_VERSION(&info.version);
    if (!SDL_GetWindowWMInfo(win, &info) || info.subsystem != SDL_SYSWM_KMSDRM) return;
    fd = info.info.kmsdrm.drm_fd;
    memset(&res, 0, sizeof(res));
    res.crtc_id_ptr = (uintptr_t)crtcs;
    res.count_crtcs = 8;
    if (fd < 0 || ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &res) != 0) { arm_log("exit: no display resources, the screen is not held\n"); return; }
    for (k = 0; k < res.count_crtcs && k < 8; k++)
        if (get_crtc(fd, crtcs[k], &c) == 0 && c.fb_id != 0 && c.mode_valid) break;
    if (k >= res.count_crtcs || k >= 8) { arm_log("exit: no active display, the screen is not held\n"); return; }
    /* RetroArch must be able to take the display while the helper still has it open */
    if (ioctl(fd, DRM_IOCTL_DROP_MASTER, 0) != 0) { arm_log("exit: the display cannot be handed over, the screen is not held\n"); return; }
    snprintf(a[0], sizeof(a[0]), "%d", fd);
    snprintf(a[1], sizeof(a[1]), "%u", c.crtc_id);
    snprintf(a[2], sizeof(a[2]), "%u", c.fb_id);
    fcntl(fd, F_SETFD, fcntl(fd, F_GETFD) & ~FD_CLOEXEC);
    rc = posix_spawn(&pid, "/proc/self/exe", NULL, NULL, av, environ);
    arm_log("exit: screen held for the next program (crtc %u, buffer %u): %s\n", c.crtc_id, c.fb_id, rc ? strerror(rc) : "ok");
}

int arm_hold_screen(int argc, char **argv) {
    const uint64_t t0 = arm_now_ms();
    int fd, i, good = 0, waited = 0, stopped = 0, mode = 1;
    unsigned crtc, fb, shown;
    char who[200], last[200] = "";
    if (argc < 5) return 1;
    fd = atoi(argv[2]);
    crtc = (unsigned)strtoul(argv[3], NULL, 10);
    fb = shown = (unsigned)strtoul(argv[4], NULL, 10);
    for (i = 0; i < 1024; i++) if (i != fd) close(i);
    sExitLog = open("exit.log", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (chdir("/") != 0) return 1;
    setsid();
    exit_log(t0, "holding the screen: crtc %u, buffer %u\n", crtc, fb);
    /* The console's launcher starts RetroArch as soon as the game is gone. It has the screen once a buffer that isn't ours is shown; if it
     * runs for 15 s without that, it hangs in its start, and is stopped: the launcher starts it again. */
    for (i = 0; i < 1200 && good < 60; i++) {   /* 50 ms each: a minute at most, 3 s once all is well */
        struct drm_mode_crtc c;
        int taken;
        if (get_crtc(fd, crtc, &c) != 0) { exit_log(t0, "the display can't be asked\n"); break; }
        taken = c.mode_valid && c.fb_id != 0 && c.fb_id != fb;
        if ((c.fb_id != fb) != (shown != fb) || (c.fb_id != 0) != (shown != 0) || (c.mode_valid != 0) != mode)
            exit_log(t0, "screen: buffer %u%s, mode %s %ux%u\n", c.fb_id, c.fb_id == fb ? " (the game's)" : "", c.mode_valid ? "on" : "OFF", c.mode.hdisplay, c.mode.vdisplay);
        shown = c.fb_id;
        mode = c.mode_valid != 0;
        good = taken ? good + 1 : 0;
        if (i % 10 == 0) {
            const int ra = frontends(who, sizeof(who));
            if (strcmp(who, last) != 0) { exit_log(t0, "RetroArch:%s\n", who); strcpy(last, who); waited = 0; }
            waited = ra && !taken ? waited + 1 : 0;
            if (waited >= 30 && stopped < 2) {
                stopped++;
                waited = 0;
                exit_log(t0, "RetroArch %d shows nothing after 15 s: stopped, the launcher starts it again\n", ra);
                kill(ra, SIGKILL);
            }
        }
        usleep(50000);
    }
    exit_log(t0, good >= 60 ? "RetroArch has the screen\n" : "gave up waiting\n");
    return 0;
}

/* (from the thread that draws) */
void arm_window_quit(SDL_Window *win) {
    int k;
    if (!win) return;
    glFinish();
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDisable(GL_SCISSOR_TEST);
    glClearColor(0, 0, 0, 1);
    for (k = 0; k < 3; k++) { glClear(GL_COLOR_BUFFER_BIT); SDL_GL_SwapWindow(win); }
    glFinish();
    usleep(40000);                      /* the last flip */
    hold_screen(win);
}
#endif
