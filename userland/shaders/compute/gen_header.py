#!/usr/bin/env python3
"""Regenerate ../../computedemo_shaders.h from the *.comp.mdsl files here.
    python3 gen_header.py            (run from anywhere)"""
import os, subprocess, sys, tempfile
HERE = os.path.dirname(os.path.abspath(__file__))
MDSLC = os.path.join(HERE, "..", "..", "..", "tools", "umcs", "mdslc.py")
OUT = os.path.join(HERE, "..", "..", "computedemo_shaders.h")
names = sorted(f[:-len(".comp.mdsl")] for f in os.listdir(HERE) if f.endswith(".comp.mdsl"))
lines = ["/* Generated from the .comp.mdsl files in shaders/compute/ with",
         " * shaders/compute/gen_header.py (tools/umcs/mdslc.py -a UMCS).",
         " * Regenerate after editing the shaders; do not edit by hand. */",
         "#pragma once", "#include <stdint.h>", ""]
for n in names:
    tmp = tempfile.mktemp(suffix=".umcs")
    subprocess.check_call([sys.executable, MDSLC, os.path.join(HERE, n + ".comp.mdsl"),
                           "-a", "UMCS", "-o", tmp], stdout=subprocess.DEVNULL)
    data = open(tmp, "rb").read(); os.unlink(tmp)
    lines.append("static const uint8_t cs_%s_umcs[%d] __attribute__((aligned(8))) = {" % (n, len(data)))
    for i in range(0, len(data), 12):
        lines.append("    " + ", ".join("0x%02x" % b for b in data[i:i + 12]) + ",")
    lines += ["};", ""]
open(OUT, "w").write("\n".join(lines))
print("wrote", os.path.normpath(OUT), "-", ", ".join(names))
