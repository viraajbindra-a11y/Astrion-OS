#!/usr/bin/env python3
"""
fb_test.py — boot the kernel at more than one screen mode and prove it gets a
framebuffer it can actually paint on.

WHY THIS EXISTS
---------------
fb_validate() in src/kernel_mb2.c refuses any mode that is not 32 bits per
pixel, because every painter in this kernel writes uint32_t. That refusal is
correct and it is also the whole problem: a machine whose bootloader hands us
800x600x24 gets no desktop at all. Serial output, a black screen, and nothing
on it to explain why. For somebody booting a stranger's operating system off a
USB stick for the first time, that is the worst outcome there is — worse than a
crash, because a crash at least looks like a bug instead of a lie.

boot/multiboot2.S used to ask for depth 0, meaning "any reasonable mode", which
on hardware we do not own includes the one mode we cannot use. It now asks for
32 — AND THAT IS NOT ENOUGH, which is the reason this file is a boot test and
not a source review. GRUB ignores a depth the tag does not pair with a width and
a height; measured by printing $gfxpayload either side of the `multiboot2`
command, it rewrites the variable to the single word "auto" in both cases. What
actually works is an ordered gfxpayload list set AFTER `multiboot2`, which the
Makefile writes into grub.cfg, because the mode is not chosen until `boot`.

Two different things therefore have to hold, and only a boot can check either:

  1. the ISO AS SHIPPED comes up with a usable 32-bpp framebuffer;
  2. it still does at a DIFFERENT resolution, so what passes is the depth
     requirement and not one lucky mode.

And one control, which is what makes the two above mean anything:

  3. forced to 800x600x24, the kernel REFUSES and says exactly why. If this
     row passed, checks 1 and 2 would be satisfied by a kernel that accepted
     anything at all, and the thing being tested would be untested.

Resolutions are forced the same way the real grub.cfg sets them — a gfxpayload
line after `multiboot2` — so this test exercises the actual mechanism the ISO
depends on rather than a different one that happens to be easier to drive.

    python3 fb_test.py <iso-or-kernel.elf> <tag> [outdir]

Given an ISO, check 1 reads that ISO's own grub.cfg (the shipped path). Given a
kernel ELF, every check builds its own ISO and check 1 is skipped, because
there is no shipped grub.cfg to read.
"""
import os, re, shutil, subprocess, sys, tempfile, time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from drag_test import QEMU_GUARD, BOOT_MARKER

GRUB_MKRESCUE = (shutil.which("i686-elf-grub-mkrescue")
                 or shutil.which("grub-mkrescue"))

# What the kernel prints once fb_validate() has had its say. Both shapes, so a
# refusal is READ rather than inferred from the absence of a success line —
# "the kernel said no" and "the kernel never got that far" are different
# failures and must not look the same here.
FB_OK = re.compile(r"framebuffer\s*:\s*(\d+)x(\d+) @ (\d+) bpp")
FB_BAD = re.compile(r"framebuffer\s*:\s*UNUSABLE - (.+)")
FB_GOT = re.compile(r"got (\d+)x(\d+) @ (\d+) bpp")


def build_iso(kernel_elf, gfx, workdir):
    """An ISO whose grub.cfg forces one gfxpayload, and nothing else changed."""
    if not GRUB_MKRESCUE:
        raise SystemExit("FAIL: no grub-mkrescue (tried i686-elf-grub-mkrescue, "
                         "grub-mkrescue) - cannot build a probe ISO")
    root = os.path.join(workdir, "iso")
    os.makedirs(os.path.join(root, "boot", "grub"), exist_ok=True)
    shutil.copy(kernel_elf, os.path.join(root, "boot", "kernel_mb2.elf"))
    with open(os.path.join(root, "boot", "grub", "grub.cfg"), "w") as fh:
        fh.write("set timeout=0\nset default=0\n"
                 'menuentry "Astrion fb probe" {\n'
                 "  multiboot2 /boot/kernel_mb2.elf\n"
                 # AFTER the multiboot2 line. Before it, GRUB overwrites this
                 # while loading the kernel and the probe would silently test
                 # nothing. That is the bug this whole file is about.
                 f"  set gfxpayload={gfx}\n"
                 "  boot\n}\n")
    iso = os.path.join(workdir, "probe.iso")
    subprocess.run([GRUB_MKRESCUE, "-o", iso, root],
                   check=True, stdout=subprocess.DEVNULL,
                   stderr=subprocess.DEVNULL)
    return iso


def boot(iso, serial, timeout=120):
    """Boot until the kernel says it finished, or give up and say so."""
    if os.path.exists(serial):
        os.remove(serial)
    qemu = subprocess.Popen(
        ["qemu-system-x86_64", "-cdrom", iso, "-m", "512", "-display", "none",
         *QEMU_GUARD, "-serial", f"file:{serial}"],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        deadline = time.time() + timeout
        while time.time() < deadline:
            time.sleep(0.5)
            try:
                with open(serial, "rb") as fh:
                    if BOOT_MARKER in fh.read():
                        break
            except FileNotFoundError:
                pass
        time.sleep(1.5)
    finally:
        qemu.terminate()
        try:
            qemu.wait(timeout=10)
        except subprocess.TimeoutExpired:
            qemu.kill()
    with open(serial, errors="replace") as fh:
        return fh.read()


def main():
    if len(sys.argv) < 3:
        raise SystemExit(__doc__)
    target, tag = sys.argv[1], sys.argv[2]
    here = os.path.dirname(os.path.abspath(__file__))
    out = sys.argv[3] if len(sys.argv) > 3 else here
    os.makedirs(out, exist_ok=True)

    is_iso = target.lower().endswith(".iso")
    bad = 0

    def check(ok, what):
        nonlocal bad
        print(f"[{tag}] [{'PASS' if ok else 'FAIL'}] {what}")
        if not ok:
            bad += 1

    def report(txt):
        """(width, height, bpp) the kernel ACCEPTED, or None, plus its reason.

        A REFUSAL IS CHECKED FIRST, and that order is load-bearing. The kernel
        prints two lines that both start "framebuffer     :" — one describing
        the mode the bootloader handed over, and then, separately, whether
        fb_validate() will let anything paint on it:

            framebuffer     : 800x600 @ 24 bpp, base=0x00000000fd000000
            framebuffer     : UNUSABLE - needs 32 bpp

        Reading the first one and stopping means a refused framebuffer reports
        as an accepted one. That is not a hypothetical: the first version of
        this function did exactly that, and the 24-bpp control was the row that
        caught it. Worth the paragraph — a control that is read wrong is worse
        than no control, because it reports green.
        """
        b = FB_BAD.search(txt)
        if b:
            return None, b.group(1).strip()
        m = FB_OK.search(txt)
        if m:
            return (int(m.group(1)), int(m.group(2)), int(m.group(3))), None
        return None, None

    work = tempfile.mkdtemp(prefix="astrion-fb-")
    try:
        # ── 1. the ISO exactly as it ships ──
        if is_iso:
            txt = boot(target, os.path.join(out, f"fb-{tag}-shipped.log"))
            mode, why = report(txt)
            print(f"[{tag}] shipped ISO: {mode if mode else 'REFUSED (' + str(why) + ')'}")
            check(BOOT_MARKER.decode() in txt,
                  "the ISO as shipped finishes booting")
            check(mode is not None,
                  f"...with a framebuffer it can paint on (said: {why})")
            if mode:
                check(mode[2] == 32, f"...and it is 32 bpp (got {mode[2]})")
                # Not a fixed number: a future grub.cfg may legitimately pick a
                # different size, and this test is about DEPTH. A size floor is
                # still worth having - a 0-wide framebuffer validates fine and
                # paints nothing.
                check(mode[0] >= 640 and mode[1] >= 480,
                      f"...and big enough to draw a desktop on ({mode[0]}x{mode[1]})")
        else:
            print(f"[{tag}] [SKIP] shipped-ISO check: given a kernel ELF, so "
                  f"there is no shipped grub.cfg to read")

        kernel = target
        if is_iso:
            # Probe ISOs are built from the ELF next to the ISO, not from the
            # ISO's contents - extracting a file out of an ISO 9660 image needs
            # a tool that is not guaranteed to be on either machine this runs
            # on. Named explicitly so a mismatch is a loud failure rather than
            # a test of the wrong binary.
            kernel = os.path.join(os.path.dirname(os.path.abspath(target)),
                                  "kernel_mb2.elf")
            if not os.path.exists(kernel):
                raise SystemExit(
                    f"FAIL: need {kernel} beside the ISO to build the probe "
                    f"ISOs for the other resolutions")

        # ── 2. a SECOND resolution, so what passed above is the depth ──
        for gfx, want in (("1280x800x32", (1280, 800)),
                          ("1024x768x32", (1024, 768))):
            iso = build_iso(kernel, gfx, work)
            txt = boot(iso, os.path.join(out, f"fb-{tag}-{gfx}.log"))
            mode, why = report(txt)
            check(mode is not None and mode[2] == 32,
                  f"{gfx}: a usable 32-bpp framebuffer (said: {mode or why})")
            if mode:
                check((mode[0], mode[1]) == want,
                      f"{gfx}: and it really is {want[0]}x{want[1]} - the mode "
                      f"was honoured, not ignored (got {mode[0]}x{mode[1]})")
                check("boot screen: skipped" not in txt,
                      f"{gfx}: and the kernel painted rather than skipping")

        # ── 3. THE CONTROL ──
        #
        # 24 bpp is the mode this kernel cannot use, and 800x600x24 is the exact
        # case that sends a stranger's laptop to a black screen. The kernel has
        # to REFUSE it and say so: if this row passed, the two above would be
        # satisfied by a kernel that accepted anything and neither would be
        # testing a thing.
        iso = build_iso(kernel, "800x600x24", work)
        txt = boot(iso, os.path.join(out, f"fb-{tag}-800x600x24.log"))
        mode, why = report(txt)
        check(mode is None,
              f"CONTROL 800x600x24: the kernel REFUSES it instead of painting "
              f"garbage (said: {mode or why})")
        check(why is not None and "32 bpp" in why,
              f"CONTROL: and the reason it gives names the requirement ({why})")
        g = FB_GOT.search(txt)
        check(bool(g) and (int(g.group(1)), int(g.group(2)), int(g.group(3)))
              == (800, 600, 24),
              f"CONTROL: and it reports what it actually got, so the mode "
              f"really was forced ({g.groups() if g else None})")
        check("set a 32-bpp mode" in txt,
              "CONTROL: and it tells the reader how to get the desktop back")
        # The kernel must still RUN. A refused framebuffer disables graphics; it
        # must not stop the boot, or a 24-bpp machine has no serial console
        # either and there is nothing left to diagnose with.
        check(BOOT_MARKER.decode() in txt,
              "CONTROL: and the kernel still finishes booting, on serial alone")
    finally:
        shutil.rmtree(work, ignore_errors=True)

    verdict = ("CLEAN - 32 bpp at two resolutions, and 24 bpp refused out loud"
               if not bad else f"{bad} FAILURE(S)")
    print(f"[{tag}] VERDICT: {verdict}")
    return 0 if not bad else 1


if __name__ == "__main__":
    sys.exit(main())
