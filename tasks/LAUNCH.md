# LAUNCH — Wednesday 2026-10-14

*Written 2026-09-13. Date relocked 2026-10-14 by the founder: "lock in today."
This is the only plan file that is live. Every other roadmap, checklist and
handoff in the repo carries a SUPERSEDED header pointing here. One date, one
artifact, one checklist.*

**The file used to be called LAUNCH-SEPT.md.** It is LAUNCH.md now, with no
month in the name, because a plan file that carries a date in its filename goes
stale in the one place nobody edits. That is the third time this repo has had a
dead date on a live document.

## Why Sep 28 did not happen

Nothing was decided and nothing was cut — the tag was simply never pushed, and
no one was watching the date. Between Sep 13 and Oct 14 the work that DID land
was real: both sanitizer findings in the engine, the negation bug (the
Assistant wrote a file when told not to), the A/B filesystem so a crash
mid-sync cannot destroy the image, the GDT/IDT moved ahead of every parser so a
fault prints instead of silently rebooting, and the whole visual pass. The
product got better. The release did not happen. Those are different things and
this file exists to stop them being confused again.

**The rule from here: the tag is pushed the day the suite is green, not the day
the work feels finished.**

## Why the ISO had 0 downloads on Nov 30

Same shape of failure, one step later. The ISO shipped on Oct 14 and is real,
Latest, and one click away. The two posts were never written, so they were never
sent, so nobody knew it existed. **A release nobody is told about is not a
launch.** The drafts now exist (`tasks/launch-posts.md`); the only remaining
step is a human pressing send.

## What launches

The from-scratch kernel, as a downloadable ISO a stranger can boot in five
minutes. Nothing else.

The web-desktop freeze (`PLAN-SEPT.md`, decided 2026-09-13) ran to Oct 1 and
has EXPIRED. The track is thawed, but it is still not what launches, and two
things are owed on it before anyone looks: valentina's deferred item 13 (the web
CSS still disagrees with the kernel on accent colour, button shape and logo) and
`js/apps/settings.js:443,454`, which still says "Ollama Settings" and "Ember runs
on qwen3:8b" — untrue since the Qwen mod was renamed Kindling.

**The whole launch is five things:**

1. **The ISO.** Tag `os-v0.3` fires `.github/workflows/release-os.yml`, which
   publishes `astrion.iso` + sha256 as the release marked *Latest*, gated on
   all 14 UI tests. The release body says plainly that this ISO has no brain
   module in it.
2. **The README.** Leads with the kernel: one sentence, the QEMU one-liner, the
   link to `docs/try-astrion.md`. Done 2026-09-13; rebuilt 2026-11-30 around a
   15-second hook (screenshot of `exec rogue.elf`, scoped AI claim, web track
   cut to a paragraph).
3. **The demo GIF.** Recorded by rex from the os-v0.3 ISO, following
   `tasks/demo-2026-07-17/DEMO-SCRIPT.md` (Beat 3 = teach-it; no neural-net
   beat). Dropped into the README where the placeholder comment sits.
4. **One Show HN post**, drafted.
5. **One r/osdev post**, drafted.

The first line of both posts is the QEMU one-liner. No Product Hunt, no TikTok,
no Twitter thread, no Dev.to. The audience today is zero (0 stars, 0 forks, 0
downloads); one honest post in each of the two rooms where people boot strange
kernels is the entire distribution plan.

**Order, decided 2026-11-30 (mira):** r/osdev first, Show HN two or three days
later. r/osdev's critique arrives within hours and is free review; a Show HN that
has already survived it is a better Show HN. Do not post both the same day — an
HN thread needs the founder at a keyboard for its first hour.

## The ten-line checklist

- [x] `os-v0.3` tag pushed; release-os.yml green; release marked Latest — **done 2026-10-14.** Fired twice: the first run failed on a LeakSanitizer finding and published nothing, which is the gate working. The second passed all 14 tests and shipped.
- [x] `releases/latest` resolves to `astrion.iso`, not an Electron build — **done 2026-10-14**, confirmed against the GitHub API
- [x] rex boots the *released* `astrion.iso` (not a CI artifact) in QEMU and runs `docs/try-astrion.md` top to bottom — **done 2026-11-30 (rex).** Downloaded from the release page; published sha256 matches the file. Four boots. Everything in the doc works EXCEPT the teach-it example: the released ISO *understands* `gimme my files`, so the learning demo never triggers for a stranger. Also: with the doc's own diskless QEMU line nothing persists (`sync: no disk attached`). Full log in `crew/rex.md`; doc fixes sent to mira.
- [ ] rex boots the released ISO in VirtualBox once, so the doc's "unconfirmed" line can be deleted or kept honestly — rex. **UNVERIFIABLE on this machine (2026-11-30):** VirtualBox is not installed and this Mac is arm64, where VirtualBox cannot run an x86-64 guest at all. Needs an Intel box. Until then the "nobody has confirmed it yet" line stays — and try-astrion.md should stop leading Mac readers into VirtualBox as *the fastest way*.
- [ ] demo GIF recorded from the released ISO, committed, README placeholder replaced — rex (record), founder (commit). **The existing `tasks/demo-2026-07-17/demo.gif` must not be used anywhere: it ends on the neural-net beat, which this download cannot reproduce.** Until it is re-recorded the README carries a still of `exec rogue.elf` instead, which is reproducible and whose every on-screen string is still live in the source. **Recorded 2026-11-30 (rex): `docs/astrion.gif`** — 33 frames, 800x500, 957 KB, 38s, cut from the *downloaded* ISO. Beats: write/read a file · Esc · `exec rogue.elf` killed with the kernel alive · teach-it · real ACPI power-off ("Shutting down..."). Beat 3 teaches **`filez plz`**, not `gimme my files` — the scripted phrase is understood by this ISO and teaches nothing. Commit + README placeholder still owed (founder). Re-cut the day the next release ships: koa's and valentina's current work is not in the Oct 14 artifact.
- [x] `docs/try-astrion.md` release link resolves to the exact release page — **done**; points at `releases/tag/os-v0.3`, founder confirms it is one click and marked Latest
- [x] GitHub repo description + topics say "from-scratch kernel, AI inside the kernel", not Linux/GTK3 — **done 2026-09-13**
- [x] Show HN draft + r/osdev draft written, QEMU one-liner first, no claim the ISO cannot reproduce — **done 2026-11-30, `tasks/launch-posts.md`.** rex still owes a read before either goes out.
- [x] Every claim in README, try-astrion.md and the release body re-checked against the released ISO — **doc pass done 2026-11-30 (mira)**; **rex's boot-check done 2026-11-30 against the downloaded ISO**: 4 claims need changing (teach-it example; "survives a reboot" stated under a diskless QEMU line; VirtualBox-first on Apple Silicon; UTM listed unqualified) and 1 is a small oversell ("the whole desktop recolours" = ~0.9% of pixels). Everything else held. List in `crew/mira.md`.
- [ ] Post both — founder. **This is the only thing standing between the project and its first outside human.**

## What is NOT in this launch, said plainly

Ember does not run in this ISO. The 341M model trained on the 5080 has never
been loaded into the kernel, and the engine inside the download has only ever
executed random test weights. The release body says so. Until `ember.astrion`
is exported off the PC and rex has booted it, "the AI runs inside the kernel"
is a thing the code can do and not a thing this download does — and the posts
must not claim otherwise.

**The two true sentences, kept apart (mira, 2026-11-30):**

- *In the download:* **the assistant is kernel code.** The thing that parses the
  sentence and the thing that writes the file are the same binary in ring 0. No
  daemon, no IPC, no socket. Verifiable in sixty seconds.
- *Not in the download:* a transformer forward pass in ring 0 off a boot module.
  Real, booted, never shipped with weights.

Every piece of copy keeps these separate. Collapsing them into "AI inside the
kernel" is the single sentence most likely to make a reader feel lied to ten
minutes into QEMU, and that reader then disbelieves the true claims too.

koa also found the reason it would not have worked even if it were there: the
kernel's tokenizer was Qwen's and Ember speaks GPT-2 tiktoken, so the first real
`ember.astrion` would have produced wrong tokens and never stopped. **That landed
2026-09-13 in commit 667362c** (AMW2 header, GPT-2 tokenizer mode in `tok.c`,
tiktoken host gate) — it was quoted as the open launch blocker for six weeks
after it was fixed. See the status note at the foot of `FLAWS-2026-09-13.md`.

## Cut order (decided 2026-09-13)

**If the release is not live, cut from the top down until it is.** Each line is a
thing that can be removed from the ISO or the story without touching anything
below it:

1. **Network stack out of the ISO.** e1000 + ARP/DHCP/ping/DNS and `net_test.py`
   are the newest, least-reviewed code and the release gate's slowest external
   dependency (DNS needs the CI host's resolver). Drop them from the build and
   the suite; the kernel loses nothing a stranger will see.
2. **Learned phrasings.** `learn.c` and `learn_test.py`. rex found three
   demo-visible defects; if they are not closed, the Assistant ships without
   learning and Beat 3 becomes the accent beat.
3. **Chrome / Snake.** The window-frame polish and Snake are the surfaces with
   the most open cosmetic reports. Ship square corners and no game before
   shipping late.
4. **Real Ember falls back to the demo brain.** If a brain module is ever meant
   to ride in the ISO, the from-scratch 341M Ember is not a launch dependency:
   the tiny test brain (or no brain, as today) is what ships, and the release
   body says so.

Nothing below the network stack is cut before the network stack.

## Dates that are dead

Aug 31 (YOUR-CHECKLIST.md), Dec 21 (ROADMAP-2026.md, ROADMAP-DEC-2026-v3.md,
kernel/README.md), "end of September, browser in scope" (PLAN-SEPT.md, now
amended). If a date is not in this file it is not a date.
