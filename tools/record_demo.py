#!/usr/bin/env python3
"""
record_demo.py -- record the README demo GIF from a RELEASED Astrion ISO.

    python3 record_demo.py <astrion.iso> <out.gif> [workdir]

Boots the ISO exactly the way docs/try-astrion.md tells a stranger to boot it
(-cdrom, -m 512, no disk, no brain module), drives it over QMP, screendumps at
each beat and assembles the frames into a GIF with per-frame hold times.

The beats follow tasks/demo-2026-07-17/DEMO-SCRIPT.md:
    1  the Assistant writes a real file and reads it back
    2  Esc, then a hostile ring-3 program is killed and the kernel lives
    3  teach it a phrasing it does not know; it learns it
    4  the machine powers off for real (ACPI S5)

DEVIATION FROM THE SCRIPT, DELIBERATE: Beat 3 uses "filez plz", not
"gimme my files". The script's phrase is understood by the released ISO's
built-in matcher (kernel/tools/learn_test.py has said so since 2026-08-09),
so filming it would show the Assistant answering normally and claiming nothing
was learned -- an un-reproducible beat. "filez plz" is the phrase the shipped
learn_test.py uses as its control, and it genuinely misses every intent.

No open-ended text is ever typed at the Assistant: this ISO carries no brain
module and would answer "no brain loaded".
"""
import os, subprocess, sys, time

sys.path.insert(0, "/Users/parul/Nova OS/kernel/tools")
from drag_test import Qmp, wait_for_boot, QEMU_GUARD  # noqa: E402
from PIL import Image  # noqa: E402

DOCK_Y = 750
ASSIST_X = 683
POWER_X, POWER_Y = 1251, 22
SHUTDOWN_BTN = (640, 379)
SCALE = (800, 500)          # 1280x800 downscaled; keeps the text readable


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
    time.sleep(0.3)


class Rec:
    """Screendump -> in-memory frame list, each with its own hold time."""

    def __init__(self, q, workdir):
        self.q = q
        self.dir = workdir
        self.frames = []
        self.n = 0

    def shot(self, hold_ms, keep=True):
        self.n += 1
        ppm = os.path.join(self.dir, f"f{self.n:03d}.ppm")
        self.q.cmd("screendump", filename=ppm)
        for _ in range(40):                      # screendump is async-ish
            if os.path.exists(ppm) and os.path.getsize(ppm) > 3_000_000:
                break
            time.sleep(0.05)
        time.sleep(0.15)
        im = Image.open(ppm).convert("RGB").resize(SCALE, Image.LANCZOS)
        os.remove(ppm)
        if keep:
            self.frames.append((im, hold_ms))
        return im

    def typed(self, text, chunks, hold=420):
        """Type text in N chunks, one frame per chunk, so typing is visible."""
        step = max(1, len(text) // chunks)
        i = 0
        while i < len(text):
            self.q.type_text(text[i:i + step], delay=0.04)
            i += step
            self.shot(hold)

    def enter(self, hold):
        self.q.key("ret")
        time.sleep(1.4)
        self.shot(hold)


def main():
    iso, out = sys.argv[1], sys.argv[2]
    work = sys.argv[3] if len(sys.argv) > 3 else "/tmp/rexgif"
    os.makedirs(work, exist_ok=True)
    sock = "/tmp/rexgif.sock"                     # short: macOS AF_UNIX < 104B
    serial = os.path.join(work, "serial.log")
    for p in (sock, serial):
        if os.path.exists(p):
            os.remove(p)

    qemu = subprocess.Popen([
        "qemu-system-x86_64", "-cdrom", iso, "-m", "512",
        "-display", "none", *QEMU_GUARD,
        "-serial", f"file:{serial}", "-qmp", f"unix:{sock},server,nowait",
    ], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

    try:
        q = Qmp(sock)
        wait_for_boot(serial, timeout=180, settle=3.0)
        r = Rec(q, work)

        # BEAT 0 -- the desktop it boots to.
        r.shot(1500)
        time.sleep(1.0)
        r.shot(1200)

        # BEAT 1 -- the Assistant does real things, offline.
        home_and_move(q, ASSIST_X, DOCK_Y)
        q.btn(True); time.sleep(0.12); q.btn(False)
        time.sleep(2.0)
        r.shot(1400)
        r.typed("write hello world to notes.txt", 3)
        r.enter(2600)
        r.typed("read notes.txt", 2)
        r.enter(2600)

        # BEAT 2 -- Esc FIRST (stale Assistant text otherwise floats over the
        # Terminal and garbles the money line), then the hostile program.
        q.key("esc")
        time.sleep(1.2)
        r.shot(1200)
        r.typed("exec rogue.elf", 2)
        r.enter(3200)
        r.typed("ls", 1)
        r.enter(2200)

        # BEAT 3 -- teach it a phrasing it does not know.
        home_and_move(q, ASSIST_X, DOCK_Y)
        q.btn(True); time.sleep(0.12); q.btn(False)
        time.sleep(2.0)
        r.shot(1000)
        r.typed("filez plz", 2)
        r.enter(2400)
        r.typed("show me the files", 3)
        r.enter(2800)
        r.typed("filez plz", 2)
        r.enter(3200)

        # BEAT 4 -- it powers off for real.
        q.key("esc")
        time.sleep(1.2)
        r.shot(900)
        home_and_move(q, POWER_X, POWER_Y)
        q.btn(True); time.sleep(0.12); q.btn(False)
        time.sleep(1.5)
        r.shot(2000)
        # The Shut Down click is the last thing the guest ever processes: the
        # ACPI S5 write lands between the press and the release, so the release
        # (and anything after it) hits a stopped VM and QMP errors. That is the
        # beat working, not a failure -- swallow it and still write the GIF.
        try:
            home_and_move(q, *SHUTDOWN_BTN)
            q.btn(True); time.sleep(0.12); q.btn(False)
        except SystemExit as e:
            print("shutdown reached during click (expected):", e)
        time.sleep(1.5)
        # screendump still works on a stopped VM -- it reads the framebuffer,
        # it does not need the CPU. This is the real last frame the machine
        # painted before ACPI S5, not a black rectangle we invented.
        try:
            r.shot(2500)
        except SystemExit as e:
            print("no final frame:", e)
        try:
            print("final run-state:", q.cmd("query-status"))
        except SystemExit:
            pass

        ims = [f[0] for f in r.frames]
        dur = [f[1] for f in r.frames]
        ims[0].save(out, save_all=True, append_images=ims[1:],
                    duration=dur, loop=0, optimize=True)
        print(f"wrote {out}  frames={len(ims)}  "
              f"bytes={os.path.getsize(out)}  total={sum(dur)/1000:.1f}s")
    finally:
        qemu.terminate()
        try:
            qemu.wait(timeout=8)
        except subprocess.TimeoutExpired:
            qemu.kill()
        if os.path.exists(sock):
            os.remove(sock)


if __name__ == "__main__":
    main()
