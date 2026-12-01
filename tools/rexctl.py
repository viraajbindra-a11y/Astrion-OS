#!/usr/bin/env python3
"""
rexctl.py -- drive an ALREADY-RUNNING QEMU over its QMP socket, one step at a
time, from separate shell invocations.

Why this exists: shot.py boots its own QEMU per run, so a 20-step stranger
walkthrough is 20 boots. This connects to a long-lived VM instead, so one boot
can be driven across many commands and every frame can be LOOKED AT between
steps.

    python3 rexctl.py <qmp.sock> <outdir> '<script>'

Script is semicolon-separated (same vocabulary as kernel/tools/shot.py):
    click:X,Y      slam to origin, step to X,Y, left click
    move:X,Y       same without the click
    type:text      type ASCII, lowercase only (QCODE in drag_test.py)
    enter          one Return
    key:qcode      one press+release of a raw qcode ('esc', 'ret', 'f1', ...)
    wait:SEC       sleep
    shot:name      screendump -> <outdir>/<name>.png
    status         print run-state (a dead guest must not look like a pass)

Mouse moves are relative PS/2 deltas. QEMU clamps each one to ~+-255, so a
single big delta lands short and the click misses. Hence the slam-to-origin +
<=100px stepping, copied from dock_test.py rather than reinvented.
"""
import os, subprocess, sys, time

sys.path.insert(0, "/Users/parul/Nova OS/kernel/tools")
from drag_test import Qmp, QCODE  # noqa: E402


def home_and_move(q, x, y):
    for _ in range(32):
        q.rel(-120, -120)
        time.sleep(0.006)
    dx, dy = x, y
    while dx or dy:
        sx, sy = min(dx, 100), min(dy, 100)
        q.rel(sx, sy)
        dx -= sx
        dy -= sy
        time.sleep(0.010)
    time.sleep(0.35)


def png(ppm):
    out = ppm[:-4] + ".png"
    subprocess.run(["sips", "-s", "format", "png", ppm, "--out", out],
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                   check=True)
    os.remove(ppm)
    return out


def main():
    sock, outdir, script = sys.argv[1], sys.argv[2], sys.argv[3]
    os.makedirs(outdir, exist_ok=True)
    q = Qmp(sock)
    for step in script.split(";"):
        step = step.strip()
        if not step:
            continue
        op, _, arg = step.partition(":")
        if op in ("click", "move"):
            x, y = (int(v) for v in arg.split(","))
            home_and_move(q, x, y)
            if op == "click":
                q.btn(True)
                time.sleep(0.12)
                q.btn(False)
                time.sleep(0.9)
            print(f"{op} {x},{y}")
        elif op == "type":
            q.type_text(arg, delay=0.045)
            print(f"type {arg!r}")
        elif op == "enter":
            q.key("ret")
            time.sleep(0.6)
            print("enter")
        elif op == "key":
            q.key(arg)
            time.sleep(0.35)
            print(f"key {arg}")
        elif op == "wait":
            time.sleep(float(arg))
            print(f"wait {arg}")
        elif op == "shot":
            ppm = os.path.join(outdir, arg + ".ppm")
            q.cmd("screendump", filename=ppm)
            time.sleep(0.8)
            print("SHOT " + png(ppm))
        elif op == "status":
            print("STATUS " + repr(q.cmd("query-status")))
        else:
            raise SystemExit(f"rexctl: unknown step {step!r}")
    st = q.cmd("query-status")
    print("END STATUS " + repr(st))
    if st.get("running") is False:
        raise SystemExit("guest NOT running: run-state %r" % st.get("status"))


if __name__ == "__main__":
    main()
