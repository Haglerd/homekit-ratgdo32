#!/usr/bin/env python3
#
# This script runs patch command on specified files.
#
# fork patch invocations:
#   - hap_heap_gate.patch (log-audit-20260517-001) — HAP preflight gate
#     applied against the vendored HomeSpan TempBuffer ctor in HAP.cpp.
#     Without it, low-heap HomeKit requests crash on the TempBuffer ctor
#     (observed .84 crash 2026-05-17 08:20 CDT at free=324 B).
#   - hap_client_log.patch — calls the hap_client_*() hooks in
#     src/homekit_health.cpp so HomeKit connects/disconnects, and which side
#     closed, reach syslog. HomeSpan only prints them to serial.
#
# Copyright (c) 2024-25 David Kerr, https://github.com/dkerr64
#
import os
import subprocess

Import("env")
#print(env['PROJECT_PACKAGES_DIR']);
#print(env['PROJECT_LIBDEPS_DIR']);

if os.name == "nt":
    # On Windows the dev environment doesn't ship the POSIX `patch` binary
    # by default; the build is exercised by CI on Linux. Local Windows
    # builds will use whatever was last patched in `.pio/libdeps/...`.
    # If patches need a refresh, run `patch -N -p0 < <patchfile>` manually
    # from a bash shell.
    pass
else:
    # Idempotent re-apply (-N skips already-applied hunks). -p0 because the
    # patch files use relative paths from the repo root.
    repo_root = env['PROJECT_DIR']
    libdeps = env['PROJECT_LIBDEPS_DIR']
    pio_env = env['PIOENV']  # e.g. "ratgdo_esp32dev"

    src_dir = os.path.join(libdeps, pio_env, "HomeSpan", "src")

    # (patch file, patched file, text that proves the patch is in)
    # hap_heap_gate.patch holds one file; hap_client_log.patch holds two, named
    # relative to src_dir, so both run from there.
    patches = [
        ("hap_heap_gate.patch", "HAP.cpp", "hap_client_refused(this)"),
        ("hap_client_log.patch", "HomeSpan.cpp", "hap_client_closed(&*currentClient"),
        ("hap_client_log.patch", "HAP.cpp", "hap_client_note_close(this"),
    ]
    if not os.path.isdir(src_dir):
        print("ERROR: HomeSpan source not found, cannot patch: %s" % src_dir)
        env.Exit(1)
    else:
        def missing():
            out = []
            for name, target, marker in patches:
                with open(os.path.join(src_dir, target), encoding="utf-8", errors="replace") as f:
                    if marker not in f.read():
                        out.append(name)
            return list(dict.fromkeys(out))

        # A rejected hunk gives a non-zero exit code even if the marker text went in.
        failed = [name for name in missing()
                  if subprocess.call(["patch", "-N", "-p0", "-i", os.path.join(repo_root, name)], cwd=src_dir) != 0]
        # A failed hunk would otherwise ship a build without the patch.
        if failed or missing():
            print("ERROR: HomeSpan patches did not apply: %s" % ", ".join(failed or missing()))
            env.Exit(1)
