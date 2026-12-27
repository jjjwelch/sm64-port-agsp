/* hold_screen.c -- the first picture and the last one.
 * The television loses its signal when nothing is shown for a few seconds, so a LOADING picture goes up as soon as there is a window. And the
 * process has to be between two pictures when it goes: a page flip or a GPU job that is under way leaves the display driver waiting for it.
 * When the last user of the frame buffer goes, the kernel switches the display off until RetroArch shows something. So: black, the last flip
 * waited for, and a small helper process (this program again, "--hold-screen") that keeps the frame buffer until another program shows its
 * own. */
#ifdef TARGET_ARM
#define _GNU_SOURCE
#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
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
#include "loading_picture.h"
#include "arm_platform.h"
extern char **environ;

/* the console's own LOADING... picture (loading_picture.h: from its firmware) */
void arm_show_loading(SDL_Window *win, int W, int H) {
    int k;
    for (k = 0; k < 2; k++) {           /* both buffers, so that whichever is shown is right */
        loading_draw_gl(W, H);
        SDL_GL_SwapWindow(win);
    }
}

static int get_crtc(int fd, unsigned crtc, struct drm_mode_crtc *c) {
    memset(c, 0, sizeof(*c));
    c->crtc_id = crtc;
    return ioctl(fd, DRM_IOCTL_MODE_GETCRTC, c);
}

/* RetroArch's process number, 0 when there is none, and its state (R running, S sleeping, D in the kernel) */
static int frontend(char *state) {
    int pid = 0;
    DIR *d = opendir("/proc");
    struct dirent *e;
    *state = 0;
    while (d && !pid && (e = readdir(d)) != NULL) {
        char p[64], line[256];
        FILE *f;
        if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
        snprintf(p, sizeof(p), "/proc/%.12s/stat", e->d_name);
        if ((f = fopen(p, "r")) != NULL) {
            if (fgets(line, sizeof(line), f) && strstr(line, "(retroarch)")) {
                const char *st = strrchr(line, ')');
                if (st && st[1] && st[2] != 'Z') { pid = atoi(e->d_name); *state = st[2]; }     /* (Z: gone already) */
            }
            fclose(f);
        }
    }
    if (d) closedir(d);
    return pid;
}

static void hold_screen(SDL_Window *win) {
    SDL_SysWMinfo info;
    struct drm_mode_card_res res;
    struct drm_mode_crtc c;
    unsigned crtcs[8], k;
    char a[3][16];
    char *av[6] = { (char *)"sm64-hold", (char *)"--hold-screen", a[0], a[1], a[2], NULL };
    pid_t pid;
    int fd;
    if (!arm_cfg_int("holdscreen", 1)) return;
    SDL_VERSION(&info.version);
    if (!SDL_GetWindowWMInfo(win, &info) || info.subsystem != SDL_SYSWM_KMSDRM) return;
    fd = info.info.kmsdrm.drm_fd;
    memset(&res, 0, sizeof(res));
    res.crtc_id_ptr = (uintptr_t)crtcs;
    res.count_crtcs = 8;
    if (fd < 0 || ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &res) != 0) return;
    for (k = 0; k < res.count_crtcs && k < 8; k++)
        if (get_crtc(fd, crtcs[k], &c) == 0 && c.fb_id != 0 && c.mode_valid) break;
    if (k >= res.count_crtcs || k >= 8) return;      /* no active display */
    /* RetroArch must be able to take the display while the helper still has it open */
    if (ioctl(fd, DRM_IOCTL_DROP_MASTER, 0) != 0) return;
    snprintf(a[0], sizeof(a[0]), "%d", fd);
    snprintf(a[1], sizeof(a[1]), "%u", c.crtc_id);
    snprintf(a[2], sizeof(a[2]), "%u", c.fb_id);
    fcntl(fd, F_SETFD, fcntl(fd, F_GETFD) & ~FD_CLOEXEC);
    posix_spawn(&pid, "/proc/self/exe", NULL, NULL, av, environ);
}

int arm_hold_screen(int argc, char **argv) {
    int fd, i, good = 0, waited = 0, stopped = 0, lastRa = 0;
    char lastState = 0;
    unsigned crtc, fb;
    if (argc < 5) return 1;
    fd = atoi(argv[2]);
    crtc = (unsigned)strtoul(argv[3], NULL, 10);
    fb = (unsigned)strtoul(argv[4], NULL, 10);
    for (i = 0; i < 1024; i++) if (i != fd) close(i);
    if (chdir("/") != 0) return 1;
    setsid();
    /* The console's launcher starts RetroArch as soon as the game is gone. It has the screen once a buffer that isn't ours is shown; if it
     * runs for 15 s without that, it hangs in its start, and is stopped: the launcher starts it again. */
    for (i = 0; i < 1200 && good < 60; i++) {   /* 50 ms each: a minute at most, 3 s once all is well */
        struct drm_mode_crtc c;
        int taken;
        if (get_crtc(fd, crtc, &c) != 0) break;
        taken = c.mode_valid && c.fb_id != 0 && c.fb_id != fb;
        good = taken ? good + 1 : 0;
        if (i % 10 == 0) {
            char state;
            const int ra = frontend(&state);
            if (ra != lastRa || state != lastState) { lastRa = ra; lastState = state; waited = 0; }     /* it is getting on */
            waited = ra && !taken ? waited + 1 : 0;
            if (waited >= 30 && stopped < 2) {
                stopped++;
                waited = 0;
                kill(ra, SIGKILL);
            }
        }
        usleep(50000);
    }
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
