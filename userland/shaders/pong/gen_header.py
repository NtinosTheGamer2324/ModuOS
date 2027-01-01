#!/usr/bin/env python3
"""Regenerate ../../pong_light.h from the shaders here.
    python3 gen_header.py            (run from anywhere)"""
import os, subprocess, sys, tempfile
HERE = os.path.dirname(os.path.abspath(__file__))
MDSLC = os.path.join(HERE, "..", "..", "..", "tools", "umcs", "mdslc.py")
OUT = os.path.join(HERE, "..", "..", "pong_light.h")
SHADERS = [("pong_fs_umcs", "pong.frag.mdsl"), ("pong_post_umcs", "post.frag.mdsl")]
lines = ["/* Generated from the .mdsl files in shaders/pong/ with",
         " * shaders/pong/gen_header.py (tools/umcs/mdslc.py -a UMCS).",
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
