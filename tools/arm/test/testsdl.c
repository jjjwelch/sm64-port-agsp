/* testsdl.c -- stands in for SDL's video half in the test build (tools/arm/test/link_test.py): an off-screen Mesa context, run under
 * qemu-arm. SM_SHOT="every:from:to" saves frames as /…/SM_SHOTDIR/fNNNNN.ppm (what is on the "screen" at the swap). SM_SW, SM_SH: its size.
 * SM_FRAMES=n leaves after n swaps. SM_LEVEL=n: the title screen goes straight to that level (LEVEL_*), SM_ACT=1..6, SM_FILE=1..4;
 * SM_WARP="frame:level:area:node ..." warps at those frames (as an exit from the pause menu does); SM_WAV=file: the sound, 16-bit stereo raw. */
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <SDL2/SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <unistd.h>
#include <dlfcn.h>
#define E(n) ((__typeof__(n)*)eglsym(#n))
static void* eglsym(const char* n) { static void* h; if (!h) h = dlopen("libEGL.so.1", RTLD_NOW | RTLD_GLOBAL); void* f = h ? dlsym(h, n) : 0; if (!f) { fprintf(stderr, "no %s: %s\n", n, dlerror()); abort(); } return f; }
static EGLDisplay d; static EGLSurface s; static EGLContext c; static int W = 640, H = 480;
int gTestSwaps;
int TS_Init(Uint32 f) { return SDL_Init(f & ~(SDL_INIT_VIDEO)); }
int TS_GL_LoadLibrary(const char* p) { return 0; }
int TS_GL_SetAttribute(SDL_GLattr a, int v) { return 0; }
int TS_GetDesktopDisplayMode(int i, SDL_DisplayMode* m) { if (getenv("SM_SW")) W = atoi(getenv("SM_SW")); if (getenv("SM_SH")) H = atoi(getenv("SM_SH")); memset(m, 0, sizeof *m); m->w = W; m->h = H; m->refresh_rate = 60; return 0; }
int TS_GetNumDisplayModes(int i) { return 0; }
SDL_Window* TS_CreateWindow(const char* t, int x, int y, int w, int h, Uint32 f) {
    PFNEGLGETPLATFORMDISPLAYEXTPROC gp = (PFNEGLGETPLATFORMDISPLAYEXTPROC)E(eglGetProcAddress)("eglGetPlatformDisplayEXT");
    d = gp(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, 0);
    if (!E(eglInitialize)(d, 0, 0)) { fprintf(stderr, "egl init %x\n", E(eglGetError)()); return 0; }
    E(eglBindAPI)(EGL_OPENGL_ES_API); return (SDL_Window*)1; }
SDL_GLContext TS_GL_CreateContext(SDL_Window* w) {
    EGLint n, ca[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE }, a[] = { EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_DEPTH_SIZE, 24, EGL_NONE }, pa[] = { EGL_WIDTH, W, EGL_HEIGHT, H, EGL_NONE };
    EGLConfig g; if (!E(eglChooseConfig)(d, a, &g, 1, &n) || !n) { fprintf(stderr, "no config\n"); return 0; }
    s = E(eglCreatePbufferSurface)(d, g, pa); c = E(eglCreateContext)(d, g, 0, ca);
    if (!E(eglMakeCurrent)(d, s, s, c)) { fprintf(stderr, "make current %x\n", E(eglGetError)()); return 0; } return c; }
void TS_GL_DeleteContext(SDL_GLContext x) {} void TS_DestroyWindow(SDL_Window* w) {}
void TS_GL_GetDrawableSize(SDL_Window* w, int* a, int* b) { *a = W; *b = H; }
int TS_GL_SetSwapInterval(int i) { return 0; } int TS_GL_GetSwapInterval(void) { return 1; } int TS_ShowCursor(int i) { return 0; }
/* SM_VPAD=file: a made-up pad, for what SM_SCRIPT goes past (buttons.txt, Select): lines "from to buttons(hex) leftx lefty rightx righty",
 * in game ticks, sticks -100..100 (Y down). SM_VPADID: pad (the default; buttons are 1 << SDL_CONTROLLER_BUTTON_x), ps4 or console (1 << the
 * number in buttons.txt's j0..; the console's left stick is its hat) */
static struct { int a, b; unsigned m; int x[4]; } vl[128]; static int vn = -1, vkind; static unsigned vm; static int vx[4];
static int vpad(void) {
    if (vn < 0) { const char *p = getenv("SM_VPAD"), *k = getenv("SM_VPADID"); FILE* f = p ? fopen(p, "r") : 0; vn = 0; vkind = !k ? 0 : *k == 'p' && k[1] == 's' ? 1 : *k == 'c' ? 2 : 0;
        while (f && vn < 128 && fscanf(f, "%d %d %x %d %d %d %d", &vl[vn].a, &vl[vn].b, &vl[vn].m, &vl[vn].x[0], &vl[vn].x[1], &vl[vn].x[2], &vl[vn].x[3]) == 7) vn++;
        if (f) fclose(f); }
    vm = 0; memset(vx, 0, sizeof vx);
    for (int i = 0; i < vn; i++) if (gTestSwaps >= vl[i].a && gTestSwaps < vl[i].b) { vm |= vl[i].m; for (int k = 0; k < 4; k++) if (vl[i].x[k]) vx[k] = vl[i].x[k]; }
    return vn; }
Uint32 TS_WasInit(Uint32 f) { return f; }
int TS_NumJoysticks(void) { return vpad() > 0; }
const char* TS_JoystickNameForIndex(int i) { vpad(); return vkind == 2 ? "ShanWan test" : "test pad"; }
Uint16 TS_JoystickGetDeviceVendor(int i) { vpad(); return vkind == 1 ? 0x054c : vkind == 2 ? 0x20bc : 1; }
Uint16 TS_JoystickGetDeviceProduct(int i) { return 1; }
SDL_bool TS_IsGameController(int i) { return SDL_TRUE; }
SDL_GameController* TS_GameControllerOpen(int i) { return (SDL_GameController*)1; }
void TS_GameControllerClose(SDL_GameController* g) {} void TS_JoystickClose(SDL_Joystick* g) {}
SDL_Joystick* TS_GameControllerGetJoystick(SDL_GameController* g) { return (SDL_Joystick*)1; }
SDL_Joystick* TS_JoystickOpen(int i) { return (SDL_Joystick*)1; }
SDL_JoystickID TS_JoystickInstanceID(SDL_Joystick* j) { return 0; }
int TS_JoystickNumButtons(SDL_Joystick* j) { return 32; } int TS_JoystickNumHats(SDL_Joystick* j) { return 1; } int TS_JoystickNumAxes(SDL_Joystick* j) { return 6; }
Uint8 TS_JoystickGetButton(SDL_Joystick* j, int b) { vpad(); return vm >> b & 1; }
Uint8 TS_JoystickGetHat(SDL_Joystick* j, int h) { vpad(); return (vx[0] > 50 ? SDL_HAT_RIGHT : vx[0] < -50 ? SDL_HAT_LEFT : 0) | (vx[1] > 50 ? SDL_HAT_DOWN : vx[1] < -50 ? SDL_HAT_UP : 0); }
Sint16 TS_GameControllerGetAxis(SDL_GameController* g, SDL_GameControllerAxis a) { vpad(); return a < 4 ? vx[a] * 327 : a == 4 && (vm >> 31) ? 32767 : 0; }
Sint16 TS_JoystickGetAxis(SDL_Joystick* j, int a) { vpad(); return a < 4 ? vx[a] * 327 : a == 4 && (vm >> 31) ? 32767 : 0; }
Uint8 TS_GameControllerGetButton(SDL_GameController* g, SDL_GameControllerButton b) { vpad(); return vm >> b & 1; }
/* SM_QUIT=n: the window is closed after n swaps, as holding Home does */
int TS_PollEvent(SDL_Event* e) { static int q = -1; if (q < 0) { const char* p = getenv("SM_QUIT"); q = p ? atoi(p) : 0; } if (q && gTestSwaps >= q) { q = 0; e->type = SDL_QUIT; return 1; } return 0; }
SDL_bool TS_GetWindowWMInfo(SDL_Window* w, void* i) { return SDL_FALSE; } SDL_GLContext TS_GL_GetCurrentContext(void) { return (SDL_GLContext)1; }
int TS_GetDisplayMode(int a, int b, SDL_DisplayMode* m) { return -1; }
/* frames that are not saved are not drawn (the draw calls return at once), unless SM_DRAWALL=1 */
static int every, from, to = 1 << 30, init, last; static const char* dir;
static void setup(void) { if (init) return; init = 1; const char* e = getenv("SM_SHOT"); if (e) sscanf(e, "%d:%d:%d", &every, &from, &to); dir = getenv("SM_SHOTDIR"); if (!dir) dir = "."; last = getenv("SM_FRAMES") ? atoi(getenv("SM_FRAMES")) : 0; }
int gTestDraw(void) { static int all = -1; if (all < 0) { setup(); all = getenv("SM_DRAWALL") != 0; } return all || (every && gTestSwaps >= from && gTestSwaps <= to && (gTestSwaps - from) % every == 0); }
static void (*rDA)(GLenum, GLint, GLsizei); static void (*rDE)(GLenum, GLsizei, GLenum, const void*); static void (*rCl)(GLbitfield);
static void wDA(GLenum a, GLint b, GLsizei n) { if (gTestDraw()) rDA(a, b, n); }
static void wDE(GLenum a, GLsizei n, GLenum t, const void* p) { if (gTestDraw()) rDE(a, n, t, p); }
static void wCl(GLbitfield m) { if (gTestDraw()) rCl(m); }
void* TS_GL_GetProcAddress(const char* n) { void* f = (void*)E(eglGetProcAddress)(n);
    if (!strcmp(n, "glDrawArrays")) { rDA = f; return wDA; } if (!strcmp(n, "glDrawElements")) { rDE = f; return wDE; } if (!strcmp(n, "glClear")) { rCl = f; return wCl; } return f; }
void T_no_swap(SDL_Window* w) {}
/* the game's side */
extern void create_next_audio_buffer(short*, unsigned);
void T_create_next_audio_buffer(short* s, unsigned n) { static FILE* f; static int in; create_next_audio_buffer(s, n); if (!in) { in = 1; if (getenv("SM_WAV")) f = fopen(getenv("SM_WAV"), "wb"); } if (f) fwrite(s, 4, n, f); }
extern short gCurrActNum, gCurrSaveFileNum, gCurrLevelNum;
extern int lvl_intro_update(short arg, int unused);
extern void initiate_warp(short level, short area, short node, int arg); extern void fade_into_special_warp(unsigned arg, unsigned color);
extern void save_file_set_flags(unsigned);
int T_lvl_intro_update(short arg, int unused) {
    const char *l = getenv("SM_LEVEL");
    if (l && arg == 1) { gCurrActNum = getenv("SM_ACT") ? atoi(getenv("SM_ACT")) : 1; gCurrSaveFileNum = getenv("SM_FILE") ? atoi(getenv("SM_FILE")) : 1; save_file_set_flags(getenv("SM_FLAGS") ? strtoul(getenv("SM_FLAGS"), 0, 16) : 0xe); /* a file that is there, so no opening scene; the three cap switches */ return atoi(l); }
    return lvl_intro_update(arg, unused); }
extern void change_area(int); extern char* gMarioState; extern void* gCurrentArea;
void TS_prof(int);
/* SM_CAP=bits: at frame 330 he has those caps on (2 vanish, 4 metal, 8 wing) for ten seconds */
static void caps(void) { const char* c = getenv("SM_CAP"); if (c && gTestSwaps == 330) { *(unsigned*)(gMarioState + 4) |= strtoul(c, 0, 16); *(unsigned short*)(gMarioState + 0xB6) = 300; } }
/* SM_OP="frame:op": that warp (WARP_OP_*: 21 the credits) happens then */
extern short level_trigger_warp(char*, int);
static void ops(void) { int f, o; const char* c = getenv("SM_OP"); if (c && sscanf(c, "%d:%d", &f, &o) == 2 && gTestSwaps == f) level_trigger_warp(gMarioState, o); }
/* SM_STAR=frame: he has the first star of the course he is in then, and the game saves, as after the star's dance */
extern void save_file_collect_star_or_key(short, short); extern void save_file_do_save(int);
static void star(void) { const char* c = getenv("SM_STAR"); if (c && gTestSwaps == atoi(c)) { save_file_collect_star_or_key(57, 0); save_file_do_save(gCurrSaveFileNum - 1); } }
/* SM_SPAWN="frame:model:side:ahead": a goomba (model 192) is there from then on, so far to his right and ahead of him */
static void *who; extern void *spawn_object(void *, int, const void *); extern void *gMarioObject; extern const unsigned bhvGoomba[];
static void spawn(void) { int f, m, x, z; const char *c = getenv("SM_SPAWN"); if (c && sscanf(c, "%d:%d:%d:%d", &f, &m, &x, &z) == 4 && gTestSwaps == f) { char *o = who = spawn_object(gMarioObject, m, bhvGoomba); float *q = (float *)(o + 0xA0); *(void **)(o + 0x68) = o; /* (its own parent, or it goes) */ const double y = (short)*(int *)((char *)gMarioObject + 0xD4) * 3.14159265 / 32768; q[0] += z * sin(y) - x * cos(y); q[2] += z * cos(y) + x * sin(y); } }

/* (SM_STILL=degrees: he keeps his place and looks that much away from Mario's own direction) */
static void tell(void) { const char *o = who; static float at[3]; static int in; if (o && getenv("SM_STILL")) { float *q = (float *)(o + 0xA0); if (!in) { in = 1; memcpy(at, q, 12); } q[0] = at[0]; q[2] = at[2]; ((int *)(o + 0xC8))[0] = (short)(*(int *)((char *)gMarioObject + 0xD4) + atoi(getenv("SM_STILL")) * 65536 / 360); } if (o && gTestSwaps % 20 == 0) { const float *q = (const float *)(o + 0xA0), *m = (const float *)((char *)gMarioObject + 0xA0); fprintf(stderr, "%d goomba %.0f %.0f %.0f act %d flags %x, he %.0f %.0f %.0f yaw %d\n", gTestSwaps, q[0], q[1], q[2], *(int *)(o + 0x14C), *(unsigned short *)(o + 0x74), m[0], m[1], m[2], *(int *)((char *)gMarioObject + 0xD4)); } }
/* SM_STOCKCAM=1: the camera of the N64 instead of the free one */
extern short newcam_active;
static void warps(void) { if (getenv("SM_STOCKCAM")) newcam_active = 0; caps(); ops(); star(); spawn(); tell(); static char *p; static int in; int f, l, a, n; if (!in) { in = 1; p = getenv("SM_WARP"); }
    if (p && sscanf(p, "%d:%d:%d:%d", &f, &l, &a, &n) == 4 && gTestSwaps >= f) { fprintf(stderr, "warp to %d area %d node %d at %d\n", l, a, n, gTestSwaps); if (n) { initiate_warp(l, a, n, 0); fade_into_special_warp(0, 0); } else { /* node 0: at once, where he stands */ change_area(a); *(void**)(gMarioState + 0x90) = gCurrentArea; } p = strchr(p, ' '); if (p) p++; } }
void TS_GL_SwapWindow(SDL_Window* w) {
    setup(); warps(); TS_prof(gTestSwaps);
    if (every && gTestSwaps >= from && gTestSwaps <= to && (gTestSwaps - from) % every == 0) {
        void (*rp)(GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void*) = (void*)TS_GL_GetProcAddress("glReadPixels");
        void (*bf)(GLenum, GLuint) = (void*)TS_GL_GetProcAddress("glBindFramebuffer"); void (*gi)(GLenum, GLint*) = (void*)TS_GL_GetProcAddress("glGetIntegerv");
        GLint was = 0; gi(GL_FRAMEBUFFER_BINDING, &was); bf(GL_FRAMEBUFFER, 0); /* the screen, not the game's own picture */
        unsigned char* b = malloc(W * H * 4); rp(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, b); bf(GL_FRAMEBUFFER, was); char n[300]; snprintf(n, sizeof n, "%s/f%05d.ppm", dir, gTestSwaps); FILE* f = fopen(n, "wb");
        if (f) { fprintf(f, "P6 %d %d 255\n", W, H); for (int y = H - 1; y >= 0; y--) for (int x = 0; x < W; x++) fwrite(b + (y * W + x) * 4, 1, 3, f); fclose(f); } free(b); }
    gTestSwaps++; if (last && gTestSwaps >= last) { TS_prof(-1); usleep(300000); _exit(0); } }
/* SM_PROF=n: from frame n on, where the CPU is, every millisecond of its time; written to prof.txt at the end (address count, 16-byte blocks) */
#include <signal.h>
#include <sys/time.h>
#include <ucontext.h>
static struct { unsigned a, n; } ph[65536];
static void on_prof(int s, siginfo_t* i, void* c) { unsigned pc = ((ucontext_t*)c)->uc_mcontext.arm_pc >> 4, h = pc * 2654435761u >> 16; for (int k = 0; k < 64; k++, h = (h + 1) & 65535) if (ph[h].a == pc || !ph[h].n) { ph[h].a = pc; ph[h].n++; return; } }
void TS_prof(int frame) { static int at = -1, on; if (at < 0) at = getenv("SM_PROF") ? atoi(getenv("SM_PROF")) : 0;
    if (at && frame == at && !on) { on = 1; struct sigaction sa; memset(&sa, 0, sizeof sa); sa.sa_sigaction = on_prof; sa.sa_flags = SA_SIGINFO | SA_RESTART; sigaction(SIGPROF, &sa, 0); struct itimerval t = { { 0, 1000 }, { 0, 1000 } }; setitimer(ITIMER_PROF, &t, 0); }
    if (frame < 0 && on) { struct itimerval t = { { 0, 0 }, { 0, 0 } }; setitimer(ITIMER_PROF, &t, 0); FILE* f = fopen("prof.txt", "w"); for (int k = 0; k < 65536; k++) if (ph[k].n) fprintf(f, "prof: 0x%x %u\n", ph[k].a << 4, ph[k].n); fclose(f); } }
