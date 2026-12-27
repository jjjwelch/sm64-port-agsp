#!/usr/bin/env python3
"""Link the console executable.  link.py OUT SDLDIR OBJ...
SDL's KMS/DRM driver calls libdrm, gbm and EGL; on the console those come from libmali.so.1. The program
names that library as one it needs; for the link a stand-in of the same name exports whatever the first
link found undefined (the real one is used at run time). drm/gbm/gl calls that the console's libraries
may lack go through the late-bound shims (src/pc/arm/*_shim.c)."""
import os, re, subprocess, sys
out, sdl, objs = sys.argv[1], sys.argv[2], sys.argv[3:]
ZIG = [sys.executable, "-m", "ziglang", "cc", "-target", "arm-linux-gnueabihf.2.29", "-mcpu=cortex_a7", "-mfloat-abi=hard", "-mfpu=neon-vfpv4"]
open(os.path.join(os.path.dirname(out), "objs.txt"), "w").write("\n".join(objs))     # for tools/arm/test/link_test.py
stub = os.path.join(os.path.dirname(out), "stub"); os.makedirs(stub, exist_ok=True)

def link(names):
    with open(os.path.join(stub, "stub.c"), "w") as f:
        f.write("int agsp_mali_stub;\n" + "".join("void %s(void){}\n" % n for n in names))
    r = subprocess.run(ZIG + ["-shared", "-Wl,-soname,libmali.so.1", "-o", os.path.join(stub, "libmali.so.1"), os.path.join(stub, "stub.c")], capture_output=True, text=True)
    if r.returncode: sys.stdout.write(r.stderr); sys.exit(1)
    return subprocess.run(ZIG + ["-o", out] + objs + [os.path.join(sdl, "libSDL2.a"), "-L" + stub, "-Wl,--no-as-needed", "-l:libmali.so.1", "-lm", "-lpthread", "-ldl", "-lrt"], capture_output=True, text=True)

r = link([])
if r.returncode:
    names = sorted(set(re.findall(r"undefined symbol: (\w+)", r.stderr)))
    if names and all(re.match(r"(drm|gbm_|egl|EGL)", n) for n in names):
        print("libmali provides:", " ".join(names)); r = link(names)
sys.stdout.write("\n".join(r.stderr.splitlines()[:40]) + "\n")
if r.returncode: sys.exit(1)
import shutil; shutil.copy2(out, out + ".unstripped")
subprocess.run(["arm-linux-gnueabihf-strip", out], capture_output=True)
print("linked", out, os.path.getsize(out))
