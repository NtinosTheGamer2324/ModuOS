#!/usr/bin/env python3
"""Compile the compute kernels in userland/shaders/compute with mdslc and check
their results against Python references on the reference interpreter
(wumcs-emu.py). A failure here is a compiler or ABI-model bug, found without a
GPU. Run:  python3 wumcs-emu-test.py"""
import os, random, struct, subprocess, sys, tempfile
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import importlib.util
spec = importlib.util.spec_from_file_location("emu", os.path.join(HERE, "wumcs-emu.py"))
emu = importlib.util.module_from_spec(spec); spec.loader.exec_module(emu)
SH = os.path.join(HERE, "..", "..", "userland", "shaders", "compute")
f32, bits2f, f2bits = emu.f32, emu.bits2f, emu.f2bits


def build(name):
    out = tempfile.mktemp(suffix=".umcs")
    subprocess.check_call([sys.executable, os.path.join(HERE, "mdslc.py"),
                           os.path.join(SH, name + ".comp.mdsl"), "-a", "UMCS", "-o", out],
                          stdout=subprocess.DEVNULL)
    data = open(out, "rb").read(); os.unlink(out)
    return emu.Emu(data)


def ints(n, seed=1, lo=-1000, hi=1000):
    rnd = random.Random(seed)
    return [rnd.randint(lo, hi) for _ in range(n)]


def pack_i(v): return bytearray(struct.pack("<%di" % len(v), *v))
def pack_f(v): return bytearray(struct.pack("<%df" % len(v), *v))
def unpack_i(b): return list(struct.unpack("<%di" % (len(b) // 4), bytes(b)))
def unpack_f(b): return list(struct.unpack("<%df" % (len(b) // 4), bytes(b)))
def uni(*vals):
    out = b""
    for v in vals:
        out += struct.pack("<f", v) if isinstance(v, float) else struct.pack("<i", v)
    return out


fails = 0
def check(ok, name):
    global fails
    print(("[PASS] " if ok else "[FAIL] ") + name)
    fails += 0 if ok else 1


# ---- scan: shared memory + barrier inside a data-dependent-looking loop
e = build("scan")
data = ints(256)
out = bytearray(4 * 4)
e.run((4, 1, 1), {0: pack_i(data), 1: out})
check(unpack_i(out) == [sum(data[i * 64:(i + 1) * 64]) for i in range(4)], "scan (shared + barrier)")

# ---- histogram: atomics (shared and global), barrier, strided loop
e = build("histogram")
n = 3000
vals = [random.Random(7).randint(0, 2**31 - 1) for _ in range(1)]
rnd = random.Random(7)
vals = [rnd.randint(0, 2**31 - 1) for _ in range(n)]
hist = bytearray(256 * 4)
e.run((3, 1, 1), {0: pack_i(vals), 1: hist}, uni(n))
want = [0] * 256
for v in vals: want[v & 255] += 1
check(unpack_i(hist) == want, "histogram (atomics + barrier, uneven trip counts)")

# ---- mandelbrot: float loops, bounds test, divergence
e = build("mandelbrot")
W, H, MAXI = 40, 24, 60
cx, cy, scale = -0.6, 0.0, 0.08
buf = bytearray(W * H * 4)
e.run(((W + 7) // 8, (H + 7) // 8, 1), {0: buf}, uni(W, H, MAXI, f32(cx), f32(cy), f32(scale)))
got = unpack_i(buf)
ok = True
for py in range(H):
    for px in range(W):
        x0 = f32(f32(cx) + f32(f32(float(px)) - f32(f32(float(W)) * 0.5)) * f32(scale))
        y0 = f32(f32(cy) + f32(f32(float(py)) - f32(f32(float(H)) * 0.5)) * f32(scale))
        x = y = 0.0; i = 0
        while i < MAXI and f32(f32(x * x) + f32(y * y)) <= 4.0:
            t = f32(f32(f32(x * x) - f32(y * y)) + x0)
            y = f32(f32(f32(2.0 * x) * y) + y0)
            x = t; i += 1
        if got[py * W + px] != i:
            ok = False
check(ok, "mandelbrot (float, per-pixel loop, 2D groups, bounds guard)")
check(max(got) == MAXI and min(got) < 5, "mandelbrot has both interior and exterior pixels")

# ---- nbody: reads every body from a storage buffer
e = build("nbody")
N = 70
rnd = random.Random(3)
pos = []
for _ in range(N):
    pos += [f32(rnd.uniform(-5, 5)), f32(rnd.uniform(-5, 5)), f32(rnd.uniform(-5, 5)), f32(rnd.uniform(0.5, 2))]
acc = bytearray(N * 16)
e.run(((N + 63) // 64, 1, 1), {0: pack_f(pos), 1: acc}, uni(N, f32(0.05)))
got = unpack_f(acc)
worst = 0.0
for i in range(N):
    ax = ay = az = 0.0
    for j in range(N):
        dx = f32(pos[j*4] - pos[i*4]); dy = f32(pos[j*4+1] - pos[i*4+1]); dz = f32(pos[j*4+2] - pos[i*4+2])
        r2 = f32(f32(f32(f32(dx*dx) + f32(dy*dy)) + f32(dz*dz)) + f32(0.05))
        inv = f32(1.0 / (r2 ** 0.5))
        s = f32(f32(f32(pos[j*4+3] * inv) * inv) * inv)
        ax = f32(ax + f32(dx * s)); ay = f32(ay + f32(dy * s)); az = f32(az + f32(dz * s))
    for k, w in enumerate((ax, ay, az)):
        worst = max(worst, abs(got[i*4+k] - w) / (abs(w) + 1e-6))
check(worst < 1e-3, "nbody (O(n^2) over a storage buffer), worst rel. error %.2g" % worst)

print("\n%s" % ("all passed" if not fails else "%d FAILED" % fails))
sys.exit(1 if fails else 0)
