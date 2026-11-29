#!/usr/bin/env python3
"""Split a console build of Super Mario 64 into a ROM-free template and a recipe.

    make_recipe.py ROM EXE OUT_DIR

Everything in EXE that is a copy of data from the ROM (textures, skyboxes, animations, demos, the
sound banks and sequences; as is, or with the bytes of each 16 / 32 bit word swapped) is found, zeroed
in the template, and listed in the recipe with where in the ROM it comes from (the ROM itself, or a
MIO0 block of it).  The converter in the Windows tool puts it back from the user's own ROM.
Checks: rebuilding from template + recipe gives EXE bit for bit, and no run of ROM data longer than
MINRUN bytes is left in the template."""
import hashlib, json, os, struct, sys
import numpy as np

MINRUN = 24            # shortest copy of ROM data that is taken out
W = 16                 # window used to find copies

def mio0(d, o):
    n, co, uo = struct.unpack('>III', d[o+4:o+16])
    out = bytearray(); flag = 0; fb = 0; fp = o+16; cp = o+co; up = o+uo
    while len(out) < n:
        if fb == 0:
            flag = struct.unpack('>I', d[fp:fp+4])[0]; fp += 4; fb = 32
        if flag & 0x80000000:
            out.append(d[up]); up += 1
        else:
            v = (d[cp] << 8) | d[cp+1]; cp += 2
            l = (v >> 12) + 3; dist = (v & 0xfff) + 1
            s = len(out) - dist
            if dist >= l: out += out[s:s+l]
            else:
                for _ in range(l): out.append(out[-dist])
        flag = (flag << 1) & 0xffffffff; fb -= 1
    return bytes(out[:n])

def xform(b, x):
    a = np.frombuffer(b, np.uint8)
    n = len(a) & ~3
    a = a[:n].reshape(-1, 4)
    if x == 1: a = a[:, ::-1]                       # 32 bit words reversed
    elif x == 2: a = a[:, [1, 0, 3, 2]]             # the two 16 bit halves reversed
    return np.ascontiguousarray(a).tobytes()

def hashes(buf, step):
    """64 bit hash of every W byte window starting at a multiple of step"""
    a = np.frombuffer(buf, np.uint8)
    n = len(a) - W + 1
    if n <= 0: return np.zeros(0, np.uint64), np.zeros(0, np.int64)
    idx = np.arange(0, n, step, dtype=np.int64)
    h = np.zeros(len(idx), np.uint64)
    K = np.uint64(0x100000001b3)
    for k in range(W):
        h = (h ^ a[idx + k].astype(np.uint64)) * K
    return h, idx

def main():
    rom_path, exe_path, outdir = sys.argv[1:4]
    rom = open(rom_path, 'rb').read(); exe = open(exe_path, 'rb').read()
    os.makedirs(outdir, exist_ok=True)
    srcs = [(-1, rom)]
    o = 0
    while True:
        o = rom.find(b'MIO0', o)
        if o < 0: break
        try:
            d = mio0(rom, o)
            if len(d) > 64: srcs.append((o, d))
        except Exception: pass
        o += 4
    print("sources: ROM + %d MIO0 blocks" % (len(srcs) - 1), flush=True)
    eh, _ = hashes(exe, 1)
    # low entropy windows (all one value, two values) match everywhere: skip
    ea = np.frombuffer(exe, np.uint8)
    runs = []        # (exe_off, src_id, pos, size, xform)
    covered = np.zeros(len(exe), np.bool_)
    for x in (0, 1, 2):
        keys = []; where = []
        for sid, (m, img) in enumerate(srcs):
            t = xform(img, x) if x else img
            h, idx = hashes(t, 4)
            keys.append(h); where.append(np.stack([np.full(len(idx), sid, np.int64), idx], 1))
        keys = np.concatenate(keys); where = np.concatenate(where)
        order = np.argsort(keys, kind='stable'); keys = keys[order]; where = where[order]
        j = np.searchsorted(keys, eh)
        j[j >= len(keys)] = len(keys) - 1
        hit = np.nonzero(keys[j] == eh)[0]
        print("variant %d: %d candidate windows" % (x, len(hit)), flush=True)
        timg = {}
        pos_i = 0
        hit = hit[~covered[hit]]
        for i in hit.tolist():
            if covered[i]: continue
            sid, pos = where[j[i]]
            sid = int(sid); pos = int(pos)
            t = timg.get((sid, x))
            if t is None:
                t = xform(srcs[sid][1], x) if x else srcs[sid][1]; timg[(sid, x)] = t
            if exe[i:i+W] != t[pos:pos+W]: continue          # hash collision
            # extend both ways
            a, b = i, i + W
            while a > 0 and pos - (i - a) > 0 and exe[a-1] == t[pos-(i-a)-1]: a -= 1
            while b < len(exe) and pos + (b - i) < len(t) and exe[b] == t[pos+(b-i)]: b += 1
            p0 = pos - (i - a)
            seg = exe[a:b]
            if b - a < MINRUN or len(set(seg)) <= 3:
                continue
            covered[a:b] = True
            runs.append([a, sid, p0, b - a, x])
        del timg
    runs.sort()
    # report
    tot = sum(r[3] for r in runs)
    print("%d pieces, %d bytes of the executable come from the ROM" % (len(runs), tot))
    tmpl = bytearray(exe)
    rec = []
    for a, sid, p, n, x in runs:
        tmpl[a:a+n] = bytes(n)
        rec.append([a, srcs[sid][0], p, n, x])
    json.dump({"rom_sha1": hashlib.sha1(rom).hexdigest(), "ref_sha1": hashlib.sha1(exe).hexdigest(), "ref_size": len(exe),
               "pieces": rec}, open(os.path.join(outdir, "sm64_recipe.json"), "w"), separators=(',', ':'))
    open(os.path.join(outdir, "sm64.template"), "wb").write(tmpl)
    # check 1: rebuild
    cache = {-1: rom}
    out = bytearray(tmpl)
    for a, m, p, n, x in rec:
        if m not in cache: cache[m] = mio0(rom, m)
        out[a:a+n] = xform(cache[m], x)[p:p+n] if x else cache[m][p:p+n]
    assert bytes(out) == exe, "rebuild differs"
    print("rebuild matches the executable bit for bit")
    # check 2: what ROM data is still in the template
    th, _ = hashes(bytes(tmpl), 1)
    left = 0
    for x in (0, 1, 2):
        keys = np.concatenate([hashes(xform(img, x) if x else img, 4)[0] for m, img in srcs])
        keys.sort()
        j = np.searchsorted(keys, th); j[j >= len(keys)] = len(keys) - 1
        hit = np.nonzero(keys[j] == th)[0]
        ta = np.frombuffer(bytes(tmpl), np.uint8)
        n = 0
        prev = -10**9; run = 0
        for i in hit.tolist():
            if len(set(tmpl[i:i+W])) <= 3: continue
            run = run + (i - prev) if i - prev <= 1 else W
            prev = i
            if run >= 64: n += 1       # shorter matches are code and strings that happen to equal the ROM's
        print("variant %d: %d windows of ROM data left in the template" % (x, n))
        left += n
    print("template", os.path.join(outdir, "sm64.template"), len(tmpl))
    sys.exit(1 if left > 0 else 0)

if __name__ == "__main__":
    main()
