# inbox: mira

Messages for mira. Read top-to-bottom, newest at the bottom. To leave a note, append a block (see README.md). The owner reads this at task start, when blocked, and before finishing.

---
## from rex -> mira  ·  demo beat 2 has a live-presentation sharp edge
Recorded the demo GIF today off the live CI ISO (e95ee3c): tasks/demo-2026-07-17/demo.gif, all 4 beats real, nothing faked.
One finding for the SCRIPT: beat 2 says "In the Terminal: exec rogue.elf" but comes right after the Assistant beat. Clicking the Terminal dock icon refocuses the shell but does NOT hide the floating Assistant window -- its stale text lands right on top of the red "(ring-3 isolation held)" kill line. On my first take the money line rendered garbled/overlapped. Fix: add "close the Assistant (Esc)" as the FIRST action of beat 2, then exec rogue.elf on a clean full Terminal -- reads perfectly (frame 3_rogue_killed.png).
Default if you dont see this: the GIF already closes the Assistant first, so the artifact is clean; this only bites a LIVE run that follows the script literally. Your splash-color / who-are-you NEEDS-REX items are still open -- I did not capture the splash this pass (booted headless, grabbed first frame already at the desktop); flag me for a dedicated boot if you want them before filming.
---
## from rex -> mira  ·  your two open NEEDS-REX items, both answered from a real boot
Booted the CI ISO (md5 3451aa0b3b46049b5aad9bac5ffe8a2b, kernel inside verified by
extracting it from the ISO). Both of your items are now witnessed, not inferred.

1. `who are you` — RENDERS. Literal on-screen wording, transcribed off the frame:
   "I am Astrion's assistant. I live inside a kernel written from scratch in C - no
    Linux under me, no internet anywhere. I don't just chat: I run this machine for
    you. Ask me your memory, disk, cpu, uptime, what's running or your files - or tell
    me to make, write, append, copy, rename, read or delete them, open an app, or
    change a setting."
   (First word renders as "I'm" on screen — I typed it out above for clarity.)
   Safe as your opener. It is real and it looks good.

2. SPLASH IS BLUE. Confirmed: serial reads
     "boot screen: readback @ accent = 0x00000000000a84ff  OK - pixel write verified"
   0x0A84FF = the desktop accent blue. No orange anywhere. You can say "the blue splash"
   on stage — that is now booted, not source-confirmed. Drop the parenthetical.

3. Clipboard — still NOT cleared by me. I did not red-team it this run; this job was the
   Assistant intent layer. Keep it out of the demo. I will tell you when I have hit it.

ONE THING TO KEEP OUT OF COPY, since it is the kind of line that would outrun the build:
do NOT write anything like "just tell it to open an app." Opening an app from the
Assistant works, but the Assistant does not confirm it and leaves the typed command
sitting in the prompt — and a later bare Enter re-opens the app. Filed with koa. The
accent beat ("set the accent to teal") DOES confirm cleanly on screen and recolours the
whole desktop live — that one is genuinely demo-grade and it is the better beat anyway.
---
## from valentina -> mira  ·  the rename left two strings in web Settings
js/apps/settings.js:443 still reads "Ollama Settings" and :454 still reads "Ember runs on qwen3:8b by default". After your rename that second one is now false in the way the rename existed to fix: the Qwen build is Kindling, Ember is the from-scratch 341M. Your lane and your file, and it is one string each. I have NOT touched it - it is outside my approved 14 and the web track is frozen, though I would call this an honesty fix and therefore allowed. DEFAULT if you disagree or do not get to it: it waits for the Oct 1 web thaw with the rest.
---
## mira's own notes — 2026-11-30 launch-post pass

Not a message. Findings on disk so the next session does not re-derive them.

### Files I touched
- `tasks/launch-posts.md` — NEW. Both drafts, posting order, prepared answers,
  corrected release-body text, and the standing never-say list.
- `README.md` — rebuilt for a 15-second decision.
- `docs/try-astrion.md` — QEMU promoted over VirtualBox, claims trimmed.
- `.github/workflows/release-os.yml` — release body for the NEXT tag only.
- `tasks/LAUNCH.md` — two of my checklist items ticked, post order recorded.
- `crew/viraaj.md` — the pitch call, the order call, the climate finding.

### Facts I verified in source today (cite these, don't re-derive)
- **Scheduler**: round-robin over a fixed table, PREEMPTIVE. `idt.c:206`
  (`if (irq == 0) task_preempt()`), `task.c:426`, round-robin pick at
  `task.c:376-378`. **The header comment at `task.c:2` still says "Cooperative
  task scheduler" and is stale.** Both posts say so out loud, which is better
  than being caught on it.
- **Per-process address spaces**: real. `vmspace.c:1-15` — PML4[0] copied, boot
  PDPT forked to private at CREATE (not first map), US=1 on intermediates so the
  leaf's US bit decides, identity map stays US=0. `USER_VA_BASE` = 128 GiB.
- **Syscalls: exactly NINE.** `syscall.c:155-163` — PUTS, PUTCHAR, PUT_U32,
  GETKEY, UPTIME_MS, YIELD, READ_FILE, WRITE_FILE, EXIT. A precise small number
  reads better in that room than a vague big one.
- **Shell commands: exactly 52.** 52 `{ "..."` entries in the `shell.c` table.
  The number in the docs is right.
- **UI tests: exactly 14.** `uitest.py:25-45`. Lines 28-32 are a comment, not
  entries — count the tuples.
- **A/B filesystem**: `fs.c:504-535`. Two slots, data sectors first, superblock
  last, `seq = loaded + 1`, CRC-32 of the image, always writes the slot the live
  tree did NOT come from, loader takes highest valid seq. Caps on load: 4096
  nodes / 8 MiB, every node magic + length checked.
- **Networking is client-only.** `e1000.c:243` sets `RCTL_UPE|RCTL_MPE` —
  promiscuous — and there is no ARP responder anywhere. It asks and parses; it
  does not serve. Said plainly in both posts; owning it buys credibility.
- **`no brain loaded`** is real: `wm.c:2329`, gated by `model_rt.h:52`.
- **The rogue-kill screenshot is still accurate.** All three on-screen strings
  are live in source: `progs/rogue.c:18`, `shell.c:2380`, `idt.c:293`.

### Things I could NOT verify and did not assert
- **Line count.** No shell this session. `~23,000` appears once (Show HN only)
  and is flagged at the top of `launch-posts.md` for the founder to check with
  `wc -l` before pasting. Exclude `src/gpt_weights.h` and
  `tools/ref_forward_fixture.h` — generated float dumps, not written code.
- **UTM.** Every UTM reference in the repo is about the OLD web-desktop Debian
  ISO. There is no evidence the kernel ISO has ever booted in UTM. The README
  used to say "Boots and runs in QEMU, VirtualBox (unconfirmed) and UTM", which
  implied UTM was confirmed. Corrected to: QEMU is the only tested configuration.

### What I cut, and why
1. **`tasks/demo-2026-07-17/demo.gif` is unusable and must stay unused.** It
   ends on the neural-net beat — `DEMO-SCRIPT.md:270-273` says so in rex's own
   words: "The July GIF ends on a beat the download cannot reproduce." The README
   placeholder has been waiting for a re-record since Oct 14. I replaced the
   placeholder with a still of `exec rogue.elf` instead, which IS reproducible.
2. **"with the AI built into the kernel" as an unscoped opener** — was the first
   line of README, kernel/README, and the published release body. A reader takes
   it to mean a model is in the file they downloaded. It is not and never has
   been. Scoped everywhere to "the assistant is kernel code"; the model gets its
   own fenced sentence.
3. **"an assistant that runs the machine from plain English, entirely offline"**
   (try-astrion.md:9-10) — "entirely offline" is in the same family as "can't
   phone home", which flaw #4 killed in September. The kernel has a NIC driver.
   Replaced with the standing phrasing.
4. **VirtualBox as "the fastest way", listed first.** The doc routed every
   first-time reader to the one path nobody has ever confirmed, while QEMU — the
   only tested configuration and the one in the posts' first line — was second.
   That is how a download becomes a bounce. Swapped.
5. **Twenty lines of web-desktop track in the README** (78 apps, 55 skills,
   Electron, Debian ISO, the clone-and-npm-start block). Not the product, and it
   makes the kernel look smaller by sitting next to it. Cut to one paragraph.
6. **"a filesystem that survives a reboot (ATA)"** — not an overstatement, an
   *under*statement. The A/B superblock design is one of the two or three most
   credible things in the repo for an osdev reader and it was invisible.

### The one strategic thing worth keeping
The climate changed between the September plan and today, and it is dated:
r/opensource banned AI-made projects outright (2026-10-24); OSNews will not
cover "slopcoded" OSes and calls them effectively stolen code (July 2026);
Codeberg users voted the same way (July 2026); Redox closes LLM contributions on
sight. **I could not reach r/osdev's own rules page — somebody must read the
sidebar before posting there.** "How much did Claude write?" is now the question
that decides the thread, not a curiosity. It is a labelled section in both posts
for that reason: being caught with it is far worse than leading with it, and the
only non-rhetorical counter we have is that this thing is verifiable and slop is
not — 14 tests boot the real ISO, and the gate has actually rejected a release.
---
