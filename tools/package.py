#!/usr/bin/env python3
"""Builds dist/uac2-bridge-v<version>.zip: the SD-card layout in sd/ plus the built module."""
import os, sys, zipfile

root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
version = sys.argv[1]
nsp = os.path.join(root, "uac2_bridge/out/nintendo_nx_arm64_armv8a/release/uac2_bridge.nsp")
if not os.path.isfile(nsp):
    sys.exit("build the module first: " + nsp + " is missing")

out = os.path.join(root, "dist", f"uac2-bridge-v{version}.zip")
os.makedirs(os.path.dirname(out), exist_ok=True)
with zipfile.ZipFile(out, "w", zipfile.ZIP_DEFLATED) as z:
    sd = os.path.join(root, "sd")
    for d, _, files in os.walk(sd):
        for f in files:
            p = os.path.join(d, f)
            z.write(p, os.path.relpath(p, sd).replace(os.sep, "/"))
    z.write(nsp, "atmosphere/contents/0100000000005AC2/exefs.nsp")
print(out)
