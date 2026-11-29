/* controller_arm.c -- pads of the console build (SDL2 game controllers). One player: every pad that is
 * plugged in is read together, so the console's own pad and an external one both work.
 *
 *   A (bottom)  -> A         X (left)   -> B
 *   Y (top)     -> C-up      B (right)  -> C-right     D-pad, right stick -> the C buttons
 *   L2 or R2    -> Z         R1 -> R    L1 -> L        Start -> Start
 * The console's own pad has only A, B, Menu (left bumper), Trigger (right bumper), Select, Start and Home:
 *   A -> A   B -> B   Select -> Z   Menu -> C-left   Trigger -> C-right
 * Home (PS button) held for a second quits (arm_platform.c). */
#ifdef TARGET_ARM
#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <SDL2/SDL.h>
#include <ultra64.h>
#include "controller_api.h"
#include "../arm/arm_platform.h"

#define MAXSRC 8
#define DEADZONE 4960

typedef struct { SDL_GameController *gc; SDL_Joystick *js; int stock; } Src;
static Src sSrc[MAXSRC];
static int sSrcN, sFrame = -1, sLastN = -1;

static int is_stock(int idx) {
    const char *n = SDL_JoystickNameForIndex(idx);
    return (n && (strstr(n, "ShanWan") || strstr(n, "Shanwan") || strstr(n, "SHANWAN"))) || SDL_JoystickGetDeviceVendor(idx) == 0x20bc;
}

static void close_sources(void) {
    int i;
    for (i = 0; i < sSrcN; i++) {
        if (sSrc[i].gc) SDL_GameControllerClose(sSrc[i].gc);
        else if (sSrc[i].js) SDL_JoystickClose(sSrc[i].js);
    }
    sSrcN = 0;
}

static void rescan(void) {
    int n = SDL_NumJoysticks(), i;
    close_sources();
    for (i = 0; i < n && sSrcN < MAXSRC; i++) {
        Src *s = &sSrc[sSrcN];
        memset(s, 0, sizeof(*s));
        s->stock = is_stock(i);
        if (SDL_IsGameController(i)) s->gc = SDL_GameControllerOpen(i);
        if (s->gc) s->js = SDL_GameControllerGetJoystick(s->gc);
        else s->js = SDL_JoystickOpen(i);
        if (s->js) sSrcN++;
    }
    arm_log("pad: %d joystick(s) seen\n", n);
    for (i = 0; i < n; i++)
        arm_log("pad: #%d \"%s\" %04x:%04x gamecontroller=%d%s\n", i, SDL_JoystickNameForIndex(i) ? SDL_JoystickNameForIndex(i) : "?",
                SDL_JoystickGetDeviceVendor(i), SDL_JoystickGetDeviceProduct(i), SDL_IsGameController(i) ? 1 : 0, is_stock(i) ? " (console pad)" : "");
}

static void controller_arm_init(void) {
    SDL_InitSubSystem(SDL_INIT_JOYSTICK | SDL_INIT_GAMECONTROLLER);
}

#define BTN(b) (SDL_GameControllerGetButton(g, (b)) ? 1 : 0)

static void controller_arm_read(OSContPad *pad) {
    int k;
    int lx = 0, ly = 0, rx = 0, ry = 0;
    SDL_JoystickUpdate();
    if (sFrame < 0 || (++sFrame % 120) == 0) {
        int n = SDL_NumJoysticks();
        if (sFrame < 0 || n != sLastN) rescan();
        sLastN = n;
        sFrame = 0;
    }
    for (k = 0; k < sSrcN; k++) {
        const Src *s = &sSrc[k];
        int a = 0, b = 0, x = 0, y = 0, l1 = 0, r1 = 0, l2 = 0, r2 = 0, start = 0, select = 0, guide = 0, du = 0, dd = 0, dl = 0, dr = 0;
        int v;
        if (s->gc) {
            SDL_GameController *g = s->gc;
            a = BTN(SDL_CONTROLLER_BUTTON_A); b = BTN(SDL_CONTROLLER_BUTTON_B);
            x = BTN(SDL_CONTROLLER_BUTTON_X); y = BTN(SDL_CONTROLLER_BUTTON_Y);
            l1 = BTN(SDL_CONTROLLER_BUTTON_LEFTSHOULDER); r1 = BTN(SDL_CONTROLLER_BUTTON_RIGHTSHOULDER);
            start = BTN(SDL_CONTROLLER_BUTTON_START); select = BTN(SDL_CONTROLLER_BUTTON_BACK); guide = BTN(SDL_CONTROLLER_BUTTON_GUIDE);
            du = BTN(SDL_CONTROLLER_BUTTON_DPAD_UP); dd = BTN(SDL_CONTROLLER_BUTTON_DPAD_DOWN);
            dl = BTN(SDL_CONTROLLER_BUTTON_DPAD_LEFT); dr = BTN(SDL_CONTROLLER_BUTTON_DPAD_RIGHT);
            l2 = SDL_GameControllerGetAxis(g, SDL_CONTROLLER_AXIS_TRIGGERLEFT) > 8000;
            r2 = SDL_GameControllerGetAxis(g, SDL_CONTROLLER_AXIS_TRIGGERRIGHT) > 8000;
            v = SDL_GameControllerGetAxis(g, SDL_CONTROLLER_AXIS_LEFTX); if (abs(v) > abs(lx)) lx = v;
            v = SDL_GameControllerGetAxis(g, SDL_CONTROLLER_AXIS_LEFTY); if (abs(v) > abs(ly)) ly = v;
            v = SDL_GameControllerGetAxis(g, SDL_CONTROLLER_AXIS_RIGHTX); if (abs(v) > abs(rx)) rx = v;
            v = SDL_GameControllerGetAxis(g, SDL_CONTROLLER_AXIS_RIGHTY); if (abs(v) > abs(ry)) ry = v;
        } else if (s->js) {
            SDL_Joystick *j = s->js;
            int nb = SDL_JoystickNumButtons(j), na = SDL_JoystickNumAxes(j), nh = SDL_JoystickNumHats(j);
#define JB(i) ((i) < nb && SDL_JoystickGetButton(j, (i)))
            a = JB(0); b = JB(1); x = JB(2); y = JB(3); l1 = JB(4); r1 = JB(5); select = JB(6); start = JB(7); guide = JB(8);
#undef JB
            if (nh > 0) {
                Uint8 h = SDL_JoystickGetHat(j, 0);
                du = (h & SDL_HAT_UP) != 0; dd = (h & SDL_HAT_DOWN) != 0; dl = (h & SDL_HAT_LEFT) != 0; dr = (h & SDL_HAT_RIGHT) != 0;
            }
            if (na > 0) { v = SDL_JoystickGetAxis(j, 0); if (abs(v) > abs(lx)) lx = v; }
            if (na > 1) { v = SDL_JoystickGetAxis(j, 1); if (abs(v) > abs(ly)) ly = v; }
            if (na > 3) { v = SDL_JoystickGetAxis(j, 2); if (abs(v) > abs(rx)) rx = v; }
            if (na > 4) { v = SDL_JoystickGetAxis(j, 3); if (abs(v) > abs(ry)) ry = v; }
        }
        if (guide) arm_pad_guide_ms = arm_now_ms();
        if (a) pad->button |= A_BUTTON;
        if (s->stock) {
            if (b) pad->button |= B_BUTTON;
            if (select) pad->button |= Z_TRIG;
            if (l1) pad->button |= L_CBUTTONS;
            if (r1) pad->button |= R_CBUTTONS;
        } else {
            if (x) pad->button |= B_BUTTON;
            if (y) pad->button |= U_CBUTTONS;
            if (b) pad->button |= R_CBUTTONS;
            if (l1) pad->button |= L_TRIG;
            if (r1) pad->button |= R_TRIG;
            if (l2 || r2) pad->button |= Z_TRIG;
            if (select) pad->button |= L_TRIG;
        }
        if (start) pad->button |= START_BUTTON;
        if (du) pad->button |= U_CBUTTONS;
        if (dd) pad->button |= D_CBUTTONS;
        if (dl) pad->button |= L_CBUTTONS;
        if (dr) pad->button |= R_CBUTTONS;
    }
    if (rx < -0x4000) pad->button |= L_CBUTTONS;
    if (rx > 0x4000) pad->button |= R_CBUTTONS;
    if (ry < -0x4000) pad->button |= U_CBUTTONS;
    if (ry > 0x4000) pad->button |= D_CBUTTONS;
    if ((uint32_t)(lx * lx) + (uint32_t)(ly * ly) > (uint32_t)(DEADZONE * DEADZONE)) {
        pad->stick_x = lx / 409;                /* the game expects -80..80 */
        pad->stick_y = -ly / 409;
    }
}

struct ControllerAPI controller_arm = { controller_arm_init, controller_arm_read };
#endif
