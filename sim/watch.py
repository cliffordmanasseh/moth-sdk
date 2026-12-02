#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Rebuild and restart a play-sim app whenever a source file changes.

    python3 sim/watch.py APP LP [extra sim args]

    make sim-watch                        (APP = $(SIM_WATCH), hello_play by
    make sim-watch SIM_WATCH=selftest      default; LP = .; extra = $(SIM_ARGS))

Run from the checkout that builds the app (build/sim/APP); LP is the path to
this SDK (`.` here).  Watches apps/ and sim/ of that checkout, and the
libplay sources, the sim engine and the fonts of LP.  On a change it stops
the running simulator, runs `make build/sim/APP`, and starts it again.  A
failed build leaves the error in the terminal and waits for the next save.
Ctrl-C stops the watcher and the simulator.
"""
from __future__ import annotations

import subprocess
import sys
import time
from pathlib import Path

ROOT = Path.cwd()


def snapshot(dirs: list[Path]) -> dict[Path, float]:
    files = {}
    for d in dirs:
        if not d.is_dir():
            continue
        for p in d.rglob("*"):
            if p.suffix in (".c", ".h", ".eve", ".l8", ".mk") or p.name == "Makefile":
                try:
                    files[p] = p.stat().st_mtime
                except FileNotFoundError:
                    pass
    return files


def stop(proc: subprocess.Popen | None) -> None:
    if proc and proc.poll() is None:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()


def main() -> int:
    if len(sys.argv) < 3:
        print(__doc__)
        return 2
    app, lp, extra = sys.argv[1], (ROOT / sys.argv[2]).resolve(), sys.argv[3:]
    dirs = sorted({ROOT / "apps", ROOT / "sim", lp / "libplay", lp / "sim",
                   lp / "assets" / "fonts"})
    target = f"build/sim/{app}"
    proc = None
    seen: dict[Path, float] = {}
    try:
        while True:
            now = snapshot(dirs)
            if now != seen:
                seen = now
                stop(proc)
                print(f"\n[sim-watch] make {target}", flush=True)
                if subprocess.run(["make", "-s", target], cwd=ROOT).returncode == 0:
                    proc = subprocess.Popen([str(ROOT / target), "--name", app, *extra],
                                            cwd=ROOT)
                else:
                    print("[sim-watch] build failed; fix and save again", flush=True)
                    proc = None
            time.sleep(0.4)
    finally:
        stop(proc)


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except KeyboardInterrupt:
        pass
