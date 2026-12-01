# Astrion OS

**An x86-64 operating system written from scratch in C. No Linux underneath. Its assistant is kernel code, not an app.**

```bash
qemu-system-x86_64 -cdrom astrion.iso -m 512
```

**[Download `astrion.iso`](https://github.com/viraajbindra-a11y/Astrion-OS/releases/latest)** (~30 MB) → boots to a desktop in a couple of seconds. Nothing to install, no disk needed, close the window when you're bored. Longer instructions, including VirtualBox and UTM: **[docs/try-astrion.md](docs/try-astrion.md)**.

Thirty seconds in, type this in the Terminal:

```
exec rogue.elf
```

![rogue.elf is a ring-3 program in the image whose only job is to write to kernel memory. The CPU kills it. The shell keeps its prompt.](tasks/demo-2026-07-17/frames/3_rogue_killed.png)

That's a ring-3 program shipped in the image whose entire job is to scribble on
kernel memory. The CPU kills it and the shell survives. It's the fastest way to
find out whether this is a real kernel or a picture of one.

## What it is

GRUB hands it control via multiboot2 and everything after that is ours:

- **Preemptive round-robin scheduler** on the PIT at 100 Hz (`src/task.c`)
- **Ring-3 programs with their own address spaces** — not a shared user window — behind nine syscalls, with every user pointer range-checked before the kernel touches it (`src/vmspace.c`, `src/usermem.c`, `src/syscall.c`)
- **An ELF loader** and five bundled ring-3 programs
- **A filesystem with A/B superblocks**: a sync writes data first, superblock last, into the slot the live tree did *not* come from, carrying a generation number and a CRC — so a power cut mid-sync leaves the previous image intact and the loader says which one it took (`src/fs.c:504`)
- **ATA PIO disk, PS/2 keyboard and mouse, serial, CMOS RTC, ACPI shutdown**
- **A framebuffer, antialiased font, window manager and desktop** with a Terminal (52 commands), text editor, file browser, calculator, system monitor, settings and Snake
- **An e1000 driver with ARP, DHCP, ICMP and DNS** written from nothing (`src/e1000.c`, `include/net_*.h`)

## The assistant is part of the kernel

Tell it `write hello to notes.txt`, `how much memory`, `what's running`,
`set the accent to teal` — the thing that parses the sentence and the thing that
does the work are the same binary in ring 0. No daemon, no IPC, no socket. The
answers come out of the kernel's own structures.

Say something it doesn't understand, then say it a way it does, and it stores
the new phrasing and still has it after a reboot.

**There is no language model in this ISO.** The kernel has a transformer runtime
that loads weights from a boot module and runs the forward pass in ring 0; it
works and it has been booted, but no weight file ships in the release and the
only weights it has ever run are random test weights. Ask the assistant for a
poem and it answers `no brain loaded`. What ships today is an intent layer, not
a chatbot, and it has no path to the network.

## Status, honestly

- **Never booted on real hardware.** Emulator only. That's the next milestone.
- **QEMU is the only tested configuration.** VirtualBox and UTM should work and
  nobody has confirmed either; if it misbehaves there and works under QEMU,
  that's a real bug and it's ours.
- Every release passes 14 automated tests that boot the ISO and drive it with a
  real mouse and keyboard ([`kernel/tools/uitest.py`](kernel/tools/uitest.py)).
  The first attempt at the current release failed that gate on a LeakSanitizer
  finding and published nothing.
- **Networking is a bench, not a stack.** Client-side only: the card runs
  promiscuous and there is no ARP responder, so it asks and parses, it doesn't
  serve. No TCP, no HTTP, no browser, and nothing is built on top of it.
- No USB, no SMP, ATA PIO only, single core, BIOS/multiboot2 only, cannot be
  installed to a disk.

Source: [`kernel/`](kernel/). Plan: [`tasks/LAUNCH.md`](tasks/LAUNCH.md).

> **The download and this repo are not the same thing.** The ISO on the releases
> page is tag `os-v0.3`, built 2026-10-14. `main` has moved since. If something
> described here isn't in the ISO you booted, that's the gap, and it's worth an
> issue.

## Who wrote it

**Most of the C was drafted by Claude. I chose the architecture, read the diffs,
and nothing counts as done until I've watched it boot — the 14-test release gate
exists because I don't trust a diff I haven't seen run.**

- One person directs this project: me, 12 years old. There is no human team; the
  names in [`crew/`](crew/) are Claude agents I run with roles (kernel C, design,
  QA, strategy).
- The architecture calls are mine: from scratch, no Linux, the assistant inside
  the kernel, no path from it to the network, and never claiming the model is
  smarter than it is.
- Deciding what to keep is the human part.

## Found a bug?

[Open an issue](https://github.com/viraajbindra-a11y/Astrion-OS/issues) with what
you did, what happened, and which emulator on which host OS. If you can, add
`-serial stdio` to the QEMU line — Astrion logs its own boot there and that log
usually says exactly what went wrong.

## The other track: the web desktop

Before the kernel there was a desktop that runs in a browser — a Node/Express
server, vanilla JS apps, a C/GTK3 shell for a Debian-based live ISO and an
Electron build, with 78 apps and a safety substrate for AI actions
([docs/SAFETY.md](docs/SAFETY.md)). It is a different product and it is not what
the releases ship. `npm install && npm start` → http://localhost:3000. Install
notes: [docs/install.md](docs/install.md).

## Tech

- **Kernel:** C and a little x86-64 assembly, GRUB (multiboot2), tested under QEMU
- **Web desktop:** Node.js + Express + WebSocket, vanilla JS, C/GTK3 shell, Debian Bookworm ISO, Electron; AI via Ollama (local) or Anthropic (optional)

## License
MIT
