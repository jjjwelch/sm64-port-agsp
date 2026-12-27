#include <stdlib.h>
#include <string.h>

#ifdef TARGET_WEB
#include <emscripten.h>
#include <emscripten/html5.h>
#endif

#include "sm64.h"

#include "game/memory.h"
#include "audio/external.h"

#include "gfx/gfx_pc.h"
#include "gfx/gfx_opengl.h"
#include "gfx/gfx_direct3d11.h"
#include "gfx/gfx_direct3d12.h"
#include "gfx/gfx_dxgi.h"
#include "gfx/gfx_glx.h"
#include "gfx/gfx_sdl.h"
#include "gfx/gfx_dummy.h"

#include "audio/audio_api.h"
#include "audio/audio_wasapi.h"
#include "audio/audio_pulse.h"
#include "audio/audio_alsa.h"
#include "audio/audio_sdl.h"
#include "audio/audio_null.h"

#include "controller/controller_keyboard.h"

#include "configfile.h"

#include "compat.h"

#define CONFIG_FILE "sm64config.txt"

OSMesg gMainReceivedMesg;
OSMesgQueue gSIEventMesgQueue;

s8 gResetTimer;
s8 gNmiResetBarsTimer;
s8 gDebugLevelSelect;
s8 gShowProfiler;
s8 gShowDebugText;

static struct AudioAPI *audio_api;
static struct GfxWindowManagerAPI *wm_api;
static struct GfxRenderingAPI *rendering_api;

extern void gfx_run(Gfx *commands);
extern void thread5_game_loop(void *arg);
extern void create_next_audio_buffer(s16 *samples, u32 num_samples);
void game_loop_one_iteration(void);

void dispatch_audio_sptask(UNUSED struct SPTask *spTask) {
}

void set_vblank_handler(UNUSED s32 index, UNUSED struct VblankHandler *handler, UNUSED OSMesgQueue *queue, UNUSED OSMesg *msg) {
}

static uint8_t inited = 0;

#include "game/game_init.h" // for gGlobalTimer
#ifdef TARGET_ARM
#include <time.h>
#endif
void exec_display_list(struct SPTask *spTask) {
    if (!inited) {
        return;
    }
#ifdef TARGET_ARM
    {
        extern double gArmGfxUs;
        struct timespec a, b;
        clock_gettime(CLOCK_MONOTONIC, &a);
        gfx_run((Gfx *)spTask->task.t.data_ptr);
        clock_gettime(CLOCK_MONOTONIC, &b);
        gArmGfxUs += (b.tv_sec - a.tv_sec) * 1e6 + (b.tv_nsec - a.tv_nsec) / 1e3;
    }
#else
    gfx_run((Gfx *)spTask->task.t.data_ptr);
#endif
}

#define printf

#ifdef VERSION_EU
#define SAMPLES_HIGH 656
#define SAMPLES_LOW 640
#else
#define SAMPLES_HIGH 544
#define SAMPLES_LOW 528
#endif

#ifdef TARGET_ARM
#include <time.h>
#include "arm/arm_platform.h"
static double arm_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e6 + ts.tv_nsec / 1e3;
}
double gArmGfxUs;                       /* time spent in gfx_run this frame (display lists -> GL calls) */
static double sLogic, sGfx, sAudio, sWorkMax, sFrameMax, sLast, sCpu;
extern double gArmDrawUs, gArmTexUs, gArmFinishUs;
extern int gArmDraws, gArmTris, gArmTexUploads, gArmShaders, gArmNewShaders;
extern short gCurrLevelNum, gCurrAreaIndex;
static double sDraw, sTex, sFin;
static long sDraws, sTris, sUps, sShaders;
static double cpu_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return ts.tv_sec * 1e6 + ts.tv_nsec / 1e3;
}
static double sCpuStart;
static int sFrameNo;
static int sFrames;
#endif

void produce_one_frame(void) {
#ifdef TARGET_ARM
    double t0, t1, t2;
    t0 = arm_us();
    if (sLast) { double d = t0 - sLast; if (d > sFrameMax) sFrameMax = d; }
    sLast = t0;
    gArmGfxUs = 0;
    sCpuStart = cpu_us();
#endif
    gfx_start_frame();
    game_loop_one_iteration();
#ifdef TARGET_ARM
    t1 = arm_us();
#endif
    
    int samples_left = audio_api->buffered();
    u32 num_audio_samples = samples_left < audio_api->get_desired_buffered() ? SAMPLES_HIGH : SAMPLES_LOW;
    //printf("Audio samples: %d %u\n", samples_left, num_audio_samples);
    s16 audio_buffer[SAMPLES_HIGH * 2 * 2];
    for (int i = 0; i < 2; i++) {
        /*if (audio_cnt-- == 0) {
            audio_cnt = 2;
        }
        u32 num_audio_samples = audio_cnt < 2 ? 528 : 544;*/
        create_next_audio_buffer(audio_buffer + i * (num_audio_samples * 2), num_audio_samples);
    }
    //printf("Audio samples before submitting: %d\n", audio_api->buffered());
#ifdef TARGET_ARM
    t2 = arm_us();
#endif
    audio_api->play((u8 *)audio_buffer, 2 * num_audio_samples * 4);
#ifdef TARGET_ARM
    {
        double t3 = arm_us();
        sLogic += t1 - t0 - gArmGfxUs; sGfx += gArmGfxUs; sAudio += t3 - t1;
        sCpu += cpu_us() - sCpuStart;
        if (t3 - t0 > 70000 && sFrameNo > 120)       /* a frame far over its 33 ms: say when and what was going on */
            arm_log("slow frame: %.0f ms (game logic %.0f ms, sound %.0f ms) level %d area %d, %d texture uploads, %d shaders compiled\n",
                    (t3 - t0) / 1000, (t1 - t0 - gArmGfxUs) / 1000, (t3 - t1) / 1000, (int)gCurrLevelNum, (int)gCurrAreaIndex, gArmTexUploads, gArmNewShaders);
        gArmNewShaders = 0;
        sFrameNo++;
        sDraw += gArmDrawUs; sTex += gArmTexUs; sFin += gArmFinishUs; sDraws += gArmDraws; sTris += gArmTris; sUps += gArmTexUploads; sShaders += gArmShaders;
        gArmDrawUs = gArmTexUs = gArmFinishUs = 0; gArmDraws = gArmTris = gArmTexUploads = gArmShaders = 0;
        if (t3 - t0 > sWorkMax) sWorkMax = t3 - t0;
        if (++sFrames >= 300) {
            if (arm_cfg_int("perflog", 0)) {
            arm_log("perf: per frame logic %.1f ms, display lists %.1f ms, audio %.1f ms; slowest frame's work %.1f ms, longest frame %.1f ms\n",
                    sLogic / sFrames / 1000, sGfx / sFrames / 1000, sAudio / sFrames / 1000, sWorkMax / 1000, sFrameMax / 1000);
            arm_log("perf: drawing calls %.1f ms (%ld draws, %ld triangles, %ld shader switches per frame), texture uploads %.1f ms (%ld per frame), the GPU still finishing %.1f ms; this thread's CPU time %.1f ms of the frame\n",
                    sDraw / sFrames / 1000, sDraws / sFrames, sTris / sFrames, sShaders / sFrames, sTex / sFrames / 1000, sUps / sFrames, sFin / sFrames / 1000, sCpu / sFrames / 1000);
            }
            sLogic = sGfx = sAudio = sWorkMax = sFrameMax = sCpu = sDraw = sTex = sFin = 0; sFrames = 0; sDraws = sTris = sUps = sShaders = 0;
        }
    }
#endif
    
    gfx_end_frame();
}

#ifdef TARGET_WEB
static void em_main_loop(void) {
}

static void request_anim_frame(void (*func)(double time)) {
    EM_ASM(requestAnimationFrame(function(time) {
        dynCall("vd", $0, [time]);
    }), func);
}

static void on_anim_frame(double time) {
    static double target_time;

    time *= 0.03; // milliseconds to frame count (33.333 ms -> 1)

    if (time >= target_time + 10.0) {
        // We are lagging 10 frames behind, probably due to coming back after inactivity,
        // so reset, with a small margin to avoid potential jitter later.
        target_time = time - 0.010;
    }

    for (int i = 0; i < 2; i++) {
        // If refresh rate is 15 Hz or something we might need to generate two frames
        if (time >= target_time) {
            produce_one_frame();
            target_time = target_time + 1.0;
        }
    }

    request_anim_frame(on_anim_frame);
}
#endif

static void save_config(void) {
    configfile_save(CONFIG_FILE);
}

static void on_fullscreen_changed(bool is_now_fullscreen) {
    configFullscreen = is_now_fullscreen;
}

#ifdef TARGET_ARM
#include "arm/arm_platform.h"
extern struct GfxWindowManagerAPI gfx_arm;
#endif

void main_func(void) {
#ifdef TARGET_ARM
    arm_log_open();
#endif
#ifdef USE_SYSTEM_MALLOC
    main_pool_init();
    gGfxAllocOnlyPool = alloc_only_pool_init();
#else
    static u64 pool[0x165000/8 / 4 * sizeof(void *)];
    main_pool_init(pool, pool + sizeof(pool) / sizeof(pool[0]));
#endif
    gEffectsMemoryPool = mem_pool_init(0x4000, MEMORY_POOL_LEFT);

    configfile_load(CONFIG_FILE);
    atexit(save_config);

#ifdef TARGET_WEB
    emscripten_set_main_loop(em_main_loop, 0, 0);
    request_anim_frame(on_anim_frame);
#endif

#if defined(ENABLE_DX12)
    rendering_api = &gfx_direct3d12_api;
    wm_api = &gfx_dxgi_api;
#elif defined(ENABLE_DX11)
    rendering_api = &gfx_direct3d11_api;
    wm_api = &gfx_dxgi_api;
#elif defined(ENABLE_OPENGL)
    rendering_api = &gfx_opengl_api;
    #if defined(TARGET_ARM)
        wm_api = &gfx_arm;
    #elif defined(__linux__) || defined(__BSD__)
        wm_api = &gfx_glx;
    #else
        wm_api = &gfx_sdl;
    #endif
#elif defined(ENABLE_GFX_DUMMY)
    rendering_api = &gfx_dummy_renderer_api;
    wm_api = &gfx_dummy_wm_api;
#endif

    gfx_init(wm_api, rendering_api, "Super Mario 64 PC-Port", configFullscreen);
    
    wm_api->set_fullscreen_changed_callback(on_fullscreen_changed);
    wm_api->set_keyboard_callbacks(keyboard_on_key_down, keyboard_on_key_up, keyboard_on_all_keys_up);
    
#if HAVE_WASAPI
    if (audio_api == NULL && audio_wasapi.init()) {
        audio_api = &audio_wasapi;
    }
#endif
#if HAVE_PULSE_AUDIO && !defined(TARGET_ARM)
    if (audio_api == NULL && audio_pulse.init()) {
        audio_api = &audio_pulse;
    }
#endif
#if HAVE_ALSA
    if (audio_api == NULL && audio_alsa.init()) {
        audio_api = &audio_alsa;
    }
#endif
#if defined(TARGET_WEB) || defined(TARGET_ARM)
    if (audio_api == NULL && audio_sdl.init()) {
        audio_api = &audio_sdl;
    }
#endif
    if (audio_api == NULL) {
        audio_api = &audio_null;
    }

    audio_init();
    sound_init();

    thread5_game_loop(NULL);
#ifdef TARGET_WEB
    /*for (int i = 0; i < atoi(argv[1]); i++) {
        game_loop_one_iteration();
    }*/
    inited = 1;
#else
    inited = 1;
    while (1) {
        wm_api->main_loop(produce_one_frame);
    }
#endif
}

#if defined(_WIN32) || defined(_WIN64)
#include <windows.h>
int WINAPI WinMain(UNUSED HINSTANCE hInstance, UNUSED HINSTANCE hPrevInstance, UNUSED LPSTR pCmdLine, UNUSED int nCmdShow) {
    main_func();
    return 0;
}
#else
int main(UNUSED int argc, UNUSED char *argv[]) {
#ifdef TARGET_ARM
    extern int arm_hold_screen(int argc, char **argv);
    if (argc > 1 && strcmp(argv[1], "--hold-screen") == 0) return arm_hold_screen(argc, argv);
#endif
    main_func();
    return 0;
}
#endif
