/* gfx_arm.c -- window manager of the console build: SDL2 on KMS/DRM with the Mali GLES2 driver.
 * The renderer is the stock gfx_opengl.c (GLES2). The game runs at 30 fps; the window syncs to the
 * display's vblank and a timer holds 30. */
#ifdef TARGET_ARM
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dlfcn.h>
#include <time.h>
#include <SDL2/SDL.h>
#include "gfx_window_manager_api.h"
#include "../arm/arm_platform.h"

extern void arm_show_loading(SDL_Window *win, int w, int h);      /* hold_screen.c */
extern void arm_window_quit(SDL_Window *win);
static SDL_Window *wnd;
static SDL_GLContext ctx;
static unsigned int width = 640, height = 480;
static int swap_interval = 1;
static int frame_ms = 33;
static uint64_t next_frame_ns;

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + ts.tv_nsec;
}

static void gfx_arm_init(const char *game_name, bool start_in_fullscreen) {
    SDL_DisplayMode dm;
    (void)start_in_fullscreen;
    SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_JOYSTICK | SDL_INIT_GAMECONTROLLER | SDL_INIT_EVENTS) != 0) {
        arm_log("video: SDL_Init failed: %s\n", SDL_GetError());
        arm_exit_now();
    }
    if (SDL_GL_LoadLibrary("libmali.so.1") != 0) SDL_GL_LoadLibrary(NULL);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
    SDL_GL_SetAttribute(SDL_GL_RED_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_GREEN_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_BLUE_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_ALPHA_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 24);
    if (SDL_GetDesktopDisplayMode(0, &dm) != 0) { dm.w = 640; dm.h = 480; dm.refresh_rate = 60; }
    arm_log("video: display %dx%d @ %d Hz\n", dm.w, dm.h, dm.refresh_rate);
    wnd = SDL_CreateWindow(game_name, 0, 0, dm.w, dm.h, SDL_WINDOW_OPENGL | SDL_WINDOW_FULLSCREEN | SDL_WINDOW_SHOWN);
    if (!wnd) { arm_log("video: window failed: %s\n", SDL_GetError()); arm_exit_now(); }
    ctx = SDL_GL_CreateContext(wnd);
    if (!ctx) { arm_log("video: GL context failed: %s\n", SDL_GetError()); arm_exit_now(); }
    {
        int w, h;
        SDL_GL_GetDrawableSize(wnd, &w, &h);
        width = w; height = h;
        arm_log("video: drawable %dx%d\n", w, h);
    }
    swap_interval = arm_cfg_int("vsync", 1);
    if (SDL_GL_SetSwapInterval(swap_interval) != 0) { arm_log("video: swap interval %d refused: %s\n", swap_interval, SDL_GetError()); swap_interval = 0; }
    arm_log("video: vsync=%d (asked %d)\n", SDL_GL_GetSwapInterval(), arm_cfg_int("vsync", 1));
    arm_log("video: %s / %s\n", "GLES2", "ready");
    SDL_ShowCursor(SDL_DISABLE);
    arm_show_loading(wnd, width, height);
    frame_ms = 33;
    next_frame_ns = now_ns();
}

/* the way out (arm_platform.c): the picture first */
void gfx_arm_quit(void) { if (ctx) arm_window_quit(wnd); }

static void gfx_arm_set_keyboard_callbacks(bool (*d)(int), bool (*u)(int), void (*a)(void)) { (void)d; (void)u; (void)a; }
static void gfx_arm_set_fullscreen_changed_callback(void (*cb)(bool)) { (void)cb; }
static void gfx_arm_set_fullscreen(bool enable) { (void)enable; }

static void gfx_arm_main_loop(void (*run_one_game_iter)(void)) {
    run_one_game_iter();
}

/* The game draws at "renderheight" lines (sm64.ini, default 480) into an off-screen picture that gfx_opengl.c then
 * scales to the screen: far fewer pixels for the console's GPU to fill than the full 1280x720. */
void arm_render_size(int *rw, int *rh, int *dw, int *dh) {
    int h = arm_cfg_int("renderheight", 480);
    if (h < 120) h = 120;
    *dw = (int)width; *dh = (int)height;
    if (h >= (int)height) { *rw = (int)width; *rh = (int)height; return; }
    *rh = h;
    *rw = (int)((long)h * width / height) & ~1;
}

static void gfx_arm_get_dimensions(uint32_t *w, uint32_t *h) {
    int rw, rh, dw, dh;
    arm_render_size(&rw, &rh, &dw, &dh);
    *w = (uint32_t)rw; *h = (uint32_t)rh;
}

static void gfx_arm_handle_events(void) {
    SDL_Event e;
    while (SDL_PollEvent(&e)) {
        if (e.type == SDL_QUIT) arm_exit_now();
    }
    arm_home_poll();
}

static bool gfx_arm_start_frame(void) { return true; }

static void gfx_arm_swap_buffers_begin(void) {
    static uint64_t last, report;
    static int frames;
    uint64_t t;
    /* hold the game at 30 fps even when the display swaps faster */
    t = now_ns();
    if (t < next_frame_ns) {
        uint64_t d = next_frame_ns - t;
        struct timespec ts = { (time_t)(d / 1000000000ull), (long)(d % 1000000000ull) };
        nanosleep(&ts, NULL);
        t = now_ns();
    }
    next_frame_ns += 33333333ull;
    if (t > next_frame_ns + 100000000ull) next_frame_ns = t;     /* far behind: do not try to catch up */
    SDL_GL_SwapWindow(wnd);
    frames++;
    t = now_ns();
    if (!report) report = t;
    if (t - report >= 10000000000ull) {
        arm_log("video: %.1f frames/s over the last %.0f s\n", frames * 1e9 / (double)(t - report), (t - report) / 1e9);
        frames = 0; report = t;
    }
    (void)last;
}

static void gfx_arm_swap_buffers_end(void) {}
static double gfx_arm_get_time(void) { return 0.0; }

struct GfxWindowManagerAPI gfx_arm = {
    gfx_arm_init, gfx_arm_set_keyboard_callbacks, gfx_arm_set_fullscreen_changed_callback, gfx_arm_set_fullscreen,
    gfx_arm_main_loop, gfx_arm_get_dimensions, gfx_arm_handle_events, gfx_arm_start_frame,
    gfx_arm_swap_buffers_begin, gfx_arm_swap_buffers_end, gfx_arm_get_time
};
#endif
