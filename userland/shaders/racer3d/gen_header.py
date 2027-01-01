#!/usr/bin/env python3
"""Regenerate ../../racer3d_shaders.h from the shaders here.
    python3 gen_header.py            (run from anywhere)"""
import os, subprocess, sys, tempfile
HERE = os.path.dirname(os.path.abspath(__file__))
MDSLC = os.path.join(HERE, "..", "..", "..", "tools", "umcs", "mdslc.py")
OUT = os.path.join(HERE, "..", "..", "racer3d_shaders.h")
SHADERS = [("racer_vs_umcs", "racer3d.vert.mdsl"),
           ("racer_fs_umcs", "racer3d.frag.mdsl"),
           ("racer_shadow_vs_umcs", "shadow.vert.mdsl"),
           ("racer_shadow_fs_umcs", "shadow.frag.mdsl"),
           ("racer_nitro_cs_umcs", "nitro.comp.mdsl"),
           ("racer_nitro_fs_umcs", "nitro.frag.mdsl"),
           ("racer_fxaa_fs_umcs", "fxaa.frag.mdsl")]
lines = ["/* Generated from the .mdsl files in shaders/racer3d/ with",
         " * shaders/racer3d/gen_header.py (tools/umcs/mdslc.py -a UMCS).",
         " * Regenerate after editing the shaders; do not edit by hand. */",
         "#pragma once", "#include <stdint.h>", ""]
for name, src in SHADERS:
    with tempfile.TemporaryDirectory() as tmp:
        out = os.path.join(tmp, "s.umcs")
        subprocess.check_call([sys.executable, MDSLC, os.path.join(HERE, src),
                               "-a", "UMCS", "-o", out], stdout=subprocess.DEVNULL)
        with open(out, "rb") as f:
            data = f.read()
    lines.append("static const uint8_t %s[%d] __attribute__((aligned(8))) = {" % (name, len(data)))
    for i in range(0, len(data), 12):
        lines.append("    " + ", ".join("0x%02x" % b for b in data[i:i + 12]) + ",")
    lines += ["};", ""]
    print(name, len(data), "bytes")
with open(OUT, "w") as f:
    f.write("\n".join(lines))
