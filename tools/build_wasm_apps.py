#!/usr/bin/env python3
"""Build the WASM apps in apps/<id>/ (C sources + app.json) with the Kvadra SDK.

Each app is compiled with zig (wasm32-wasi reactor, wasi-libc) against the firmware's own os.h
and ui_kit.h, linked with sdk/kvadra_app.c, and written with its app.json to
firmware/build/storage/apps/<id>/ — the tree that becomes the /storage FAT image in the flash
image. The system calls an app may import are the natives registered in
firmware/components/wasm/wasm_apps.c: any other "env" import fails the build (the linker leaves
undefined functions as imports; the import section is checked here).
"""
import json
import os
import re
import shutil
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(ROOT, "firmware/build/storage")
HOST = os.path.join(ROOT, "firmware/components/wasm/wasm_apps.c")


def leb(data, i):
    """Unsigned LEB128 at i -> (value, next index)"""
    v = shift = 0
    while True:
        b = data[i]
        i += 1
        v |= (b & 0x7F) << shift
        shift += 7
        if b < 0x80:
            return v, i


def wasm_imports(path):
    """(module, name) of every function import"""
    data = open(path, "rb").read()
    i, out = 8, []
    while i < len(data):
        sid, size = data[i], None
        size, i = leb(data, i + 1)
        end = i + size
        if sid == 2:
            n, i = leb(data, i)
            for _ in range(n):
                ln, i = leb(data, i)
                mod = data[i:i + ln].decode()
                i += ln
                ln, i = leb(data, i)
                name = data[i:i + ln].decode()
                i += ln
                kind = data[i]
                i += 1
                if kind == 0:
                    _, i = leb(data, i)
                    out.append((mod, name))
                elif kind == 1:
                    i += 1
                    flags, i = leb(data, i)
                    _, i = leb(data, i)
                    if flags & 1:
                        _, i = leb(data, i)
                elif kind == 2:
                    flags, i = leb(data, i)
                    _, i = leb(data, i)
                    if flags & 1:
                        _, i = leb(data, i)
                else:
                    i += 2
        i = end
    return out


def main():
    natives = re.findall(r'NAT\("(\w+)"', open(HOST).read())
    shutil.rmtree(os.path.join(OUT, "apps"), ignore_errors=True)
    apps_dir = os.path.join(ROOT, "apps")
    for app in sorted(os.listdir(apps_dir)) if os.path.isdir(apps_dir) else []:
        src = os.path.join(apps_dir, app)
        manifest = os.path.join(src, "app.json")
        if not os.path.isfile(manifest):
            continue
        json.load(open(manifest))   # must parse
        out = os.path.join(OUT, "apps", app)
        os.makedirs(out)
        sources = sorted(os.path.join(src, f) for f in os.listdir(src) if f.endswith(".c"))
        cmd = ["zig", "cc", "--target=wasm32-wasi", "-mexec-model=reactor", "-O2", "-std=c11",
               "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
               "-I", os.path.join(ROOT, "sdk/include"),
               "-I", os.path.join(ROOT, "firmware/components/os/include"),
               "-I", os.path.join(ROOT, "firmware/components/apps"),
               *sources, os.path.join(ROOT, "sdk/kvadra_app.c"),
               "-Wl,--import-symbols",
               "-Wl,-z,stack-size=16384", "-Wl,--strip-all",
               "-o", os.path.join(out, "app.wasm")]
        r = subprocess.run(cmd)
        if r.returncode:
            sys.exit(f"{app}: build failed")
        wasm = os.path.join(out, "app.wasm")
        unknown = [f"{m}.{n}" for m, n in wasm_imports(wasm)
                   if (m == "env" and n not in natives) or m not in ("env", "wasi_snapshot_preview1")]
        if unknown:
            sys.exit(f"{app}: imports the system does not provide: {', '.join(unknown)}")
        shutil.copy(manifest, out)
        print(f"{app}: {os.path.getsize(os.path.join(out, 'app.wasm'))} bytes")
    os.makedirs(os.path.join(OUT, "apps"), exist_ok=True)


if __name__ == "__main__":
    main()
