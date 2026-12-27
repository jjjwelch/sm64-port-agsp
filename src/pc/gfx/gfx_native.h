#ifndef GFX_NATIVE_H
#define GFX_NATIVE_H
/* gfx_native.c -- the console's own renderer (sm64.ini native=1). gfx_pc.c + gfx_opengl.c stay as native=0. */
#include <stdbool.h>
#include <PR/gbi.h>
extern int gNativeGfx;                  /* 1: gfx_native.c draws; set by gfx_native_init */
bool gfx_native_init(void);             /* reads sm64.ini, builds the shaders; false: native=0 */
void gfx_native_run(const Gfx *list);   /* one frame: the display list read, drawn and stretched to the screen (not swapped) */
/* gfx_opengl.c: the off-screen picture. *fbo 0: the game draws straight to the screen (then w,h is the screen) */
void arm_rt_setup(unsigned *fbo, unsigned *tex, int *w, int *h, int *sw, int *sh, float *sx);
#endif
