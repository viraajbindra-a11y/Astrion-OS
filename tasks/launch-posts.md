# Launch posts — ready to paste

Written 2026-11-30 by mira. **Drafts only. The founder presses send.**

Both posts were checked line by line against what the **Oct 14 `os-v0.3` ISO**
actually does, not against what `main` does. Six weeks and ~40 commits have
landed since that ISO was built; nothing that landed after Oct 14 appears in
either post.

**Two numbers I could not verify** (no shell this session) — check before pasting:

1. ~~`~23,000 lines`~~ **MEASURED 2026-11-30: 26,164.** That is `kernel/src` + `kernel/include` + `kernel/boot`, every `.c`, `.h` and `.S`, MINUS the generated float dumps and embedded ELF blobs (`gpt_weights.h`, `ref_forward_fixture.h`, `*_elf.h`, `af_font.h`, `fb_font.h` — 6,134 lines of machine output nobody typed). The post now says "about 26,000". Re-measure with that same exclusion list before posting if more has landed; koa and valentina are both committing today.
2. **The release link.** Both posts link `releases/tag/os-v0.3`. You said it resolves in one click; I did not fetch it.

Everything else in both posts traces to source I read today. Citations are in
`crew/mira.md`.

**rex reads both before either goes out** (`tasks/LAUNCH.md`, checklist line 7).
He is the only person who has booted the released ISO.

---

## Order and timing

**Do not post both at once.** Post r/osdev first, then Show HN two or three days
later.

- r/osdev's critique arrives within hours and is the best free review this
  project will ever get. If it finds a factual error in the copy, you fix it
  before the bigger audience sees it.
- HN threads live or die in the first 60 minutes. You want to be fresh and at a
  keyboard for that hour, not already worn out from a Reddit thread.
- A Show HN that has already survived r/osdev is a much better Show HN.

Suggested: r/osdev on a Saturday morning. Show HN the following Tuesday around
9am ET. Be at a keyboard for three hours after each. An unanswered thread dies.

---

# POST 1 — r/osdev

**Title:**

```
Astrion: from-scratch x86-64 kernel — ring-3 isolation, per-process address spaces, and an A/B-superblock FS that survives a torn sync
```

**Body:**

---

```
qemu-system-x86_64 -cdrom astrion.iso -m 512
```

ISO is here: https://github.com/viraajbindra-a11y/Astrion-OS/releases/tag/os-v0.3 — boots to a desktop in a couple of seconds, nothing to install, no disk required. Try it before you decide whether to care.

I've been writing this since May. GRUB hands it control via multiboot2 and everything after that is mine: long mode, paging, GDT/IDT, PIC, PIT, a physical frame allocator, a heap, the scheduler, an ELF loader, the filesystem, an ATA driver, PS/2, framebuffer, window manager. No Linux underneath, no libc I didn't write.

The three questions this sub always asks, answered first.

**The scheduler.** Round-robin over a fixed task table, preemptive off the PIT at 100 Hz: IRQ0 calls `task_preempt()` after the EOI, which calls the same `schedule()` the cooperative `task_yield()` path uses. (The file header still says "cooperative scheduler". It's stale — preemption landed in June. I'd rather tell you than have you find it.) A task's `cr3` is written under a lock *before* its state becomes `TASK_READY`, so a tick can never switch into a half-built slot with a garbage page table. New tasks are entered through `context_switch` with IF forced on in the pushed RFLAGS, because the switch itself runs with interrupts off and a task that never yields would otherwise be unpreemptible from its first instruction. Dead tasks are reaped by a later scheduler pass, never by themselves — a task can't free the stack it's standing on. `src/task.c`, `src/context_switch.S`.

**Memory isolation.** Every ring-3 program gets its own address space, not a shared user window. `vmspace_create()` copies PML4[0] and then immediately forks the boot PDPT into a private one, dropping the old shared user entry, so a space is isolated at `USER_VA_BASE` (128 GiB) from the moment it exists — it never transiently exposes a shared window between create and first map. The AND rule does the work: intermediate tables are linked US=1 so the leaf PTE's US bit alone decides reachability, and the copied identity-map entries keep US=0, so kernel memory stays supervisor-only even though PML4[0] itself is user-accessible. The whole user region sits under one PML4 slot, which keeps map and teardown on a single subtree.

There are nine syscalls — `puts`, `putchar`, `put_u32`, `getkey`, `uptime_ms`, `yield`, `read_file`, `write_file`, `exit`. Every pointer that comes in from ring 3 is range-checked against the caller's own mapped region before the kernel dereferences it. `src/vmspace.c`, `src/usermem.c`, `src/syscall.c`.

There's a program in the image called `rogue.elf` whose entire job is to try to write to kernel memory. `exec rogue.elf` in the Terminal:

```
astrion:/> exec rogue.elf
exec: launched rogue.elf in ring 3 as tid 2
astrion:/> rogue: I am ring 3. Watch me try to scribble on the kernel...

[kernel] user task 'rogue.elf' killed: #PF page fault (ring-3 isolation held)
```

The shell keeps its prompt. That's 20 seconds of your time and it's the fastest way to find out whether I'm wasting it.

**The filesystem.** In-RAM tree, serialised to an ATA PIO disk on `sync`, with **two slots**. Each slot is one superblock plus its image — slot A's superblock at LBA 0, slot B's at a fixed offset. A sync writes the *data sectors first* and the superblock *last*, carrying `seq = loaded_seq + 1` and a CRC-32 of the image, and it always writes to the slot the current tree did **not** come from. The loader reads both superblocks and takes the highest `seq` that passes magic, version and CRC.

So: a power cut anywhere in a sync leaves the previous generation intact in the other slot. A torn superblock or torn data fails its CRC and the older generation loads instead — and says so on the serial log rather than quietly pretending. This replaced a v2 layout that wrote the superblock to sector 0 *first*, which is precisely how you eat an image. The design is written out in the header comment at `src/fs.c:504` if you want to check my reasoning rather than my prose.

Hard caps are enforced on load — 4096 nodes / 8 MiB, every node's magic and declared length validated — because that superblock comes off a disk somebody else may have written. A hostile image is rejected, not trusted.

**The AI part, scoped honestly**, because "AI OS" is doing a lot of load-bearing work in a lot of titles right now and I don't want to be one of them.

There's an Assistant window and it is kernel code. When you type `write hello to notes.txt`, the thing that parses the sentence and the thing that writes the file are the same binary in ring 0 — no daemon, no IPC, no socket, nothing on the far end of a network. It answers memory, uptime, process list, disk and file questions out of the kernel's own structures. It changes settings (`set the accent to teal` recolours the live desktop). Phrase something a way it doesn't know, then rephrase it a way it does, and it stores the new phrasing and still has it after a reboot.

What it is **not**: there is no language model in this ISO. The kernel does contain a transformer runtime that loads weights from a multiboot2 module and runs an integer forward pass in ring 0 — that works and has been booted — but no weight file ships in this release and the only weights it has ever executed are random test weights. Ask the Assistant for a poem and it says `no brain loaded`. I'm not going to call it a feature of something you can download. If you want to call the shipping Assistant an intent table with a learned-phrasing store rather than AI, that's a fair description and I won't argue with it.

**Networking is a bench, not a stack.** PCI scan → e1000 driver → ARP, DHCP, ICMP echo and DNS from the Terminal's `net` command. Client-side only: the card runs promiscuous (`UPE|MPE`) and there's no ARP responder, so it asks and parses, it doesn't serve. No TCP, no HTTP, no browser, and nothing else in the OS is built on top of it.

**How it's tested.** Fourteen scripts boot the actual ISO under QEMU and drive it over QMP with synthesised mouse and keyboard, then read back real pixels and serial text: shell commands, Assistant answers, 26 intent phrasings across six separate boots (sharing one boot let a fullscreen Snake and a pending `learn` leak between checks and report 4/4 PASS on a run where one prompt never reached the guest), FPU state across a task switch, PCI enumeration against the hardware actually present, a packet capture taken from *outside* the guest, an editor save that power-cycles the VM and cats the file back, window-drag repaint residue, and every dock icon opening its own app. The release workflow publishes nothing unless all fourteen pass. It's already stopped one: the first attempt at this tag died on a LeakSanitizer finding and shipped no ISO. `kernel/tools/uitest.py`.

**How much of this did Claude write?** Most of the C was drafted by Claude. I chose the architecture, read the diffs, and nothing counts as done until I've watched it boot — the fourteen-test release gate exists because I don't trust a diff I haven't seen run. If that disqualifies the project for you, better you know it in the first screen than halfway down the thread. The code is there either way, and it either survives `exec rogue.elf` or it doesn't.

**What it isn't.** Never booted on real hardware — emulator only, and that's the next milestone. No USB, no SMP, ATA PIO only, single core, can't be installed to a disk, BIOS/multiboot2 only (the UEFI path is parked on OVMF firmware bugs). QEMU is the only configuration anything is tested in; VirtualBox and UTM *should* work and nobody has confirmed either, so if it misbehaves there and works under QEMU that's a real bug and it's mine.

I'm 12. I'm putting that last because it's the least interesting thing here and it isn't a reason to go easy on the code.

Source: https://github.com/viraajbindra-a11y/Astrion-OS — the parts I'm least confident in are the reap path in `task.c` and whether my `usermem` range checks have a hole. If you find one I'll take it as the best outcome of this post.

---

# POST 2 — Show HN

**Title** (74 chars, fits):

```
Show HN: Astrion – a from-scratch x86-64 OS whose assistant is kernel code
```

**URL field:** `https://github.com/viraajbindra-a11y/Astrion-OS`

**Body (first comment):**

---

```
qemu-system-x86_64 -cdrom astrion.iso -m 512
```

ISO: https://github.com/viraajbindra-a11y/Astrion-OS/releases/tag/os-v0.3 — boots to a desktop in a couple of seconds, nothing to install, no disk needed, close the window when you're bored.

Astrion is an x86-64 operating system written from scratch in C. GRUB hands it control and everything after that is mine: long mode and paging, interrupts, a physical frame allocator and heap, a preemptive round-robin scheduler on a 100 Hz timer, ring-3 programs with their own page tables and nine syscalls, an ELF loader, a filesystem on a real ATA driver, PS/2 keyboard and mouse, a framebuffer, a window manager, and a desktop with a Terminal (52 commands), text editor, file browser, calculator, system monitor, settings and Snake. About 26,000 lines of C and a little assembly. No Linux underneath.

The part I actually care about: **the assistant is not an app, it's kernel code.** Type `write hello to notes.txt` into it and the thing that parses the sentence and the thing that writes the file are the same binary running in ring 0 — no daemon, no IPC, no socket, nothing on the other end of a network. Ask how much memory, what's running, how big the disk is, and the answer comes out of the kernel's own structures rather than an API. Say `set the accent to teal` and the whole desktop recolours while you watch. Phrase something a way it doesn't know, then rephrase it a way it does, and it keeps the new phrasing across a reboot.

Three things it would be easy to let you assume, so I'll say them instead:

1. **There is no language model in this ISO.** The kernel has a transformer runtime that loads weights from a boot module and runs the forward pass in ring 0. It works and it's been booted. But no weight file ships in the download, and the only weights it has ever run are random test weights. Ask the assistant for a poem and it answers `no brain loaded`. The assistant you can download today is an intent layer, not a chatbot — and when the model does ship it will produce English-shaped text rather than answers, which I'd rather tell you now than have you discover.
2. **It has never run on real hardware.** QEMU only. That's the next milestone.
3. **Networking is a bench, not a feature.** An e1000 driver, ARP, DHCP, ping and DNS from the Terminal. No TCP, no HTTP, no browser, nothing built on top of it, and the assistant has no path to it.

Every release is gated on fourteen tests that boot the real ISO in QEMU and drive it with synthesised mouse and keyboard — including one that power-cycles the VM and checks your file came back, and one that captures packets from outside the guest to confirm something really crossed the wire. The first attempt at this release failed that gate on a LeakSanitizer finding and published nothing, which is most of why I trust the second one.

**How much of this did Claude write?** Most of the C was drafted by Claude. I chose the architecture, read the diffs, and nothing counts as done until I've watched it boot — the fourteen-test gate exists because I don't trust a diff I haven't seen run. Make of that what you want; the ISO either survives `exec rogue.elf` or it doesn't.

Which is the one thing to try if you've only got a minute. `exec rogue.elf` in the Terminal runs a ring-3 program in the image whose only job is to scribble on kernel memory. The CPU kills it, the shell keeps its prompt, and you've learned more about whether this is real than any paragraph I could write.

I'm 12. Code's at the link and I'd rather have a bug report than a compliment.

---

# Prepared answers

Have these ready. Paste, don't improvise — the first hour decides the thread.

**"So it's a hardcoded command table with fuzzy matching, not AI."**
> Essentially yes, and that's a fair description of what ships today — an intent table plus a learned-phrasing store that persists to disk. I don't call it a model; the model is a separate runtime that isn't in this build. The bit I think is interesting isn't the parsing, it's that there's no userspace and no network anywhere between the sentence and the syscall.

**"Putting an AI in the kernel is terrible design."**
> It's a legitimate objection and I'm not going to pretend otherwise. Today this is single-user, single-core, and the desktop itself is kernel code, so the assistant sits where the desktop sits. If it ever needs a privilege boundary it becomes a ring-3 service — the ELF loader and the syscall layer are already there. It isn't a principle I'm defending, it's where the project currently is.

**"Cooperative or preemptive?"**
> Preemptive. PIT at 100 Hz, IRQ0 → `task_preempt()` → `schedule()`. The comment at the top of `task.c` still says cooperative and it's wrong; preemption landed in June and the comment didn't.

**"Does it run on real hardware?"**
> No. Never has. Emulator only, QEMU specifically. It's the next milestone and I'm not going to claim it before it happens.

**"Isn't this just VibeOS?"**
> Different thing, and VibeOS is ahead of me on real measures — it boots on a Raspberry Pi Zero 2W, it has TCP and TLS and a browser, and I have none of that. The difference is direction: VibeOS was *written by* an AI and runs none; Astrion has an AI subsystem *inside* the kernel. Both are honest projects and I'd rather be compared to it than not.

**"Why should I trust the test suite?"**
> Don't take my word for it — `kernel/tools/uitest.py` is the whole list, each script says what it proves, and the release workflow refuses to publish if any of them fails. Easiest check: clone it and run `make ui-test`.

**If someone reports it doesn't boot:** thank them, ask for emulator + host OS + the output of `qemu-system-x86_64 -cdrom astrion.iso -m 512 -serial stdio`, and file it. A bug report from a stranger on day one is worth more than the upvotes.

---

# Corrected release-body text for the Oct 14 release

`.github/workflows/release-os.yml` has been updated for the *next* tag. The
**already-published** `os-v0.3` body can only be fixed by editing the release on
GitHub. One sentence changed, and it matters: the old first line said "with the
AI built into the kernel", which a reader naturally takes to mean a model is in
the file they just downloaded. Replace the first two paragraphs with:

> An operating system written from scratch in C — no Linux underneath. Its assistant is kernel code, not an app: the thing that reads your sentence and the thing that writes your file are the same binary in ring 0. **There is no language model in this ISO** (see *What doesn't, yet*).

Leave the rest of the body as it is. It was already honest.

---

# What must never appear in either post

Standing list. Anything here is a sentence that would make a reader feel misled
after ten minutes in QEMU.

- "The AI runs inside the kernel" **unscoped**. The *assistant* does. The *model* is not in the download.
- "Neural net on bare metal", "a language model running on a from-scratch kernel". Not in the ISO.
- "Can't phone home" / "physically can't reach the network". The kernel has a NIC driver. Say: **the assistant has no path to the network.**
- "Secure", "sandboxed", "hardened". Say **per-process memory isolation**.
- "Just tell it to open an app." It works but doesn't confirm on screen and leaves the command in the prompt (rex, `crew/mira.md`). Use the accent beat instead.
- Any mention of TCP, HTTP, a browser, or installing to disk.
- Real hardware, in any tense other than "has never".
- **`tasks/demo-2026-07-17/demo.gif`.** It ends on the neural-net beat, which this download cannot reproduce. Do not put it in the README, the posts, or a comment. It needs re-recording from the released ISO first (`tasks/LAUNCH.md`, checklist line 5).
- Anything from the web-desktop track: 78 apps, 55 skills, the Electron build, the Debian ISO. Different product, and bringing it up makes the kernel look smaller.
