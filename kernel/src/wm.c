/*
 * Astrion v2.0 — window manager + built-in apps (see wm.h).
 *
 * Freestanding: integer-only, no libc. Draws through the kernel_mb2.c fb_*
 * wrappers and reads the framebuffer directly for the save/restore of the
 * base layer under the floating window.
 */
#include <stdint.h>
#include "wm.h"
#include "desktop.h"    /* palette + desktop_dock_hit + desktop_repaint_chrome */
#include "fb_font.h"
#include "fs.h"
#include "kbd.h"
#include "clipboard.h"  /* copy the current line / paste at the cursor */
#include "heap.h"       /* kmalloc/kfree (ksize_t) */
#include "console.h"    /* console_clear/console_puts */
#include "serial.h"     /* the WM: open <app> test hook */
#include "learn.h"      /* what the Assistant has learned from you */
#include "snake.h"      /* snake_play */
#include "mouse.h"      /* mouse_x/y/left_down/take_left_click/lift */
#include "gpt.h"        /* on-device GPT for the Assistant */
#include "model_rt.h"   /* the loaded brain: model_rt_ready/config/generate */
#include "assist_match.h" /* prompt matching, unit-tested on the host */
#include "af.h"         /* antialiased Inter text */
#include "task.h"       /* task_get_info — the assistant reports what's running */
#include "ata.h"        /* ata_present/model/sectors — disk + persistence status */
#include "rtc.h"        /* rtc_read — the assistant knows the real date */
#include "calc.h"       /* the Calculator's arithmetic + state machine */
#include "settings.h"   /* the session's accent / wallpaper / clock format */
#include "pmm.h"        /* pmm_frames_* — the assistant reports physical RAM */
#include "version.h"    /* ASTRION_VERSION — shared with the shell, not a second copy */

/* Framebuffer wrappers live in kernel_mb2.c with no header — declare them
 * here the same way console.c / mouse.c do. */
/* Base + stride together or not at all — the single validated way to reach
 * framebuffer memory. Returns 0 unless the mode is one we can drive; see
 * fb_validate() in kernel_mb2.c for the out-of-bounds bug that motivated it. */
extern volatile uint32_t *fb_pixels_x(uint32_t *stride_px);
extern int      fb_present_x(void);
extern uint32_t fb_width_x(void);
extern uint32_t fb_height_x(void);
extern void     fb_rect_x(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t color);
extern uint32_t fb_puts_x(uint32_t x, uint32_t y, const char *s, uint32_t color, int scale);

/* Boot facts GRUB handed us, same accessors the shell's `version` / `mem`
 * commands read. Declared here rather than in a header for the same reason
 * the fb_* wrappers are — kernel_mb2.c doesn't publish one. */
extern uint32_t    mb_total_available_mib_x(void);
extern uint32_t    mb_mmap_entry_count_x(void);
extern uint8_t     mb_fb_bpp_x(void);
extern const char *mb_bootloader_name_x(void);

/* ─── Geometry ─── */
/* One generous size for the apps that hold content of unbounded length — a
 * file list, a document, a conversation. The window can't know how much
 * there'll be, so it takes room and lets the content fill it.
 *
 * The System Monitor is NOT one of those: its content is a fixed-width mono
 * table and a heap gauge, and both are bounded. It gets a size derived from
 * that table instead (size_for), so its rules, its bar and its rows all end
 * on the same right edge. At APP_W it was ~30% full — the table stranded in
 * the left 60% and the footer rule framing 245px of nothing. */
#define APP_W     860u
#define APP_H     520u
/* Cascade step: one title bar plus 4px of air, so the title under a window
 * is never sliced. See the placement note in open_common(). */
#define CASCADE_STEP (WIN_TITLE_H + 4u)
/* Window chrome is defined ONCE, in desktop.h, and shared with desktop.c —
 * which computes where the Terminal opens. Same values these always had; they
 * just live in one place now, because the Terminal is a real window and its
 * opening rect is computed in the other file. Two copies of a content-rect
 * formula is two formulas and they drift. */
#define TITLE_H   WIN_TITLE_H
#define PAD       WIN_PAD
#define WM_TOP    66u    /* below top bar + accent */
#define WM_DOCK   86u    /* reserved dock height at the bottom — == DOCK_H */
/* Content text cell — seeded from the antialiased mono face (JetBrains Mono)
 * in wm_init(), the same trick as console.c: the editor/assistant layout math
 * (advance, wrap, line step) is unchanged; only the glyph draw + cell differ. */
static uint32_t GW = 12, GH = 27, LINE = 29;   /* real values set in wm_init */

/* APP_TERM is the shell. It is a window like any other now — it opens, it
 * drags, it closes, it raises when you click it, and the dock reopens it. It
 * used to be "the background": drawn by desktop.c, permanently present, and
 * modelled here as the ABSENCE of a window (focus_shell == 1, focused() == 0).
 * That is why the desktop never felt like a desktop. */
enum app_kind { APP_NONE = 0, APP_FILES, APP_EDITOR, APP_ASSIST, APP_MON,
                APP_CALC, APP_SET, APP_TERM };

static uint32_t SW, SH;

/* ─── Windows ───
 * One window per app kind (the dock model: clicking an app opens it, or
 * focuses it if it is already open), several open at once, stacked in
 * z-order — the topmost is the focused one.
 *
 * `savebuf` holds the pixels that were beneath a window when it was painted,
 * so dragging the TOP window stays cheap (restore → move → save → draw) with
 * no full repaint. Anything that changes the stack (open / close / raise)
 * calls repaint_all() instead, which is always correct — that is why the
 * console needs a backing store (console_redraw).
 *
 * That savebuf rule is also what bounds the System Monitor's live repaint:
 * a window may only paint over itself, because anything above it holds a
 * savebuf snapshotted from BEFORE the paint. See mon_can_live_paint(). */
#define WM_MAX 7      /* six apps + the Terminal */

struct window {
    int           open;
    enum app_kind app;
    uint32_t      x, y, w, h;     /* outer rect */
    uint32_t      sx, sy, sw, sh; /* saved rect: outer rect grown by the shadow */
    uint32_t     *savebuf;        /* pixels beneath this window at paint time */
    uint32_t      savecap;        /* savebuf capacity in pixels (grows, never shrinks) */
};
static struct window wins[WM_MAX];
static int zord[WM_MAX];      /* z-order: [0] = bottom … [zn-1] = top */
static int zn;                /* number of open windows */

/* Content rect of the window currently being drawn / keyed. */
static uint32_t cx, cy, cw, ch;

/* Forward decls. */
static void wm_close(void);
static void repaint_all(void);
static void draw_frame(struct window *w);
static void draw_content(struct window *w);
static void set_content_rect(struct window *w);
static void settings_apply(int g, int idx);   /* the Assistant can change settings too */

static int slot_of(enum app_kind a) {
    switch (a) { case APP_FILES: return 0; case APP_EDITOR: return 1;
                 case APP_ASSIST: return 2; case APP_MON: return 3;
                 case APP_CALC: return 4; case APP_SET: return 5;
                 case APP_TERM: return 6;
                 default: return -1; }
}
static int icon_of(enum app_kind a) {   /* dock icon index */
    switch (a) { case APP_FILES: return 1; case APP_EDITOR: return 2;
                 case APP_ASSIST: return 4; case APP_MON: return 5;
                 case APP_CALC: return 6; case APP_SET: return 7;
                 case APP_TERM: return 0;
                 default: return 0; }
}
static struct window *topwin(void)  { return zn > 0 ? &wins[zord[zn - 1]] : 0; }
/* The focused window is simply the top one. There is no focus_shell flag any
 * more: "the keyboard belongs to the shell" is now just "the Terminal window
 * is on top", which is a thing you can see rather than a hidden mode. */
static struct window *focused(void) { return topwin(); }
/* 1 when keystrokes should fall through to the shell — i.e. the Terminal is
 * the focused window. */
static int shell_has_keys(void) {
    struct window *f = topwin();
    return f && f->app == APP_TERM;
}
static void z_remove(int slot) {
    int k = 0;
    for (int i = 0; i < zn; i++) if (zord[i] != slot) zord[k++] = zord[i];
    zn = k;
}
static void z_raise(int slot) { z_remove(slot); zord[zn++] = slot; }

/* Drag state. */
static int dragging, drag_ox, drag_oy, last_mx, last_my;

/* ─── Small helpers ─── */

static int str_len(const char *s) { int n = 0; while (s && s[n]) n++; return n; }
static void str_copy(char *d, const char *s, int max) {
    int i = 0; while (s && s[i] && i < max - 1) { d[i] = s[i]; i++; } d[i] = 0;
}

static void save_rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t *buf) {
    if (!fb_present_x() || !buf) return;
    uint32_t pitch;
    volatile uint32_t *fb = fb_pixels_x(&pitch);
    if (!fb) return;
    for (uint32_t r = 0; r < h; r++)
        for (uint32_t c = 0; c < w; c++) {
            uint32_t px = x + c, py = y + r, v = 0;
            if (px < SW && py < SH) v = fb[py * pitch + px];
            buf[r * w + c] = v;
        }
}
static void restore_rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t *buf) {
    if (!fb_present_x() || !buf) return;
    uint32_t pitch;
    volatile uint32_t *fb = fb_pixels_x(&pitch);
    if (!fb) return;
    for (uint32_t r = 0; r < h; r++)
        for (uint32_t c = 0; c < w; c++) {
            uint32_t px = x + c, py = y + r;
            if (px < SW && py < SH) fb[py * pitch + px] = buf[r * w + c];
        }
}

/* The saved rect: the window's outer rect grown by WIN_SHADOW_PAD on every
 * side, clamped at the screen edges (save_rect takes unsigned origins, so a
 * window near the top-left would otherwise hand it a wrapped coordinate).
 * Computed in ONE place and stored, because the save and the restore have to
 * agree about the same rectangle across a move. */
static void win_set_saverect(struct window *w) {
    uint32_t p = WIN_SHADOW_PAD;
    w->sx = (w->x > p) ? w->x - p : 0;
    w->sy = (w->y > p) ? w->y - p : 0;
    w->sw = (w->x - w->sx) + w->w + p;
    w->sh = (w->y - w->sy) + w->h + p;
}

/* ─── Console occlusion (installed into console.c at wm_init) ───
 *
 * The console draws straight to the framebuffer and knows nothing about the
 * window stack, so it painted the shell's next prompt across the Files window.
 * This is the missing half: given a rectangle inside the Terminal, is anything
 * stacked ABOVE the Terminal covering it?
 *
 * Tested against each window's SAVED rect (sx,sy,sw,sh) rather than its outer
 * rect, because that is the window's real footprint — it includes the shadow,
 * and console ink punched through a neighbour's shadow looks just as wrong as
 * ink punched through its body.
 *
 * Called once per glyph cell, so it stays a handful of integer compares. */
static int console_rect_occluded(uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    int ti = -1;
    for (int i = 0; i < zn; i++)
        if (wins[zord[i]].app == APP_TERM) { ti = i; break; }
    if (ti < 0) return 1;          /* Terminal not open: nothing may be painted */
    for (int i = ti + 1; i < zn; i++) {
        struct window *o = &wins[zord[i]];
        if (x + w <= o->sx || o->sx + o->sw <= x) continue;
        if (y + h <= o->sy || o->sy + o->sh <= y) continue;
        return 1;
    }
    return 0;
}

/* These two live down in the System Monitor's section (one formatter for the
 * whole file beats three), and the Editor's footer needs them up here. */
static int str_app(char *d, int at, int cap, const char *s);
static int num_app(char *d, int at, int cap, uint64_t v);

/* ─── The scrollbar, shared ───
 *
 * Files drew one first; the Editor needs exactly the same object, so the rule
 * lives here rather than being copied with slightly different numbers. A slim
 * track on the right edge with a thumb sized to the fraction on screen: where
 * you are and how much there is, in four pixels of width.
 *
 * The two apps differ in one deliberate way. Files only shows the bar when a
 * folder overflows, because a short folder should look exactly as it always
 * did. The Editor reserves the lane ALWAYS and draws a full-height thumb when
 * the document fits — a document grows under your hands, and a lane appearing
 * at line 19 would reflow every line you had already written. */
#define SB_W        4u                /* scrollbar width                     */
#define SB_GAP      5u                /* breathing room between rows and bar  */
#define SB_LANE     (SB_W + SB_GAP)
#define SB_MINTHUMB 24u               /* a thumb still visible in a huge dir  */

/* Draw a vertical bar: track from (bx, ty) down `th` pixels, with a thumb
 * covering `shown` of `total` units starting at `first`. total <= shown gives
 * a full-height thumb, which is the honest picture of "this is all of it". */
static void draw_scrollbar(uint32_t bx, uint32_t ty, uint32_t th,
                           uint32_t first, uint32_t shown, uint32_t total) {
    fb_rect_x(bx, ty, SB_W, th, AC_PANEL);                   /* track */
    if (shown < 1) shown = 1;
    uint32_t thumb = (total > shown) ? th * shown / total : th;
    if (thumb < SB_MINTHUMB) thumb = SB_MINTHUMB;
    if (thumb > th)          thumb = th;
    uint32_t y = ty;
    if (total > shown) y += first * (th - thumb) / (total - shown);
    fb_rect_x(bx, y, SB_W, thumb, AC_MUTED);                 /* thumb */
}

/* ─── Editor state ─── */
/* ed_name holds a PATH now, not a bare name (Files hands it a full one),
 * so both buffers are sized off FS_PATH_MAX. */
static char     ed_name[FS_PATH_MAX + 1];
static char     ed_title[FS_PATH_MAX + 16];
static uint8_t *ed_buf;
static uint32_t ed_len, ed_cap, ed_cursor;
static int      ed_copied;   /* raise a brief "copied" cue after Ctrl+C; any next key clears it */

/* ─── Why this app has a scroll offset at all ───
 *
 * It did not, and that was the worst bug on the desktop. editor_draw() walked
 * the buffer from byte 0 and stopped the moment a row fell past the footer, so
 * on an 860x520 window the eighteenth line was the last one anybody ever saw.
 * Type past it and the text you were typing did not appear — and because the
 * caret is only painted when it lands on a drawn row, the caret snapped back to
 * the top-left corner of line 1 and stayed there.
 *
 * Nothing was lost: every byte was in the buffer and ESC still wrote all of it.
 * But a person cannot know that. What they see is a text editor eating their
 * work, and the rational response is to stop using it.
 *
 * So the view scrolls. ed_scroll is the first VISUAL row on screen (visual, not
 * logical — a wrapped line is two rows and the view has to be able to stop
 * between them), and it is reconciled to the caret on every paint rather than
 * nudged by the key handlers. That is the same discipline files_ensure_visible
 * keeps, and for the same reason: however the cursor got where it is — arrowed,
 * typed, clicked, pasted, undone — the view owes it one rule, not six. */
static uint32_t ed_scroll;

/* The column Up/Down aim for. Walking down past a short line and back should
 * return to where you started, so the goal is remembered from the last move
 * that was ABOUT a column, and only those moves reset it. */
static uint32_t ed_goal;

/* Unsaved work, and what the last save actually achieved. The Editor used to
 * write on ESC and say nothing, which is two separate silences: you cannot tell
 * whether you have unsaved changes, and you cannot tell whether a save reached
 * the disk or only the RAM tree because no disk is attached. The footer says
 * both, in words. */
static int ed_dirty;
static int ed_saved;    /* 0 = not saved yet, 1 = on disk, 2 = in memory only */

/* Ctrl+S and Ctrl+Z are not in kbd.h yet (kbd.c is koa's file and the chord
 * table lives there). The handlers are written anyway against the classic
 * control codes, so the day the scancodes land the keys simply start working.
 * Until then the footer offers the same two actions as buttons you can click,
 * and — the part that matters — it advertises ONLY the one that works. A hint
 * naming a key that does nothing is worse than no hint. */
#ifndef KEY_CTRL_S
#define KEY_CTRL_S ((char)0x13)   /* DC3 */
#endif
#ifndef KEY_CTRL_Z
#define KEY_CTRL_Z ((char)0x1A)   /* SUB */
#endif

/* ─── Undo ───
 *
 * A stack of edits, each one small enough to invert: an insert is undone by
 * deleting what it added, a delete by putting the bytes back. The bytes that
 * deletes have to remember live in one arena used as a stack alongside the
 * records, which is why dropping the oldest record and popping the newest are
 * both a subtraction rather than an allocator.
 *
 * Runs coalesce. Typing "hello" is one record, not five, and five backspaces
 * are one record, because "undo" means "undo what I just did" and nobody counts
 * their keystrokes. A paste is one record for the same reason.
 *
 * It is bounded and it says so by behaviour: past 64 edits or 1 KB of deleted
 * text the oldest record falls off the bottom. That is a real limit, and the
 * alternative — an unbounded history in a kernel with a fixed heap — is a limit
 * too, just one that arrives as an out-of-memory instead of a forgotten edit. */
#define ED_UNDO_MAX   64
#define ED_UNDO_TEXT  1024u
enum { EU_INS = 0, EU_DEL };
struct ed_urec { uint8_t op; uint32_t pos, len, toff; };
static struct ed_urec ed_u[ED_UNDO_MAX];
static uint8_t  ed_utext[ED_UNDO_TEXT];
static int      ed_un;        /* records held        */
static uint32_t ed_utop;      /* bytes used in ed_utext */

/* "Start a new record, whatever is on the stack." Set after Enter, after any
 * cursor move and after an undo — the three moments a person stops thinking of
 * what comes next as part of what came before.
 *
 * It exists because coalescing without it was wrong in a way only a booted
 * machine showed: typing two lines and pressing Undo erased BOTH, because the
 * newline's own insert satisfied the "begins where the last one ended" test and
 * glued the whole session into one record. Undo has to mean "the thing I just
 * did", and a line is the unit of that. */
static int      ed_ubreak;

static void ed_undo_reset(void) { ed_un = 0; ed_utop = 0; ed_ubreak = 1; }

/* Forget the oldest edit. Its bytes are at the BOTTOM of the arena (records
 * append in order and only ever leave from one end or the other), so freeing
 * them is a slide and a fix-up of the offsets above. */
static void ed_undo_drop_oldest(void) {
    if (ed_un <= 0) return;
    uint32_t freed = (ed_u[0].op == EU_DEL) ? ed_u[0].len : 0;
    for (uint32_t i = freed; i < ed_utop; i++) ed_utext[i - freed] = ed_utext[i];
    ed_utop -= freed;
    for (int i = 1; i < ed_un; i++) {
        ed_u[i - 1] = ed_u[i];
        if (ed_u[i - 1].op == EU_DEL) ed_u[i - 1].toff -= freed;
    }
    ed_un--;
}

/* Called AFTER len bytes were inserted at pos. */
static void ed_note_insert(uint32_t pos, uint32_t len) {
    if (len == 0) return;
    if (ed_un > 0 && !ed_ubreak) {
        struct ed_urec *l = &ed_u[ed_un - 1];
        if (l->op == EU_INS && l->pos + l->len == pos) { l->len += len; return; }
    }
    while (ed_un >= ED_UNDO_MAX) ed_undo_drop_oldest();
    ed_u[ed_un].op = EU_INS; ed_u[ed_un].pos = pos;
    ed_u[ed_un].len = len;   ed_u[ed_un].toff = 0;
    ed_un++;
    ed_ubreak = 0;
}

/* Called BEFORE len bytes at pos are removed — s must still point at them. */
static void ed_note_delete(uint32_t pos, const uint8_t *s, uint32_t len) {
    if (len == 0 || len > ED_UNDO_TEXT) return;   /* bigger than the arena: remember nothing rather than half */
    if (ed_un > 0 && !ed_ubreak) {
        struct ed_urec *l = &ed_u[ed_un - 1];
        /* Backspace walking leftwards: the new bytes belong in FRONT of the
         * ones already recorded, so the run reads back in document order. */
        if (l->op == EU_DEL && l->pos == pos + len &&
            l->toff + l->len == ed_utop && ed_utop + len <= ED_UNDO_TEXT) {
            for (uint32_t i = l->len; i > 0; i--)
                ed_utext[l->toff + i - 1 + len] = ed_utext[l->toff + i - 1];
            for (uint32_t i = 0; i < len; i++) ed_utext[l->toff + i] = s[i];
            l->pos = pos; l->len += len; ed_utop += len;
            return;
        }
    }
    while (ed_un >= ED_UNDO_MAX || ed_utop + len > ED_UNDO_TEXT) {
        if (ed_un == 0) return;
        ed_undo_drop_oldest();
    }
    ed_u[ed_un].op = EU_DEL; ed_u[ed_un].pos = pos;
    ed_u[ed_un].len = len;   ed_u[ed_un].toff = ed_utop;
    for (uint32_t i = 0; i < len; i++) ed_utext[ed_utop + i] = s[i];
    ed_utop += len;
    ed_un++;
    ed_ubreak = 0;
}

/* Roll the top edit back. 1 if anything happened — the caller only repaints
 * and only flashes the cue when it did, so an empty history is silent rather
 * than pretending. */
static int ed_undo_pop(void) {
    if (!ed_buf || ed_un <= 0) return 0;
    struct ed_urec *r = &ed_u[ed_un - 1];
    uint32_t p = r->pos, n = r->len;
    if (r->op == EU_INS) {
        if (p > ed_len) n = 0;
        else if (p + n > ed_len) n = ed_len - p;
        for (uint32_t i = p; i + n < ed_len; i++) ed_buf[i] = ed_buf[i + n];
        ed_len -= n;
        ed_cursor = p;
    } else {
        if (p > ed_len) p = ed_len;
        if (ed_len + n + 1 > ed_cap) n = (ed_cap > ed_len + 1) ? ed_cap - ed_len - 1 : 0;
        for (uint32_t i = ed_len; i > p; i--) ed_buf[i + n - 1] = ed_buf[i - 1];
        for (uint32_t i = 0; i < n; i++) ed_buf[p + i] = ed_utext[r->toff + i];
        ed_len += n;
        ed_cursor = p + n;
        ed_utop = r->toff;
    }
    ed_un--;
    ed_ubreak = 1;
    ed_dirty = 1;              /* conservative on purpose: an undone edit is still a change */
    return 1;
}

/* Pin a possibly-relative name to the cwd AS IT IS RIGHT NOW. The editor
 * holds ed_name across many keystrokes and only writes it on ESC, so a
 * 'cd' in the terminal in between would otherwise silently redirect the
 * save into a different directory. Absolute names are taken as-is. */
static void abs_path_of(const char *name, char *out, int cap) {
    if (cap <= 0) return;
    out[0] = 0;
    if (!name || !name[0]) return;
    if (name[0] == '/') { str_copy(out, name, cap); return; }
    char base[FS_PATH_MAX + 1];
    if (fs_cwd_path(base, sizeof(base)) == 0) { str_copy(out, name, cap); return; }
    int t = 0;
    for (int i = 0; base[i] && t < cap - 1; i++) out[t++] = base[i];
    if (t > 0 && out[t - 1] != '/' && t < cap - 1) out[t++] = '/';   /* "/" needs no second slash */
    for (int i = 0; name[i] && t < cap - 1; i++) out[t++] = name[i];
    out[t] = 0;
}

static void editor_open(const char *name) {
    if (ed_buf) { kfree(ed_buf); ed_buf = 0; }   /* reopening: don't leak */
    ed_cap = 8192;
    ed_buf = (uint8_t *)kmalloc(ed_cap);
    ed_len = 0; ed_cursor = 0; ed_copied = 0;
    ed_scroll = 0; ed_goal = 0; ed_dirty = 0; ed_saved = 0;
    ed_undo_reset();
    abs_path_of((name && name[0]) ? name : "untitled.txt", ed_name, sizeof(ed_name));
    str_copy(ed_title, "Editor: ", sizeof(ed_title));
    /* append the name to the title */
    {
        int t = str_len(ed_title), i = 0;
        while (ed_name[i] && t < (int)sizeof(ed_title) - 1) ed_title[t++] = ed_name[i++];
        ed_title[t] = 0;
    }
    if (!ed_buf) return;
    /* Load through the SAME anchored path we'll save to, so open and save
     * can never disagree about which file this is. */
    fs_node *n = (name && name[0]) ? fs_find(ed_name) : 0;
    if (n && n->kind == FS_FILE) {
        uint32_t k = n->size;
        if (k > ed_cap - 1) k = ed_cap - 1;
        for (uint32_t i = 0; i < k; i++) ed_buf[i] = n->data[i];
        ed_len = k; ed_cursor = 0;      /* open at the TOP, where a reader starts */
        ed_saved = 1;                   /* what is on screen is what is on disk */
    }
}

/* Write the file and record what that actually achieved. fs_sync returning
 * non-zero means the bytes are in the RAM tree and nowhere else — usually
 * because no disk is attached — and the footer says exactly that instead of a
 * green tick that is only two-thirds true. */
static void editor_save(void) {
    if (!ed_buf) return;
    fs_write(ed_name, ed_buf, ed_len);
    ed_saved = (fs_sync() == 0) ? 1 : 2;
    ed_dirty = 0;
}

/* ─── Editor geometry ───
 * Every number the page needs, derived once from the content rect and the
 * font. The painter, the hit test and the caret all read these, so there is
 * one layout rather than three that agree today. */
#define ED_CHIP_H  26u
#define ED_FOOT_H  (ED_CHIP_H + 16u)   /* chip height plus 8px of air each side */
#define ED_GUT_PAD 14u                 /* air between the line numbers and the rule */

/* Y of the Editor's footer rule. The text, the caret and the "copied" chip all
 * have to stay above it, so the arithmetic lives in one place instead of being
 * repeated and drifting. Clamped rather than allowed to wrap: these are
 * uint32_t and cy + ch - ED_FOOT_H underflows to a huge number in a very short
 * window, which would put the rule off-screen and the text clip test
 * permanently true. */
static uint32_t ed_foot_y(void) {
    if (ch < ED_FOOT_H) return cy;
    return cy + ch - ED_FOOT_H;
}
static uint32_t ed_page_bot(void) {                 /* last y a glyph may touch */
    uint32_t f = ed_foot_y();
    return (f > cy + 4) ? f - 4 : cy;
}
static uint32_t ed_vis_rows(void) {
    uint32_t bot = ed_page_bot();
    if (bot <= cy + GH) return 1;
    return (bot - cy - GH) / LINE + 1;
}
/* Logical lines — '\n' count plus one. The gutter is sized off this, not off
 * the visual rows, because a wrapped line carries one number. */
static uint32_t ed_lines(void) {
    uint32_t n = 1;
    for (uint32_t i = 0; i < ed_len; i++) if (ed_buf[i] == '\n') n++;
    return n;
}
/* The gutter grows with the document instead of reserving four digits for a
 * file that has eleven lines. Minimum two, so a one-line file still has a
 * gutter wide enough to read as one. */
static uint32_t ed_gut_w(void) {
    uint32_t n = ed_lines(), d = 1;
    while (n >= 10) { n /= 10; d++; }
    if (d < 2) d = 2;
    return d * GW + ED_GUT_PAD;
}
static uint32_t ed_text_x(void) { return cx + ed_gut_w(); }
/* Columns of text that fit. The scrollbar lane is reserved unconditionally —
 * see the note on SB_W above. */
static uint32_t ed_cols(void) {
    uint32_t g = ed_gut_w() + SB_LANE;
    if (cw <= g + GW) return 1;
    return (cw - g) / GW;
}

/* ─── The one walk ───
 *
 * Both of these step the buffer with exactly the rule the painter uses, so a
 * caret, a click and a glyph can never disagree about where a byte lives.
 * ed_walk gives the cursor's visual row/column and the document's total rows;
 * ed_index_of is its inverse, used by the arrow keys and the mouse. */
static uint32_t ed_walk(uint32_t *crow, uint32_t *ccol) {
    uint32_t cols = ed_cols(), row = 0, col = 0;
    if (crow) *crow = 0;
    if (ccol) *ccol = 0;
    for (uint32_t i = 0; i <= ed_len; i++) {
        if (col >= cols && (i == ed_len || ed_buf[i] != '\n')) { row++; col = 0; }
        if (i == ed_cursor) { if (crow) *crow = row; if (ccol) *ccol = col; }
        if (i == ed_len) break;
        if (ed_buf[i] == '\n') { row++; col = 0; continue; }
        col++;
    }
    return row + 1;
}

static uint32_t ed_index_of(uint32_t want_row, uint32_t want_col) {
    uint32_t cols = ed_cols(), row = 0, col = 0, best = 0;
    int on = 0;
    for (uint32_t i = 0; i <= ed_len; i++) {
        if (col >= cols && (i == ed_len || ed_buf[i] != '\n')) { row++; col = 0; }
        if (row == want_row) {
            if (!on) { on = 1; best = i; }
            if (col <= want_col) best = i;      /* nearest gap at or before the column */
            else return best;
        } else if (row > want_row) {
            return on ? best : i;
        }
        if (i == ed_len) break;
        if (ed_buf[i] == '\n') { row++; col = 0; continue; }
        col++;
    }
    return on ? best : ed_len;
}

/* Slide the view so the caret is on it. Reconciled from state on every paint
 * rather than nudged by each key — see the note on ed_scroll. */
static void ed_reconcile(uint32_t crow, uint32_t total, uint32_t vis) {
    if (total <= vis) { ed_scroll = 0; return; }
    if (crow < ed_scroll)          ed_scroll = crow;
    if (crow >= ed_scroll + vis)   ed_scroll = crow - vis + 1;
    if (ed_scroll > total - vis)   ed_scroll = total - vis;
}

/* ─── The footer ───
 *
 * Two real buttons, where you are, what state the file is in, and the keys.
 * Left to right, because that is the order you need them in: the thing you can
 * press, then the thing it would act on, then the thing to read if you are
 * stuck.
 *
 * Undo and Save are chips rather than text because they are ACTIONS and this
 * machine already has a shape for a pressable thing — the Settings chip, same
 * radius, same panel fill. A dim chip is one that would do nothing right now:
 * no history to undo, or no changes to save. That makes the pair double as the
 * dirty indicator, which is why a lit Save is the first thing your eye lands on
 * when you have typed something. */
enum { EDB_UNDO = 0, EDB_SAVE, EDB_N };
static const char *const ed_chip_label[EDB_N] = { "Undo", "Save" };

static int ed_chip_rect(int i, uint32_t *rx, uint32_t *ry, uint32_t *rw, uint32_t *rh) {
    if (i < 0 || i >= EDB_N || ch < ED_FOOT_H) return 0;
    uint32_t x = cx;
    for (int k = 0; k < i; k++) x += af_text_width(ed_chip_label[k], AF_REG13) + 24 + 8;
    uint32_t w = af_text_width(ed_chip_label[i], AF_REG13) + 24;
    if (x + w > cx + cw) return 0;
    *rx = x; *ry = ed_foot_y() + (ED_FOOT_H - ED_CHIP_H) / 2; *rw = w; *rh = ED_CHIP_H;
    return 1;
}

static void ed_draw_chip(int i, int live) {
    uint32_t rx, ry, rw, rh;
    if (!ed_chip_rect(i, &rx, &ry, &rw, &rh)) return;
    ac_fill_round(rx, ry, rw, rh, 8, AC_PANEL);
    if (live) ac_stroke_round(rx, ry, rw, rh, 8, AC_BORDER);
    af_draw_center(rx + rw / 2, ry + (rh - (uint32_t)af_line_height(AF_REG13)) / 2,
                   ed_chip_label[i], live ? AC_WHITE : AC_BORDER, AF_REG13);
}

static void editor_draw_footer(uint32_t crow, uint32_t ccol) {
    uint32_t foot = ed_foot_y();
    uint32_t lh   = (uint32_t)af_line_height(AF_REG13);
    uint32_t fy   = foot + (ED_FOOT_H - lh) / 2;
    fb_rect_x(cx, foot, cw, 1, AC_BORDER);
    if (ch < ED_FOOT_H) return;

    ed_draw_chip(EDB_UNDO, ed_un > 0);
    ed_draw_chip(EDB_SAVE, ed_dirty);

    /* Where the chips end is where the readout starts. */
    uint32_t rx, ry, rw, rh, x = cx;
    if (ed_chip_rect(EDB_N - 1, &rx, &ry, &rw, &rh)) x = rx + rw + 20;

    /* "Ln 12, Col 7" — one-based, because a person counting lines starts at
     * one and the gutter beside it says the same numbers. */
    char pos[48]; int k = 0;
    k = str_app(pos, k, (int)sizeof(pos), "Ln ");
    k = num_app(pos, k, (int)sizeof(pos), (uint64_t)crow + 1);
    k = str_app(pos, k, (int)sizeof(pos), ", Col ");
    k = num_app(pos, k, (int)sizeof(pos), (uint64_t)ccol + 1);
    (void)k;

    const char *state = 0; uint32_t sink = AC_MUTED;
    if (ed_dirty)            { state = "unsaved changes";        sink = settings_accent(); }
    else if (ed_saved == 1)  { state = "saved to disk";          sink = AC_TEAL; }
    else if (ed_saved == 2)  { state = "saved - no disk attached"; sink = AC_MUTED; }

    /* The hint degrades instead of overhanging: full, then the one key nobody
     * can guess, then nothing. Esc is last to go because Esc is the only key
     * here with a consequence — it writes the file. */
    const char *hint = "Ctrl+C copies a line   Ctrl+V pastes   Esc saves + closes";
    uint32_t pw = af_text_width(pos, AF_REG13);
    uint32_t sw = state ? af_text_width(state, AF_REG13) + 16 : 0;
    uint32_t hw = af_text_width(hint, AF_REG13);
    if (x + pw + sw + 24 + hw > cx + cw) {
        hint = "Esc saves + closes";
        hw = af_text_width(hint, AF_REG13);
    }
    if (x + pw + sw + 24 + hw > cx + cw) { state = 0; sw = 0; }
    if (x + pw + 24 + hw > cx + cw)      { pw = 0; }

    if (pw) af_draw(x, fy, pos, AC_MUTED, AF_REG13);
    if (state) af_draw(x + pw + 16, fy, state, sink, AF_REG13);
    if (cx + cw > hw) af_draw(cx + cw - hw, fy, hint, AC_MUTED, AF_REG13);
}

/* A calm "copied" chip in the bottom-right of the page — the one reassurance
 * that Ctrl+C took, since the copy itself is invisible (the clipboard is
 * off-screen). It's the small chrome face (Inter), not the document's mono, so
 * it reads as the machine speaking rather than text you typed; a 2px teal edge
 * gives it the same "here" language the Files selection uses. It never lingers
 * or nags: the next keystroke repaints the page without it. Teal is Astrion's
 * soft yes (the folder glyph, the prompt caret) — a quieter affirmative than
 * the loud blue accent, which is the right register for reassurance. */
static void editor_draw_copied(void) {
    const char *msg = "copied";
    uint32_t tw = af_text_width(msg, AF_REG13);
    uint32_t lh = (uint32_t)af_line_height(AF_REG13);
    uint32_t edge = 2, padx = 10, pady = 5, margin = 8;
    uint32_t pw = edge + padx + tw + padx;
    uint32_t ph = pady + lh + pady;
    if (pw + margin > cw || ph + margin > ch) return;   /* tiny window: skip, never overhang */
    uint32_t bx = cx + cw - pw - margin - SB_LANE;
    /* Above the footer, not over it. This chip used to sit at the bottom of
     * the content rect, which is exactly where the footer now lives — the
     * chip is a solid panel and would have covered the row telling the user
     * how to save. */
    uint32_t foot = ed_foot_y();
    if (foot < cy + ph + margin) return;               /* no room: skip the cue */
    uint32_t by = foot - ph - margin;
    fb_rect_x(bx, by, pw, ph, AC_PANEL);                /* chip body   */
    fb_rect_x(bx, by, edge, ph, AC_TEAL);               /* accent edge */
    af_draw(bx + edge + padx, by + pady, msg, AC_TEAL, AF_REG13);
}

/* One line number, right-aligned against the rule. The caret's own line is
 * lifted to white and everything else sits at AC_BORDER: a gutter you can read
 * when you look for it and cannot see when you are reading the text. A WRAPPED
 * row carries no number at all, which is what makes the column mean "lines"
 * rather than "rows that happen to be on screen". */
static void ed_draw_gutnum(uint32_t vy, uint32_t line, int cont, int cur) {
    if (cont) return;
    char b[12]; int k = num_app(b, 0, (int)sizeof(b), (uint64_t)line); (void)k;
    uint32_t w = af_text_width(b, AF_MONO);
    uint32_t right = cx + ed_gut_w() - ED_GUT_PAD;
    if (right < cx + w) return;
    af_draw(right - w, vy, b, cur ? AC_WHITE : AC_BORDER, AF_MONO);
}

static void editor_draw(void) {
    fb_rect_x(cx, cy, cw, ch, AC_TERM_BG);
    if (!ed_buf) { editor_draw_footer(0, 0); return; }

    uint32_t crow, ccol;
    uint32_t total = ed_walk(&crow, &ccol);
    uint32_t vis   = ed_vis_rows();
    ed_reconcile(crow, total, vis);

    editor_draw_footer(crow, ccol);

    uint32_t bot  = ed_page_bot();
    uint32_t gutw = ed_gut_w();
    uint32_t tx0  = cx + gutw;
    uint32_t cols = ed_cols();

    /* The gutter's rule: the same 1px AC_BORDER that frames every other app's
     * header and footer, stood on its end. It is what stops the numbers from
     * reading as part of the first word on the line. */
    if (bot > cy) fb_rect_x(cx + gutw - ED_GUT_PAD / 2, cy, 1, bot - cy, AC_BORDER);

    uint32_t row = 0, col = 0, line = 1;
    uint32_t caret_x = tx0, caret_y = cy;
    int      caret_on = 0;
    uint32_t last = ed_scroll + vis;

    if (ed_scroll == 0) ed_draw_gutnum(cy, 1, 0, crow == 0);

    for (uint32_t i = 0; i <= ed_len; i++) {
        if (col >= cols && (i == ed_len || ed_buf[i] != '\n')) {
            row++; col = 0;
            if (row >= last) break;
            if (row >= ed_scroll)
                ed_draw_gutnum(cy + (row - ed_scroll) * LINE, line, 1, row == crow);
        }
        if (i == ed_cursor && row >= ed_scroll && row < last) {
            caret_x = tx0 + col * GW;
            caret_y = cy + (row - ed_scroll) * LINE;
            caret_on = 1;
        }
        if (i == ed_len) break;
        if (ed_buf[i] == '\n') {
            row++; col = 0; line++;
            if (row >= last) break;
            if (row >= ed_scroll)
                ed_draw_gutnum(cy + (row - ed_scroll) * LINE, line, 0, row == crow);
            continue;
        }
        if (row >= ed_scroll) {
            char s[2] = { (char)ed_buf[i], 0 };
            af_draw(tx0 + col * GW, cy + (row - ed_scroll) * LINE, s, AC_WHITE, AF_MONO);
        }
        col++;
    }

    if (caret_on && caret_y + GH <= bot)
        fb_rect_x(caret_x, caret_y, 2, GH, settings_accent());   /* text caret */

    /* The lane on the right: where you are in the document and how much of it
     * there is. Always present — see SB_W. */
    if (bot > cy)
        draw_scrollbar(cx + cw - SB_W, cy, bot - cy, ed_scroll, vis, total);

    if (ed_copied) editor_draw_copied();
}

/* Where in the buffer is (mx, my)? Straight arithmetic now that rows and
 * columns are the model: the painter puts row r at cy + (r - ed_scroll)*LINE
 * and column c at tx0 + c*GW, so the hit test is that, inverted. Half a cell of
 * rounding on the column means clicking the right half of a glyph puts the
 * caret after it, which is what every text field does and what the eye expects
 * at the end of a word. */
static uint32_t editor_index_at(int mx, int my) {
    if (!ed_buf) return 0;
    uint32_t vis = ed_vis_rows(), cols = ed_cols();
    int tx0 = (int)ed_text_x();
    int r = ((int)my - (int)cy) / (int)LINE;
    if (r < 0) r = 0;
    if (r > (int)vis - 1) r = (int)vis - 1;
    int c = (mx - tx0 + (int)GW / 2) / (int)GW;
    if (c < 0) c = 0;
    if (c > (int)cols) c = (int)cols;
    return ed_index_of(ed_scroll + (uint32_t)r, (uint32_t)c);
}

/* Pressing a footer chip. Returns 1 if the click landed on one, so the caller
 * knows not to also move the caret. A dim chip still swallows the click —
 * pressing a disabled button should do nothing, not something else. */
static int editor_chip_click(int mx, int my) {
    for (int i = 0; i < EDB_N; i++) {
        uint32_t rx, ry, rw, rh;
        if (!ed_chip_rect(i, &rx, &ry, &rw, &rh)) continue;
        if (mx < (int)rx || mx >= (int)(rx + rw)) continue;
        if (my < (int)ry || my >= (int)(ry + rh)) continue;
        if (i == EDB_UNDO && ed_un > 0) ed_undo_pop();
        if (i == EDB_SAVE && ed_dirty)  editor_save();
        ed_copied = 0;
        editor_draw();
        return 1;
    }
    return 0;
}

static void editor_click(int mx, int my) {
    if (!ed_buf) return;
    if (my >= (int)ed_foot_y()) { editor_chip_click(mx, my); return; }
    ed_copied = 0;                            /* any action clears the cue */
    ed_cursor = editor_index_at(mx, my);
    { uint32_t r, c; ed_walk(&r, &c); ed_goal = c; }
    ed_ubreak = 1;
    editor_draw();
}

/* Move the caret one visual row and keep the column you were aiming for. */
static void editor_vmove(int dy) {
    uint32_t crow, ccol, total = ed_walk(&crow, &ccol);
    (void)ccol;                 /* the goal column is owned by horizontal moves */
    if (dy < 0 && crow == 0) return;
    if (dy > 0 && crow + 1 >= total) return;
    ed_cursor = ed_index_of(crow + (uint32_t)dy, ed_goal);
}

static void editor_key(char c) {
    if (c == 27) { wm_close(); return; }   /* ESC: save + close */
    ed_copied = 0;   /* any action clears the cue... (copy re-raises it below) */
    if (c == (char)KEY_LEFT)  {
        if (ed_cursor > 0) ed_cursor--;
        { uint32_t r, k; ed_walk(&r, &k); ed_goal = k; }
        ed_ubreak = 1;
        editor_draw(); return;
    }
    if (c == (char)KEY_RIGHT) {
        if (ed_cursor < ed_len) ed_cursor++;
        { uint32_t r, k; ed_walk(&r, &k); ed_goal = k; }
        ed_ubreak = 1;
        editor_draw(); return;
    }
    if (c == (char)KEY_UP)   { editor_vmove(-1); ed_ubreak = 1; editor_draw(); return; }
    if (c == (char)KEY_DOWN) { editor_vmove(+1); ed_ubreak = 1; editor_draw(); return; }
    if (c == KEY_CTRL_Z) { ed_undo_pop(); editor_draw(); return; }
    if (c == KEY_CTRL_S) { editor_save();  editor_draw(); return; }
    if (c == KEY_CTRL_C) {   /* copy the current line (cursor's line) to clipboard */
        if (ed_buf) {
            uint32_t s = ed_cursor, e = ed_cursor;
            while (s > 0     && ed_buf[s - 1] != '\n') s--;   /* back to line start */
            while (e < ed_len && ed_buf[e]     != '\n') e++;  /* fwd to line end     */
            clipboard_set((const char *)ed_buf + s, e - s);   /* excludes the '\n'   */
            ed_copied = 1;   /* ...except copy, which raises it */
        }
        editor_draw();       /* repaint so the cue appears */
        return;
    }
    if (c == KEY_CTRL_V) {   /* paste the clipboard at the cursor */
        if (ed_buf) {
            const char *p = clipboard_get();
            uint32_t n = clipboard_len(), at = ed_cursor, put = 0;
            /* Insert byte-by-byte, mirroring the printable-insert path below.
             * Wrap-safe: stop while there is no room for one more byte. */
            for (uint32_t k = 0; k < n && ed_len + 1 < ed_cap; k++) {
                for (uint32_t i = ed_len; i > ed_cursor; i--) ed_buf[i] = ed_buf[i - 1];
                ed_buf[ed_cursor] = (uint8_t)p[k]; ed_len++; ed_cursor++; put++;
            }
            if (put) {
                /* One record for the whole paste: undo should put back what one
                 * keystroke did, and that keystroke pasted all of it. */
                ed_note_insert(at, put);
                ed_ubreak = 1;
                ed_dirty = 1;
                { uint32_t r, k2; ed_walk(&r, &k2); ed_goal = k2; }
            }
            editor_draw();
        }
        return;
    }
    if (c == '\b') {
        if (ed_cursor > 0 && ed_len > 0) {
            ed_note_delete(ed_cursor - 1, &ed_buf[ed_cursor - 1], 1);
            for (uint32_t i = ed_cursor - 1; i < ed_len - 1; i++) ed_buf[i] = ed_buf[i + 1];
            ed_len--; ed_cursor--;
            ed_dirty = 1;
            { uint32_t r, k; ed_walk(&r, &k); ed_goal = k; }
        }
        editor_draw(); return;
    }
    if (c == '\n' || (c >= 32 && c <= 126)) {
        if (ed_buf && ed_len + 1 < ed_cap) {
            for (uint32_t i = ed_len; i > ed_cursor; i--) ed_buf[i] = ed_buf[i - 1];
            ed_buf[ed_cursor] = (uint8_t)c;
            ed_note_insert(ed_cursor, 1);
            if (c == '\n') ed_ubreak = 1;   /* a line is the unit of one undo */
            ed_len++; ed_cursor++;
            ed_dirty = 1;
            { uint32_t r, k; ed_walk(&r, &k); ed_goal = k; }
        }
        editor_draw();
    }
}

/* ─── Files state ───
 *
 * A directory browser over the shell's cwd. Entries are stored as FULL
 * paths: a leaf name no longer identifies a file (two directories can
 * each hold a "notes.txt"), and handing the editor an absolute path means
 * it opens the right one no matter where the cwd has wandered since. The
 * ROW still shows only the leaf — every row in a folder shares the same
 * prefix, so printing it on each one is noise the breadcrumb already
 * covered.
 *
 * Navigation moves the machine-wide cwd (fs_chdir), because that is the
 * model fs.h commits to: one cwd, shared by the shell, the Assistant and
 * ring-3 programs. Files showing a different "here" than `pwd` would be a
 * lie. Every key reloads from fs_cwd(), so the view can't drift from it.
 *
 * ─── And it writes now ───
 *
 * This was a viewer, on a machine whose headline promise is that what you
 * make survives a power cut. You could look at files and you could not make
 * one. The shell could — `touch`, `mkdir`, `rm` — so the capability was there
 * the whole time and the window simply did not offer it, which is the worst
 * kind of missing feature: the one that makes the app look like a mock-up of
 * itself.
 *
 * Four actions, on the four letters they are named after: n new file, f new
 * folder, r rename, d delete. Each one runs through the same small machine —
 * arm, name or confirm, commit, report — so there is one path for "it worked"
 * and one for "here is exactly why it did not", and no action anywhere that
 * fails in silence. Every commit ends in fs_sync() and the bar says which of
 * the two things actually happened: it reached the disk, or there is no disk
 * and this will not survive a reboot. The second sentence is the one an
 * honest machine has to be willing to say.
 */
enum { FL_UP = 0, FL_DIR = 1, FL_FILE = 2 };   /* also the sort rank */

/* Row geometry, as a rule rather than a set of literals. The gutter is
 * built so the glyph can never crowd the name: 12px in from the row edge
 * (which also clears the selection bar), a 14px box for the glyph, then a
 * full 10px of air before the text starts. Every glyph is centred on
 * FL_INSET + FL_GLYPH/2, so folders, files and ".." share one axis. */
#define FL_INSET  12u    /* row edge  -> glyph box */
#define FL_GLYPH  14u    /* glyph box width        */
#define FL_GAP    10u    /* glyph box -> name      */
#define FL_TEXT   (FL_INSET + FL_GLYPH + FL_GAP)
#define FL_SIZE_GAP 16u  /* air between the longest name and the size column */

#define FL_MAX 64
static char     fl_names[FL_MAX][FS_PATH_MAX + 1];   /* full path — the editor needs it */
static uint8_t  fl_kind[FL_MAX];
static uint32_t fl_meta[FL_MAX];           /* file: bytes.  folder: how many things are in it */
static int      fl_count, fl_sel, fl_top;  /* fl_top = first visible row (the scroll offset) */
static int      fl_total;                  /* children the folder really has, FL_MAX or not */
static uint32_t fl_bytes;                  /* total size of the files in this folder */

/* ─── The action machine ───
 * BROWSE is the resting state. The other four each own the bar under the
 * breadcrumb for exactly as long as they need it and then hand it back. */
enum { FM_BROWSE = 0, FM_NEW_FILE, FM_NEW_DIR, FM_RENAME, FM_CONFIRM, FM_MSG };
static int  fl_mode;
static char fl_input[FS_NAME_MAX + 1];
static int  fl_inlen;
static char fl_msg[80];
static int  fl_msg_bad;                    /* red bar: something refused */

static int str_eq(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}
/* The last component of a path — what the row actually prints. */
static const char *leaf_of(const char *path) {
    const char *l = path;
    for (const char *p = path; *p; p++) if (*p == '/') l = p + 1;
    return l;
}
static char lower_c(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c; }
static int name_cmp(const char *a, const char *b) {
    for (;;) {
        char x = lower_c(*a), y = lower_c(*b);
        if (x != y) return (int)(unsigned char)x - (int)(unsigned char)y;
        if (!x) return 0;
        a++; b++;
    }
}
/* Sort key: rank first (up < dir < file), then name. Folders landing above
 * files is the real signal — the glyph only confirms what the order
 * already told you. FL_UP being rank 0 pins ".." first for free. */
static int entry_after(uint8_t ka, const char *pa, uint8_t kb, const char *pb) {
    if (ka != kb) return ka > kb;
    return name_cmp(leaf_of(pa), leaf_of(pb)) > 0;
}

/* Bytes, in the shortest true form. Integer only, so the one decimal is
 * computed rather than printed by a formatter we do not have: the remainder
 * times ten over 1024. Dropped above 100 of a unit, where it is noise. */
static int fmt_bytes(char *d, int at, int cap, uint32_t n) {
    uint32_t K = 1024u, M = 1024u * 1024u;
    uint32_t whole, frac; const char *unit;
    if (n < K)      { at = num_app(d, at, cap, n); return str_app(d, at, cap, " B"); }
    if (n < M)      { whole = n / K; frac = (n % K) * 10 / K; unit = " KB"; }
    else            { whole = n / M; frac = (n % M) * 10 / M; unit = " MB"; }
    at = num_app(d, at, cap, whole);
    if (whole < 100 && frac) { at = str_app(d, at, cap, "."); at = num_app(d, at, cap, frac); }
    return str_app(d, at, cap, unit);
}

/* What a row says on its right: a size for a file, a population for a folder.
 * ".." gets nothing — it is a direction, not a thing. */
static void fl_meta_str(int i, char *b, int cap) {
    b[0] = 0;
    if (i < 0 || i >= fl_count) return;
    if (fl_kind[i] == FL_FILE) { fmt_bytes(b, 0, cap, fl_meta[i]); return; }
    if (fl_kind[i] == FL_DIR) {
        if (fl_meta[i] == 0) { str_app(b, 0, cap, "empty"); return; }
        int k = num_app(b, 0, cap, fl_meta[i]);
        str_app(b, k, cap, fl_meta[i] == 1 ? " item" : " items");
    }
}

/* Trim a mono string to the pixels it is allowed, ending in ".." so a cut
 * name admits it was cut. The advance is fixed, so this is a character count
 * and not a measuring loop. */
static void fl_fit(char *d, int cap, const char *s, uint32_t avail) {
    uint32_t cells = (GW > 0) ? avail / GW : 0;
    int len = str_len(s);
    if (cells == 0 || cap < 2) { d[0] = 0; return; }
    if ((uint32_t)len <= cells) { str_copy(d, s, cap); return; }
    if (cells < 4) { d[0] = 0; return; }
    int keep = (int)cells - 2, i = 0;
    for (; i < keep && i < cap - 3; i++) d[i] = s[i];
    d[i++] = '.'; d[i++] = '.'; d[i] = 0;
}

/* Load the cwd's children. If `want` (a full path) turns up in the list the
 * cursor parks on it — coming back up from a folder should land you on that
 * folder, not scrolled back to the top; a freshly created file gets the same
 * treatment, so what you just made is what is selected. Otherwise the cursor
 * takes the first real row, skipping ".." so Enter never just bounces you
 * back out. */
static void files_load_at(const char *want) {
    fl_count = 0; fl_sel = 0; fl_top = 0; fl_total = 0; fl_bytes = 0;
    fs_node *dir = fs_cwd();

    /* Off the root, "up" is a real place you can go, so it gets a real row. */
    if (dir != fs_root() && dir->parent) {
        if (fs_path(dir->parent, fl_names[fl_count], FS_PATH_MAX + 1)) {
            fl_kind[fl_count] = FL_UP; fl_meta[fl_count] = 0; fl_count++;
        }
    }
    for (fs_node *n = fs_first_in(dir); n; n = fs_next_in(dir, n)) {
        fl_total++;
        if (n->kind == FS_FILE) fl_bytes += n->size;
        if (fl_count >= FL_MAX) continue;      /* keep counting: the header says so */
        /* fs_path returns 0 only if the path can't fit, which fs.c refuses
         * to create in the first place - skip rather than show a blank row. */
        if (fs_path(n, fl_names[fl_count], FS_PATH_MAX + 1) == 0) continue;
        if (n->kind == FS_DIR) {
            uint32_t k = 0;
            for (fs_node *c = fs_first_in(n); c; c = fs_next_in(n, c)) k++;
            fl_kind[fl_count] = FL_DIR; fl_meta[fl_count] = k;
        } else {
            fl_kind[fl_count] = FL_FILE; fl_meta[fl_count] = n->size;
        }
        fl_count++;
    }

    /* Insertion sort. FL_MAX is 64 and this runs once per directory change,
     * so the O(n^2) is cheaper than the string compares a path walk does. */
    for (int i = 1; i < fl_count; i++) {
        char key[FS_PATH_MAX + 1]; str_copy(key, fl_names[i], FS_PATH_MAX + 1);
        uint8_t kk = fl_kind[i]; uint32_t km = fl_meta[i];
        int j = i - 1;
        while (j >= 0 && entry_after(fl_kind[j], fl_names[j], kk, key)) {
            str_copy(fl_names[j + 1], fl_names[j], FS_PATH_MAX + 1);
            fl_kind[j + 1] = fl_kind[j];
            fl_meta[j + 1] = fl_meta[j];
            j--;
        }
        str_copy(fl_names[j + 1], key, FS_PATH_MAX + 1);
        fl_kind[j + 1] = kk;
        fl_meta[j + 1] = km;
    }

    if (fl_count > 1 && fl_kind[0] == FL_UP) fl_sel = 1;
    if (want && want[0]) {
        for (int i = 0; i < fl_count; i++)
            if (fl_kind[i] != FL_UP && str_eq(fl_names[i], want)) { fl_sel = i; break; }
    }
}
static void files_load(void) { files_load_at(0); }

/* Where you are, drawn as a path you can read left to right: the folder
 * you are actually in is the only white thing, everything behind it
 * recedes. AF_REG13 throughout — this is chrome, not content.
 *
 * The separators wanted to be AC_BORDER (structure, not text) and that
 * failed on contact: AC_BORDER is a fine 1px rule because a rule is 100%
 * coverage, but an antialiased glyph is mostly PARTIAL coverage, so the
 * same hex lands near 1.7:1 on AC_TERM_BG and the slashes dissolve. A
 * path with invisible separators is just words in a row. They're muted
 * alongside the ancestors instead — two levels that you can read beats
 * three that you can't. */
static void files_draw_crumb(uint32_t bx, uint32_t by) {
    char path[FS_PATH_MAX + 1];
    if (fs_cwd_path(path, sizeof(path)) == 0) { path[0] = '/'; path[1] = 0; }

    /* At the root the separator IS the current folder, so it goes white. */
    if (path[0] == '/' && path[1] == 0) {
        af_draw(bx, by, "/", AC_WHITE, AF_REG13);
        return;
    }

    int last = 0;                       /* index of the final '/' */
    for (int i = 0; path[i]; i++) if (path[i] == '/') last = i;

    uint32_t x = bx;
    int i = 0;
    while (path[i]) {
        if (path[i] == '/') {
            af_draw(x, by, "/", AC_MUTED, AF_REG13);
            x += af_text_width("/", AF_REG13);
            i++;
            continue;
        }
        char comp[FS_NAME_MAX + 1];
        int j = i, k = 0;
        while (path[j] && path[j] != '/') { if (k < FS_NAME_MAX) comp[k++] = path[j]; j++; }
        comp[k] = 0;
        af_draw(x, by, comp, (i - 1 == last) ? AC_WHITE : AC_MUTED, AF_REG13);
        x += af_text_width(comp, AF_REG13);
        i = j;
    }
}

/* The right of the header line: how much is here. A folder with a number on
 * it is a place; a folder with nothing on it is a mystery. It is also where
 * the one lie this window could still tell gets told truthfully — the view
 * holds FL_MAX rows, so a bigger folder says "64 of 71 shown" rather than
 * quietly dropping the rest. */
static void files_draw_summary(uint32_t by) {
    char b[80]; int k = 0;
    if (fl_total > FL_MAX) {
        k = num_app(b, k, (int)sizeof(b), (uint64_t)FL_MAX);
        k = str_app(b, k, (int)sizeof(b), " of ");
        k = num_app(b, k, (int)sizeof(b), (uint64_t)fl_total);
        k = str_app(b, k, (int)sizeof(b), " shown");
    } else if (fl_total == 0) {
        k = str_app(b, k, (int)sizeof(b), "empty folder");
    } else {
        k = num_app(b, k, (int)sizeof(b), (uint64_t)fl_total);
        k = str_app(b, k, (int)sizeof(b), fl_total == 1 ? " item" : " items");
    }
    if (fl_bytes) {
        k = str_app(b, k, (int)sizeof(b), "   ");
        k = fmt_bytes(b, k, (int)sizeof(b), fl_bytes);
    }
    (void)k;
    uint32_t w = af_text_width(b, AF_REG13);
    if (cw > w) af_draw(cx + cw - w, by, b, (fl_total > FL_MAX) ? AC_TEAL : AC_MUTED, AF_REG13);
}

/* The kind glyph. gx is the left of the 14px box, gcy the row's optical
 * centre — every glyph is built outward from that one point so they all
 * sit on a shared axis. A folder is a filled tab-and-body; a file is a
 * hollow portrait page. Solid-vs-outline reads faster at this size than
 * any two silhouettes would, and it survives being 14px tall. */
static void files_row_glyph(uint8_t kind, uint32_t gx, uint32_t gcy, int sel) {
    uint32_t mid = gx + FL_GLYPH / 2;                       /* the shared axis */
    if (kind == FL_UP) {
        for (uint32_t k = 0; k < 7; k++)                    /* head */
            fb_rect_x(mid - k, gcy - 7 + k, 1 + k * 2, 1, AC_MUTED);
        fb_rect_x(mid - 2, gcy - 1, 5, 8, AC_MUTED);        /* shaft */
        return;
    }
    if (kind == FL_DIR) {
        fb_rect_x(gx, gcy - 6, 6, 2, AC_TEAL);              /* tab  */
        fb_rect_x(gx, gcy - 4, FL_GLYPH, 10, AC_TEAL);      /* body */
        return;
    }
    /* A page with a folded corner. An empty outline is legible but says
     * nothing; the fold is what makes it read as a file rather than a box.
     * Drawn as edges + a 1px stair because we have no diagonals — at 14px
     * the stair IS the fold. AC_BORDER keeps it quiet (files are the
     * default and shouldn't compete with the folders above them), but it
     * would sink into AC_PANEL, so a selected row lifts it to stay seen. */
    uint32_t c = sel ? AC_MUTED : AC_BORDER;
    fb_rect_x(gx + 1, gcy - 7,  8,  1, c);        /* top, stopping at the fold */
    fb_rect_x(gx + 1, gcy - 7,  1, 14, c);        /* left  */
    fb_rect_x(gx + 1, gcy + 6, 12,  1, c);        /* bottom */
    fb_rect_x(gx + 12, gcy - 3, 1, 10, c);        /* right, below the fold */
    for (uint32_t k = 0; k < 5; k++)              /* the fold itself */
        fb_rect_x(gx + 8 + k, gcy - 7 + k, 1, 1, c);
}

/* Slide the visible window so the selection is always on it. Driven from
 * files_draw with the live row budget, so the view reconciles to the cursor
 * however fl_sel got where it is — arrowed past an edge, or parked deep by
 * files_load_at coming back up out of a folder. */
static void files_ensure_visible(int vis) {
    if (vis < 1) vis = 1;
    if (fl_count <= vis)        { fl_top = 0; return; }   /* it all fits: no scroll */
    if (fl_sel < fl_top)          fl_top = fl_sel;                 /* selection above view */
    if (fl_sel >= fl_top + vis)   fl_top = fl_sel - vis + 1;       /* selection below view */
    int maxtop = fl_count - vis;                          /* no blank tail past the end */
    if (fl_top > maxtop) fl_top = maxtop;
    if (fl_top < 0)      fl_top = 0;
}

/* Is the action bar up, and therefore eating a row at the top of the list? */
static int fl_bar_up(void) { return fl_mode != FM_BROWSE; }

/* Row geometry, worked out once and used by BOTH the painter and the hit
 * test. Two copies of a layout are two layouts, and the one the mouse
 * believes would be the one nobody looks at. Returns the number of visible
 * rows; *top is the first row's y, *rh the row pitch, *rw the row's width
 * (narrower when the scrollbar is out). */
static int files_rows(uint32_t *top, uint32_t *rh, uint32_t *rw) {
    uint32_t h   = GH + 5;                         /* line height + 5px of air */
    uint32_t t   = cy + 32;
    if (fl_bar_up()) t += h;                       /* the action bar sits above the rows */
    uint32_t fy   = cy + ch - (uint32_t)af_line_height(AF_REG13);
    uint32_t foot = fy - 8;                        /* the footer's rule */
    int vis = (foot > t) ? (int)((foot - t) / h) : 0;
    if (vis < 1) vis = 1;
    if (top) *top = t;
    if (rh)  *rh  = h;
    if (rw)  *rw  = (fl_count > vis && cw > SB_LANE) ? cw - SB_LANE : cw;
    return vis;
}

/* Which row is under (mx, my)? -1 for none -- the header, the footer, the
 * scrollbar lane, or past the last entry. */
static int files_row_at(int mx, int my) {
    uint32_t top, rh, rw;
    int vis = files_rows(&top, &rh, &rw);
    if (mx < (int)cx || mx >= (int)(cx + rw)) return -1;
    if (my < (int)top) return -1;
    int k = (int)(((uint32_t)my - top) / rh);
    if (k < 0 || k >= vis) return -1;
    int i = fl_top + k;
    return (i < fl_count) ? i : -1;
}

/* ─── The action bar ───
 *
 * One strip under the breadcrumb that the current action owns: a label saying
 * what is about to happen, the name you are typing with a caret in it, and on
 * the right the two keys that end it. It is up here rather than down in the
 * footer because this is where the question is — the breadcrumb says where you
 * are and the bar says what you are doing to it, one under the other.
 *
 * The edge colour carries the register. Accent for a thing you are building,
 * red for a thing that is about to be destroyed or that just refused. Nothing
 * else in the app is red, so red here means exactly one thing. */
static void files_draw_bar(uint32_t by, uint32_t rh) {
    const char *label = "", *keys = "Enter confirms   Esc cancels";
    uint32_t edge = settings_accent();
    switch (fl_mode) {
        case FM_NEW_FILE: label = "New file";   keys = "Enter creates   Esc cancels"; break;
        case FM_NEW_DIR:  label = "New folder"; keys = "Enter creates   Esc cancels"; break;
        case FM_RENAME:   label = "Rename to";  keys = "Enter renames   Esc cancels"; break;
        case FM_CONFIRM:  label = fl_msg; keys = "Enter deletes   Esc cancels"; edge = AC_RED; break;
        case FM_MSG:      label = fl_msg; keys = "any key dismisses";
                          edge = fl_msg_bad ? AC_RED : AC_TEAL; break;
        default: return;
    }
    fb_rect_x(cx, by, cw, rh, AC_PANEL);
    fb_rect_x(cx, by, 2, rh, edge);

    uint32_t lh = (uint32_t)af_line_height(AF_REG13);
    uint32_t ly = by + (rh - lh) / 2;
    uint32_t x  = cx + FL_INSET;
    uint32_t lw = af_text_width(label, AF_REG13);
    af_draw(x, ly, label, (fl_mode == FM_MSG || fl_mode == FM_CONFIRM) ? edge : AC_MUTED, AF_REG13);

    /* The name being typed, in the document face, with the caret after it —
     * it is text you are entering, not chrome, and it should look like it. */
    if (fl_mode == FM_NEW_FILE || fl_mode == FM_NEW_DIR || fl_mode == FM_RENAME) {
        uint32_t tx = x + lw + 14;
        uint32_t ty = by + (rh - GH) / 2;
        char shown[FS_NAME_MAX + 1];
        uint32_t room = (cx + cw > tx + 220) ? cx + cw - tx - 220 : 0;
        fl_fit(shown, (int)sizeof(shown), fl_input, room);
        af_draw(tx, ty, shown, AC_WHITE, AF_MONO);
        fb_rect_x(tx + af_text_width(shown, AF_MONO), ty, 2, GH, settings_accent());
    }

    uint32_t kw = af_text_width(keys, AF_REG13);
    if (cw > kw + FL_INSET * 2) af_draw(cx + cw - kw - FL_INSET, ly, keys, AC_MUTED, AF_REG13);
}

static void files_draw(void) {
    fb_rect_x(cx, cy, cw, ch, AC_TERM_BG);

    /* Header: where you are on the left, how much is here on the right. */
    files_draw_crumb(cx, cy);
    files_draw_summary(cy);
    fb_rect_x(cx, cy + 24, cw, 1, AC_BORDER);

    /* Footer: the keys. These sit at the foot rather than beside the
     * breadcrumb because up there a long hint out-shouted the one short
     * string the row exists to say. Same rule as the header, so the content
     * is framed top and bottom by the same 1px line.
     *
     * Two groups: what you can DO on the left, how you MOVE on the right.
     * They degrade in that order too — the navigation keys are the ones a
     * person can guess, so they are the ones a narrow window drops. */
    const char *acts = "n new file   f new folder   r rename   d delete";
    const char *nav  = "Enter opens   Backspace up   Esc closes";
    uint32_t fy   = cy + ch - (uint32_t)af_line_height(AF_REG13);
    uint32_t foot = fy - 8;                        /* the footer's rule */
    fb_rect_x(cx, foot, cw, 1, AC_BORDER);
    uint32_t aw = af_text_width(acts, AF_REG13);
    uint32_t nw = af_text_width(nav,  AF_REG13);
    if (aw + 24 + nw <= cw) {
        af_draw(cx, fy, acts, AC_MUTED, AF_REG13);
        af_draw(cx + cw - nw, fy, nav, AC_MUTED, AF_REG13);
    } else if (aw <= cw) {
        af_draw(cx, fy, acts, AC_MUTED, AF_REG13);
    } else if (nw <= cw) {
        af_draw(cx + cw - nw, fy, nav, AC_MUTED, AF_REG13);
    }

    /* The row derives from the font rather than a guess, so the rhythm
     * follows if the face ever changes: line height plus 5px of air, with
     * the text centred in it instead of riding the bottom. files_rows() is
     * the one place that arithmetic lives; the mouse hit test reads it too.
     * More rows than fit -> a scrollbar, and the rows yield it a lane so a
     * long name can't run under the thumb. */
    uint32_t rh, top, rw;
    int vis = files_rows(&top, &rh, &rw);
    files_ensure_visible(vis);
    int over = (fl_count > vis);

    if (fl_bar_up()) files_draw_bar(top - rh, rh);

    for (int k = 0; k < vis; k++) {
        int i = fl_top + k;
        if (i >= fl_count) break;
        uint32_t ry = top + (uint32_t)k * rh;
        int sel = (i == fl_sel);
        if (sel) {
            fb_rect_x(cx, ry, rw, rh, AC_PANEL);
            fb_rect_x(cx, ry, 2, rh, settings_accent());   /* the selection's edge */
        }
        files_row_glyph(fl_kind[i], cx + FL_INSET, ry + rh / 2, sel);

        uint32_t tx = cx + FL_TEXT, ty = ry + (rh - GH) / 2;

        /* The size column first: it is fixed to the right edge, and the name
         * is given whatever is left. A name that would reach it is trimmed,
         * so the two never overlap however long the name is. */
        char meta[24]; fl_meta_str(i, meta, (int)sizeof(meta));
        uint32_t mw = meta[0] ? af_text_width(meta, AF_REG13) : 0;
        if (mw && rw > FL_TEXT + mw + FL_INSET + FL_SIZE_GAP)
            af_draw(cx + rw - mw - FL_INSET, ry + (rh - (uint32_t)af_line_height(AF_REG13)) / 2,
                    meta, sel ? AC_MUTED : AC_BORDER, AF_REG13);

        uint32_t room = cx + rw - tx;
        uint32_t used = (mw ? mw + FL_INSET + FL_SIZE_GAP : FL_INSET);
        room = (room > used) ? room - used : 0;

        const char *nm = leaf_of(fl_names[i]);
        char shown[FS_PATH_MAX + 1];
        if (fl_kind[i] == FL_UP) {
            af_draw(tx, ty, "..", sel ? AC_WHITE : AC_MUTED, AF_MONO);
        } else if (fl_kind[i] == FL_DIR) {
            /* The trailing '/' says "this opens into something" before the
             * colour or the glyph has to. Teal holds through selection —
             * the accent bar carries that, so colour is free to mean kind.
             * The slash is part of what has to fit, hence the one cell. */
            fl_fit(shown, (int)sizeof(shown), nm, (room > GW) ? room - GW : 0);
            af_draw(tx, ty, shown, AC_TEAL, AF_MONO);
            af_draw(tx + af_text_width(shown, AF_MONO), ty, "/", AC_TEAL, AF_MONO);
        } else {
            fl_fit(shown, (int)sizeof(shown), nm, room);
            af_draw(tx, ty, shown, sel ? AC_WHITE : AC_MUTED, AF_MONO);
        }
    }

    /* Nothing here. An empty folder used to be a blank rectangle, which looks
     * identical to a window that failed to load — and it is also the exact
     * moment a person most needs to know that this window can MAKE something.
     * So it says both, centred in the space it has, quietly. */
    if (fl_total == 0) {
        uint32_t ly = (uint32_t)af_line_height(AF_REG16);
        uint32_t mid = top + ((uint32_t)vis * rh) / 2;
        if (mid > ly + 14 && mid + ly < foot) {
            af_draw_center(cx + rw / 2, mid - ly - 7, "Nothing here yet", AC_MUTED, AF_REG16);
            af_draw_center(cx + rw / 2, mid + 7, "Press n for a new file, f for a new folder",
                           AC_BORDER, AF_REG13);
        }
    }

    /* Only when a folder overflows — a short folder should look exactly as it
     * always did. (The Editor reserves its lane unconditionally; see SB_W.) */
    if (over) draw_scrollbar(cx + cw - SB_W, top, (uint32_t)vis * rh,
                             (uint32_t)fl_top, (uint32_t)vis, (uint32_t)fl_count);
}

/* Up one level. Backspace and the ".." row land here; ESC still closes the
 * window — "up" and "leave" must never be the same key. */
static void files_up(void) {
    fs_node *dir = fs_cwd();
    if (dir == fs_root() || !dir->parent) return;      /* already home */
    char here[FS_PATH_MAX + 1];
    if (fs_path(dir, here, sizeof(here)) == 0) here[0] = 0;
    if (fs_chdir("..") != 0) return;
    files_load_at(here);                               /* land on where we were */
    files_draw();
}

/* ─── Saying what happened ───
 * Every action ends in one of these. A refusal names the reason; a success
 * names where the bytes went, which on a machine with no disk attached is not
 * the same sentence as "saved". */
static void files_say(const char *m, int bad) {
    str_copy(fl_msg, m, (int)sizeof(fl_msg));
    fl_msg_bad = bad;
    fl_mode = FM_MSG;
}
static void files_say_synced(const char *did) {
    char b[80]; int k = 0;
    k = str_app(b, k, (int)sizeof(b), did);
    if (fs_sync() == 0) k = str_app(b, k, (int)sizeof(b), " - saved to disk");
    /* "will not survive a reboot" was wrong for half the actions it reported:
     * for a DELETE what does not survive is the deletion, and the file comes
     * back. The sentence is about the CHANGE, so it has to be worded that
     * way to be true in both directions. */
    else                k = str_app(b, k, (int)sizeof(b), " - no disk attached, this change is lost at reboot");
    (void)k;
    files_say(b, 0);
}

/* Start an action. Rename seeds the box with the current name, because the
 * common rename is a small edit to what is already there. */
static void files_begin(int mode) {
    if (fl_count <= 0 && mode == FM_RENAME) return;
    fl_input[0] = 0; fl_inlen = 0;
    if (mode == FM_RENAME) {
        if (fl_kind[fl_sel] == FL_UP) { files_say("\"..\" is not a file you can rename", 1); files_draw(); return; }
        str_copy(fl_input, leaf_of(fl_names[fl_sel]), (int)sizeof(fl_input));
        fl_inlen = str_len(fl_input);
    }
    fl_mode = mode;
    files_draw();
}

/* Arm a delete. The confirm text names the thing, because "are you sure?" is
 * not a question anybody can answer. */
static void files_begin_delete(void) {
    if (fl_count <= 0) return;
    if (fl_kind[fl_sel] == FL_UP) { files_say("\"..\" is not a file you can delete", 1); files_draw(); return; }
    char b[80]; int k = 0;
    k = str_app(b, k, (int)sizeof(b), "Delete ");
    k = str_app(b, k, (int)sizeof(b), leaf_of(fl_names[fl_sel]));
    k = str_app(b, k, (int)sizeof(b), (fl_kind[fl_sel] == FL_DIR) ? " and keep nothing?" : "?");
    (void)k;
    str_copy(fl_msg, b, (int)sizeof(fl_msg));
    fl_msg_bad = 1;
    fl_mode = FM_CONFIRM;
    files_draw();
}

static void files_do_delete(void) {
    char path[FS_PATH_MAX + 1];
    str_copy(path, fl_names[fl_sel], sizeof(path));
    int was = fl_sel;
    fs_node *n = fs_find(path);
    if (n && n->kind == FS_DIR && fs_first_in(n)) {
        files_say("that folder is not empty - empty it first", 1);
        files_draw(); return;
    }
    if (fs_unlink(path) != 0) { files_say("could not delete that", 1); files_draw(); return; }
    files_load();
    if (was >= fl_count) was = fl_count - 1;
    if (was >= 0) fl_sel = was;
    char b[80]; int k = 0;
    k = str_app(b, k, (int)sizeof(b), "Deleted ");
    k = str_app(b, k, (int)sizeof(b), leaf_of(path));
    (void)k;
    files_say_synced(b);
    files_draw();
}

/* Commit a typed name. Every refusal below is a real one the filesystem can
 * hand back, and each gets its own sentence — "could not do that" four times
 * over teaches nobody anything. */
static void files_commit(void) {
    int mode = fl_mode;
    if (fl_inlen == 0) { fl_mode = FM_BROWSE; files_draw(); return; }

    char path[FS_PATH_MAX + 1];
    abs_path_of(fl_input, path, sizeof(path));
    if (path[0] == 0) { files_say("that name does not resolve to anywhere", 1); files_draw(); return; }

    if (mode == FM_RENAME) {
        char from[FS_PATH_MAX + 1];
        str_copy(from, fl_names[fl_sel], sizeof(from));
        if (str_eq(from, path)) { fl_mode = FM_BROWSE; files_draw(); return; }
        if (fs_find(path)) { files_say("that name is already taken", 1); files_draw(); return; }
        fs_node *src = fs_find(from);
        if (!src) { files_say("that file is gone", 1); files_draw(); return; }
        /* fs.h has no rename, and fs.c is not mine to add one to. A FILE can
         * be renamed honestly with what is here — copy the bytes to the new
         * name, then unlink the old — and a FOLDER cannot, because moving one
         * means moving everything under it. So the folder case says so in
         * those words instead of doing three quarters of the job. */
        if (src->kind == FS_DIR) {
            files_say("renaming a folder needs fs_rename, which is not built yet", 1);
            files_draw(); return;
        }
        if (fs_write(path, src->data, src->size) != 0) {
            files_say("could not write the new name", 1); files_draw(); return;
        }
        if (fs_unlink(from) != 0) {
            files_say("copied to the new name, but the old one would not delete", 1);
            files_draw(); return;
        }
        files_load_at(path);
        files_say_synced("Renamed");
        files_draw(); return;
    }

    if (fs_find(path)) { files_say("that name is already taken", 1); files_draw(); return; }
    uint32_t kind = (mode == FM_NEW_DIR) ? FS_DIR : FS_FILE;
    if (!fs_create(path, kind)) {
        files_say("could not create that - check the name and the folder above it", 1);
        files_draw(); return;
    }
    files_load_at(path);
    files_say_synced((kind == FS_DIR) ? "Folder created" : "File created");
    files_draw();
}

static void files_key(char c) {
    /* A report is cleared by whatever you press next, and that key still does
     * its job — a message you have to dismiss before you can work is a message
     * that trains people to dismiss messages. */
    if (fl_mode == FM_MSG) { fl_mode = FM_BROWSE; fl_msg[0] = 0; }

    if (fl_mode == FM_CONFIRM) {
        if (c == '\n') { files_do_delete(); return; }
        fl_mode = FM_BROWSE; files_draw(); return;   /* anything else means no */
    }

    if (fl_mode != FM_BROWSE) {                      /* a name is being typed */
        if (c == 27)   { fl_mode = FM_BROWSE; files_draw(); return; }
        if (c == '\n') { files_commit(); return; }
        if (c == '\b') { if (fl_inlen > 0) fl_input[--fl_inlen] = 0; files_draw(); return; }
        if (c >= 32 && c <= 126 && fl_inlen < FS_NAME_MAX) {
            fl_input[fl_inlen++] = c; fl_input[fl_inlen] = 0;
        }
        files_draw(); return;
    }

    if (c == 27) { wm_close(); return; }
    if (c == (char)KEY_UP)   { if (fl_sel > 0)             fl_sel--; files_draw(); return; }
    if (c == (char)KEY_DOWN) { if (fl_sel < fl_count - 1)  fl_sel++; files_draw(); return; }
    if (c == '\b') { files_up(); return; }
    if (c == 'n' || c == 'N') { files_begin(FM_NEW_FILE); return; }
    if (c == 'f' || c == 'F') { files_begin(FM_NEW_DIR);  return; }
    if (c == 'r' || c == 'R') { files_begin(FM_RENAME);   return; }
    if (c == 'd' || c == 'D') { files_begin_delete();     return; }
    if (c == '\n' && fl_count > 0) {
        if (fl_kind[fl_sel] == FL_UP) { files_up(); return; }
        char nm[FS_PATH_MAX + 1]; str_copy(nm, fl_names[fl_sel], sizeof(nm));
        if (fl_kind[fl_sel] == FL_DIR) {
            /* A directory is not text — descend into it instead of handing
             * the editor an empty buffer that would no-op on save. */
            if (fs_chdir(nm) == 0) { files_load(); files_draw(); }
            return;
        }
        wm_open_editor(nm);
        return;
    }
    files_draw();
}

/* A click selects; a click on the row that is ALREADY selected opens it.
 * Deliberately not a double-click: there is no timer in this window and a
 * timed gesture is one more thing that can be too slow for someone. Select-
 * then-confirm is the same two steps arrowing down and pressing Enter takes,
 * done with the pointer, and it can never open the wrong thing by accident. */
static void files_click(int mx, int my) {
    /* With the action bar up the list is not what the window is for. A click
     * puts the bar away rather than doing something to a row you cannot see
     * yourself aiming at. */
    if (fl_mode != FM_BROWSE) { fl_mode = FM_BROWSE; fl_msg[0] = 0; files_draw(); return; }
    int i = files_row_at(mx, my);
    if (i < 0) return;
    if (i != fl_sel) { fl_sel = i; files_draw(); return; }
    files_key('\n');                   /* the one open path, keyboard or mouse */
}


/* ─── Assistant: the on-device GPT chat window ─── */
static char     as_prompt[128];
/* The last prompt that FAILED. If the very next one succeeds, the pair is a
 * lesson worth keeping. Cleared the moment it is used or a lookup hits, so a
 * failure can only ever teach the prompt that came directly after it. */
/* Sized to as_prompt, NOT to LEARN_TEXT. It was LEARN_TEXT (96) against a
 * 128-char as_prompt, so a 110-char prompt was copied in as its 95-char prefix,
 * stored that way, and then compared against the FULL string at lookup — it
 * could never match, and it burned a table slot permanently. learn_record
 * refuses anything too long outright now, which is a visible no rather than a
 * silent maiming. */
static char     as_learn_pending[sizeof(as_prompt)];
static int      as_plen;
static uint32_t as_ox, as_oy;      /* streaming output cursor */
/* ─── the output area scrolls, and says when it has ───
 *
 * The area holds 15 lines and `help` was 17, so the last two were simply not
 * drawn: assist_put() clipped them and nothing said so. A person reading a
 * list that stops mid-thought has no way to tell a short answer from a cut
 * one -- and the two lines that fell off were the ones about the on-device
 * model, which is the thing this window exists to show off.
 *
 * So the area keeps the TAIL, the way every terminal does: as_skip is how
 * many lines of the recorded answer have scrolled off the top, and the top
 * row says so rather than leaving the cut silent. `as_line` is the logical
 * line the output cursor is on, counted from the start of the answer, so
 * the two survive a repaint together. */
static int as_line, as_skip;
static int as_top_row;             /* screen row the first visible line sits on */
static int as_overflow;            /* a line did not fit: re-render to the tail */
/* Everything the assistant has emitted for the current answer. Kept so the
 * output can be repainted when the window moves / is raised — pixels alone
 * can't be recovered once another window has covered them. */
static char     as_out[3072];
static int      as_olen;

/* ─── the confirmation gate ───
 *
 * A destructive action that has been described to the user and is waiting on
 * a yes. Nothing here is a pointer into the filesystem: the file is stored by
 * NAME and re-resolved at the moment it is acted on, because the shell can
 * unlink or replace it between the question and the answer, and an fs_node*
 * cached across those two keystrokes is a stale pointer aimed at a delete.
 *
 * Cleared by assist_reset(), which runs every time the window is opened — so
 * an armed delete can never outlive the window that asked about it. */
enum as_pend {
    AS_PEND_NONE = 0,
    AS_PEND_DELETE,      /* unlink as_pend_a                            */
    AS_PEND_OVERWRITE,   /* copy as_pend_b over the existing as_pend_a  */
    AS_PEND_WRITE,       /* put as_pend_text into the existing as_pend_a */
};
static enum as_pend as_pending;
static char         as_pend_a[FS_NAME_MAX + 1];
static char         as_pend_b[FS_NAME_MAX + 1];
/* The payload of a held-back write. Held here rather than re-parsed from the
 * prompt at confirm time, because by then the prompt is the word "y". */
static char         as_pend_text[128];
/* What as_pend_a looked like when we described it on screen. The answer is
 * only good for the file the question was about. */
static struct am_ident as_pend_id;

/* ─── the conversation's one slot ───
 *
 * The last file an intent actually succeeded on. "it" / "that" / "the file"
 * resolve to this and nothing else — one slot, never a stack.
 *
 * as_last_age counts prompts that went by without touching a file; the bound
 * itself is AM_REF_MAX_AGE, in assist_match.h with the reasoning. */
static char as_last_file[FS_NAME_MAX + 1];
static int  as_last_age;

/* Record a file as the thing "it" now means. Called only where an intent has
 * genuinely succeeded on that file — a failed operation must not move the slot,
 * or "it" starts meaning something the user never got. */
static void assist_touch_file(const char *name) {
    int k = 0;
    while (name[k] && k < (int)sizeof(as_last_file) - 1) { as_last_file[k] = name[k]; k++; }
    as_last_file[k] = 0;
    as_last_age = 0;
}

static void assist_forget_file(void) { as_last_file[0] = 0; as_last_age = 0; }

static void assist_disarm(void) {
    as_pending = AS_PEND_NONE;
    as_pend_a[0] = 0; as_pend_b[0] = 0; as_pend_text[0] = 0;
    as_pend_id.size = 0; as_pend_id.hash = 0; as_pend_id.valid = 0;
}

/* The file the pending question is about, or 0 when nothing is armed. Every
 * gate stores the file that stands to lose something in as_pend_a — the one
 * being unlinked, or the one whose bytes get replaced — so a confirmation can
 * always be checked against the thing it is supposed to be confirming. */
static const char *assist_pending_target(void) {
    return as_pending != AS_PEND_NONE ? as_pend_a : 0;
}

/* FNV-1a over a file's bytes. Not a security hash and does not need to be —
 * the job is to notice that a file was replaced between the question and the
 * answer, and the other actor here is a person typing at a shell, not an
 * adversary constructing collisions. One pass at arm and one at confirm; a
 * file this filesystem can hold is a few KiB, so it costs nothing. */
static unsigned long file_hash(const fs_node *n) {
    unsigned long h = 2166136261UL;
    if (!n->data) return h;                 /* an empty file has no bytes */
    for (uint32_t i = 0; i < n->size; i++) {
        h ^= (unsigned long)n->data[i];
        h *= 16777619UL;
    }
    return h;
}

/* What `name` resolves to RIGHT NOW: the size we would put on screen and a
 * fingerprint of the content behind it. Invalid when there is no regular file
 * there, which is itself a change worth refusing on. */
static struct am_ident ident_of(const char *name) {
    struct am_ident id;
    id.size = 0; id.hash = 0; id.valid = 0;
    fs_node *n = fs_find(name);
    if (!n || n->kind != FS_FILE) return id;
    id.size  = (unsigned long)n->size;
    id.hash  = file_hash(n);
    id.valid = 1;
    return id;
}

static void assist_reset(void) {
    as_plen = 0; as_prompt[0] = 0; as_olen = 0; assist_disarm();
    /* The half-finished lesson goes too. This function already drops the
     * prompt, the armed action and the "it" slot precisely because a closed
     * window must not carry state into the next one — and the pending failure
     * was the one thing left behind. rex: fail "wumpus hunt", press Esc, reopen,
     * ask "uptime", and it announced it had learned that wumpus hunt meant
     * uptime. Two unrelated sessions, welded together by a leftover. */
    as_learn_pending[0] = 0;
    /* The slot expires with the window. Reopening the Assistant is a new
     * conversation, and "it" must not reach back into the last one. */
    assist_forget_file();
}

static void assist_prompt_line(void) {
    uint32_t py = cy + 60;
    fb_rect_x(cx, py, cw, GH + 2, AC_TERM_BG);
    af_draw(cx, py, ">", AC_TEAL, AF_MONO);

    /* ─── the prompt is CLIPPED, and the clip is the bug fix ───
     *
     * This drew as_prompt whole, from cx + GW + 6, with nothing bounding it.
     * as_prompt holds 128 characters and the window is not 128 characters
     * wide, so a long question ran straight out of the right-hand edge and
     * painted glyphs onto the bare desktop.
     *
     * The part that made it more than ugly: the clear above is
     * fb_rect_x(cx, py, cw, ...) — it erases INSIDE the window only. Anything
     * that escaped was never erased by anything, so it sat on the wallpaper
     * through every later prompt, every repaint, and every window that did not
     * happen to cover it. rex found it by typing a 120-character question.
     *
     * Fixed as a text field should behave rather than by truncating: work out
     * how many whole glyphs fit, and when the line outgrows that, scroll it so
     * the CARET stays visible. Truncating the tail would have stopped the
     * overflow and left the person typing blind past column N, which is a
     * different bug with the same screenshot. */
    uint32_t x0    = cx + GW + 6;
    uint32_t avail = (cx + cw > x0) ? (cx + cw - x0) : 0;
    uint32_t cols  = avail / GW;              /* whole glyphs that fit */
    if (cols == 0) return;                    /* absurdly narrow: draw nothing */

    /* Show the last `cols` columns, counting the caret as one of them, so the
     * caret can never sit past the right edge either — it was computed from
     * the full length and ran off with the text. */
    uint32_t plen  = (uint32_t)(as_plen < 0 ? 0 : as_plen);
    uint32_t first = (plen + 1 > cols) ? plen + 1 - cols : 0;

    af_draw(x0, py, as_prompt + first, AC_WHITE, AF_MONO);
    uint32_t caret = x0 + (plen - first) * GW;
    fb_rect_x(caret, py, 2, GH, settings_accent());
}

static void assist_render_output(void);   /* defined below; assist_emit scrolls through it */

/* Top of the output area, and how many lines of it there are. */
static uint32_t as_out_y0(void) { return cy + 96; }
static int as_out_rows(void) {
    uint32_t oy0 = as_out_y0();
    if (cy + ch < oy0 + GH) return 1;
    return (int)((cy + ch - oy0 - GH) / LINE) + 1;
}

/* Which screen row of the output area a logical line lands on. Row 0 is the
 * marker's when anything has scrolled off, so the text starts at row 1. */
static int as_row_of(int line) { return line - as_skip + as_top_row; }

/* Put the output cursor's y where its logical line says it belongs. */
static void as_sync_y(void) {
    as_oy = as_out_y0() + (uint32_t)as_row_of(as_line) * LINE;
}

/* Draw one char at the streaming cursor, wrapping + scrolling. Draw only.
 * Lines above the view are still walked (the column has to advance or the
 * wrapping below them would be wrong); they just don't paint. */
static void assist_put(char c) {
    if (c == '\n') { as_ox = cx; as_line++; as_sync_y(); return; }
    if (as_ox + GW > cx + cw) { as_ox = cx; as_line++; as_sync_y(); }
    if (as_line < as_skip) { as_ox += GW; return; }      /* scrolled off the top */
    if (as_row_of(as_line) >= as_out_rows()) {           /* past the bottom */
        as_overflow = 1;                                 /* assist_emit re-renders */
        as_ox += GW;
        return;
    }
    char s[2] = { c, 0 };
    af_draw(as_ox, as_oy, s, AC_WHITE, AF_MONO);
    as_ox += GW;
}

/* Record + draw. Everything (intent replies and streamed GPT text) goes
 * through here, so assist_render_output() can rebuild the answer verbatim. */
static void assist_emit(char c) {
    if (as_olen < (int)sizeof(as_out) - 1) as_out[as_olen++] = c;
    assist_put(c);
    /* The answer outgrew the area. Re-render to its tail, which is one pass
     * over the recorded text and happens once per line that overflows --
     * never per character. Streaming output scrolls as it arrives, so a long
     * generation reads like a terminal instead of stopping mid-sentence. */
    if (as_overflow) assist_render_output();
    /* ...and out the serial port. The Assistant is the one part of Astrion that
     * an onlooker actually judges, and it was invisible to every test we have:
     * it paints its own text and never touches console.c, so a headless boot and
     * a UI test both saw a window with SOMETHING in it and no way to tell a real
     * answer from a wrong one.
     *
     * Here and not in assist_put(): assist_render_output() replays the recorded
     * answer through assist_put on every repaint, so mirroring there would emit
     * the whole reply again each time the window was uncovered or moved. This
     * runs once, when the character is first produced. */
    console_serial_echo(c);
}

/* Record + draw, but deliberately NOT to serial.
 *
 * Only the echoed question goes through here. assist_test.py reads the serial
 * log to check that an ANSWER contained an expected string, and it is careful
 * that the expected string must not also appear in what the user typed —
 * mirroring the question would put the question's own words in the log and
 * hand that test a way to pass without the assistant having said anything.
 * Recording into as_out is still required so the echo survives a repaint. */
static void assist_echo_char(char c) {
    if (as_olen < (int)sizeof(as_out) - 1) as_out[as_olen++] = c;
    assist_put(c);
}

/* How many logical lines the recorded answer occupies, by the same wrap rule
 * assist_put() uses. Measuring rather than guessing is what lets the scroll
 * land on the last line exactly, whatever the window width is. */
static int as_measure_lines(void) {
    int lines = 1;
    uint32_t ox = cx;
    for (int i = 0; i < as_olen; i++) {
        if (as_out[i] == '\n') { ox = cx; lines++; continue; }
        if (ox + GW > cx + cw)  { ox = cx; lines++; }
        ox += GW;
    }
    return lines;
}

/* Repaint the output area from the recorded answer, showing its tail. */
static void assist_render_output(void) {
    uint32_t oy0 = as_out_y0();
    int rows  = as_out_rows();
    int total = as_measure_lines();
    /* When it does not all fit, the top row is spent saying so and the rest
     * holds the last (rows - 1) lines. Spending a row on the marker is the
     * whole point: an answer that silently loses its head is the same bug
     * this fixes, pointed the other way. */
    if (total <= rows) { as_skip = 0; as_top_row = 0; }
    else               { as_skip = total - (rows - 1); as_top_row = 1; }

    fb_rect_x(cx, oy0, cw, (cy + ch) - oy0, AC_TERM_BG);
    if (as_skip > 0) {
        /* ASCII only -- everything in this file can reach the serial log. */
        af_draw(cx, oy0, "^ earlier lines scrolled off", AC_MUTED, AF_REG13);
    }

    /* Walk the WHOLE answer. Lines above as_skip advance the column without
     * painting, so the first visible line starts in the column it really
     * would have -- a wrapped line resumed mid-word otherwise. */
    as_overflow = 0;
    as_line = 0; as_ox = cx; as_sync_y();
    for (int i = 0; i < as_olen; i++) assist_put(as_out[i]);
    as_overflow = 0;               /* a full render is by definition not overflowing */
}

/* ─── local command layer: the assistant DOES things, fully offline ─── */
extern uint64_t pit_elapsed_ms(void);

#define lc  am_lc   /* both now live in include/assist_match.h */

#define has am_has

/* Bounded string copy — always terminates, never runs past cap. */
static void scopy(char *dst, const char *src, int cap) {
    int k = 0;
    while (src[k] && k < cap - 1) { dst[k] = src[k]; k++; }
    dst[k] = 0;
}

/* last whitespace-delimited token of s, trailing punctuation trimmed.
 *
 * LENIENT ON PURPOSE, and only safe for the intents that read rather than
 * destroy. It takes whatever ends the sentence, so `delete edge3.txt later`
 * hands back "later" — which is how a file the user never named got deleted.
 * Anything that removes or overwrites data uses am_named_file() instead and
 * refuses when it can't find exactly one explicitly named file. */
static void last_word(const char *s, char *out, int cap) {
    int end = 0; while (s[end]) end++;
    while (end > 0) { char c = s[end - 1];
        if (c==' '||c=='\t'||c=='.'||c=='!'||c=='?'||c==',') end--; else break; }
    int st = end;
    while (st > 0 && s[st - 1] != ' ' && s[st - 1] != '\t') st--;
    int k = 0; for (int i = st; i < end && k < cap - 1; i++) out[k++] = s[i];
    out[k] = 0;
}

/* the word following key (case-insensitive) -> out; 1 if found + non-empty */
static int word_after(const char *s, const char *key, char *out, int cap) {
    const char *p = 0;
    for (int i = 0; s[i]; i++) {
        int j = 0; while (key[j] && lc(s[i + j]) == lc(key[j])) j++;
        if (!key[j]) { p = &s[i + j]; break; }
    }
    if (!p) return 0;
    while (*p == ' ' || *p == '\t') p++;
    int k = 0;
    while (*p && *p != ' ' && *p != '\t' && k < cap - 1) out[k++] = *p++;
    out[k] = 0;
    return k > 0;
}

/* first of " into " / " to " / " in " in s; returns pointer + sets *sl to len */
static const char *find_to(const char *s, int *sl) {
    static const char *const seps[] = { " into ", " to ", " in " };
    static const int lens[] = { 6, 4, 4 };
    for (int k = 0; k < 3; k++)
        for (int i = 0; s[i]; i++) {
            int j = 0; while (seps[k][j] && lc(s[i + j]) == lc(seps[k][j])) j++;
            if (!seps[k][j]) { *sl = lens[k]; return &s[i]; }
        }
    return 0;
}

static int name_has_ext(const char *n) {
    for (int i = 0; n[i]; i++) if (n[i] == '.') return 1;
    return 0;
}

/* Resolve `name`, or `name`.txt (appended in place); returns node or 0. */
static fs_node *resolve_file(char *name, int cap) {
    fs_node *n = fs_find(name);
    if (n) return n;
    if (!name_has_ext(name)) {
        int k = 0; while (name[k]) k++;
        const char *e = ".txt"; int j = 0;
        while (e[j] && k < cap - 1) name[k++] = e[j++];
        name[k] = 0;
        n = fs_find(name);
    }
    return n;
}

/* The closest existing filename to what they typed, or 0 when nothing is near
 * enough to be worth saying. Best match only.
 *
 * SUGGESTION ONLY. Nothing here is ever applied automatically, and least of
 * all in front of a destructive verb: a near-miss on `delete` is exactly where
 * a helpful guess destroys the wrong file. It turns a dead end into a
 * retype, which is all it should ever do. */
static const char *assist_did_you_mean(const char *typed) {
    const char *best = 0; int bestd = 99;
    for (fs_node *n = fs_first(); n; n = fs_next(n)) {
        if (n->kind != FS_FILE) continue;
        if (!am_did_you_mean(typed, n->name)) continue;
        int d = am_edit_distance(typed, n->name);
        if (d < bestd) { bestd = d; best = n->name; }
    }
    return best;
}

/* ─── the answer starts by repeating the question ───
 *
 * Watching a stranger use this is what found it. The prompt line is pinned
 * above the output area and is cleared the instant you press Enter, so asking
 * three things in a row showed three answers and an empty prompt, and at no
 * point could you see what you had asked. The screen said, in effect, "here is
 * an answer to something." For the one feature the whole product leads with —
 * and one whose pitch is that it REMEMBERS — reading as amnesia is the worst
 * possible first impression.
 *
 * A scrolling transcript is the real fix and it is a bigger change than this
 * one. This is the cheap 80%: every answer opens with the question that caused
 * it, in the same ">" the prompt uses, so the output area always reads as an
 * exchange instead of a fragment. It lives here, in the one function every
 * intent calls before it says anything, so no reply can forget to do it. */
static void assist_begin_output(void) {
    uint32_t oy0 = cy + 96;
    fb_rect_x(cx, oy0, cw, (cy + ch) - oy0, AC_TERM_BG);
    as_ox = cx; as_oy = oy0;
    as_olen = 0;                 /* start recording a fresh answer */
    as_line = 0; as_skip = 0; as_top_row = 0; as_overflow = 0;
    /* "you: ", not "> ". The first attempt echoed the question with the same
     * ">" the prompt uses, and on screen that put two identical ">" markers a
     * line and a half apart — the live empty one and the echoed one — with
     * nothing but a caret to say which was which. Naming the speaker instead
     * can't collide with the prompt, and it sets up the shape a real scrolling
     * transcript wants later. Lowercase because that is the voice the whole
     * assistant answers in. */
    if (as_prompt[0]) {
        const char *who = "you: ";
        for (int i = 0; who[i]; i++) assist_echo_char(who[i]);
        for (int i = 0; as_prompt[i]; i++) assist_echo_char(as_prompt[i]);
        assist_echo_char('\n'); assist_echo_char('\n');
    }
    mouse_lift();
}
static void assist_say(const char *s) { while (*s) assist_emit(*s++); }
static void assist_num(uint32_t v) {
    char b[12]; int i = 0;
    if (!v) { assist_emit('0'); return; }
    while (v) { b[i++] = (char)('0' + v % 10); v /= 10; }
    while (i) assist_emit(b[--i]);
}

/* human-readable scheduler state, for "what's running" */
static const char *task_state_name(enum task_state s) {
    switch (s) {
        case TASK_RUNNING: return "running";
        case TASK_READY:   return "ready";
        case TASK_DONE:    return "done";
        default:           return "-";
    }
}

/* Append ".txt" to a bare name, in place. Every file intent wants this so
 * "copy notes to backup" means what a person means by it. */
static void ensure_txt(char *name, int cap) {
    if (name_has_ext(name)) return;
    int k = 0; while (name[k]) k++;
    const char *e = ".txt"; int j = 0;
    while (e[j] && k < cap - 1) name[k++] = e[j++];
    name[k] = 0;
}

/* Copy a file's bytes to another name. Straight out of the source node's
 * buffer: the previous copy path ran through a fixed 1 KiB static and
 * silently truncated anything larger, which is the worst possible way for a
 * "copy" to fail — you don't find out until you read the copy back. Returns
 * bytes written, or -1. */
static int dup_file_bytes(fs_node *sn, const char *dst) {
    if (!sn->data || sn->size == 0)
        return fs_write(dst, (const uint8_t *)"", 0) < 0 ? -1 : 0;
    return fs_write(dst, sn->data, sn->size);
}

static void cpuid_x(uint32_t leaf, uint32_t *a, uint32_t *b,
                    uint32_t *c, uint32_t *d) {
    __asm__ volatile("cpuid"
        : "=a"(*a), "=b"(*b), "=c"(*c), "=d"(*d)
        : "a"(leaf), "c"(0));
}

/* CPUID returns its ASCII four bytes to a register. Unpacked by shifting
 * rather than by casting the buffer to uint32_t*: the buffer is a char array
 * with alignment 1, and the cast is the kind of aliasing the compiler is
 * allowed to be creative about. */
static void cpuid_word(char *dst, uint32_t v) {
    dst[0] = (char)(v & 0xFF);         dst[1] = (char)((v >> 8) & 0xFF);
    dst[2] = (char)((v >> 16) & 0xFF); dst[3] = (char)((v >> 24) & 0xFF);
}

/* ─── the question half of the intent table ───
 * Everything here is terminal: the kernel always has something true to say,
 * so none of these can fall through. WHICH one runs is decided by
 * am_classify() in include/assist_match.h, where the order is unit-tested —
 * see the note there about first-match-wins silently eating prompts. */
static void assist_report(enum am_intent w, const char *p) {
    switch (w) {

    case AM_VERSION: {
        const char *bl = mb_bootloader_name_x();
        assist_begin_output();
        assist_say(ASTRION_VERSION "\n");
        assist_say("  boot:       multiboot2, handed over by ");
        assist_say(bl ? bl : "(unknown)"); assist_emit('\n');
        assist_say("  arch:       x86_64 long mode, ring 0 + ring 3\n");
        assist_say("  built:      " __DATE__ " " __TIME__ "\n");
        assist_say("written from scratch in C. no Linux under me.\n");
        return;
    }

    case AM_IDENTITY:
        assist_begin_output();
        assist_say("I'm Astrion's assistant. I live inside a kernel written from\n");
        assist_say("scratch in C - no Linux under me, no path to the network.\n");
        assist_say("I don't just chat: I run this machine for you. Ask me your\n");
        assist_say("memory, disk, cpu, uptime, what's running or your files -\n");
        assist_say("or tell me to make, write, append, copy, rename, read or\n");
        assist_say("delete them, open an app, or change a setting.\n");
        return;

    case AM_HELP:
        assist_begin_output();
        /* Thirteen lines, which is what the output area holds under the
         * echoed question. It was seventeen: the last two fell off the
         * bottom with nothing to say they had, and they were the two about
         * the on-device model -- the part this window exists to show. The
         * area scrolls now, but `help` is a menu and a menu you have to
         * scroll is a menu that failed. Same commands, said shorter: the
         * file verbs share one line because they take the same shape, and
         * the closer no longer quotes a parameter count that is only true
         * of the demo brain. */
        assist_say("I run this machine, all offline:\n\n");
        assist_say("  machine: how much memory / disk space / what cpu\n");
        assist_say("           what's running / uptime / what version\n");
        assist_say("           screen resolution / what happened at boot\n");
        assist_say("  files:   list my files / make notes.txt / read notes.txt\n");
        assist_say("           write hi to notes.txt / append bye to notes.txt\n");
        assist_say("           copy, rename or delete notes.txt\n");
        assist_say("  desktop: what apps do i have / open the editor\n");
        assist_say("           set the accent to teal / clear the screen\n\n");
        assist_say("ask me to write a story and the on-device model writes it,\n");
        assist_say("offline like everything else here.\n");
        return;

    /* ─── change a setting, for real: this repaints the whole desktop ─── */
    case AM_SET_CHANGE: {
        int g = am_setting_group(p);
        if (g < 0) {
            assist_begin_output();
            assist_say("I can change the accent, the wallpaper or the clock.\n");
            assist_say("try: set the accent to teal\n");
            return;
        }
        int n = settings_count(g), hit = -1;
        for (int i = 0; i < n; i++)
            if (am_word(p, settings_label(g, i))) { hit = i; break; }
        /* The clock's labels are "24-hour" / "12-hour"; people say "12 hour". */
        if (hit < 0 && g == SET_CLOCK) {
            if      (am_word(p, "12")) hit = 1;
            else if (am_word(p, "24")) hit = 0;
        }
        if (hit < 0) {
            assist_begin_output();
            assist_say(settings_group_name(g)); assist_say(" can be:\n  ");
            for (int i = 0; i < n; i++) {
                assist_say(settings_label(g, i));
                if (i + 1 < n) assist_say("  ");
            }
            assist_emit('\n');
            return;
        }
        /* Say it BEFORE applying. settings_apply() calls repaint_all(), which
         * redraws this window from as_out and leaves the content rect pointing
         * at some other window - so nothing may be emitted after it. */
        assist_begin_output();
        assist_say("set "); assist_say(settings_group_name(g));
        assist_say(" to ");  assist_say(settings_label(g, hit));
        assist_say(".\nlive now - the whole desktop just repainted.\n");
        settings_apply(g, hit);
        return;
    }

    case AM_SET_SHOW:
        assist_begin_output();
        assist_say("your settings right now:\n");
        for (int g = 0; g < SET_GROUPS; g++) {
            assist_say("  "); assist_say(settings_group_name(g));
            assist_say(": ");  assist_say(settings_label(g, settings_get(g)));
            assist_emit('\n');
        }
        assist_say("say 'set the accent to teal' and I'll change it.\n");
        assist_say("session only - none of it is written to disk yet.\n");
        return;

    /* ─── memory: the kernel heap AND the physical RAM behind it ─── */
    case AM_MEMORY: {
        uint32_t usedkb = (uint32_t)(heap_used() >> 10);
        uint32_t freekb = (uint32_t)(heap_free() >> 10);
        uint32_t ffree  = (uint32_t)pmm_frames_free();
        uint32_t ftotal = (uint32_t)pmm_frames_total();
        assist_begin_output();
        /* A label, like the two lines under it. It read "RAM this machine
         * has: 511 MiB usable." — the only sentence in the answer with its
         * subject inverted, sitting on top of two clean "label: value" rows.
         * Now all three parse the same way. */
        assist_say("RAM: ");
        assist_num(mb_total_available_mib_x()); assist_say(" MiB usable.\n");
        assist_say("kernel heap: ");
        assist_num(usedkb); assist_say(" KB used, ");
        assist_num(freekb); assist_say(" KB free (");
        assist_num(usedkb + freekb); assist_say(" KB total).\n");
        assist_say("page frames: "); assist_num(ffree);
        assist_say(" free of ");     assist_num(ftotal);
        assist_say(" (");            assist_num(ffree / 256);
        assist_say(" MiB spare for new programs).\n");
        assist_say("all on this machine - nothing in a cloud.\n");
        return;
    }

    /* ─── disk: is one attached, how big, and what's on it ─── */
    case AM_DISK: {
        assist_begin_output();
        if (ata_present()) {
            uint32_t sect = ata_total_sectors();
            assist_say("disk: attached");
            const char *m = ata_model();
            if (m && m[0]) { assist_say(" - "); assist_say(m); }
            assist_emit('\n');
            assist_say("  capacity: "); assist_num(sect / 2048);
            assist_say(" MiB ("); assist_num(sect); assist_say(" sectors)\n");
            assist_say("  in use:   "); assist_num(fs_total_bytes());
            assist_say(" bytes across "); assist_num(fs_count());
            assist_say(" files\n");
            assist_say("your files persist across reboots - I save on every change.\n");
        } else {
            assist_say("no disk this boot - your ");
            assist_num(fs_count()); assist_say(" files (");
            assist_num(fs_total_bytes()); assist_say(" bytes) live in RAM\n");
            assist_say("and go away at power-off. attach a disk and they stay.\n");
        }
        return;
    }

    /* ─── cpu: straight out of CPUID, not a guess ─── */
    case AM_CPU: {
        uint32_t a, b, c, d;
        char vendor[13];
        cpuid_x(0, &a, &b, &c, &d);
        uint32_t maxleaf = a;
        cpuid_word(&vendor[0], b); cpuid_word(&vendor[4], d);
        cpuid_word(&vendor[8], c); vendor[12] = 0;

        assist_begin_output();
        assist_say("cpu: "); assist_say(vendor); assist_emit('\n');

        cpuid_x(0x80000000, &a, &b, &c, &d);
        if (a >= 0x80000004) {
            char brand[49];
            int at = 0;
            for (uint32_t leaf = 0x80000002; leaf <= 0x80000004; leaf++) {
                cpuid_x(leaf, &a, &b, &c, &d);
                cpuid_word(&brand[at],      a); cpuid_word(&brand[at + 4],  b);
                cpuid_word(&brand[at + 8],  c); cpuid_word(&brand[at + 12], d);
                at += 16;
            }
            brand[48] = 0;
            const char *bp = brand; while (*bp == ' ') bp++;
            assist_say("  "); assist_say(bp); assist_emit('\n');
        }

        cpuid_x(1, &a, &b, &c, &d);
        uint32_t family = (a >> 8) & 0xF, model = (a >> 4) & 0xF;
        if (family == 0xF) family += (a >> 20) & 0xFF;
        if (family >= 6)   model  += ((a >> 16) & 0xF) << 4;
        assist_say("  family "); assist_num(family);
        assist_say(", model ");  assist_num(model);
        assist_say(", stepping "); assist_num(a & 0xF);
        assist_say(" (cpuid leaves to "); assist_num(maxleaf); assist_say(")\n");
        assist_say("one core is all I use - the scheduler is single-CPU.\n");
        return;
    }

    /* ─── what's running — the real scheduler table ─── */
    case AM_TASKS: {
        struct task_info ti;
        int live = 0;
        assist_begin_output();
        assist_say("running right now:\n");
        for (int i = 0; i < TASK_MAX; i++) {
            if (!task_get_info(i, &ti)) continue;
            live++;
            assist_say("  "); assist_num((uint32_t)ti.tid);
            assist_say("  "); assist_say(ti.name);
            assist_say("  ("); assist_say(task_state_name(ti.state)); assist_say(")\n");
        }
        assist_say("  = "); assist_num((uint32_t)live);
        assist_say(" of "); assist_num((uint32_t)TASK_MAX); assist_say(" task slots.\n");
        assist_say("preemptive - no runaway task can freeze me.\n");
        return;
    }

    case AM_CLEAR:
        /* Clears THIS window's answer, not the Terminal's scrollback. Painting
         * the console while a window floats over it would poison that window's
         * saved backdrop, which is a bug we have already fixed twice. */
        assist_begin_output();
        assist_say("cleared.\n");
        assist_say("(this window - type 'clear' in the Terminal for that one.)\n");
        return;

    case AM_SCREEN:
        assist_begin_output();
        assist_say("screen: "); assist_num(fb_width_x());
        assist_emit('x');       assist_num(fb_height_x());
        assist_say(" at ");     assist_num((uint32_t)mb_fb_bpp_x());
        assist_say(" bits per pixel.\n");
        assist_say("a linear framebuffer GRUB set up before I started - I draw\n");
        assist_say("every pixel of this myself, no graphics driver underneath.\n");
        return;

    case AM_APPS:
        assist_begin_output();
        assist_say("apps on this machine:\n");
        assist_say("  Terminal        the shell - say 'go to the terminal'\n");
        assist_say("  Files           browse the tree - 'open files'\n");
        assist_say("  Editor          write a file - 'open the editor'\n");
        assist_say("  Snake           'open snake'\n");
        assist_say("  Assistant       me - you're in it\n");
        assist_say("  System Monitor  live tasks + heap - 'open the monitor'\n");
        assist_say("  Calculator      'open the calculator'\n");
        assist_say("  Settings        'open the settings'\n");
        assist_say("all built in. there is no app store and no download.\n");
        return;

    case AM_UPTIME: {
        uint32_t secs = (uint32_t)(pit_elapsed_ms() / 1000);
        assist_begin_output();
        assist_say("up ");
        if (secs >= 3600) { assist_num(secs / 3600);        assist_say(" hr ");
                            assist_num((secs / 60) % 60);   assist_say(" min ");
                            assist_num(secs % 60);          assist_say(" sec"); }
        else if (secs >= 60) { assist_num(secs / 60);       assist_say(" min ");
                               assist_num(secs % 60);       assist_say(" sec"); }
        else                 { assist_num(secs);            assist_say(" seconds"); }
        assist_say(" - counted off the PIT at 100 Hz, no network.\n");
        return;
    }

    /* ─── what happened at boot: everything GRUB and init actually found ─── */
    case AM_BOOT: {
        const char *bl = mb_bootloader_name_x();
        uint32_t secs = (uint32_t)(pit_elapsed_ms() / 1000);
        assist_begin_output();
        assist_say("this boot, in order:\n");
        assist_say("  "); assist_say(bl ? bl : "the bootloader");
        assist_say(" loaded me at 1 MiB and jumped in 32-bit,\n");
        assist_say("  my asm stub built page tables and entered long mode,\n");
        assist_say("  memory map: "); assist_num(mb_mmap_entry_count_x());
        assist_say(" regions, "); assist_num(mb_total_available_mib_x());
        assist_say(" MiB usable,\n");
        assist_say("  framebuffer: "); assist_num(fb_width_x());
        assist_emit('x'); assist_num(fb_height_x());
        assist_say(" at "); assist_num((uint32_t)mb_fb_bpp_x());
        assist_say(" bpp,\n");
        assist_say("  heap "); assist_num((uint32_t)(heap_total() >> 10));
        assist_say(" KB up, "); assist_num((uint32_t)pmm_frames_total());
        assist_say(" page frames claimed,\n");
        assist_say("  disk: ");
        assist_say(ata_present() ? "found, files loaded from it.\n"
                                 : "none, so files are in RAM only.\n");
        assist_say("that was "); assist_num(secs); assist_say(" seconds ago.\n");
        return;
    }

    /* ─── date / time — the real wall clock, not uptime ─── */
    case AM_DATE: {
        struct rtc_time t;
        assist_begin_output();
        if (rtc_read(&t) == 0) {
            char c[9];
            rtc_format_time(&t, c);
            assist_say("it's "); assist_say(c);
            assist_say(" on ");  assist_say(rtc_month_name(t.month));
            assist_emit(' ');    assist_num((uint32_t)t.day);
            assist_say(", ");    assist_num((uint32_t)t.year);
            assist_say("\nstraight off the clock chip - I never asked a server.\n");
        } else {
            assist_say("my clock chip isn't answering - I only know uptime.\n");
        }
        return;
    }

    case AM_FILES_COUNT:
        assist_begin_output();
        assist_say("you have "); assist_num(fs_count());
        assist_say(" files, "); assist_num(fs_total_bytes());
        assist_say(" bytes total.\n");
        return;

    case AM_FILES_LIST:
        assist_begin_output();
        assist_say("your files:\n");
        /* Whole tree, by full path - a leaf name on its own would be a lie
         * now that /a/notes.txt and /b/notes.txt can both exist. */
        for (fs_node *n = fs_first(); n; n = fs_next(n)) {
            char path[FS_PATH_MAX + 1];
            if (fs_path(n, path, sizeof(path)) == 0) continue;
            assist_say("  "); assist_say(path);
            if (n->kind == FS_DIR) { assist_say("/\n"); continue; }
            assist_say("  ("); assist_num(n->size); assist_say(" B)\n");
        }
        assist_say("  = "); assist_num(fs_count()); assist_say(" files, ");
        assist_num(fs_total_bytes()); assist_say(" bytes.\n");
        return;

    /* AM_CLOSE never reaches here (try_intent handles it before any drawing —
     * there is no window left to draw into) and AM_NONE never gets sent. */
    case AM_CLOSE:
    case AM_NONE:
        return;
    }
}

/* The other half of the confirmation gate: the armed action is described, the
 * user answered, and this is where it happens or doesn't.
 *
 * Two properties worth stating out loud, because both were bugs elsewhere:
 *
 *   Disarmed FIRST, before anything can fail. One question gets exactly one
 *   answer — there is no path through here that leaves the action still armed
 *   for the NEXT thing the user types.
 *
 *   The target is looked up again, by name, right now. The file the question
 *   was about may have been unlinked or replaced from the shell in between,
 *   and acting on a remembered pointer would be acting on whatever moved into
 *   its place. */
static void assist_answer_pending(const char *p, int confirmed) {
    enum as_pend op = as_pending;
    struct am_ident id = as_pend_id;   /* what we told them they'd lose */
    char a[FS_NAME_MAX + 1], b[FS_NAME_MAX + 1], txt[sizeof(as_pend_text)];
    scopy(a, as_pend_a, sizeof(a));
    scopy(b, as_pend_b, sizeof(b));
    scopy(txt, as_pend_text, sizeof(txt));
    assist_disarm();

    assist_begin_output();
    if (!confirmed) {
        assist_say("cancelled - "); assist_say(a); assist_say(" is untouched.\n");
        assist_say("nothing was deleted and nothing was written.\n");
        /* An affirmative that named a DIFFERENT file is the case worth
         * spelling out: the user was correcting me, not agreeing with me, and
         * a bare "cancelled" would leave them thinking I had simply misheard
         * a yes. Name both files so it is obvious which question was on the
         * table and which one they answered. */
        char other[FS_NAME_MAX + 1];
        am_confirm_other(p, a, other, sizeof(other));
        if (other[0] && am_confirm_yes(p)) {
            assist_say("\nyou said yes but named "); assist_say(other);
            assist_say(", and the question was\nabout "); assist_say(a);
            assist_say(". I won't guess which one you meant,\nso I've touched neither. say what you want and I'll ask again.\n");
            return;
        }
        /* If they answered with a COMMAND rather than a yes or a no, say that
         * it did not run. It is deliberately not executed — a command typed
         * while a different question was on screen would be carried out in a
         * context the user was not looking at, which is its own surprise. One
         * retype is the cheaper end of that trade, but only if we admit the
         * command was swallowed instead of quietly dropping it. */
        if (p && p[0] && !am_word_any(p, "n|no|nope|nah|cancel|stop|wait")) {
            assist_say("\nI didn't run \""); assist_say(p);
            assist_say("\" - that was your answer to the\nquestion above. say it again and I will.\n");
        }
        return;
    }

    /* The answer is only good for the file the question DESCRIBED. Every gate
     * put a byte count on screen, so every gate has to prove that count is
     * still true before it acts on the strength of it. Hoisted above the
     * three branches precisely so it cannot be true of one and forgotten in
     * another. */
    struct am_ident now = ident_of(a);
    if (!am_ident_same(id, now)) {
        if (!now.valid) {
            assist_say("no file called "); assist_say(a);
            assist_say(" any more - it went away while I was\nasking, so I've done nothing.\n");
        } else if (id.size != now.size) {
            assist_say(a); assist_say(" changed while I was asking - it was ");
            assist_num((uint32_t)id.size); assist_say(" B, it's ");
            assist_num((uint32_t)now.size); assist_say(" B now.\n");
            assist_say("you agreed to the old one, so I've touched nothing.\n");
            assist_say("have a look at it and ask me again.\n");
        } else {
            /* Same byte count, different bytes. Printing "it was 9 B, it's
             * 9 B now" is true and reads like a contradiction, which makes a
             * correct refusal look like a bug — so say what actually changed.
             * This is the case the content fingerprint exists for; a size
             * check alone would have let the swap through. */
            assist_say(a); assist_say(" changed while I was asking - same size (");
            assist_num((uint32_t)now.size); assist_say(" B), different contents.\n");
            assist_say("something replaced it between my question and your\n");
            assist_say("answer, so I've touched nothing. have a look and ask again.\n");
        }
        return;
    }

    if (op == AS_PEND_WRITE) {
        int tl = 0; while (txt[tl]) tl++;
        if (fs_write(a, (const uint8_t *)txt, (uint32_t)tl) < 0) {
            assist_say("couldn't write "); assist_say(a); assist_emit('\n');
            return;
        }
        fs_sync();
        assist_touch_file(a);
        assist_say("wrote to "); assist_say(a); assist_say(", replacing what was there:\n  ");
        assist_say(txt); assist_emit('\n');
        return;
    }

    if (op == AS_PEND_DELETE) {
        fs_node *n = fs_find(a);
        if (!n || n->kind != FS_FILE) {
            assist_say("no file called "); assist_say(a);
            assist_say(" any more - nothing deleted.\n");
            return;
        }
        fs_unlink(a); fs_sync();
        /* Do NOT record a deleted file: "it" would then name something that no
         * longer exists, and the next "open it" would fail confusingly. */
        assist_forget_file();
        assist_say("deleted "); assist_say(a); assist_emit('\n');
        return;
    }

    /* AS_PEND_OVERWRITE: b -> a, where a already exists and loses its bytes. */
    fs_node *sn = fs_find(b);
    if (!sn || sn->kind != FS_FILE) {
        assist_say("no file called "); assist_say(b); assist_say(" any more - ");
        assist_say(a); assist_say(" is untouched.\n");
        return;
    }
    int wn = dup_file_bytes(sn, a);
    fs_sync();
    if (wn < 0) {
        assist_say("couldn't write "); assist_say(a); assist_emit('\n');
    } else {
        assist_touch_file(a);
        assist_say("copied "); assist_say(b); assist_say(" -> "); assist_say(a);
        assist_say(" ("); assist_num((uint32_t)wn); assist_say(" B, replaced)\n");
    }
}

/* Try to handle the prompt as a real, safe, LOCAL action — the whole thesis:
 * you talk to the OS and it DOES things, offline. Returns 1 if handled; 0
 * falls through to the GPT for open-ended text.
 *
 * Two passes, matching the two halves of include/assist_match.h. The question
 * pass is terminal. The action pass may DELIBERATELY fall through when it
 * can't find its argument: "write me a poem in the style of X" contains " in "
 * and must not become a file called "the". */
static int try_intent(const char *p) {
    enum am_intent w = am_classify(p);

    /* Handled before assist_report because there will be no window to draw
     * into afterwards, and cx/cy would be pointing at a dead rect. */
    if (w == AM_CLOSE) { wm_close(); return 1; }
    if (w != AM_NONE)  { assist_report(w, p); return 1; }

    /* ─── resolve "it" before anything looks for a filename ───
     *
     * The prompt is rewritten and everything downstream runs on the rewrite —
     * extractor, guards, confirmation — so a pronoun gets exactly the same
     * treatment a typed filename does, including having its resolution shown
     * on screen before a destructive verb touches anything.
     *
     * (The slot's age was already stepped at the top of this function, where
     * no early return can skip it.) */
    char rp[sizeof(as_prompt)];
    switch (am_resolve_ref(p, as_last_file, rp, sizeof(rp))) {
    case AM_REF_DONE:
        p = rp;                       /* act on the rewrite from here on */
        break;
    case AM_REF_UNSET: {
        /* Refuse, and never fall back to the literal word — "open it" must not
         * become a file called it.txt. */
        char w2[32]; am_ref_word(p, w2, sizeof(w2));
        assist_begin_output();
        assist_say("I don't know what \""); assist_say(w2);
        assist_say("\" refers to.\n\n");
        assist_say("I only remember the last file I worked on, and right now\n");
        assist_say("there isn't one. name the file and I'll keep track of it:\n");
        assist_say("  read notes.txt   then   delete it\n");
        return 1;
    }
    case AM_REF_NONE:
        break;
    }

    switch (am_action_of(p)) {

    /* rename / move FILE to NEWNAME — a real move on disk, not a copy left
     * behind. Refuses to clobber: an existing destination stops it. */
    case AM_ACT_RENAME: {
        int sl; const char *sep = find_to(p, &sl);
        char src[FS_NAME_MAX + 1];
        if (!sep) break;
        /* Same exposure as DELETE, milder shape: the source is unlinked, so
         * picking the wrong one loses the name the user's data was under.
         * word_after() is anchored to the verb rather than the end of the
         * sentence, so it never invented a target the way last_word did — but
         * it still hands back "the" for `rename the file notes.txt to x.txt`.
         * If the source side names exactly one file, that IS the source; two
         * is ambiguous and refused; none keeps the old verb-anchored guess,
         * which is what lets `rename notes to todo` still work. */
        char left[sizeof(as_prompt)]; int lk = 0;
        for (const char *q = p; q < sep && lk < (int)sizeof(left) - 1; q++)
            left[lk++] = *q;
        left[lk] = 0;
        enum am_named snf = am_named_file(left, src, sizeof(src));
        if (snf == AM_NAMED_MANY) {
            char other[FS_NAME_MAX + 1];
            am_file_tokens(left, 1, other, sizeof(other));
            assist_begin_output();
            assist_say("I won't rename anything - you named more than one file (");
            assist_say(src); assist_say(", "); assist_say(other);
            assist_say(")\nbefore the 'to', so I can't tell which one moves.\n");
            return 1;
        }
        if (snf == AM_NAMED_NONE &&
            !word_after(p, "rename", src, sizeof(src)) &&
            !word_after(p, "move",   src, sizeof(src))) break;
        char dst[64]; const char *fp = sep + sl; while (*fp == ' ') fp++;
        int k = 0; while (*fp && *fp != ' ' && k < 63) dst[k++] = *fp++;
        while (k > 0 && (dst[k-1]=='.'||dst[k-1]=='!'||dst[k-1]=='?'||dst[k-1]==',')) k--;
        dst[k] = 0;
        if (!dst[0]) break;
        fs_node *sn = resolve_file(src, sizeof(src));
        ensure_txt(dst, sizeof(dst));
        assist_begin_output();
        if (!sn || sn->kind != FS_FILE) {
            assist_say("no file called "); assist_say(src); assist_emit('\n');
        { const char *sg = assist_did_you_mean(src);
          if (sg) { assist_say("did you mean "); assist_say(sg); assist_say("?\n"); } }
        } else if (fs_find(dst) == sn) {
            assist_say(src); assist_say(" is already called that.\n");
        } else if (fs_find(dst)) {
            assist_say(dst); assist_say(" already exists - I won't overwrite it.\n");
        } else if (dup_file_bytes(sn, dst) < 0) {
            assist_say("couldn't write "); assist_say(dst); assist_say(" - nothing moved.\n");
        } else {
            uint32_t moved = sn->size;
            fs_unlink(src);          /* only after the copy landed */
            fs_sync();
            assist_touch_file(dst);
            assist_say("renamed "); assist_say(src); assist_say(" -> ");
            assist_say(dst); assist_say(" ("); assist_num(moved); assist_say(" B)\n");
        }
        return 1;
    }

    /* copy FILE to NEWNAME — a real duplicate on disk */
    case AM_ACT_COPY: {
        int sl; const char *sep = find_to(p, &sl);
        char src[64];
        if (!sep || (!word_after(p, "copy", src, sizeof(src)) &&
                     !word_after(p, "duplicate", src, sizeof(src)))) break;
        char dst[64]; const char *fp = sep + sl; while (*fp == ' ') fp++;
        int k = 0; while (*fp && *fp != ' ' && k < 63) dst[k++] = *fp++;
        while (k > 0 && (dst[k-1]=='.'||dst[k-1]=='!'||dst[k-1]=='?'||dst[k-1]==',')) k--;
        dst[k] = 0;
        fs_node *sn = resolve_file(src, sizeof(src));
        assist_begin_output();
        if (sn && sn->kind == FS_FILE && dst[0]) {
            ensure_txt(dst, sizeof(dst));
            /* A copy onto a name that already exists is a destroy: fs_write
             * replaces the destination's bytes outright and they are not
             * recoverable. RENAME has always refused to clobber; COPY did it
             * silently. It asks now, which is the same answer in a friendlier
             * shape — say yes and the copy lands. */
            fs_node *dn = fs_find(dst);
            if (dn && dn->kind != FS_FILE) {
                assist_say(dst); assist_say(" is a folder - I won't write over it.\n");
                return 1;
            }
            if (am_needs_confirm(AM_ACT_COPY, dn && dn->size > 0)) {
                as_pending = AS_PEND_OVERWRITE;
                as_pend_id = ident_of(dst);   /* the bytes about to be replaced */
                scopy(as_pend_a, dst, sizeof(as_pend_a));
                scopy(as_pend_b, src, sizeof(as_pend_b));
                assist_say(dst); assist_say(" already exists (");
                assist_num(dn->size); assist_say(" B) and copying over it\n");
                assist_say("replaces what's in it. that can't be undone.\n\n");
                assist_say("type y to replace it. anything else cancels.\n");
                return 1;
            }
            fs_create(dst, FS_FILE);
            int n = dup_file_bytes(sn, dst);
            fs_sync();
            if (n < 0) { assist_say("couldn't write "); assist_say(dst); assist_emit('\n'); }
            else {
                assist_touch_file(dst);
                assist_say("copied "); assist_say(src); assist_say(" -> ");
                assist_say(dst); assist_say(" ("); assist_num((uint32_t)n);
                assist_say(" B)\n");
            }
        } else {
            assist_say("copy needs: copy <file> to <newname>\n");
        }
        return 1;
    }

    /* append TEXT to FILE — grow an existing note */
    case AM_ACT_APPEND: {
        int sl; const char *sep = find_to(p, &sl);
        if (!sep) break;
        char file[64]; const char *fp = sep + sl; while (*fp == ' ') fp++;
        int fk = 0; while (*fp && *fp != ' ' && fk < 63) file[fk++] = *fp++;
        while (fk > 0 && (file[fk-1]=='.'||file[fk-1]=='!'||file[fk-1]=='?'||file[fk-1]==',')) fk--;
        file[fk] = 0;
        const char *tp = p; while (*tp && *tp != ' ') tp++;   /* skip the verb */
        while (*tp == ' ') tp++;
        char text[128]; int tk = 0;
        for (const char *q = tp; q < sep && tk < 127; q++) text[tk++] = *q;
        text[tk] = 0;
        if (!file[0] || !text[0]) break;
        ensure_txt(file, sizeof(file));
        int existed = (fs_find(file) != 0);
        if (!existed) fs_create(file, FS_FILE);
        if (existed) fs_append(file, (const uint8_t *)" ", 1);
        fs_append(file, (const uint8_t *)text, (uint32_t)tk);
        fs_sync();
        assist_touch_file(file);
        assist_begin_output();
        assist_say("appended to "); assist_say(file); assist_say(":\n  ");
        assist_say(text); assist_emit('\n');
        return 1;
    }

    /* write TEXT to FILE — gated so creative "write a poem in X" still hits GPT */
    case AM_ACT_WRITE: {
        int sl; const char *sep = find_to(p, &sl);
        if (!sep) break;
        const char *rhs = sep + sl;
        while (*rhs == ' ') rhs++;
        char file[64]; const char *fp = rhs;
        int fk = 0; while (*fp && *fp != ' ' && fk < 63) file[fk++] = *fp++;
        while (fk > 0 && (file[fk-1]=='.'||file[fk-1]=='!'||file[fk-1]=='?'||file[fk-1]==',')) fk--;
        file[fk] = 0;
        /* The gate that keeps "write a poem in the style of X" out of the
         * filesystem: the destination has to LOOK like a file. */
        int looks_like_file = has(p, "file") || name_has_ext(file) || (fs_find(file) != 0);
        const char *tp = p; while (*tp && *tp != ' ') tp++;   /* skip the verb */
        while (*tp == ' ') tp++;
        char text[128]; int tk = 0;
        for (const char *q = tp; q < sep && tk < 127; q++) text[tk++] = *q;
        text[tk] = 0;

        /* ── "set notes.txt to hello" — the operands the other way round ──
         *
         * English has two idioms and this extractor only knew one. "write Y
         * to X" puts the destination on the right; "set X to Y" puts it on
         * the LEFT, and that is the ordinary way to say assignment. Routing
         * already sent this here correctly — it is a WRITE — and it still
         * came back "I didn't understand that one" on a booted kernel,
         * because file was read as "hello" and failed the shape gate.
         *
         * intent_probe.c could not see this. It answers WHICH ACTION a
         * sentence is and stops; the failure is a layer past that, in the
         * extractor. It took typing the sentence into a running Astrion.
         *
         * Keyed on the VERB, not on which side looks file-shaped. Shape
         * alone cannot tell "set notes.txt to hello" from "write notes.txt
         * to the console" — the file is on the left in both — and guessing
         * wrong there replaces a file's contents with the wrong bytes. The
         * verb is unambiguous, so the verb decides. */
        if (!looks_like_file && am_word(p, "set")) {
            char lfile[64];
            if (am_file_tokens(text, 0, lfile, sizeof lfile) == 1 && lfile[0]) {
                scopy(file, lfile, sizeof(file));
                tk = 0;
                for (const char *q = rhs; *q && tk < 127; q++) text[tk++] = *q;
                while (tk > 0 && text[tk-1] == ' ') tk--;
                text[tk] = 0;
                looks_like_file = 1;
            }
        }
        if (!file[0] || !text[0] || !looks_like_file) break;
        ensure_txt(file, sizeof(file));
        fs_node *wn = fs_find(file);
        assist_begin_output();
        if (wn && wn->kind != FS_FILE) {
            assist_say(file); assist_say(" is a folder - I won't write over it.\n");
            return 1;
        }
        /* fs_write REPLACES: every byte already in the file goes. Writing a
         * file that doesn't exist yet destroys nothing and stays one step —
         * that is the demo's headline command and it must not slow down. */
        if (am_needs_confirm(AM_ACT_WRITE, wn && wn->size > 0)) {
            as_pending = AS_PEND_WRITE;
            as_pend_id = ident_of(file);  /* the bytes about to be replaced */
            scopy(as_pend_a, file, sizeof(as_pend_a));
            scopy(as_pend_text, text, sizeof(as_pend_text));
            assist_say(file); assist_say(" already exists and has ");
            assist_num(wn->size); assist_say(" B in it.\n");
            assist_say("writing replaces all of it - those bytes don't come back.\n\n");
            assist_say("type y to replace them. anything else cancels, and\n");
            assist_say(file); assist_say(" stays exactly as it is.\n");
            return 1;
        }
        fs_write(file, (const uint8_t *)text, (uint32_t)tk);
        fs_sync();
        assist_touch_file(file);
        assist_say("wrote to "); assist_say(file); assist_say(":\n  ");
        assist_say(text); assist_emit('\n');
        return 1;
    }
    /* make FILE (or a folder) */
    case AM_ACT_CREATE: {
        char name[64];
        if (!word_after(p, "called", name, sizeof(name)) &&
            !word_after(p, "named", name, sizeof(name)))
            last_word(p, name, sizeof(name));
        if (!name[0]) break;
        /* A folder is a real kind in this fs, so "make a folder called notes"
         * makes a DIRECTORY - and must not get ".txt" stapled to it. */
        int want_dir = am_word_any(p, "folder|folders|directory|mkdir");
        if (!want_dir) ensure_txt(name, sizeof(name));
        assist_begin_output();
        if (fs_find(name)) {
            assist_say(name); assist_say(" already exists.\n");
            return 1;
        }
        if (!fs_create(name, want_dir ? (uint32_t)FS_DIR : (uint32_t)FS_FILE)) {
            assist_say("couldn't make "); assist_say(name);
            assist_say(" - is the folder above it there?\n");
            return 1;
        }
        fs_sync();
        assist_touch_file(name);
        assist_say("made "); assist_say(name);
        if (want_dir) assist_say("/\nsay 'list my files' to see it.\n");
        else          assist_say("\nsay 'open the editor' to write in it.\n");
        return 1;
    }

    /* DELETE — the only branch here that destroys data, and now the only one
     * that asks first.
     *
     * The target comes from am_named_file(), NOT last_word(). last_word takes
     * whatever ends the sentence, so `delete edge3.txt later` deleted a file
     * called later.txt while edge3.txt sat there untouched — the user named a
     * file and a different one died. Nothing on this path may guess: no bare
     * word, no ".txt" stapled onto a noun (which is why this calls fs_find
     * directly rather than resolve_file), and no acting on one of two named
     * files while quietly leaving the other.
     *
     * And then, having found the exact file: ask. The word list in am_negated
     * has a ceiling — "the last thing I want is to delete edge4.txt" contains
     * no negation token to match on — so the guard that actually holds is the
     * one that makes the user press a key. */
    case AM_ACT_DELETE: {
        char name[FS_NAME_MAX + 1], other[FS_NAME_MAX + 1];
        enum am_named nf = am_named_file(p, name, sizeof(name));
        assist_begin_output();

        if (nf == AM_NAMED_NONE) {
            assist_say("I won't delete anything - you didn't name a file.\n\n");
            assist_say("I need the whole filename, extension and all:\n");
            assist_say("  delete notes.txt\n\n");
            assist_say("I won't guess which file you meant from a bare word.\n");
            assist_say("guessing is how the wrong file gets deleted.\n");
            return 1;
        }
        if (nf == AM_NAMED_MANY) {
            am_file_tokens(p, 1, other, sizeof(other));
            assist_say("I won't delete anything - you named more than one file (");
            assist_say(name); assist_say(", "); assist_say(other);
            assist_say(").\n\nI delete one at a time, so nothing here is half-done.\n");
            assist_say("say 'delete "); assist_say(name);
            assist_say("', then 'delete "); assist_say(other); assist_say("'.\n");
            return 1;
        }

        fs_node *n = fs_find(name);
        if (!n || n->kind != FS_FILE) {
            assist_say("no file called "); assist_say(name); assist_emit('\n');
            { const char *sg = assist_did_you_mean(name);
          if (sg) { assist_say("did you mean "); assist_say(sg); assist_say("?\n"); } }
            return 1;
        }
        as_pending = AS_PEND_DELETE;
        as_pend_id = ident_of(name);  /* the file about to be unlinked */
        scopy(as_pend_a, name, sizeof(as_pend_a));
        assist_say("delete "); assist_say(name); assist_say(" (");
        assist_num(n->size); assist_say(" B)?\n");
        assist_say("this cannot be undone - there is no trash to fish it out of.\n\n");
        assist_say("type y to confirm. anything else, including a bare Enter,\n");
        assist_say("cancels and leaves the file exactly where it is.\n");
        return 1;
    }

    case AM_ACT_READ: {
        char name[64]; last_word(p, name, sizeof(name));
        /* Read this BEFORE resolving. resolve_file() appends ".txt" to a bare
         * name in place, so asking "does it have a dot?" afterwards is always
         * yes — which made the fall-through below dead code and turned
         * "show me something nice" into "no file called nice.txt" instead of
         * the honest menu. The question is whether the USER named a file. */
        int named_a_file = has(name, ".");
        fs_node *n = resolve_file(name, sizeof(name));
        if (n && n->kind == FS_FILE) {
            assist_touch_file(name);
            assist_begin_output();
            assist_say("contents of "); assist_say(name); assist_say(":\n");
            for (uint32_t i = 0; i < n->size && i < 1024; i++) assist_emit((char)n->data[i]);
            assist_emit('\n');
            return 1;
        }
        /* No such file. This used to fall through on the theory that it was
         * "probably a chat request" — only ever true while there WAS a chat
         * model behind it to catch the fall. There isn't any more, and the
         * fall-through is how `read poem.txt` reached a poetry generator.
         * If they named something shaped like a file, say the file is missing;
         * anything else falls through to the honest menu. */
        if (named_a_file) {
            assist_begin_output();
            assist_say("no file called "); assist_say(name); assist_say(".\n");
        { const char *sg = assist_did_you_mean(name);
          if (sg) { assist_say("did you mean "); assist_say(sg); assist_say("?\n"); } }
            assist_say("say 'list my files' to see what's there.\n");
            return 1;
        }
        break;
    }

    /* open an APP, or - when no app is named - a FILE in the editor. Every
     * one of these hands the window over immediately; nothing may draw into
     * the Assistant's rect afterwards. */
    case AM_ACT_OPEN: {
        switch (am_open_target(p)) {
            case AM_OPEN_FILES:    wm_open_app(1);    return 1;
            case AM_OPEN_EDITOR:   wm_open_editor(0); return 1;
            case AM_OPEN_SNAKE:    wm_open_app(3);    return 1;
            case AM_OPEN_ASSIST:   wm_open_app(4);    return 1;
            case AM_OPEN_MONITOR:  wm_open_app(5);    return 1;
            case AM_OPEN_CALC:     wm_open_app(6);    return 1;
            case AM_OPEN_SETTINGS: wm_open_app(7);    return 1;
            case AM_OPEN_TERMINAL: wm_close();        return 1;
            case AM_OPEN_NONE:     break;
        }
        /* "open notes.txt" - no app by that name, so try it as a file. Same
         * before-resolve rule as READ: "start over" must reach the menu, not
         * be told there is no file called over.txt. */
        char name[64]; last_word(p, name, sizeof(name));
        int named_a_file = has(name, ".");
        fs_node *n = resolve_file(name, sizeof(name));
        if (n && n->kind == FS_FILE) { assist_touch_file(name); wm_open_editor(name); return 1; }
        if (named_a_file) {
            assist_begin_output();
            assist_say("no file or app called "); assist_say(name); assist_say(".\n");
        { const char *sg = assist_did_you_mean(name);
          if (sg) { assist_say("did you mean "); assist_say(sg); assist_say("?\n"); } }
            assist_say("say 'what apps do i have' for the list.\n");
            return 1;
        }
        break;
    }

    /* The action chain declined. If it declined something DESTRUCTIVE, say so
     * and say which guard did it — a blocked delete used to come back as the
     * same "I didn't understand that one" a typo gets, so the user could not
     * tell they had been refused on purpose, and the natural thing to do with
     * a parser miss is to type it again. */
    case AM_ACT_NONE: {
        char name[FS_NAME_MAX + 1];
        int one;
        switch (am_delete_refusal(p)) {
        case AM_REFUSE_NEGATED:
            one = (am_named_file(p, name, sizeof(name)) == AM_NAMED_ONE);
            assist_begin_output();
            assist_say("I won't delete ");
            assist_say(one ? name : "anything");
            assist_say(" - that reads like you're telling me NOT to.\n\n");
            if (one) {
                assist_say("if you do want it gone, say it on its own:\n  delete ");
                assist_say(name);
            } else {
                assist_say("if you did mean it, say just the verb and the\n");
                assist_say("filename:\n  delete notes.txt");
            }
            assist_say("\nand I'll ask you to confirm before it goes.\n");
            return 1;
        case AM_REFUSE_UNNAMED:
            assist_begin_output();
            assist_say("I won't delete anything - you didn't name a file.\n\n");
            assist_say("say the whole filename, extension and all:\n");
            assist_say("  delete notes.txt\n\n");
            assist_say("I won't work out which file you meant from a bare word.\n");
            assist_say("say 'list my files' if you want to see what's there.\n");
            return 1;
        case AM_REFUSE_NONE:
            break;
        }
        break;
    }
    }

    return 0;   /* -> GPT */
}


static void assist_run(void) {
    /* One decision, made in one place (include/assist_match.h) and asked the
     * same way by the key handler above. A pending question is modal and
     * consumes EVERY submission, the empty one included — that is what makes
     * a bare Enter cancel instead of leaving the action armed behind a
     * question the user thinks they dismissed. */
    switch (am_submit_action(as_prompt, assist_pending_target())) {
    case AM_SUBMIT_IGNORE:  return;
    case AM_SUBMIT_RUN:     assist_answer_pending(as_prompt, 1); return;
    case AM_SUBMIT_CANCEL:  assist_answer_pending(as_prompt, 0); return;
    case AM_SUBMIT_PROMPT:  break;
    }

    /* A prompt was submitted, so the slot is one prompt older.
     *
     * HERE, not inside try_intent, and the placement is the fix. It used to
     * sit after try_intent's classifier had already taken its early return,
     * so every question the classifier recognised aged the slot by nothing:
     * "uptime" twenty times left "it" pointing at a file from the top of the
     * session. The documented rule counts prompts that touch no FILE; what the
     * code counted was prompts that matched no INTENT, and machine questions
     * are precisely the topic drift the expiry exists for.
     *
     * This spot is the one place a prompt is recognised as a prompt, it has no
     * early return before it, and it is the same structural position the host
     * model ages its slot in — so the model and the kernel can be compared by
     * looking rather than by remembering. Touching a file resets it to zero. */
    if (as_last_file[0] && am_ref_expired(++as_last_age)) assist_forget_file();

    /* ─── what it has learned from you ───
     *
     * If this exact phrasing failed before and something worked right after it,
     * replay the phrasing that worked. Tried BEFORE try_intent so a lesson can
     * never lose to the built-in matcher — but learn_record only ever stores a
     * phrasing that genuinely failed, so nothing that already works can end up
     * in here to be shadowed.
     *
     * It says what it did. A machine that silently answers a different question
     * than the one you asked is unsettling even when it is right, and "learned
     * from you" is only a feature if you can see it happen. */
    /* THE BUILT-IN MEANING WINS, ALWAYS. This used to consult the lesson book
     * first, and the justification was a comment: learn_record only ever stores
     * a phrasing that genuinely failed, so nothing that already works can be in
     * there to be shadowed. That reasoning holds at RECORD time and says
     * nothing about LOOKUP time, and the gap between them is the whole bug —
     * the machine changes underneath it.
     *
     * rex's repro: "read thing" fails because thing.txt does not exist, so the
     * next working prompt teaches it. Then you CREATE thing.txt. Now "read
     * thing" is a real request with a real answer, and the Assistant confidently
     * showed a file listing instead, "(you taught me that this means...)" and
     * all. Same shape with "open gadget": the Editor simply never opened.
     *
     * So the order is the fix, not a stronger comment. Try what the prompt
     * actually means; only if the machine has no answer at all does a lesson
     * get a turn. A lesson whose failed side later starts working just stops
     * firing, which is exactly right. */
    if (try_intent(as_prompt)) {         /* did a real action, offline */
        /* The previous prompt failed and this one worked. That sequence is a
         * free lesson and Astrion used to throw it away: ask the same way
         * tomorrow, fail the same way, forever. Take it. */
        if (as_learn_pending[0]) {
            /* Announce only what was actually STORED. learn_record refuses
             * pairs that do not fit or teach nothing, and this printed
             * "(learned: ...)" regardless — so the Assistant claimed a lesson
             * that was never on disk, and the same prompt failed again a moment
             * later. Saying you remembered something and then not remembering
             * it is worse for trust than not offering to remember at all. */
            if (learn_record(as_learn_pending, as_prompt)) {
                assist_say("\n(learned: \"");
                assist_say(as_learn_pending);
                assist_say("\" means this too)\n");
            }
            as_learn_pending[0] = 0;
        }
        return;
    }

    /* Nothing built in matched. NOW a lesson may speak. */
    const char *taught = learn_lookup(as_prompt);
    if (taught && try_intent(taught)) {
        /* Said AFTER, not before: try_intent starts its answer with
         * assist_begin_output(), which clears the output buffer, so anything
         * announced first would be wiped before anyone saw it. */
        assist_say("\n(you taught me that this means \"");
        assist_say(taught);
        assist_say("\")\n");
        as_learn_pending[0] = 0;
        return;
    }

    /* The model is 212K parameters. It can produce English-shaped text; it
     * cannot answer a question. Routing every unmatched prompt into it is what
     * made the assistant look like it was hallucinating — it was being handed
     * the one job a model this size cannot do. So: run it only when someone
     * explicitly asks for invented text, and label what they're getting. */
    if (am_wants_generation(as_prompt)) {
        assist_begin_output();
        if (!model_rt_ready()) {
            /* No brain module arrived at boot - say so plainly instead of
             * inventing text. Every other Assistant answer is still live. */
            assist_say("no brain loaded - I booted without a model module,\n");
            assist_say("so there's no on-device model to generate text with.\n");
            assist_say("everything else (files, machine, settings) still works.\n");
            return;
        }
        /* The one path that runs the neural engine: tokenize the prompt, greedy-
         * decode through model.c, detokenize, stream it out - all offline. The
         * brain file says what it is: one with a chat template is a trained
         * Ember that answers as itself; one without is the tiny random test
         * brain, whose text is deliberately gibberish - the point there is real
         * tokens flowing through the in-kernel forward pass. Say which, so the
         * label is never wrong about what follows. */
        const struct model_config *mc = model_rt_config();
        int chat = mc->tpl_prefix[0] || mc->tpl_suffix[0];
        assist_say(chat ? "Ember, on-device, " : "on-device model, ");
        assist_num(mc->dim);      assist_say("-dim / ");
        assist_num(mc->n_layers); assist_say("-layer, no internet involved.\n");
        if (chat) {
            assist_say("the real transformer runs inside the kernel:\n\n");
        } else {
            assist_say("it runs the real transformer inside the kernel - this brain\n");
            assist_say("is random weights, so expect gibberish, not sense:\n\n");
        }
        model_rt_generate(as_prompt, 64, assist_emit);
        return;
    }

    /* Remember WHAT failed, so that if the next prompt works we can learn the
     * pair. This is the only place a phrasing enters the lesson book, which is
     * what guarantees the book never contains something that already worked. */
    {
        int k = 0;
        while (as_prompt[k] && k < (int)sizeof(as_learn_pending) - 1) {
            as_learn_pending[k] = as_prompt[k]; k++;
        }
        as_learn_pending[k] = 0;
    }

    /* Everything else: say so. An honest "I didn't get that" reads as a small
     * assistant that knows its limits; confident nonsense reads as a broken
     * one. Same information, and only one of them survives a demo. */
    assist_begin_output();
    assist_say("I didn't understand that one.\n\n");
    assist_say("If you say it another way and that works, I'll remember this\n");
    assist_say("wording meant the same thing.\n\n");
    assist_say("I'm not a chatbot - I run this machine. What I do:\n\n");
    assist_say("  machine: how much memory / how much disk space\n");
    assist_say("           what cpu / what's running / uptime\n");
    assist_say("           what version / screen resolution\n");
    assist_say("  files:   list my files / make notes.txt / read notes.txt\n");
    assist_say("           write hi to notes.txt / append bye to notes.txt\n");
    assist_say("           copy notes.txt to backup.txt\n");
    assist_say("           rename notes.txt to todo.txt / delete notes.txt\n");
    assist_say("  desktop: what apps do i have / open the editor\n");
    assist_say("           set the accent to teal\n\n");
    assist_say("say 'help' for the full list.\n");
}

static void assist_draw(void) {
    fb_rect_x(cx, cy, cw, ch, AC_TERM_BG);
    af_draw(cx, cy, "Astrion Assistant", settings_accent(), AF_SB16);
    /* The first two are word-for-word the ones the Terminal's first-boot text
     * tells you to try. They did not used to match: the Terminal sent you here
     * for "how much memory / list my files / what version" and this line then
     * offered five entirely different things, so following the instruction
     * landed you somewhere that had never heard of it. The third keeps one
     * example of the assistant DOING rather than answering, which is the part
     * people do not expect. */
    af_draw(cx, cy + 24, "offline - try:  how much memory  /  list my files  /  write hi to notes.txt  /  help",
            AC_MUTED, AF_REG13);
    assist_prompt_line();
    assist_render_output();      /* redraw the last answer from its buffer */
}

static void assist_key(char c) {
    if (c == 27) { wm_close(); return; }
    if (c == KEY_CTRL_V) {   /* paste the clipboard into the prompt */
        const char *p = clipboard_get();
        for (int k = 0; p[k] && as_plen < (int)sizeof(as_prompt) - 1; k++) {
            char ch = p[k];
            if (ch < 32 || ch > 126) continue;   /* prompt is one printable line */
            as_prompt[as_plen++] = ch; as_prompt[as_plen] = 0;
        }
        assist_prompt_line();
        return;
    }
    if (c == '\n') {
        /* THE BUG THIS REPLACED: `if (as_plen > 0)`. An empty submission was
         * discarded right here, so it never reached the pending-action check
         * and a bare Enter left an armed delete armed — behind a question the
         * user had every reason to believe they had just dismissed. A "yes"
         * typed later for any unrelated reason then destroyed the file.
         *
         * am_confirm_yes("") returning 0 did not help and could not: the
         * string never got that far. So the emptiness test lives in
         * am_submit_action() now, BELOW the pending test, where an empty line
         * is a real answer rather than a non-event. */
        enum am_submit s = am_submit_action(as_prompt, assist_pending_target());
        if (s == AM_SUBMIT_IGNORE) return;
        assist_run();
        /* Two separate questions, and conflating them was the bug. Whether the
         * line is cleared depends on whether it was CONSUMED; whether we
         * repaint depends on who has focus now. The clear used to live inside
         * the focus test, so "open the calculator" left its text in the buffer
         * for the next bare Enter to re-run. */
        struct window *f = focused();
        int kept = (f && f->app == APP_ASSIST);
        if (am_submit_consumes(s, kept)) { as_plen = 0; as_prompt[0] = 0; }
        if (kept) { set_content_rect(f); assist_prompt_line(); }
        return;
    }
    if (c == '\b') {
        if (as_plen > 0) { as_plen--; as_prompt[as_plen] = 0; assist_prompt_line(); }
        return;
    }
    if (c >= 32 && c <= 126 && as_plen < (int)sizeof(as_prompt) - 1) {
        as_prompt[as_plen++] = c; as_prompt[as_plen] = 0;
        assist_prompt_line();
    }
}

/* ─── System Monitor ───
 *
 * The GUI form of what the Assistant already answers in prose: the real
 * scheduler table, the real heap, real uptime. Every number is read live
 * from the kernel at paint time — nothing here is cached or simulated.
 *
 * LIVE UPDATE, AND WHY IT IS SHAPED LIKE THIS:
 *
 * 1. It repaints from wm_tick(), i.e. task 0's main loop — NOT from a
 *    spawned task. A background task would be preempted into the middle
 *    of another window's draw and interleave two apps' pixels. Every
 *    other wm draw already happens on task 0; the monitor joins that
 *    single thread rather than opening a second one. The clock task gets
 *    away with being a task only because the top bar (y < 44) is a region
 *    wm_move() can never let a window reach (it clamps to WM_TOP = 66).
 *
 * 2. It repaints ONLY when no window above it in z-order overlaps the
 *    rect it is about to touch. This is forced, not lazy: `savebuf` holds
 *    what was under a window when it was painted, so if we redrew our
 *    numbers while covered we would (a) paint straight over the window on
 *    top of us, and (b) leave that window's savebuf holding stale digits
 *    to smear back on its next drag. Covered => hold the last frame; the
 *    next raise repaints it through repaint_all() anyway.
 *
 * 3. Only the volatile bands (header / heap numbers / rows) clear+redraw.
 *    The rules, labels and column header are painted once per full paint.
 *    Fixed-width mono fields mean a shrinking number can't leave a digit
 *    behind without the whole rect flashing.
 */
#define MON_REFRESH_MS 500u
#define MON_BAR_H      10u
#define MON_RH         (GH + 5)   /* row pitch — same rhythm as the Files rows */

/* Mono column grid. AF_MONO advances exactly GW px for every glyph, so a
 * column is just a multiple of GW and the digits line up for free. */
#define MON_C_TID     0u
#define MON_W_TID     2
#define MON_C_NAME    5u          /* NAME field is 15 wide — TASK_NAME_MAX */
#define MON_C_STATE   22u
#define MON_C_SWEND   42u         /* right edge of the switches field */
#define MON_W_SW      11

/* MON_C_SWEND is not just the table's last column, it is the window's right
 * edge: the window is sized to it (size_for), so the header, the heap gauge,
 * both rules, the table and the footer all start at cx and end at cx+cw.
 * One left edge, one right edge, nothing stranded. */
#define MON_COLS      MON_C_SWEND
/* The table's row budget is set at open from the tasks actually present
 * (mon_open_rows), not a constant — so the window fits the machine you have
 * instead of a guessed worst case. These bound it: never shorter than a
 * readable table, never so tall it reaches the dock on a modest screen. */
#define MON_ROWS_MIN  3u
#define MON_ROWS_MAX  10u

/* Vertical layout, as offsets from the top of the content rect. Text sits 8px
 * off a rule — the rhythm files_draw already set — and every y below is
 * derived from these, so the block moves as one if a number changes. */
/* The heap row: three [label][value][unit] groups on one baseline. The value
 * is the data (mono, coloured); the label and the unit are REG13 so the word
 * "used" stops shouting as loud as the number it names. */
#define MON_C_G1      0u          /* group anchors, in mono cells         */
#define MON_C_G2      14u
#define MON_C_G3      28u
#define MON_C_MEMVAL  3u          /* value field, offset within a group   */
#define MON_W_MEM     6           /* six digits of KB = 999 MB of heap    */
#define MON_C_MEMUNIT 9u          /* "KB", offset within a group          */

#define MON_HDR_DY    0u          /* uptime · task count                  */
#define MON_RULE1_DY  24u
#define MON_MEM_DY    32u         /* "Kernel heap"                        */
#define MON_BAR_DY    54u         /* the gauge                            */
#define MON_VAL_DY    70u         /* used / free / peak                   */
#define MON_RULE2_DY  112u
#define MON_COL_DY    120u        /* TID NAME STATE SWITCHES              */
#define MON_ROW0_DY   142u        /* first task row                       */

static uint64_t mon_last_ms;

/* u64 -> decimal. buf needs 21 bytes. Returns the length. */
static int u64_str(uint64_t v, char *buf) {
    char t[24]; int n = 0;
    if (!v) { buf[0] = '0'; buf[1] = 0; return 1; }
    while (v) { t[n++] = (char)('0' + (int)(v % 10)); v /= 10; }
    for (int i = 0; i < n; i++) buf[i] = t[n - 1 - i];
    buf[n] = 0;
    return n;
}
static int str_app(char *d, int at, int cap, const char *s) {
    while (*s && at < cap - 1) d[at++] = *s++;
    d[at] = 0; return at;
}
static int num_app(char *d, int at, int cap, uint64_t v) {
    char b[24]; u64_str(v, b); return str_app(d, at, cap, b);
}

/* Do rects A and B share a pixel? Written in difference form so no
 * coordinate is ever added — nothing can wrap past 2^32. */
static int rects_overlap(uint32_t ax, uint32_t ay, uint32_t aw, uint32_t ah,
                         uint32_t bx, uint32_t by, uint32_t bw, uint32_t bh) {
    if (!aw || !ah || !bw || !bh) return 0;
    if (ax >= bx) { if (ax - bx >= bw) return 0; } else { if (bx - ax >= aw) return 0; }
    if (ay >= by) { if (ay - by >= bh) return 0; } else { if (by - ay >= ah) return 0; }
    return 1;
}

/* Row geometry, derived from the content rect rather than guessed, so the
 * layout follows if the window or the face ever changes size. */
static uint32_t mon_mem_y(void)  { return cy + MON_MEM_DY; }
static uint32_t mon_bar_y(void)  { return cy + MON_BAR_DY; }
static uint32_t mon_val_y(void)  { return cy + MON_VAL_DY; }
static uint32_t mon_rule_y(void) { return cy + MON_RULE2_DY; }
static uint32_t mon_col_y(void)  { return cy + MON_COL_DY; }
static uint32_t mon_row0_y(void) { return cy + MON_ROW0_DY; }
static uint32_t mon_hint_y(void) { return cy + ch - (uint32_t)af_line_height(AF_REG13); }
static uint32_t mon_foot_y(void) { return mon_hint_y() - 8; }

/* Height the content rect needs for the chrome plus n task rows. size_for()
 * asks for mon_open_rows(); mon_fits() checks we still have room for one. */
static uint32_t mon_ch_for(uint32_t rows) {
    return MON_ROW0_DY + rows * MON_RH + 8 + (uint32_t)af_line_height(AF_REG13);
}

/* The content rect has to be big enough for the layout to mean anything.
 * Everything below subtracts from ch/cw, so this is the wrap guard too. */
static int mon_fits(void) { return cw >= MON_COLS * GW && ch >= mon_ch_for(1); }

/* Draw a REG13 label sharing a BASELINE with AF_MONO text drawn at y. af_draw
 * takes the TOP of the line box and the two faces have different ascents, so
 * the smaller face has to drop by the difference or it floats above the digits
 * it belongs to. Labels are the small face on purpose: the number is the data
 * and the word is only there to say which number it is. */
static void mon_label(uint32_t x, uint32_t y, const char *s) {
    af_draw(x, y + (uint32_t)(af_ascent(AF_MONO) - af_ascent(AF_REG13)),
            s, AC_MUTED, AF_REG13);
}

/* Right-align v in a cols-wide mono field, clearing the field first so a
 * number that shrinks can't leave its old leading digits on screen. */
static void mon_num_field(uint32_t x, uint32_t y, int cols, uint64_t v, uint32_t color) {
    char b[24];
    if (cols <= 0) return;
    if (cols > 20) cols = 20;               /* b[] bound: a u64 is <= 20 digits */
    int n = u64_str(v, b);
    fb_rect_x(x, y, (uint32_t)cols * GW, GH, AC_TERM_BG);
    if (n > cols) { n = cols; b[n] = 0; }   /* leading digits beat a blown field */
    af_draw(x + (uint32_t)(cols - n) * GW, y, b, color, AF_MONO);
}

static int mon_task_count(void) {
    struct task_info ti; int n = 0;
    for (int i = 0; i < TASK_MAX; i++) if (task_get_info(i, &ti)) n++;
    return n;
}

/* Header: uptime on the left, task count on the right, spanning the content
 * rect so the rule under it frames something at both ends.
 *
 * No wall clock. It was here, and it was the same string the top bar shows
 * 130px above — read together the two even disagreed by a second, because
 * they refresh on different phases, which reads as a bug and isn't one. The
 * top bar owns the clock. This header says the two things only the Monitor
 * knows: how long the machine has been up, and how many tasks are in the
 * table below. The uptime is also the liveness tell — if it is ticking, the
 * numbers under it are this second's.
 *
 * Variable width, so the whole band clears — it is a line, not a table. */
static void mon_draw_header(void) {
    char s[64]; int k = 0;
    uint32_t secs = (uint32_t)(pit_elapsed_ms() / 1000);
    k = str_app(s, k, sizeof(s), "up ");
    if (secs >= 3600) { k = num_app(s, k, sizeof(s), secs / 3600); k = str_app(s, k, sizeof(s), "h "); }
    if (secs >= 60)   { k = num_app(s, k, sizeof(s), (secs / 60) % 60); k = str_app(s, k, sizeof(s), "m "); }
    k = num_app(s, k, sizeof(s), secs % 60); k = str_app(s, k, sizeof(s), "s");

    int n = mon_task_count();
    char r[24]; int j = num_app(r, 0, sizeof(r), (uint64_t)n);
    j = str_app(r, j, sizeof(r), (n == 1) ? " task" : " tasks");

    uint32_t hy = cy + MON_HDR_DY;
    fb_rect_x(cx, hy, cw, (uint32_t)af_line_height(AF_REG13), AC_TERM_BG);
    af_draw(cx, hy, s, AC_MUTED, AF_REG13);
    uint32_t rw = af_text_width(r, AF_REG13);
    if (cw > rw) af_draw(cx + cw - rw, hy, r, AC_MUTED, AF_REG13);
}

/* Heap: a bar plus the three numbers that matter. The bar is the only
 * thing here that is a picture rather than a digit — used fills from the
 * left, and a 1px teal tick marks the high-water mark, so you can see how
 * close this boot has ever come to the ceiling. It spans the whole content
 * rect, which only reads as a gauge (and not as a third rule) because the
 * table under it now reaches the same right edge. */
static void mon_draw_mem(void) {
    uint64_t tot = heap_total(), used = heap_used(), pk = heap_peak();
    uint32_t by = mon_bar_y(), vy = mon_val_y();

    fb_rect_x(cx, by, cw, MON_BAR_H, AC_PANEL);            /* trough */
    if (tot) {
        /* cw <= screen width and used <= tot < 2^32, so the u64 product
         * cannot overflow; the divide keeps it inside the bar. */
        uint64_t fw = (uint64_t)cw * used / tot;
        if (fw > (uint64_t)cw) fw = cw;
        fb_rect_x(cx, by, (uint32_t)fw, MON_BAR_H, settings_accent());
        uint64_t px = (uint64_t)cw * pk / tot;
        if (px >= (uint64_t)cw) px = cw - 1;      /* cw >= MON_COLS*GW, so no wrap */
        fb_rect_x(cx + (uint32_t)px, by, 1, MON_BAR_H, AC_TEAL);
    }
    /* KB, not bytes: the heap moves in KB and six digits of bytes is noise. */
    mon_num_field(cx + (MON_C_G1 + MON_C_MEMVAL) * GW, vy, MON_W_MEM, used >> 10, AC_WHITE);
    mon_num_field(cx + (MON_C_G2 + MON_C_MEMVAL) * GW, vy, MON_W_MEM, heap_free() >> 10, AC_MUTED);
    mon_num_field(cx + (MON_C_G3 + MON_C_MEMVAL) * GW, vy, MON_W_MEM, pk >> 10, AC_TEAL);
}

/* The scheduler table, straight from task_get_info. */
static void mon_draw_rows(void) {
    uint32_t top = mon_row0_y(), foot = mon_foot_y();
    if (foot <= top) return;
    fb_rect_x(cx, top, cw, foot - top, AC_TERM_BG);

    int cap = (int)((foot - top) / MON_RH);
    int total = mon_task_count();
    int limit = (total > cap) ? cap - 1 : cap;   /* keep a row for "+N more" */
    if (limit < 0) limit = 0;

    int cur = task_current_tid(), shown = 0;
    struct task_info ti;
    for (int i = 0; i < TASK_MAX && shown < limit; i++) {
        if (!task_get_info(i, &ti)) continue;
        uint32_t ry = top + (uint32_t)shown * MON_RH;
        uint32_t ty = ry + (MON_RH - GH) / 2;

        mon_num_field(cx + MON_C_TID * GW, ty, MON_W_TID, (uint64_t)ti.tid, AC_MUTED);
        /* The task we are actually executing on is the only white thing —
         * same rule the Files breadcrumb uses for the folder you're in. */
        af_draw(cx + MON_C_NAME * GW, ty, ti.name,
                (ti.tid == cur) ? AC_WHITE : AC_MUTED, AF_MONO);
        af_draw(cx + MON_C_STATE * GW, ty, task_state_name(ti.state),
                (ti.state == TASK_RUNNING) ? AC_GREEN : AC_MUTED, AF_MONO);
        /* Switches is the column with life in it: state is nearly constant
         * (whoever asks is by definition the one running), but this climbs. */
        mon_num_field(cx + (MON_C_SWEND - MON_W_SW) * GW, ty, MON_W_SW,
                      ti.switches, AC_TEAL);
        shown++;
    }
    if (total > shown) {
        char s[32]; int k = str_app(s, 0, sizeof(s), "+");
        k = num_app(s, k, sizeof(s), (uint64_t)(total - shown));
        k = str_app(s, k, sizeof(s), " more");
        af_draw(cx + MON_C_NAME * GW, top + (uint32_t)shown * MON_RH, s,
                AC_MUTED, AF_MONO);
    }
}

/* Painted once per full paint: rules, labels, column header, footer. */
static void mon_draw_chrome(void) {
    fb_rect_x(cx, cy + MON_RULE1_DY, cw, 1, AC_BORDER);
    af_draw(cx, mon_mem_y(), "Kernel heap", AC_MUTED, AF_REG13);

    uint32_t vy = mon_val_y();
    mon_label(cx + MON_C_G1 * GW, vy, "used");
    mon_label(cx + MON_C_G2 * GW, vy, "free");
    mon_label(cx + MON_C_G3 * GW, vy, "peak");
    mon_label(cx + (MON_C_G1 + MON_C_MEMUNIT) * GW + 4, vy, "KB");
    mon_label(cx + (MON_C_G2 + MON_C_MEMUNIT) * GW + 4, vy, "KB");
    mon_label(cx + (MON_C_G3 + MON_C_MEMUNIT) * GW + 4, vy, "KB");

    fb_rect_x(cx, mon_rule_y(), cw, 1, AC_BORDER);

    uint32_t hy = mon_col_y();
    af_draw(cx + MON_C_TID * GW,   hy, "TID",   AC_MUTED, AF_REG13);
    af_draw(cx + MON_C_NAME * GW,  hy, "NAME",  AC_MUTED, AF_REG13);
    af_draw(cx + MON_C_STATE * GW, hy, "STATE", AC_MUTED, AF_REG13);
    /* Right-aligned to the same edge as the digits below it. */
    uint32_t shw = af_text_width("SWITCHES", AF_REG13);
    if (MON_C_SWEND * GW > shw)
        af_draw(cx + MON_C_SWEND * GW - shw, hy, "SWITCHES", AC_MUTED, AF_REG13);

    /* Same footer rule as Files: content framed top and bottom by one line,
     * and the footer says KEYS — that is the whole job of this row, here and
     * in Files. It used to also carry "live - updates while visible", which
     * was a promise immediately taking itself back. Dropped: the ticking
     * uptime in the header is the liveness proof, a covered window showing
     * its last frame is simply what a covered window is, and raising it
     * repaints it — so there is no moment where the user is shown a stale
     * number and told it is fresh. (A "stale" badge is also unbuildable:
     * painting one is exactly the thing a covered window cannot do.) */
    const char *hint = "Esc closes";
    fb_rect_x(cx, mon_foot_y(), cw, 1, AC_BORDER);
    uint32_t hw = af_text_width(hint, AF_REG13);
    if (cw > hw) af_draw(cx + cw - hw, mon_hint_y(), hint, AC_MUTED, AF_REG13);
}

/* Just the numbers — what a tick redraws. */
static void mon_draw_live(void) {
    mon_draw_header();
    mon_draw_mem();
    mon_draw_rows();
}

static void mon_draw(void) {
    fb_rect_x(cx, cy, cw, ch, AC_TERM_BG);
    if (!mon_fits()) {                      /* too small to say anything true */
        af_draw(cx, cy, "window too small", AC_MUTED, AF_MONO);
        return;
    }
    mon_draw_chrome();
    mon_draw_live();
}

static void mon_key(char c) {
    if (c == 27) { wm_close(); return; }    /* read-only: ESC is the only key */
}

/* May the monitor paint its own content rect right now without touching a
 * window above it? See the header comment — this is the whole live-update
 * contract in one function. */
/* Can slot s repaint part of its own content right now without painting over
 * somebody? True when no window above it in the z-order overlaps its content
 * rect. Written for the Monitor's live numbers; the Calculator's press light
 * uses it too. */
static int win_can_live_paint(int s) {
    if (s < 0 || !wins[s].open) return 0;
    struct window *w = &wins[s];

    int zi = -1;
    for (int i = 0; i < zn; i++) if (zord[i] == s) { zi = i; break; }
    if (zi < 0) return 0;

    /* The rect we are about to touch = our content rect (set_content_rect). */
    uint32_t rx = w->x + PAD, ry = w->y + TITLE_H + 10;
    uint32_t rw = w->w - 2 * PAD, rh = w->h - TITLE_H - 10 - PAD;
    for (int i = zi + 1; i < zn; i++) {
        struct window *o = &wins[zord[i]];
        /* o->sw/sh include the drop shadow, so this errs toward "covered". */
        if (rects_overlap(rx, ry, rw, rh, o->x, o->y, o->sw, o->sh)) return 0;
    }
    return 1;
}

static int mon_can_live_paint(void) { return win_can_live_paint(slot_of(APP_MON)); }

/* Called from wm_tick — task 0, same thread as every other wm draw. */
static void mon_tick(void) {
    int s = slot_of(APP_MON);
    if (s < 0 || !wins[s].open) return;
    uint64_t now = pit_elapsed_ms();
    if (now - mon_last_ms < MON_REFRESH_MS) return;
    /* Note we do NOT stamp mon_last_ms when covered: the first tick after
     * the window is uncovered should refresh it immediately, not wait. */
    if (!mon_can_live_paint()) return;
    mon_last_ms = now;

    set_content_rect(&wins[s]);
    if (!mon_fits()) return;
    mouse_lift();               /* don't bake the cursor into what we redraw */
    mon_draw_live();
}

/* ─── Calculator ───
 *
 * The window and the pixels only; the arithmetic and the state machine live in
 * calc.c, which has no idea a screen exists. Two reasons that split is worth a
 * second file: the maths is the part that has to be exactly right and it is
 * easier to reason about on its own, and this file is already long enough.
 *
 * BOTH keyboard and mouse, through ONE path. A click resolves to a button id
 * and so does a keystroke (calc_key_to_btn), and both then call calc_press().
 * There is no second implementation for the pointer to drift away from — the 7
 * key and the 7 button are the same line of code.
 *
 * There is no hover state. Every button changes the display the instant it is
 * pressed, so the feedback a hover would promise is already there in the thing
 * the button is for; adding hover would mean lifting the cursor and repainting
 * on every mouse move across the window, which is real work for a hint the
 * result already gives.
 */
#define CALC_W       340u
#define CALC_H       440u
#define CALC_GAP     8u
#define CALC_DISP_H  84u    /* the display panel: expression line + big number */
#define CALC_COLS    4u
#define CALC_ROWS    5u
/* Every control in this OS is a rounded object -- the windows, the dock tiles,
 * the power dialog's buttons -- so the keys are too. Same radius as the power
 * dialog's buttons, which these borrowed their tiers from. */
#define CALC_KEY_R   8u
/* How long a pressed key stays lit. One frame of the eye, not of the clock:
 * long enough to register as "that one", short enough never to lag a fast
 * typist -- the next key's press simply moves the light. */
#define CALC_PRESS_MS 90u

static uint32_t set_blend(uint32_t a, uint32_t b, int num, int den);   /* Settings, below */

/* The key most recently pressed, lit until calc_tick() puts it back. Both the
 * keyboard and the mouse land here through calc_press_btn(), so a typed 7 and
 * a clicked 7 light the same key. */
static int      calc_lit = -1;
static uint64_t calc_lit_ms;

/* Button tiers, borrowed wholesale from the power dialog so the two speak the
 * same language: one accent primary, an outlined alternative, a quiet ghost.
 * Exactly one button here is the accent — desktop.h asks for it to stay
 * scarce, and on a calculator "=" is unarguably the one. */
enum { KB_NUM = 0, KB_FN, KB_OP, KB_EQ };

/* Labels are the characters you would TYPE. No ÷ or ×: the font atlas is ASCII
 * 32..126 (af_font.h) so they aren't available, but more to the point a button
 * that reads "/" and a key that is "/" need no translation between them. */
static const struct calc_key {
    const char *label; short btn;
    unsigned char col, row, span, kind;
} calc_keys[] = {
    { "AC",  CB_CLEAR, 0, 0, 1, KB_FN  },
    { "DEL", CB_BACK,  1, 0, 1, KB_FN  },
    { "+/-", CB_SIGN,  2, 0, 1, KB_FN  },
    { "/",   CB_DIV,   3, 0, 1, KB_OP  },
    { "7",   CB_7,     0, 1, 1, KB_NUM },
    { "8",   CB_8,     1, 1, 1, KB_NUM },
    { "9",   CB_9,     2, 1, 1, KB_NUM },
    { "*",   CB_MUL,   3, 1, 1, KB_OP  },
    { "4",   CB_4,     0, 2, 1, KB_NUM },
    { "5",   CB_5,     1, 2, 1, KB_NUM },
    { "6",   CB_6,     2, 2, 1, KB_NUM },
    { "-",   CB_SUB,   3, 2, 1, KB_OP  },
    { "1",   CB_1,     0, 3, 1, KB_NUM },
    { "2",   CB_2,     1, 3, 1, KB_NUM },
    { "3",   CB_3,     2, 3, 1, KB_NUM },
    { "+",   CB_ADD,   3, 3, 1, KB_OP  },
    { "0",   CB_0,     0, 4, 2, KB_NUM },   /* double width, as a 0 key is */
    { ".",   CB_DOT,   2, 4, 1, KB_NUM },
    { "=",   CB_EQ,    3, 4, 1, KB_EQ  },
};
#define CALC_NKEYS ((int)(sizeof(calc_keys) / sizeof(calc_keys[0])))

/* The pad's origin and cell size, derived from the content rect so the buttons
 * follow the window instead of a table of literals. Returns 0 when the rect is
 * too small for a usable pad — and because everything below subtracts from
 * cw/ch, that check is the wrap guard as well as the layout guard. */
static int calc_grid(uint32_t *gx, uint32_t *gy, uint32_t *bw, uint32_t *bh) {
    uint32_t lh   = (uint32_t)af_line_height(AF_REG13);
    uint32_t top  = CALC_DISP_H + 12;      /* display + air under it      */
    uint32_t bot  = lh + 16;               /* footer rule + the hint line */
    uint32_t need = top + bot + CALC_ROWS * 18;
    if (ch < need) return 0;
    if (cw < CALC_COLS * 28 + (CALC_COLS - 1) * CALC_GAP) return 0;
    uint32_t gh = ch - top - bot;
    *gx = cx;
    *gy = cy + top;
    *bw = (cw - (CALC_COLS - 1) * CALC_GAP) / CALC_COLS;
    *bh = (gh - (CALC_ROWS - 1) * CALC_GAP) / CALC_ROWS;
    return 1;
}

/* One button's rect. Shared by the drawing and the hit-test, the same discipline
 * desktop_dock_hit() keeps with draw_dock() — two copies of a layout is two
 * layouts, and they always eventually disagree. */
static void calc_key_rect(int i, uint32_t gx, uint32_t gy, uint32_t bw, uint32_t bh,
                          uint32_t *rx, uint32_t *ry, uint32_t *rw, uint32_t *rh) {
    const struct calc_key *k = &calc_keys[i];
    *rx = gx + (uint32_t)k->col * (bw + CALC_GAP);
    *ry = gy + (uint32_t)k->row * (bh + CALC_GAP);
    *rw = bw * (uint32_t)k->span + CALC_GAP * (uint32_t)(k->span - 1);
    *rh = bh;
}

static void calc_draw_key(int i, uint32_t gx, uint32_t gy, uint32_t bw, uint32_t bh) {
    uint32_t rx, ry, rw, rh;
    calc_key_rect(i, gx, gy, bw, bh, &rx, &ry, &rw, &rh);
    uint32_t fill, ink;
    int outline = 0;
    switch (calc_keys[i].kind) {
        case KB_OP: fill = AC_TERM_BG;        ink = AC_TEAL;  outline = 1; break;
        case KB_FN: fill = AC_PANEL;          ink = AC_MUTED; break;
        case KB_EQ: fill = settings_accent(); ink = AC_WHITE; break;
        default:    fill = AC_PANEL;          ink = AC_WHITE; break;
    }
    /* The pressed key lifts a step toward white for one beat. The display
     * already answers every press; this is the key itself saying "me". */
    if (i == calc_lit) {
        fill = set_blend(fill, AC_WHITE, 1, 5);
        if (outline) { outline = 0; ink = AC_WHITE; }
    }
    /* Clear the rect first: the rounded fill blends its edge pixels onto
     * whatever is there, and a key repainted in place would otherwise stack
     * its rim on the last one's rim and slowly grow a hard corner. */
    fb_rect_x(rx, ry, rw, rh, AC_TERM_BG);
    ac_fill_round(rx, ry, rw, rh, CALC_KEY_R, fill);
    if (outline) ac_stroke_round(rx, ry, rw, rh, CALC_KEY_R, AC_BORDER);
    af_draw_center(rx + rw / 2, ry + rh / 2 - (uint32_t)af_line_height(AF_SB16) / 2,
                   calc_keys[i].label, ink, AF_SB16);
}

/* The display: what you are building on top, what it currently equals below.
 * Both right-aligned, the way a calculator has always read.
 *
 * The number takes the biggest face that fits and steps down rather than
 * overflowing the panel — a long answer stays inside its box instead of running
 * out over the buttons. */
static void calc_draw_display(void) {
    /* Same radius as the keys under it, so the window is one object. */
    ac_fill_round(cx, cy, cw, CALC_DISP_H, CALC_KEY_R, AC_PANEL);

    uint32_t pad   = 12;
    uint32_t avail = (cw > 2 * pad) ? cw - 2 * pad : 0;
    char buf[96];

    calc_expr(buf, (int)sizeof(buf));
    if (buf[0]) {
        uint32_t tw = af_text_width(buf, AF_REG13);
        /* Too long to right-align without falling off the left edge? Then pin it
         * left and let the tail sit under the number — the head of a long
         * expression is the part that has scrolled out of reach anyway. */
        af_draw((tw <= avail) ? (cx + cw - pad - tw) : (cx + pad), cy + 10,
                buf, AC_MUTED, AF_REG13);
    }

    calc_value(buf, (int)sizeof(buf));
    int      err  = calc_is_error();
    uint32_t ink  = err ? AC_RED : AC_WHITE;
    int      face = err ? AF_SB16 : AF_SB30;
    uint32_t tw   = af_text_width(buf, face);
    if (tw > avail) { face = AF_SB16; tw = af_text_width(buf, face); }
    if (tw > avail) { face = AF_MONO; tw = af_text_width(buf, face); }
    uint32_t lh = (uint32_t)af_line_height(face);
    uint32_t ty = (CALC_DISP_H > lh + 10) ? (cy + CALC_DISP_H - 10 - lh) : cy;
    af_draw((tw <= avail) ? (cx + cw - pad - tw) : (cx + pad), ty, buf, ink, face);
}

static void calc_draw(void) {
    fb_rect_x(cx, cy, cw, ch, AC_TERM_BG);
    uint32_t gx, gy, bw, bh;
    if (!calc_grid(&gx, &gy, &bw, &bh)) {
        af_draw(cx, cy, "window too small", AC_MUTED, AF_MONO);
        return;
    }
    calc_draw_display();
    for (int i = 0; i < CALC_NKEYS; i++) calc_draw_key(i, gx, gy, bw, bh);

    /* Same footer convention as Files: a 1px rule with the keys under it. */
    const char *hint = "Enter equals   c clears   Esc closes";
    uint32_t fy = cy + ch - (uint32_t)af_line_height(AF_REG13);
    uint32_t hw = af_text_width(hint, AF_REG13);
    if (hw > cw) { hint = "Esc closes"; hw = af_text_width(hint, AF_REG13); }
    fb_rect_x(cx, fy - 8, cw, 1, AC_BORDER);
    if (cw > hw) af_draw(cx + cw - hw, fy, hint, AC_MUTED, AF_REG13);
}

/* Press button b: the arithmetic, then light its key and repaint. */
static void calc_press_btn(int b) {
    calc_press(b);
    calc_lit = -1;
    for (int i = 0; i < CALC_NKEYS; i++)
        if (calc_keys[i].btn == b) { calc_lit = i; break; }
    calc_lit_ms = pit_elapsed_ms();
    calc_draw();
}

static void calc_click(int mx, int my) {
    uint32_t gx, gy, bw, bh;
    if (!calc_grid(&gx, &gy, &bw, &bh)) return;
    for (int i = 0; i < CALC_NKEYS; i++) {
        uint32_t rx, ry, rw, rh;
        calc_key_rect(i, gx, gy, bw, bh, &rx, &ry, &rw, &rh);
        if (mx < (int)rx || mx >= (int)(rx + rw)) continue;
        if (my < (int)ry || my >= (int)(ry + rh)) continue;
        calc_press_btn(calc_keys[i].btn);
        return;
    }
}

static void calc_key(char c) {
    if (c == 27) { wm_close(); return; }      /* Esc closes, as everywhere else */
    int b = calc_key_to_btn(c);
    if (b == CB_NONE) return;                 /* a key that means nothing here */
    calc_press_btn(b);
}

/* Put a lit key back once its beat is over. Same live-paint discipline as
 * mon_tick: only when nothing covers the Calculator, cursor lifted first, one
 * key repainted in place. Covered, the light simply goes out in the model and
 * the next full repaint draws the key at rest. */
static void calc_tick(void) {
    if (calc_lit < 0) return;
    if (pit_elapsed_ms() - calc_lit_ms < CALC_PRESS_MS) return;
    int i = calc_lit;
    calc_lit = -1;
    int s = slot_of(APP_CALC);
    if (s < 0 || !wins[s].open || !win_can_live_paint(s)) return;
    set_content_rect(&wins[s]);
    uint32_t gx, gy, bw, bh;
    if (!calc_grid(&gx, &gy, &bw, &bh)) return;
    mouse_lift();
    calc_draw_key(i, gx, gy, bw, bh);
}

/* ─── Settings ───
 *
 * Three things about the machine you can change, and every one of them is
 * WIRED — the panel walks settings.c's groups and knows nothing about what any
 * of them mean, so there is no place for a control to exist without something
 * behind it. Adding a fourth is a table edit in settings.c and no change here.
 *
 * A change applies the instant you make it: arrow onto another accent and the
 * whole desktop is that colour before you let go of the key. That is what
 * repaint_all() is for and it is why the panel doesn't have an Apply button —
 * an Apply button is what you build when you can't afford to do the thing.
 *
 * It also says out loud that the change lasts until shutdown. Nothing here is
 * written to disk yet, and a setting that quietly forgets overnight is the same
 * broken promise as a switch that does nothing.
 */
#define SET_W         560u
#define SET_H         360u
#define SET_ROW_H     73u    /* label line + chips + the air under them */
#define SET_CHIP_H    30u
#define SET_CHIP_GAP  10u
#define SET_SW_W      52u    /* a colour swatch's width                 */
/* How far the selection ring reaches OUTSIDE the chip it encircles. The row is
 * inset by this much and the last chip must end this far short of the right
 * edge, so the ring always lands inside the content rect. That is not cosmetic:
 * settings_draw() clears exactly cx..cx+cw, so a ring drawn one pixel outside
 * it is a ring nothing ever erases — move the selection and the old one stays
 * on the window body for the rest of the session. */
#define SET_RING      3u
#define SET_CHIP_R    8u     /* corner radius, the same as the Calculator's keys */

static int st_row;           /* which group has the keyboard */

/* Linear RGB interpolation, so a wallpaper swatch is a small picture of the
 * gradient it selects rather than a label for it. Same maths as desktop.c's
 * lerp_color; it's static there and this is the only other caller. */
static uint32_t set_blend(uint32_t a, uint32_t b, int num, int den) {
    if (den <= 0) return a;
    int ar = (int)((a >> 16) & 0xFF), ag = (int)((a >> 8) & 0xFF), ab = (int)(a & 0xFF);
    int br = (int)((b >> 16) & 0xFF), bg = (int)((b >> 8) & 0xFF), bb = (int)(b & 0xFF);
    int r = ar + (br - ar) * num / den;
    int g = ag + (bg - ag) * num / den;
    int l = ab + (bb - ab) * num / den;
    return ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)l;
}

static uint32_t set_label_h(void) { return (uint32_t)af_line_height(AF_REG13); }
static uint32_t set_group_y(int g) { return cy + (uint32_t)g * SET_ROW_H; }

/* Room for the rows, the note and the hint. Subtractive, so this is the wrap
 * guard too — everything below takes pieces out of cw/ch. */
static int set_fits(void) {
    uint32_t need = (uint32_t)SET_GROUPS * SET_ROW_H + set_label_h() + 8
                    + set_label_h() + 8;
    return cw >= 260 && ch >= need;
}

static uint32_t set_chip_w(int g, int i) {
    uint32_t top, bot;
    if (settings_swatch(g, i, &top, &bot)) return SET_SW_W;
    return af_text_width(settings_label(g, i), AF_REG13) + 24;
}

/* One chip's rect, shared by the drawing and the hit-test. Returns 0 when the
 * chip would run off the right edge, so a chip that isn't drawn also can't be
 * clicked. Written subtractively — cw is not this function's to trust. */
static int set_chip_rect(int g, int i, uint32_t *rx, uint32_t *ry,
                         uint32_t *rw, uint32_t *rh) {
    if (!set_fits()) return 0;
    if (i < 0 || i >= settings_count(g)) return 0;
    uint32_t off = 0;
    for (int k = 0; k < i; k++) off += set_chip_w(g, k) + SET_CHIP_GAP;
    uint32_t w = set_chip_w(g, i);
    /* The usable lane is the content width less the ring's reach on BOTH sides.
     * Subtractive throughout — cw is not this function's to trust. */
    uint32_t avail = (cw > 2 * SET_RING) ? cw - 2 * SET_RING : 0;
    if (w > avail || off > avail - w) return 0;
    *rx = cx + SET_RING + off;
    *ry = set_group_y(g) + set_label_h() + 6;
    *rw = w;
    *rh = SET_CHIP_H;
    return 1;
}

static void set_draw_chip(int g, int i, int selected, int focused_row) {
    uint32_t rx, ry, rw, rh, top, bot;
    if (!set_chip_rect(g, i, &rx, &ry, &rw, &rh)) return;

    /* Rounded, like every other control on this machine. The rect is cleared
     * first for the reason calc_draw_key gives: a rounded fill blends its rim
     * onto what is there, and a chip repainted in place must not stack rims. */
    fb_rect_x(rx - SET_RING, ry - SET_RING, rw + 2 * SET_RING, rh + 2 * SET_RING, AC_TERM_BG);
    if (settings_swatch(g, i, &top, &bot)) {
        ac_fill_round(rx, ry, rw, rh, SET_CHIP_R, top);
        /* The gradient rows follow the arc, one pixel inside the rim. */
        if (top != bot)
            for (uint32_t r = 1; r + 1 < rh; r++) {
                uint32_t inset = ac_round_inset(r, rh, SET_CHIP_R) + 1;
                if (inset * 2 < rw)
                    fb_rect_x(rx + inset, ry + r, rw - inset * 2, 1,
                              set_blend(top, bot, (int)r, (int)rh));
            }
        /* The same 1px border the labelled chips below already get, and for a
         * sharper reason. Every wallpaper in the list is DARK — that is what
         * makes it a wallpaper for a desktop full of white text — and they
         * were being painted straight onto AC_TERM_BG, which is also dark.
         * Four of the five swatches sat within a few luminance points of the
         * panel behind them and read as an empty row with one selected thing
         * floating in it. The border does not describe the colour; it says
         * "there is a swatch here", which is the part that was missing. */
        ac_stroke_round(rx, ry, rw, rh, SET_CHIP_R, AC_BORDER);
    } else {
        ac_fill_round(rx, ry, rw, rh, SET_CHIP_R, selected ? AC_PANEL : AC_TERM_BG);
        ac_stroke_round(rx, ry, rw, rh, SET_CHIP_R, AC_BORDER);
        af_draw_center(rx + rw / 2, ry + rh / 2 - set_label_h() / 2,
                       settings_label(g, i), selected ? AC_WHITE : AC_MUTED, AF_REG13);
    }

    if (!selected) return;
    /* The selection ring is WHITE, not the accent — one of these rows chooses
     * the accent itself, and a ring the same colour as the swatch it encircles
     * disappears exactly when it matters most. White reads on all five
     * wallpapers and all six accents, so one rule covers every row. The
     * unfocused row keeps its ring in muted, so you can still see what is set
     * everywhere while only one row is taking arrows. */
    uint32_t c = focused_row ? AC_WHITE : AC_MUTED;
    /* A 2px ring, concentric with the chip: two 1px outlines at radius + 3
     * and + 2, so the ring keeps the chip's corner rather than boxing it. */
    ac_stroke_round(rx - 3, ry - 3, rw + 6, rh + 6, SET_CHIP_R + 3, c);
    ac_stroke_round(rx - 2, ry - 2, rw + 4, rh + 4, SET_CHIP_R + 2, c);
}

static void settings_draw(void) {
    fb_rect_x(cx, cy, cw, ch, AC_TERM_BG);
    if (!set_fits()) {
        af_draw(cx, cy, "window too small", AC_MUTED, AF_MONO);
        return;
    }

    for (int g = 0; g < SET_GROUPS; g++) {
        uint32_t ly = set_group_y(g);
        int sel = settings_get(g);
        const char *name = settings_group_name(g);
        af_draw(cx, ly, name, (g == st_row) ? AC_WHITE : AC_MUTED, AF_REG13);
        /* The swatch rows have no text on their chips, so the current choice is
         * named beside the group. Teal, not the accent: this is the row telling
         * you what it is set to, and on the accent row an accent-coloured word
         * would change colour with the very thing it is naming. */
        uint32_t nx = cx + af_text_width(name, AF_REG13) + 12;
        if (nx < cx + cw)
            af_draw(nx, ly, settings_label(g, sel),
                    (g == st_row) ? AC_TEAL : AC_MUTED, AF_REG13);
        for (int i = 0; i < settings_count(g); i++)
            set_draw_chip(g, i, i == sel, g == st_row);
    }

    af_draw(cx, cy + (uint32_t)SET_GROUPS * SET_ROW_H,
            "Changes apply at once and last until you shut down.",
            AC_MUTED, AF_REG13);

    const char *hint = "Arrows choose   Esc closes";
    uint32_t fy = cy + ch - set_label_h();
    uint32_t hw = af_text_width(hint, AF_REG13);
    if (hw > cw) { hint = "Esc closes"; hw = af_text_width(hint, AF_REG13); }
    fb_rect_x(cx, fy - 8, cw, 1, AC_BORDER);
    if (cw > hw) af_draw(cx + cw - hw, fy, hint, AC_MUTED, AF_REG13);
}

/* Commit a choice. repaint_all() is the right hammer: an accent or a wallpaper
 * is system-wide, so the desktop, the terminal and every open window all have
 * to be redrawn — including this panel, which repaint_all() reaches through
 * draw_content(). It also lifts the mouse cursor first, so nothing bakes the
 * pointer into the new chrome. Nothing may touch cx/cy after this: repaint_all
 * walks every window and leaves the content rect pointing at the last one. */
static void settings_apply(int g, int idx) {
    settings_set(g, idx);
    repaint_all();
}

static void settings_key(char c) {
    if (c == 27) { wm_close(); return; }
    if (c == (char)KEY_UP)   { if (st_row > 0)               st_row--; settings_draw(); return; }
    if (c == (char)KEY_DOWN) { if (st_row < SET_GROUPS - 1)  st_row++; settings_draw(); return; }
    if (c == (char)KEY_LEFT || c == (char)KEY_RIGHT) {
        int n = settings_count(st_row);
        if (n <= 0) return;
        int cur = settings_get(st_row);
        int nxt = cur + ((c == (char)KEY_RIGHT) ? 1 : -1);
        if (nxt < 0 || nxt >= n) return;        /* already at the end: sit still */
        settings_apply(st_row, nxt);
    }
}

static void settings_click(int mx, int my) {
    for (int g = 0; g < SET_GROUPS; g++)
        for (int i = 0; i < settings_count(g); i++) {
            uint32_t rx, ry, rw, rh;
            if (!set_chip_rect(g, i, &rx, &ry, &rw, &rh)) continue;
            if (mx < (int)rx || mx >= (int)(rx + rw)) continue;
            if (my < (int)ry || my >= (int)(ry + rh)) continue;
            int moved = (settings_get(g) != i);
            st_row = g;
            /* Clicking the chip that is already set still moves the focus ring
             * to that row, but there is nothing system-wide to redraw for it. */
            if (moved) settings_apply(g, i);
            else       settings_draw();
            return;
        }
}

/* ─── Window chrome + lifecycle ─── */

static const char *title_for(enum app_kind a) {
    switch (a) {
        case APP_FILES:  return "Files";
        case APP_EDITOR: return ed_title;
        case APP_ASSIST: return "Assistant";
        case APP_MON:    return "System Monitor";
        case APP_CALC:   return "Calculator";
        case APP_SET:    return "Settings";
        case APP_TERM:   return "Terminal";
        default:         return "App";
    }
}

/* What the top bar puts next to the Astrion mark. Same string the window's own
 * title bar carries, from the same function, so the bar and the window can
 * never disagree about what an app is called. 0 when the desktop is bare. */
const char *wm_focused_title(void) {
    struct window *f = focused();
    return f ? title_for(f->app) : 0;
}

/* Every window, including the Terminal, goes through desktop.c's one frame
 * painter — rounded corners, a real decaying shadow, round dots. There is no
 * longer a second window look for the shell. */
static void draw_frame(struct window *w) {
    desktop_draw_window_frame(w->x, w->y, w->w, w->h,
                              title_for(w->app), w == focused());
}

static void draw_content(struct window *w) {
    set_content_rect(w);
    switch (w->app) {
        case APP_EDITOR: editor_draw(); break;
        case APP_FILES:  files_draw();  break;
        case APP_ASSIST: assist_draw(); break;
        case APP_MON:    mon_draw();    break;
        case APP_CALC:   calc_draw();     break;
        case APP_SET:    settings_draw(); break;
        /* The Terminal's content is the console. Re-anchor it to wherever the
         * window is now and repaint from its backing store — that one call is
         * what makes the shell survive being dragged, covered and closed. */
        case APP_TERM:   console_attach(cx, cy, cw, ch); break;
        default: break;
    }
}

static void set_content_rect(struct window *w) {
    cx = WIN_CONTENT_X(w->x); cy = WIN_CONTENT_Y(w->y);
    cw = WIN_CONTENT_W(w->w); ch = WIN_CONTENT_H(w->h);
}

/* Repaint the world from state: desktop chrome, the terminal (from its
 * backing store), then every window bottom-to-top. Each window's savebuf is
 * snapshotted BEFORE it is drawn, so the top window can later be dragged by
 * restore→move→save without repainting anything else. */
static void repaint_all(void) {
    SW = fb_width_x(); SH = fb_height_x();
    /* FIRST, before a single pixel moves. mouse_lift() paints the cursor's
     * cached background back, and that cache is only true until somebody
     * repaints underneath it — so lifting AFTER the chrome meant stamping
     * pre-repaint pixels on top of freshly drawn chrome. That is precisely how
     * clicking a dock tile bit a 22x2 notch out of the Files active ring: the
     * ring was drawn by desktop_set_active_app(), then the resting cursor
     * restored what had been there before it. Lift while the cache is still
     * true and let the repaint below cover the hole. */
    mouse_lift();
    desktop_repaint_chrome();
    /* No console_redraw() here any more. The console is the Terminal window's
     * content, so it is painted by the draw_content() below at the Terminal's
     * place in the z-order — which is what lets a window sit ON TOP of the
     * shell instead of the shell always being repainted underneath everything.
     * When the Terminal is closed, nothing paints it at all, and the console
     * keeps recording into its backing store until it reopens. */
    /* Tell the dock what is open before who is focused: set_open_apps draws
     * the dock, set_active_app draws it again with the ring, so the ring is
     * the last thing down either way. */
    uint32_t open_mask = 0;
    for (int i = 0; i < WM_MAX; i++)
        if (wins[i].open) open_mask |= 1u << icon_of(wins[i].app);
    desktop_set_open_apps(open_mask);
    struct window *f = focused();
    desktop_set_active_app(f ? icon_of(f->app) : -1);
    for (int i = 0; i < zn; i++) {
        struct window *w = &wins[zord[i]];
        save_rect(w->sx, w->sy, w->sw, w->sh, w->savebuf);
        draw_frame(w);
        draw_content(w);
    }
}

static void close_window(struct window *w) {
    if (!w || !w->open) return;
    if (w->app == APP_EDITOR) { editor_save(); if (ed_buf) { kfree(ed_buf); ed_buf = 0; } }
    /* Closing the Terminal does not stop the shell — it stops DRAWING it. The
     * console keeps its backing store and keeps recording, so reopening from
     * the dock brings back the exact session, scrollback and cursor column
     * included. A window is a view onto a program, not the program. */
    if (w->app == APP_TERM) console_detach();
    z_remove(slot_of(w->app));
    w->open = 0;
    dragging = 0;
    repaint_all();
}

static void wm_close(void) {
    struct window *w = focused();
    if (!w) w = topwin();
    close_window(w);
}

/* Rows the Monitor window opens with: the tasks present right now plus one
 * line of headroom. The +1 matters — with a table sized to exactly N, the
 * first task that spawns while you're watching would instantly displace a
 * visible row into "+1 more"; the spare line lets it slot into empty space
 * instead. One empty row reads as "room for the next task"; four empty rows
 * read as a bug, which is the guessed-worst-case sizing this replaces. */
static uint32_t mon_open_rows(void) {
    uint32_t n = (uint32_t)mon_task_count() + 1u;
    if (n < MON_ROWS_MIN) n = MON_ROWS_MIN;
    if (n > MON_ROWS_MAX) n = MON_ROWS_MAX;
    return n;
}

/* How big a window opens. Files / Editor / Assistant hold content of unbounded
 * length, so they take the one generous size and let it fill. The Monitor's
 * content is bounded and known — a MON_COLS-wide mono table and a heap gauge —
 * so it is sized to exactly that: the table's own width sets the window's, and
 * the live task count (mon_open_rows) sets its height. That is what puts the
 * header, both rules, the gauge, the rows and the footer on one shared left and
 * right edge, with no dead band under the last task. */
static void size_for(enum app_kind a, uint32_t *w, uint32_t *h) {
    if (a == APP_MON) {
        *w = MON_COLS * GW + 2 * PAD;
        *h = mon_ch_for(mon_open_rows()) + TITLE_H + 10 + PAD;
        return;
    }
    /* The Calculator and Settings are the other two apps whose content is
     * bounded and known — a 4-column keypad, three rows of chips — so like the
     * Monitor they take a size cut to fit rather than the generous default. A
     * calculator that opened at 860px wide would be 500px of empty panel. */
    if (a == APP_CALC) { *w = CALC_W; *h = CALC_H; return; }
    if (a == APP_SET)  { *w = SET_W;  *h = SET_H;  return; }
    /* The Terminal's size comes from desktop.c, which derives it from the type
     * scale (96 columns x 20 rows) rather than from the screen — see the note
     * at desktop_terminal_frame(). */
    if (a == APP_TERM) { uint32_t tx, ty; desktop_terminal_frame(&tx, &ty, w, h); return; }
    *w = APP_W; *h = APP_H;
}

/* The lowest cascade step no open window is on. Shared across both anchors
 * (a left-anchored Files and a right-anchored Calculator overlap in the
 * middle of the Terminal, so they must not share a title row either), and
 * the Terminal counts: it sits on step 0, and a right-anchored window on the
 * same step put its title bar level with the Terminal's, so the two read as
 * one long strip. A window that has been dragged off its step no longer
 * counts, which is right: the spot it left is empty. */
static int cascade_step_used(uint32_t y) {
    for (int i = 0; i < WM_MAX; i++)
        if (wins[i].open && wins[i].y == y) return 1;
    return 0;
}

/* Two passes: first the lowest free step where a window of height h still
 * clears the dock, then, if every one of those is taken, the lowest free
 * step at all (the caller clamps it up off the dock). A 520px window has
 * only three steps that fit on an 800px screen; without the fitting pass a
 * Files opened after three narrow windows was clamped onto the same y every
 * time and the fourth, fifth and sixth windows landed exactly on each other. */
static uint32_t cascade_free_step(uint32_t ty, uint32_t h) {
    for (uint32_t k = 0; k < WM_MAX; k++) {
        uint32_t y = ty + k * CASCADE_STEP;
        if (!cascade_step_used(y) && y + h + WM_DOCK <= SH) return k;
    }
    for (uint32_t k = 0; k < WM_MAX; k++)
        if (!cascade_step_used(ty + k * CASCADE_STEP)) return k;
    return 0;
}

/* The ONE test hook in this file: say on serial which app was just opened.
 *
 * dock_test.py and intent_live_test.py both decided "an app opened" by
 * counting changed pixels -- 20,000+ means a window appeared. That number
 * cannot tell WHICH window: clicking Files and getting the Calculator repaints
 * just as much and scored OPENED, and "fire up snake" opening Settings passed
 * the same way. That is precisely the demo failure those tests exist to stop,
 * so they now read this line and assert the name.
 *
 * Names are the dock's own ids (lowercase, stable), not title_for() -- the
 * Editor's title carries the open file name and would make the hook a moving
 * target. Costs one serial line per open; the console is untouched. */
static void wm_log_open(enum app_kind app) {
    const char *n;
    switch (app) {
        case APP_FILES:  n = "files";     break;
        case APP_EDITOR: n = "editor";    break;
        case APP_ASSIST: n = "assistant"; break;
        case APP_MON:    n = "monitor";   break;
        case APP_CALC:   n = "calc";      break;
        case APP_SET:    n = "settings";  break;
        case APP_TERM:   n = "terminal";  break;
        default:         n = "app";       break;
    }
    serial_puts("WM: open ");
    serial_puts(n);
    serial_puts("\n");
}

static void open_common(enum app_kind app) {
    int s = slot_of(app);
    if (s < 0) return;
    wm_log_open(app);
    struct window *w = &wins[s];
    SW = fb_width_x(); SH = fb_height_x();
    if (!w->open) {
        w->app = app;
        size_for(app, &w->w, &w->h);
        if (app == APP_TERM) {
            /* The Terminal opens where the desktop says it should, not in the
             * cascade — it is the first thing on screen and the layout is
             * composed around it. */
            desktop_terminal_frame(&w->x, &w->y, &w->w, &w->h);
        } else {
            /* Cascade from the TERMINAL's edges, not from screen centre.
             *
             * Centring a narrower window over a wider one and then nudging it
             * right left a ~117px vertical sliver of the Terminal showing down
             * the left of every app. That sliver is TEXT, clipped mid-glyph:
             * "As / No / Ne / It / un / th / Or / as". It does not read as two
             * windows, it reads as corrupted memory, and it was in every
             * screenshot anyone would take of any app.
             *
             * WHICH edge depends on how much Terminal the window leaves bare,
             * because the Terminal's text hangs off its LEFT edge and its
             * right third is nearly always empty:
             *
             *  - a window that covers most of it (Files, Editor, Assistant:
             *    860 of 984px) sits on the LEFT edge. The 124px it leaves on
             *    the right is past the end of every line, so it is one clean
             *    band of terminal background.
             *  - a narrow window (Calculator 340, Monitor ~440, Settings 560)
             *    sits on the RIGHT edge. Left-anchored, those left the TAILS
             *    of lines showing: "ole thing. / iles what version / n / t / ."
             *    -- fragments with no beginnings, which is the sliver bug
             *    again on the other side. Right-anchored, what shows is the
             *    HEAD of every line, which reads as text under a window, and
             *    for the Calculator and the Monitor the bare band is the
             *    Terminal's empty right third, so nothing is cut at all.
             *
             * The threshold is a third of the Terminal's width: below that the
             * bare band cannot hold a readable run of words and the right side
             * is the safer bet; above it the band is a column of line heads.
             *
             * Vertical step of one title bar plus air, so each title stays
             * whole above the next window: at 18px, under a 30px title bar,
             * the cascade sliced every title in half and buried the third
             * one completely.
             *
             * The step is the lowest one no open window is sitting on, NOT
             * the app's slot number. By slot, the Monitor (slot 3) always
             * opened ABOVE a Calculator (slot 4) that was already there, and
             * being newest it opened on top -- so it covered the Calculator's
             * title from the moment it appeared. First-free puts the window
             * you just opened below the ones already open, where their titles
             * stay in view above it; a step freed by a close is reused, so
             * two windows still cannot land on each other. */
            uint32_t tx, ty, tw, th;
            desktop_terminal_frame(&tx, &ty, &tw, &th);
            uint32_t bare = (tw > w->w) ? tw - w->w : 0;   /* Terminal left uncovered */
            if (bare * 3 >= tw)  w->x = tx + tw - w->w;    /* narrow: flush right */
            else                 w->x = tx;                /* wide: flush left */
            if (w->w > SW - tx) w->x = (SW > w->w) ? (SW - w->w) / 2 : 0;
            w->y = ty + cascade_free_step(ty, w->h) * CASCADE_STEP;
            /* Never let the cascade push a window under the dock. */
            if (w->y + w->h + WM_DOCK > SH)
                w->y = (SH > w->h + WM_DOCK) ? SH - w->h - WM_DOCK : WM_TOP;
        }
        win_set_saverect(w);                          /* include shadow */
        /* The savebuf must hold the whole shadow-inclusive rect: save_rect
         * writes exactly sw*sh pixels into it. Two ways that goes wrong, and
         * both are heap smashes rather than glitches, so it is sized for the
         * worst case of each:
         *
         *  - the Monitor opens at a task-count-dependent height (size_for ->
         *    mon_open_rows), so a slot reopened TALLER than last time needs a
         *    bigger buffer than the one cached here — hence grow-never-shrink.
         *  - win_set_saverect() CLAMPS at the screen edges, so a window opened
         *    near a corner has a smaller rect than the same window dragged into
         *    the middle. Sizing to the opening rect would overrun on the first
         *    drag away from the edge. Hence the full w+2*PAD, not w->sw.
         *
         * Both dimensions are bounded by the screen plus 44px, so *4 can't wrap. */
        uint32_t need = (w->w + 2 * WIN_SHADOW_PAD) * (w->h + 2 * WIN_SHADOW_PAD);
        if (need > w->savecap) {
            if (w->savebuf) kfree(w->savebuf);
            w->savebuf = (uint32_t *)kmalloc(need * 4);
            w->savecap = w->savebuf ? need : 0;   /* 0 if OOM: save_rect no-ops on null */
        }
        w->open = 1;
        if (app == APP_ASSIST) assist_reset();
        if (app == APP_FILES)  files_load();
        if (app == APP_MON)    mon_last_ms = pit_elapsed_ms();
        /* A calculator you come back to still holding your last sum is a
         * calculator you have to remember to clear. Open means zero. */
        if (app == APP_CALC)   calc_reset();
        if (app == APP_SET)    st_row = 0;
    }
    z_raise(s);
    repaint_all();
}

void wm_open_editor(const char *name) {
    editor_open(name);              /* load the file first so the title is right */
    open_common(APP_EDITOR);
}

static void run_snake(void) {
    /* Snake has no window, so it never reaches open_common -- but the dock
     * click and "fire up snake" both land here, and both tests need to know
     * WHICH app answered. Same line, same format. */
    serial_puts("WM: open snake\n");
    /* Claim the screen for the whole run. snake_play() blocks task 0, so
     * nothing here can repair damage while it's inside — and the clock task
     * repaints the top bar every 250ms regardless of who owns the pixels. It
     * used to punch a black band over Snake's SCORE. Cleared before
     * repaint_all() so the bar comes straight back. */
    desktop_set_exclusive(1);
    snake_play();                   /* takes over the screen until ESC */
    desktop_set_exclusive(0);
    console_clear();
    console_puts("Back from Snake. Type 'help'.\n");
    repaint_all();                  /* restore desktop + any open windows */
}

void wm_open_app(int icon) {
    switch (icon) {
        /* The Terminal is opened exactly like every other app now: if it is
         * closed this reopens it (console_attach repaints the whole session
         * from the backing store), and if it is already open this raises and
         * focuses it. It used to be a special case that only flipped a
         * keyboard-ownership flag, because there was no window to raise. */
        case 0: open_common(APP_TERM);   break;
        case 1: open_common(APP_FILES);  break;
        case 2: wm_open_editor(0);       break;
        case 3: run_snake();             break;
        case 4: open_common(APP_ASSIST); break;
        case 5: open_common(APP_MON);    break;
        case 6: open_common(APP_CALC);   break;
        case 7: open_common(APP_SET);    break;
        default: break;
    }
}

/* ─── Move (drag) ─── */
/* Only ever the TOP window: a click raises before it drags, so restoring this
 * window's savebuf can never erase a window above it. */
static void wm_move(int nx, int ny) {
    struct window *w = topwin();
    if (!w) return;
    /* Clamp the WINDOW, not its shadow-inflated save rect: the shadow is
     * allowed to run off the screen (it just gets clipped), and clamping on it
     * would stop every window 22px short of every edge. */
    if (nx < 0) nx = 0;
    if (ny < (int)WM_TOP) ny = (int)WM_TOP;
    if (nx + (int)w->w > (int)SW) nx = (int)SW - (int)w->w;
    if (ny + (int)w->h > (int)(SH - WM_DOCK)) ny = (int)(SH - WM_DOCK) - (int)w->h;
    if (nx < 0) nx = 0;
    if (ny < (int)WM_TOP) ny = (int)WM_TOP;
    if (nx == (int)w->x && ny == (int)w->y) return;
    mouse_lift();
    restore_rect(w->sx, w->sy, w->sw, w->sh, w->savebuf);
    w->x = (uint32_t)nx; w->y = (uint32_t)ny;
    win_set_saverect(w);
    save_rect(w->sx, w->sy, w->sw, w->sh, w->savebuf);
    draw_frame(w);
    draw_content(w);
}

/* ─── Public API ─── */

void wm_init(void) {
    SW = fb_width_x(); SH = fb_height_x();
    /* Seed the content cell from the mono face (same as console.c). */
    GW = af_text_width("M", AF_MONO);
    GH = (uint32_t)af_line_height(AF_MONO);
    LINE = GH + 2;
    for (int i = 0; i < WM_MAX; i++) {
        wins[i].open = 0; wins[i].app = APP_NONE; wins[i].savebuf = 0; wins[i].savecap = 0;
    }
    zn = 0;
    dragging = 0; ed_buf = 0;
    mon_last_ms = 0;
    calc_reset(); st_row = 0;
    /* Teach the console about the window stack before anything opens. */
    console_set_occlusion_test(console_rect_occluded);
    /* Open the Terminal. The shell is an app, and at boot it is the app you
     * are looking at — so it comes up the same way clicking its dock tile
     * would. Everything the boot sequence prints afterwards lands inside a
     * real window. */
    open_common(APP_TERM);
}

/* 1 if a window other than the Terminal has the keyboard. Nothing outside
 * wm.h calls this today; it means "an app is in front of the shell". */
int wm_active(void) { return !shell_has_keys(); }

void wm_repaint(void) { repaint_all(); }

/* ---- the Terminal cursor ----
 *
 * Blinked from here rather than from shell_tick(): shell_tick is not on the
 * main loop at all, and this IS the function the main loop calls every pass
 * on task 0 with interrupts on -- which is the only place console.c allows
 * a paint from.
 *
 * SOLID WHILE YOU TYPE. A cursor that is blinking is saying "waiting"; mid-
 * word it should say "here", and a caret that happens to be in its dark half
 * as you hit a key reads as a dropped keystroke. So a keypress restarts the
 * phase at ON, and the blink only takes over after a beat of quiet.
 *
 * 530ms is the conventional period and it is also the clock task's own beat,
 * so the cursor and the clock breathe together rather than beating against
 * each other. */
#define CUR_BLINK_MS  530u
#define CUR_SOLID_MS  530u     /* quiet needed before the blink resumes */
static uint64_t cur_key_ms;    /* when a key last reached the shell */

static void cursor_tick(void) {
    int s = slot_of(APP_TERM);
    /* No Terminal window, or it is not the focused one: no cursor. The
     * keyboard is somewhere else, and two carets on screen would be a lie
     * about where the next character goes. */
    struct window *f = focused();
    if (s < 0 || !wins[s].open || !f || f->app != APP_TERM) { console_cursor(0); return; }
    if (!win_can_live_paint(s)) { console_cursor(0); return; }
    uint64_t now = pit_elapsed_ms();
    if (now - cur_key_ms < CUR_SOLID_MS) { console_cursor(1); return; }
    console_cursor(((now / CUR_BLINK_MS) & 1u) == 0);
}

int wm_handle_key(char c) {
    /* The power dialog is modal: while it's up it swallows every key so nothing
     * leaks to the shell, and Esc is the calm way out. */
    if (desktop_power_is_open()) {
        if (c == 27) { desktop_power_cancel(); repaint_all(); }
        return 1;
    }
    struct window *f = focused();
    /* The Terminal focused → fall through to the shell, which is what actually
     * consumes the key. Stamp the time first: the cursor stays solid while
     * somebody is typing, and only resumes blinking after a beat of quiet. */
    if (f && f->app == APP_TERM) { cur_key_ms = pit_elapsed_ms(); return 0; }
    /* Nothing open at all — the Terminal has been closed and no app replaced
     * it. Swallow the key rather than letting the shell take it: typing into a
     * console nobody can see, and finding the text waiting when you reopen the
     * window, is worse than the keystroke going nowhere. Reopen the Terminal
     * from the dock and it types again. */
    if (!f) return 1;
    /* Every one of these handlers repaints part of its window — an editor line,
     * the Files selection, an assistant reply. If the pointer is resting on that
     * window its cached background goes stale the moment they do, so take the
     * sprite off first, exactly as mon_tick does. The main loop puts it back on
     * the same pass. Free when nothing is on screen (mouse_lift is idempotent
     * between redraws), so holding a key down doesn't repeat the work. */
    mouse_lift();
    set_content_rect(f);            /* app draw fns work off cx/cy/cw/ch */
    switch (f->app) {
        case APP_EDITOR: editor_key(c); return 1;
        case APP_FILES:  files_key(c);  return 1;
        case APP_ASSIST: assist_key(c); return 1;
        case APP_MON:    mon_key(c);    return 1;
        case APP_CALC:   calc_key(c);     return 1;
        case APP_SET:    settings_key(c); return 1;
        default: return 0;
    }
}

/* Before power-off / restart, flush anything the session holds only in RAM. The
 * editor is the one app with unsaved state — Files and the Assistant write
 * through immediately — so saving it is what lets "your session will end" cost
 * the user no work. */
static void wm_prepare_for_power(void) {
    int s = slot_of(APP_EDITOR);
    if (s >= 0 && wins[s].open) editor_save();
}

void wm_tick(void) {
    int mx = mouse_x(), my = mouse_y();
    int down = mouse_left_down();
    int click = mouse_take_left_click();

    /* The power dialog is modal: it owns every click (plus hover feedback) and
     * nothing else in the wm runs while it's up — no dock, no drag, no live
     * monitor repaint that would paint over the card. */
    if (desktop_power_is_open()) {
        if (click) {
            int a = desktop_power_action(mx, my);
            if (a == PWR_OFF)    { wm_prepare_for_power(); desktop_power_shutdown(0); }
            if (a == PWR_REBOOT) { wm_prepare_for_power(); desktop_power_shutdown(1); }
            if (a == PWR_CANCEL) repaint_all();      /* clear the dim */
        } else if (mx != last_mx || my != last_my) {
            /* Hover feedback. Lift the cursor before the buttons repaint beneath
             * it — the same rule mon_tick keeps — so its cached background can't
             * smear; the main loop redraws the cursor fresh right after. */
            last_mx = mx; last_my = my;
            mouse_lift();
            desktop_power_hover(mx, my);             /* repaints only on change */
        }
        return;
    }

    if (click) {
        /* The power button lives in the top bar, not the dock — check it first.
         * mouse_lift() clears the cursor so it isn't baked into the dimmed
         * snapshot the dialog takes. */
        if (desktop_power_hit(mx, my)) { mouse_lift(); desktop_power_open(); return; }
        int icon = desktop_dock_hit(mx, my);
        if (icon >= 0) { wm_open_app(icon); return; }

        /* The topmost window under the pointer takes the click. */
        for (int i = zn - 1; i >= 0; i--) {
            int slot = zord[i];
            struct window *w = &wins[slot];
            if (mx < (int)w->x || mx > (int)(w->x + w->w) ||
                my < (int)w->y || my > (int)(w->y + w->h)) continue;
            if (i != zn - 1) {                  /* click-to-focus: raise it */
                z_raise(slot); repaint_all();
            }
            /* Close: the red dot, top-left. Same geometry the frame draws it
             * with (desktop.h WIN_DOT_*), so the target is exactly the dot. */
            if (desktop_window_close_hit(w->x, w->y, mx, my)) { wm_close(); return; }
            /* title bar → begin drag */
            if (my >= (int)w->y && my <= (int)(w->y + TITLE_H)) {
                dragging = 1; drag_ox = mx - (int)w->x; drag_oy = my - (int)w->y;
                last_mx = mx; last_my = my;
            } else {
                /* Everything below the title bar belongs to the app. The
                 * Monitor and the Assistant have nothing on their page to
                 * point at (live numbers; a prompt that already has the
                 * keyboard), so they ignore it; everything with a row, a key
                 * or a caret takes it.
                 *
                 * mouse_lift() first, for the same reason wm_handle_key does it:
                 * these handlers repaint part of the window, and a pointer
                 * resting on it holds a cached background that goes stale the
                 * moment they do. The main loop paints the cursor back on the
                 * same pass. (A raise above may already have lifted — it is
                 * idempotent between redraws, so this costs nothing.) */
                mouse_lift();
                set_content_rect(w);
                switch (w->app) {
                    case APP_CALC:   calc_click(mx, my);     break;
                    case APP_SET:    settings_click(mx, my); break;
                    case APP_FILES:  files_click(mx, my);    break;
                    case APP_EDITOR: editor_click(mx, my);   break;
                    default: break;
                }
            }
            return;
        }
        /* Clicked the bare desktop. Nothing to focus — the wallpaper is not a
         * window. This used to be how you got the keyboard back to the shell;
         * now you click the Terminal itself, like any other window. */
    }

    if (dragging) {
        if (!down) { dragging = 0; }
        else if (mx != last_mx || my != last_my) {
            wm_move(mx - drag_ox, my - drag_oy);
            last_mx = mx; last_my = my;
        }
        return;                 /* mid-drag: leave the pixels to wm_move */
    }

    /* Live numbers, last: mouse_redraw_if_dirty() runs right after us in the
     * main loop, so the cursor goes back on top of whatever we just drew.
     * The early returns above either end in a full repaint or cost a single
     * ~10ms iteration that the next tick picks up — neither loses an update. */
    mon_tick();
    calc_tick();
    cursor_tick();
}
