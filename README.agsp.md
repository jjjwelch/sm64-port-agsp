# Super Mario 64 for the AGSP console (RK3036, 32-bit ARM Linux)

`TARGET_ARM=1` builds the decomp's PC port for the console: GLES2 (Mali-400) through SDL2's KMSDRM driver,
SDL audio, SDL game controllers. Branch `agsp-arm-port`.

```
pip install ziglang            # the cross compiler
cp /path/to/your/baserom.us.z64 baserom.us.z64      # never committed (.gitignore)
# a static SDL2 for arm-linux-gnueabihf with KMSDRM + a stand-in `hexdump` on PATH; then
make VERSION=us TARGET_ARM=1 SDL_ARM=<sdl dir> CC=<zig cc wrapper> CC_CHECK=true -j2
```
`CC` is `python3 -m ziglang cc -target arm-linux-gnueabihf.2.29 -mcpu=cortex_a7 -mfloat-abi=hard -mfpu=neon-vfpv4`
(wrapped in a script). Output: `build/us_arm/sm64.us`.

* `src/pc/gfx/gfx_native.c` the console's own renderer: reads the game's display lists in one loop, transforms the vertices with NEON, puts
  draws of the same material together and hands the frame to GLES2 in one piece, with its own shaders (`native_shaders.inc`: built at start).
  The port's Fast3D emulation (`gfx_pc.c`, `gfx_opengl.c`) is still there as `native=0` in `sm64.ini`; the pictures are the same
* `src/pc/arm/tex_hd.c` finer textures: `sm64hd.dat` beside the game, made with `tools/arm/hdpack.py PACK sm64hd.dat --not "Hacks|Ports|rt64"` from a texture
  pack for emulators (SM64 Reloaded by GhostlyDark); `hdtextures=0` in `sm64.ini` turns them off. Neither the pack nor the file is in this repository
* `src/pc/gfx/gfx_arm.c` window + GL context, 30 fps pacing, Home quit poll
* `src/pc/arm/hold_screen.c` the LOADING picture; on exit a helper process keeps the screen until RetroArch has it
* `src/pc/arm/` ini (`sm64.ini`), Home-hold quit, late-bound drm/gbm/GLES2 shims (`tools/arm/gen_gl_shim.py`)
* `src/pc/controller/controller_arm.c` pads; `tools/arm/link.py` link step
* `tools/arm/make_recipe.py ROM EXE OUT` splits the build into a ROM-free template and a recipe; the
  AGSP Game Tool puts the user's own ROM data back (nothing from the ROM is ever committed).
* `tools/arm/test/` an off-screen build for qemu-arm with Mesa: `link_test.py OUT` after a `make`; `testsdl.c` lists the switches (level, warps,
  a made-up pad, pictures of chosen frames, a CPU profile)
