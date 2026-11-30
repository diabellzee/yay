#!/usr/bin/env python3
"""Link every CMake executable target on the host from EXACTLY the sources its
add_executable() lists. A source missing from a target (e.g. a new shared
utility the target now needs) becomes an "undefined reference" here instead of
a failed NDK build.

    NLOHMANN_INCLUDE=/path/to/json/include python3 scripts/check_link.py
"""
import os
import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
inc = os.environ.get("NLOHMANN_INCLUDE")
if not inc:
    sys.exit("set NLOHMANN_INCLUDE to the directory containing nlohmann/json.hpp")

txt = (ROOT / "CMakeLists.txt").read_text()
m = re.search(r"set\(COMMON_SOURCES(.*?)\)", txt, re.S)
common = re.findall(r"src/\S+\.cpp", m.group(1)) if m else []

ok = True
for m in re.finditer(r"add_executable\((\w+)(.*?)\n\)", txt, re.S):
    name, body = m.group(1), m.group(2)
    srcs = re.findall(r"src/\S+\.cpp", body)
    if "${COMMON_SOURCES}" in body:
        srcs += common
    cmd = ["g++", "-std=c++20", "-O0", f"-I{inc}", "-Isrc", "-w", *srcs, "-lz", "-o", f"/tmp/link_{name}"]
    r = subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True)
    undefined = [l.strip() for l in r.stderr.splitlines() if "undefined reference" in l]
    print(("OK   " if r.returncode == 0 else "FAIL ") + name, undefined[:2] if undefined else "")
    ok &= r.returncode == 0
sys.exit(0 if ok else 1)
