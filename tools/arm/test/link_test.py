#!/usr/bin/env python3
"""link_test.py OUT [BUILD_DIR] -- the console program with an off-screen Mesa context instead of SDL's video half (testsdl.c), from the
objects of the last make, for qemu-arm. The EGL headers come from KHR (an SDL source's src/video/khronos)."""
import os, re, subprocess, sys
HERE = os.path.dirname(os.path.abspath(__file__)); ROOT = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
B = sys.argv[2] if len(sys.argv) > 2 else os.path.join(ROOT, "build/us_arm"); SDL = os.environ.get("SDL_ARM", "/home/claude/arm/sdl")
ZIG = [sys.executable, "-m", "ziglang", "cc", "-target", "arm-linux-gnueabihf.2.29", "-mcpu=cortex_a7", "-mfloat-abi=hard", "-mfpu=neon-vfpv4"]
W = os.path.join(B, "test"); os.makedirs(W, exist_ok=True)
names = sorted(set(re.findall(r"\bTS_(\w+)\(", open(os.path.join(HERE, "testsdl.c")).read())))
subprocess.check_call(ZIG + ["-O2", "-w", "-I", os.environ.get("KHR", "/tmp/sdl2/src/video/khronos"), "-I", SDL, "-I", os.path.join(SDL, "include"), "-c", os.path.join(HERE, "testsdl.c"), "-o", os.path.join(W, "testsdl.o")])
listed = open(os.path.join(B, "objs.txt")).read().split("\n")
out = []
for o in listed:
    if not o: continue
    p = os.path.join(ROOT, o) if not os.path.isabs(o) else o
    if len(sys.argv) > 2: p = p.replace(os.path.join(ROOT, "build/us_arm"), B)
    red = []
    if re.search(r"(gfx_arm|controller_arm|gl_shim|hold_screen)\.o$", p): red = sum([["--redefine-sym", "SDL_%s=TS_%s" % (x, x)] for x in names], [])
    if p.endswith("hold_screen.o"): red[red.index("SDL_GL_SwapWindow=TS_GL_SwapWindow")] = "SDL_GL_SwapWindow=T_no_swap"      # (LOADING and black: not frames)
    if p.endswith("pc_main.o"): red = ["--redefine-sym", "create_next_audio_buffer=T_create_next_audio_buffer"]
    if p.endswith("levels/intro/script.o"): red = ["--redefine-sym", "lvl_intro_update=T_lvl_intro_update"]
    if red:
        n = os.path.join(W, os.path.basename(os.path.dirname(p)) + "_" + os.path.basename(p)); subprocess.check_call(["arm-linux-gnueabihf-objcopy"] + red + [p, n]); p = n
    out.append(p)
r = subprocess.run(ZIG + ["-o", sys.argv[1]] + out + [os.path.join(W, "testsdl.o"), os.path.join(SDL, "libSDL2.a"), "-L" + os.path.join(B, "stub"), "-Wl,--no-as-needed", "-l:libmali.so.1", "-lm", "-lpthread", "-ldl", "-lrt"], capture_output=True, text=True)
if r.returncode: print(r.stderr[-3000:]); sys.exit(1)
print("linked", sys.argv[1])
