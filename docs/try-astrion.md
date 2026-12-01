# Try Astrion

Astrion is an operating system written from scratch in C. There is no Linux
underneath it and no Windows underneath it — when it boots, the only software
running on the machine is Astrion.

It has a desktop, windows you can drag, a Terminal with 52 commands, a text
editor that saves to a real filesystem, a file browser, a calculator, a system
monitor, settings, and Snake. It also has an assistant that runs the machine
from plain English — not a chatbot, and not an app: it is kernel code, and it
**learns how you phrase things**.

You can run it in about five minutes, on the computer you already have. You do
not need a spare machine.

> **Which file.** Download **astrion.iso** from the
> [os-v0.3 release](https://github.com/viraajbindra-a11y/Astrion-OS/releases/tag/os-v0.3)
> — also the [latest release](https://github.com/viraajbindra-a11y/Astrion-OS/releases/latest).
> The kernel ISO is the release marked *Latest*. Anything tagged `v0.x` without
> the `os-` prefix is the older web-desktop track and is not this.
>
> That ISO was built on 2026-10-14. `main` has moved since. If something below
> isn't in the ISO you booted, that's the gap — please
> [say so](https://github.com/viraajbindra-a11y/Astrion-OS/issues).

---

## The way we test: QEMU

Every automated test in this project runs under QEMU, so if anything is going to
work, it is this. Start here.

**Mac** (needs [Homebrew](https://brew.sh)):

```bash
brew install qemu
```

**Windows**: install from [qemu.org/download](https://www.qemu.org/download/#windows)

**Linux**:

```bash
sudo apt install qemu-system-x86
```

Then, in the folder where you downloaded the ISO:

```bash
qemu-system-x86_64 -cdrom astrion.iso -m 512
```

You should reach the desktop in a couple of seconds.

## If you'd rather have a GUI: VirtualBox

VirtualBox is free and runs on Windows, Mac and Linux.

1. Install it from [virtualbox.org](https://www.virtualbox.org/wiki/Downloads).
2. Open VirtualBox → **New**.
   * Name: `Astrion`
   * Type: **Other**, Version: **Other/Unknown (64-bit)**
   * Memory: **512 MB** is plenty
   * Hard disk: choose **Do not add a virtual hard disk** — Astrion runs from
     the ISO. (Add one later if you want your files to survive a reboot; see
     *Keeping your files* below.)
3. Select the new machine → **Settings → Storage** → click the empty CD icon →
   choose your `astrion.iso`.
4. **Start.**

> **Honestly:** nobody has confirmed VirtualBox yet. It *should* work — Astrion
> asks for a plain BIOS boot and a PS/2 keyboard, which is exactly what
> VirtualBox provides — but every test we run is QEMU. If it misbehaves here and
> works under QEMU, that is a real bug and it is ours. Please report it.

## On a Mac: UTM

[UTM](https://mac.getutm.app) is QEMU with a friendly interface. Create a new
**Emulate** machine, pick **Other**, and point its CD drive at `astrion.iso`.
Emulate, not Virtualize — Astrion is x86-64, and Apple Silicon Macs are not.

Same caveat as VirtualBox: the kernel ISO has not been confirmed in UTM. If you
get there first, tell us what happened.

---

## What to do once it boots

The Terminal opens by itself and tells you where to start.

**If you only have twenty seconds**, type this:

```
exec rogue.elf
```

`rogue.elf` is a ring-3 program shipped inside the image whose entire job is to
try to write to kernel memory. The CPU kills it. The shell keeps its prompt.
That is per-process memory isolation, and it is the fastest way to tell whether
this is a real kernel.

**Click `Assistant` in the dock** and ask it things:

```
how much memory
list my files
what version
what's running
write hello to notes.txt
read notes.txt
set the accent to teal
```

Each of those is answered or done by kernel code reading the kernel's own
structures — there is nothing behind it. `set the accent to teal` repaints every accent
on screen while you watch — the blue outlines, the prompt, the dock highlight.

**Then teach it something.** Ask for something it does not understand:

```
filez plz
```

It will say so. Now say it a way it *does* understand:

```
show me the files
```

It answers, and tells you it learned. Now ask the first way again — it works.

That lesson is written to disk — but only if there IS a disk. The QEMU line at
the top of this page has no drive attached, so `sync` will tell you so and
nothing survives the window closing. To see persistence, boot with one:

```
qemu-img create -f raw astrion.disk 8M
qemu-system-x86_64 -cdrom astrion.iso -m 512 -hda astrion.disk
```

Type `sync` in the Terminal, close the window, boot again with the same
command. Your files and your lesson are both still there.

**Or stay in the Terminal.** `help` lists everything. `ls`, `cat readme.txt`,
`edit notes.txt`, `snake`, `ps`, `mem`, `uptime`, `exec hello.elf` all do what
you would expect. `net` shows the network card; `net arp` sends the first packet.

---

## Keeping your files

Astrion runs from the ISO, which is read-only, so by default your files vanish
when you close it. To keep them, give it a virtual hard disk:

**QEMU**: make a disk once, then pass it every time.

```bash
qemu-img create -f raw astrion.disk 64M
```

```bash
qemu-system-x86_64 -cdrom astrion.iso -drive file=astrion.disk,format=raw,if=ide -m 512
```

**VirtualBox**: add a small (64 MB is plenty) virtual hard disk in Settings →
Storage, on the **IDE** controller. Astrion speaks IDE, not SATA.

Type `sync` in the Terminal before shutting down, or use the Assistant, and your
files — and everything it has learned about how you talk — will be there next
time. The on-disk format keeps two copies with a generation number and a
checksum, so pulling the plug partway through a `sync` loses the sync, not your
files.

---

## When something breaks

It will. This is an operating system written by one person, and it has never run
on real hardware.

Please [open an issue](https://github.com/viraajbindra-a11y/Astrion-OS/issues)
and say:

1. what you were doing,
2. what happened,
3. which program you ran it in (QEMU / VirtualBox / UTM) and on what OS.

A screenshot helps enormously. If you can, run QEMU with `-serial stdio` added —
Astrion prints a running log there, including its own boot messages, and that
log usually says exactly what went wrong.

```bash
qemu-system-x86_64 -cdrom astrion.iso -m 512 -serial stdio
```

---

## What this is not, yet

Being straight about it, because finding out yourself is worse:

* **It does not run on real hardware yet.** It has only ever booted in an
  emulator. Making that work is the next milestone.
* **This ISO has no language model in it.** The kernel has a transformer runtime
  that loads weights from a separate boot module and runs the forward pass in
  ring 0 — it works, it has been booted — but no weight file ships in this
  release, and the only weights it has ever run are random test weights. Ask the
  assistant to write you a poem and it says `no brain loaded`. Everything else
  it does (files, machine, settings, learning your phrasing) is live and needs
  no model at all.
* **The assistant is not a chatbot.** It runs the machine — files, settings,
  telling you about the hardware. Ask it something it cannot do and it will
  honestly say so, which is the intended behaviour.
* **Networking is a lab bench, not a feature.** The kernel has a driver for the
  emulator's network card and can ARP, get a DHCP lease, ping and resolve a name
  from the Terminal. It is client-side only — the card runs promiscuous and
  there is no ARP responder, so it asks and parses, it does not serve. There is
  no TCP, no HTTP and no browser, and nothing else is built on top of it. The
  assistant lives inside the kernel and has no path to the network.
* **You cannot install it** to a hard drive and boot your computer into it.
* **No USB, no SMP, single core, ATA PIO only.**
