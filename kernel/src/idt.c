/*
 * Astrion v2.0 - IDT installer + exception handler
 *
 * Lays out a 256-entry IDT, fills entries 0..31 with the per-vector
 * stubs from isr.S, and loads IDTR via LIDT. After this runs, any CPU
 * exception lands in isr_handler() below instead of silent triple-fault.
 *
 * isr_handler() paints a panic screen on the framebuffer (Astrion red
 * bg, "PANIC" wordmark, exception name + vector + error code + key
 * registers), mirrors the same info to COM1 serial, then halts.
 *
 * Why each chunk:
 *   - The IDT entry format is the x86_64 interrupt gate: 16 bytes,
 *     present + ring 0 + 64-bit interrupt gate (type 0xE), no IST,
 *     code segment = the one set up by boot/multiboot2.S (selector 8
 *     in gdt64.code = first non-null GDT entry).
 *   - LIDT takes a pointer to a 10-byte IDTR: 2-byte limit + 8-byte base.
 *   - We must set CS to the kernel code selector that's actually loaded
 *     in CS. boot/multiboot2.S did `ljmp $gdt64.code, $long_mode_start`
 *     so CS holds the gdt64.code selector (offset 8 from gdt64).
 */

#include <stdint.h>
#include "idt.h"
#include "fb_font.h"

/* Forward declarations of the per-vector stubs (defined in isr.S). */
extern void isr0(void);  extern void isr1(void);  extern void isr2(void);  extern void isr3(void);
extern void isr4(void);  extern void isr5(void);  extern void isr6(void);  extern void isr7(void);
extern void isr8(void);  extern void isr9(void);  extern void isr10(void); extern void isr11(void);
extern void isr12(void); extern void isr13(void); extern void isr14(void); extern void isr15(void);
extern void isr16(void); extern void isr17(void); extern void isr18(void); extern void isr19(void);
extern void isr20(void); extern void isr21(void); extern void isr22(void); extern void isr23(void);
extern void isr24(void); extern void isr25(void); extern void isr26(void); extern void isr27(void);
extern void isr28(void); extern void isr29(void); extern void isr30(void); extern void isr31(void);

extern void irq0(void);  extern void irq1(void);  extern void irq2(void);  extern void irq3(void);
extern void irq4(void);  extern void irq5(void);  extern void irq6(void);  extern void irq7(void);
extern void irq8(void);  extern void irq9(void);  extern void irq10(void); extern void irq11(void);
extern void irq12(void); extern void irq13(void); extern void irq14(void); extern void irq15(void);

struct idt_entry {
    uint16_t offset_low;     /* handler offset bits 0..15 */
    uint16_t selector;       /* code segment selector */
    uint8_t  ist;            /* bits 0..2: IST index; rest 0 */
    uint8_t  type_attr;      /* P=1 DPL=0 0 type=0xE (64-bit interrupt gate) */
    uint16_t offset_mid;     /* offset bits 16..31 */
    uint32_t offset_high;    /* offset bits 32..63 */
    uint32_t reserved;
} __attribute__((packed));

struct idtr {
    uint16_t limit;
    uint64_t base;
} __attribute__((packed));

static struct idt_entry idt[256];
static struct idtr      idtr;

/* Same kernel code selector boot/multiboot2.S far-jumped to.
 * gdt64 has [null, code] → code offset = 8. */
#define KERNEL_CS 0x08

static void idt_set(uint8_t vec, void (*handler)(void)) {
    uint64_t addr = (uint64_t)handler;
    idt[vec].offset_low  = addr & 0xFFFF;
    idt[vec].selector    = KERNEL_CS;
    idt[vec].ist         = 0;
    idt[vec].type_attr   = 0x8E;  /* present | ring 0 | 64-bit interrupt gate */
    idt[vec].offset_mid  = (addr >> 16) & 0xFFFF;
    idt[vec].offset_high = (addr >> 32) & 0xFFFFFFFF;
    idt[vec].reserved    = 0;
}

void idt_install(void) {
    /* Wire exceptions 0..31. */
    idt_set(0,  isr0);   idt_set(1,  isr1);   idt_set(2,  isr2);   idt_set(3,  isr3);
    idt_set(4,  isr4);   idt_set(5,  isr5);   idt_set(6,  isr6);   idt_set(7,  isr7);
    idt_set(8,  isr8);   idt_set(9,  isr9);   idt_set(10, isr10);  idt_set(11, isr11);
    idt_set(12, isr12);  idt_set(13, isr13);  idt_set(14, isr14);  idt_set(15, isr15);
    idt_set(16, isr16);  idt_set(17, isr17);  idt_set(18, isr18);  idt_set(19, isr19);
    idt_set(20, isr20);  idt_set(21, isr21);  idt_set(22, isr22);  idt_set(23, isr23);
    idt_set(24, isr24);  idt_set(25, isr25);  idt_set(26, isr26);  idt_set(27, isr27);
    idt_set(28, isr28);  idt_set(29, isr29);  idt_set(30, isr30);  idt_set(31, isr31);

    /* IRQ vectors 32..47 - populated even if their per-IRQ handler is
     * NULL. The common irq_handler dispatches by index and sends EOI. */
    idt_set(32, irq0);   idt_set(33, irq1);   idt_set(34, irq2);   idt_set(35, irq3);
    idt_set(36, irq4);   idt_set(37, irq5);   idt_set(38, irq6);   idt_set(39, irq7);
    idt_set(40, irq8);   idt_set(41, irq9);   idt_set(42, irq10);  idt_set(43, irq11);
    idt_set(44, irq12);  idt_set(45, irq13);  idt_set(46, irq14);  idt_set(47, irq15);

    /* Vectors 48..255 left zeroed for now. */

    /* NMI(2), #DF(8), #MC(18) each run on their OWN dedicated IST stack (set
     * up in gdt.c). These can fire even with IF=0, including in the
     * one-instruction syscall sysret window where RSP already points at the
     * user stack but CPL is still 0 — without an IST they'd push onto the
     * user stack while in ring 0. Separate slots so they can't clobber each
     * other (IST is not re-entrant). */
    idt[2].ist  = 1;
    idt[8].ist  = 2;
    idt[18].ist = 3;

    idtr.limit = sizeof(idt) - 1;
    idtr.base  = (uint64_t)&idt;
    __asm__ volatile("lidt %0" : : "m"(idtr));
}

/* ─── 8259 PIC remap ─────────────────────────────────────────
 *
 * The legacy PIC fires IRQs at vectors 8..15 (master) + 0x70..0x77
 * (slave) by default - overlapping CPU exceptions 8..15. Remap to
 * 32..47 so IRQs and CPU exceptions don't collide.
 *
 * The remap protocol is 4 init-control-word writes per PIC, in order.
 */

#define PIC1_CMD  0x20
#define PIC1_DATA 0x21
#define PIC2_CMD  0xA0
#define PIC2_DATA 0xA1

static inline void outb_(uint16_t port, uint8_t val) {
    __asm__ volatile("outb %0, %1" : : "a"(val), "Nd"(port));
}
static inline uint8_t inb_(uint16_t port) {
    uint8_t val;
    __asm__ volatile("inb %1, %0" : "=a"(val) : "Nd"(port));
    return val;
}

/* Short I/O delay - write to unused port 0x80. Some old PICs need a
 * few cycles between command writes. */
static inline void io_wait(void) { outb_(0x80, 0); }

void pic_remap(void) {
    /* Save current masks. */
    uint8_t mask1 = inb_(PIC1_DATA);
    uint8_t mask2 = inb_(PIC2_DATA);

    /* ICW1: init + ICW4 will follow. */
    outb_(PIC1_CMD, 0x11); io_wait();
    outb_(PIC2_CMD, 0x11); io_wait();
    /* ICW2: vector offsets. */
    outb_(PIC1_DATA, 0x20); io_wait();      /* IRQs 0..7  → 32..39 */
    outb_(PIC2_DATA, 0x28); io_wait();      /* IRQs 8..15 → 40..47 */
    /* ICW3: master tells slave at IRQ2; slave its cascade identity. */
    outb_(PIC1_DATA, 0x04); io_wait();
    outb_(PIC2_DATA, 0x02); io_wait();
    /* ICW4: 8086 mode. */
    outb_(PIC1_DATA, 0x01); io_wait();
    outb_(PIC2_DATA, 0x01); io_wait();

    /* Restore previously-saved masks. Caller can pic_unmask_irq() to
     * enable specific lines. */
    outb_(PIC1_DATA, mask1);
    outb_(PIC2_DATA, mask2);
}

void pic_unmask_irq(uint8_t irq) {
    uint16_t port = (irq < 8) ? PIC1_DATA : PIC2_DATA;
    uint8_t  bit  = (irq < 8) ? irq : (irq - 8);
    uint8_t  v    = inb_(port) & ~(1 << bit);
    outb_(port, v);
}

void pic_mask_irq(uint8_t irq) {
    uint16_t port = (irq < 8) ? PIC1_DATA : PIC2_DATA;
    uint8_t  bit  = (irq < 8) ? irq : (irq - 8);
    uint8_t  v    = inb_(port) | (1 << bit);
    outb_(port, v);
}

static void pic_send_eoi(uint8_t irq) {
    if (irq >= 8) outb_(PIC2_CMD, 0x20);
    outb_(PIC1_CMD, 0x20);
}

/* ─── IRQ dispatch ────────────────────────────────────────── */

static irq_fn irq_handlers[16];

void irq_register(uint8_t irq, irq_fn fn) {
    if (irq < 16) irq_handlers[irq] = fn;
}

/* Defined in task.c — the preemptive scheduler entry. Weakly coupled
 * here so idt.c doesn't need the full task.h. Safe to call before the
 * scheduler is up (it no-ops when no other task is READY). */
extern void task_preempt(void);

void irq_handler(struct registers *r) {
    /* vector 32..47 → IRQ 0..15 */
    uint8_t irq = (uint8_t)(r->vector - 32);
    if (irq < 16 && irq_handlers[irq]) irq_handlers[irq](r);
    pic_send_eoi(irq);

    /* Preempt on the timer tick (IRQ0), AFTER EOI so the PIC is free to
     * deliver the next tick to whatever task we switch to. This is the
     * line that turns cooperative multitasking into preemptive: a task
     * that never calls task_yield() still gets descheduled every tick.
     * We're still inside the ISR with interrupts disabled, so the switch
     * is atomic; the task we leave resumes here later and iretq's back to
     * its interrupted point with its own saved interrupt flag. */
    if (irq == 0) task_preempt();
}

/* ─── Panic screen + handler ────────────────────────────────── */

#define COL_PANIC_BG   0x8A1B17u    /* deep red */
#define COL_PANIC_ACC  0xFF9F0Au    /* systemOrange - hazard, not brand.
                                     * Warm is CORRECT here: blue would paint the
                                     * most alarming screen in the OS the same
                                     * color as "this window is focused", and red
                                     * on COL_PANIC_BG (deep red) is mud. Red
                                     * field + warm bar = hazard stripe. This is
                                     * yellow-leaning where 0xFF7A00 was
                                     * red-leaning, so it separates better from
                                     * the background - which matters because the
                                     * accent also paints the vector:/error:
                                     * field labels. */
#define COL_WHITE      0xFFFFFFu
#define COL_ICE        0xCADCFCu

/* Re-use a few helpers from kernel_mb2.c via simple extern decls. The
 * boot_info struct + the serial helpers + the fb text helpers live
 * in kernel_mb2.c; we add weak decls here so the linker can resolve
 * them without us duplicating definitions. */
extern void serial_puts_x(const char *s);
extern void serial_put_hex64_x(uint64_t v);
extern int  fb_present_x(void);

extern void fb_fill_x(uint32_t color);
extern void fb_rect_x(uint32_t x0, uint32_t y0, uint32_t w, uint32_t h, uint32_t color);
extern uint32_t fb_puts_x(uint32_t x, uint32_t y, const char *s, uint32_t color, int scale);
extern uint32_t fb_put_hex64_x(uint32_t x, uint32_t y, uint64_t v, uint32_t color, int scale);
extern uint32_t fb_put_u32_x(uint32_t x, uint32_t y, uint32_t v, uint32_t color, int scale);
extern uint32_t fb_width_x(void);
extern uint32_t fb_height_x(void);

/* Ring-3 fault handling: a fault from CPL 3 kills the user task instead of
 * panicking the kernel (console + task hooks). */
extern void        console_puts(const char *s);
extern void        console_put_hex64(uint64_t v);
extern void        console_set_color(uint32_t rgb);
extern uint64_t    console_lock(void);        /* see console.h — masks IRQs */
extern void        console_unlock(uint64_t f);
extern void        task_exit(void);
extern const char *task_current_name(void);

/* ─── reading a fault, instead of just announcing one ───────────────
 *
 * The panic screen used to print vector, error code, RIP, RSP, RFLAGS and
 * RAX..RDX. For a #PF that is nearly everything EXCEPT the one number anybody
 * needs: the address that was touched. It is in CR2, the handler never read
 * it, and "a page fault happened somewhere" is not a bug report.
 *
 * The other half is the stack. RIP alone says which function died; the qwords
 * at RSP say who called it, and on a kernel with no debugger that call chain
 * is the whole diagnosis.
 *
 * READING THE STACK CAN ITSELF FAULT, and that is the hazard that has to be
 * handled rather than hoped about. A trashed RSP is a common CAUSE of the
 * panic, and dereferencing it from in here is a second fault inside the fault
 * handler — a double fault, which loses the panic entirely and leaves a
 * triple-fault reboot loop with nothing printed. A diagnostic that destroys
 * the diagnosis is worse than no diagnostic.
 *
 * So every address is checked before it is read: canonical, aligned, and
 * actually PRESENT according to a walk of the live page tables. That walk is
 * read-only, takes no locks, writes nothing and flushes nothing, which is all
 * a panic handler is allowed to do.
 */

#define PTE_P        (1ull << 0)
#define PTE_PS       (1ull << 7)   /* this entry IS a page, not a table */
#define PTE_ADDR     0x000FFFFFFFFFF000ull

/* How far boot/multiboot2.S identity-mapped. A page table's physical address
 * is used here AS a kernel pointer, which is only valid inside that map, so a
 * table pointer past the limit must not be followed. Same runtime derivation
 * as pmm.c, from the same flag the boot code sets. */
extern uint64_t pdpe1gb_used;

static uint64_t idmap_limit_x(void) {
    return pdpe1gb_used ? (512ull << 30) : 0x100000000ull;
}

static int table_ok(uint64_t phys) {
    return phys != 0 && phys < idmap_limit_x() && (phys & 0xFFFull) == 0;
}

/* Is `va` backed by a present page in the CURRENTLY LOADED address space?
 *
 * From CR3, not from the boot PML4: a ring-3 task runs on its own per-process
 * page tables, and a panic can arrive while one of those is loaded. Walking
 * the wrong tree would report a mapped stack as unmapped (so we would print
 * nothing useful) or, far worse, an unmapped one as mapped. */
static int page_present(uint64_t va) {
    /* Non-canonical first. Bits 63:48 must all equal bit 47; touching an
     * address where they do not is a #GP, not a #PF, and from inside this
     * handler that is still a double fault. */
    uint64_t hi = va >> 47;
    if (hi != 0 && hi != 0x1FFFFull) return 0;

    uint64_t cr3;
    __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
    uint64_t t_phys = cr3 & PTE_ADDR;
    if (!table_ok(t_phys)) return 0;

    const uint64_t *t = (const uint64_t *)(uintptr_t)t_phys;
    uint64_t e = t[(va >> 39) & 0x1FF];              /* PML4E */
    if (!(e & PTE_P) || !table_ok(e & PTE_ADDR)) return 0;

    t = (const uint64_t *)(uintptr_t)(e & PTE_ADDR);
    e = t[(va >> 30) & 0x1FF];                       /* PDPTE */
    if (!(e & PTE_P)) return 0;
    if (e & PTE_PS) return 1;                        /* a 1 GiB page */
    if (!table_ok(e & PTE_ADDR)) return 0;

    t = (const uint64_t *)(uintptr_t)(e & PTE_ADDR);
    e = t[(va >> 21) & 0x1FF];                       /* PDE */
    if (!(e & PTE_P)) return 0;
    if (e & PTE_PS) return 1;                        /* a 2 MiB page */
    if (!table_ok(e & PTE_ADDR)) return 0;

    t = (const uint64_t *)(uintptr_t)(e & PTE_ADDR);
    return (t[(va >> 12) & 0x1FF] & PTE_P) != 0;     /* PTE */
}

/* One qword off the stack, or 0 and *ok = 0. Checked per qword rather than
 * once for the whole block, which costs four table reads and handles a run
 * that straddles a page boundary — where the first half is readable and the
 * second half is not — for free. */
static uint64_t peek_qword(uint64_t va, int *ok) {
    if ((va & 7u) || !page_present(va)) { *ok = 0; return 0; }
    *ok = 1;
    return *(const volatile uint64_t *)(uintptr_t)va;
}

/* How many qwords of stack to show. Eight is the depth at which a call chain
 * usually becomes obvious and still fits on a photographed screen. */
#define PANIC_STACK_WORDS 8

/* The page-fault error code, in words.
 *
 * Five bits, and they turn "a page fault" into a sentence. Bit 0 inverted is
 * the one people misread: SET means the page was present and the access was
 * not allowed, CLEAR means there was nothing mapped there at all — opposite
 * causes, and a null-pointer dereference versus a permission bug is the first
 * fork in every diagnosis. Written out so nobody has to remember. */
static void put_pf_reason(uint64_t ec) {
    serial_puts_x((ec & 1) ? "protection violation" : "page not present");
    serial_puts_x((ec & 2) ? ", on a WRITE" : ", on a READ");
    serial_puts_x((ec & 4) ? ", from ring 3" : ", from ring 0");
    if (ec & 8)  serial_puts_x(", reserved bit set in a page table");
    if (ec & 16) serial_puts_x(", on an INSTRUCTION FETCH");
}

static const char *exception_name(uint32_t v) {
    static const char *names[32] = {
        "#DE divide-by-zero",     "#DB debug",              "NMI",
        "#BP breakpoint",         "#OF overflow",           "#BR bound-range",
        "#UD invalid opcode",     "#NM device not avail",   "#DF double fault",
        "(coproc seg overrun)",   "#TS invalid TSS",        "#NP segment not present",
        "#SS stack-segment",      "#GP general protection", "#PF page fault",
        "(reserved 15)",          "#MF x87 FPU error",      "#AC alignment check",
        "#MC machine check",      "#XF SIMD FPU",           "#VE virtualization",
        "#CP control protection", "(reserved 22)",          "(reserved 23)",
        "(reserved 24)",          "(reserved 25)",          "(reserved 26)",
        "(reserved 27)",          "(reserved 28)",          "#HV hypervisor",
        "#VC VMM comm",           "(reserved 31)",
    };
    if (v < 32) return names[v];
    return "(unknown)";
}

void isr_handler(struct registers *r) {
    /* CR2 FIRST, before anything else runs.
     *
     * CR2 holds the address a page fault touched, and it is live state: the
     * next page fault anywhere overwrites it. Nothing below is supposed to
     * fault, but "supposed to" is exactly the assumption a panic handler
     * cannot make — we are here because something already went wrong. Reading
     * it as the first statement costs one instruction and makes the number
     * trustworthy no matter what the rest of this function does. It is only
     * MEANINGFUL for vector 14; harmless, and reported as such, otherwise. */
    uint64_t cr2;
    __asm__ volatile("mov %%cr2, %0" : "=r"(cr2));
    const int is_pf = (r->vector == 14);

    /* Did the fault come from RING 3? In long mode every interrupt pushes
     * CS, and a user code selector has RPL 3. If so, this is a misbehaving
     * USER program (bad pointer, privileged instruction, divide-by-zero,
     * ...) — NOT a kernel bug. Kill that task and keep the kernel alive;
     * this is exactly the isolation guarantee ring 3 buys us. */
    if ((r->cs & 3) == 3) {
        serial_puts_x("\n[ring3 fault] ");
        serial_puts_x(exception_name((uint32_t)r->vector));
        serial_puts_x(" from user task - killing it, kernel survives\n");
        /* WHERE it faulted, and why. A user program that dies is the normal,
         * designed outcome of ring-3 isolation, but "it died" is not enough to
         * fix the program — the address it touched and the reason it was
         * refused are, and both were being thrown away. */
        serial_puts_x("              RIP = ");
        serial_put_hex64_x(r->rip);
        if (is_pf) {
            serial_puts_x(", CR2 = ");
            serial_put_hex64_x(cr2);
            serial_puts_x("\n              ");
            put_pf_reason(r->error_code);
        }
        serial_puts_x("\n");

        /* One line, six calls — lock the run so the shell can't interleave
         * with the kill notice, and so the red doesn't leak onto someone
         * else's text. This lock is the interrupt flag saved and restored, so
         * arriving here from a fault that hit WHILE a task held it is fine:
         * we nest, we print, we put back what we found. There is no lock word
         * to be stuck holding, which is exactly why it can't wedge the box.
         * Unlock before task_exit() — that call never returns. */
        uint64_t cf = console_lock();
        console_set_color(0xF87171u);   /* red */
        console_puts("\n[kernel] user task '");
        console_puts(task_current_name());
        console_puts("' killed: ");
        console_puts(exception_name((uint32_t)r->vector));
        /* The faulting address on screen too. Somebody running a program they
         * wrote wants to know which pointer was bad without going to find the
         * serial log — and on a machine booted from a USB stick there IS no
         * serial log. */
        if (is_pf) {
            console_puts(" at ");
            console_put_hex64(cr2);
        }
        console_puts(" (ring-3 isolation held)\n");
        console_set_color(0xFFFFFFu);
        console_unlock(cf);

        task_exit();   /* marks the task DONE, schedules away — never returns */
        for (;;) __asm__ volatile("hlt");   /* unreachable belt-and-suspenders */
    }

    /* Serial first - it works even if framebuffer is wedged. */
    serial_puts_x("\n!!! KERNEL PANIC !!!\n");
    serial_puts_x("vector  = ");
    serial_put_hex64_x(r->vector);
    serial_puts_x("\nname    = ");
    serial_puts_x(exception_name((uint32_t)r->vector));
    serial_puts_x("\nerror   = ");
    serial_put_hex64_x(r->error_code);
    /* CR2 and the error code in words, right at the top where a reader looks
     * first. For a #PF this pair is the diagnosis; everything below it is
     * supporting detail. For every other vector CR2 holds whatever the last
     * page fault left there, so it is printed as "(stale)" rather than
     * omitted — a number that is there and labelled wrong wastes an hour, and
     * a number that is missing makes people wonder if the handler ran. */
    if (is_pf) {
        serial_puts_x("\nCR2     = ");
        serial_put_hex64_x(cr2);
        serial_puts_x("   <- the address that faulted\nreason  = ");
        put_pf_reason(r->error_code);
    } else {
        serial_puts_x("\nCR2     = ");
        serial_put_hex64_x(cr2);
        serial_puts_x("   (stale - this is not a page fault)");
    }
    serial_puts_x("\nRIP     = ");
    serial_put_hex64_x(r->rip);
    serial_puts_x("\nCS      = ");
    serial_put_hex64_x(r->cs);
    serial_puts_x("\nRFLAGS  = ");
    serial_put_hex64_x(r->rflags);
    serial_puts_x("\nRSP     = ");
    serial_put_hex64_x(r->rsp);
    serial_puts_x("\nRAX     = ");
    serial_put_hex64_x(r->rax);
    serial_puts_x("\nRBX     = ");
    serial_put_hex64_x(r->rbx);
    serial_puts_x("\nRCX     = ");
    serial_put_hex64_x(r->rcx);
    serial_puts_x("\nRDX     = ");
    serial_put_hex64_x(r->rdx);

    /* The stack. RIP says which function died; these say who called it, and
     * on a kernel with no debugger that chain IS the diagnosis. Return
     * addresses look like 0x00000000001xxxxx here — the kernel loads at 1 MiB
     * — so they stand out from data by eye.
     *
     * Each qword is validated before it is read, so a trashed RSP prints
     * "unreadable" instead of double-faulting and taking the whole panic with
     * it. The address is shown on every line: the point is to be able to tell
     * WHERE it stopped being readable. */
    serial_puts_x("\nstack at RSP:\n");
    for (int i = 0; i < PANIC_STACK_WORDS; i++) {
        uint64_t a = r->rsp + (uint64_t)i * 8;
        int ok = 0;
        uint64_t v = peek_qword(a, &ok);
        serial_puts_x("  [");
        serial_put_hex64_x(a);
        serial_puts_x("] = ");
        if (ok) serial_put_hex64_x(v);
        else    serial_puts_x("<unreadable - not mapped, or RSP is bad>");
        serial_puts_x("\n");
        if (!ok) break;        /* nothing above a hole is worth printing */
    }
    serial_puts_x("--- halt ---\n");

    /* Then framebuffer panic screen. */
    if (fb_present_x()) {
        fb_fill_x(COL_PANIC_BG);
        /* Orange accent bar across the top. */
        fb_rect_x(0, 0, fb_width_x(), 18, COL_PANIC_ACC);

        fb_puts_x(60,  60,  "PANIC",                 COL_WHITE, 6);
        fb_puts_x(60,  170, "kernel exception",      COL_ICE,   2);

        uint32_t sy = 230;
        int s = 2;
        int rowh = FONT_HEIGHT * s + 4;

        int row = 0;
        fb_puts_x(60, sy,                  "vector:", COL_PANIC_ACC, s);
        fb_puts_x(220, sy,                 exception_name((uint32_t)r->vector), COL_WHITE, s);

        row++;
        fb_puts_x(60, sy + rowh*row,       "error:",  COL_PANIC_ACC, s);
        fb_put_hex64_x(220, sy + rowh*row, r->error_code, COL_WHITE, s);

        /* CR2 goes HERE, second, above RIP — on a page fault it is the number
         * the person photographing this screen actually needs. Only shown for
         * vector 14; on any other vector it holds a leftover from some earlier
         * fault and putting that on screen would send someone chasing an
         * address that has nothing to do with the crash. */
        if (is_pf) {
            row++;
            fb_puts_x(60, sy + rowh*row,       "CR2:",  COL_PANIC_ACC, s);
            fb_put_hex64_x(220, sy + rowh*row, cr2, COL_WHITE, s);
        }

        row++;
        fb_puts_x(60, sy + rowh*row,       "RIP:",    COL_PANIC_ACC, s);
        fb_put_hex64_x(220, sy + rowh*row, r->rip, COL_WHITE, s);

        row++;
        fb_puts_x(60, sy + rowh*row,       "RSP:",    COL_PANIC_ACC, s);
        fb_put_hex64_x(220, sy + rowh*row, r->rsp, COL_WHITE, s);

        row++;
        fb_puts_x(60, sy + rowh*row,       "RFLAGS:", COL_PANIC_ACC, s);
        fb_put_hex64_x(220, sy + rowh*row, r->rflags, COL_WHITE, s);

        row++;
        fb_puts_x(60, sy + rowh*row,       "RAX:",    COL_PANIC_ACC, s);
        fb_put_hex64_x(220, sy + rowh*row, r->rax, COL_WHITE, s);

        row++;
        fb_puts_x(60, sy + rowh*row,       "RBX:",    COL_PANIC_ACC, s);
        fb_put_hex64_x(220, sy + rowh*row, r->rbx, COL_WHITE, s);

        row++;
        fb_puts_x(60, sy + rowh*row,       "RCX:",    COL_PANIC_ACC, s);
        fb_put_hex64_x(220, sy + rowh*row, r->rcx, COL_WHITE, s);

        row++;
        fb_puts_x(60, sy + rowh*row,       "RDX:",    COL_PANIC_ACC, s);
        fb_put_hex64_x(220, sy + rowh*row, r->rdx, COL_WHITE, s);

        uint32_t fy = fb_height_x() - FONT_HEIGHT*2 - 20;

        /* ── the stack, in a 4-wide grid at scale 1 ──
         *
         * Scale 1 and four columns because of WIDTH, not taste. A 64-bit hex
         * number at scale 2 is 16 chars * 16 px = 256 px, so eight of them
         * down the left column needs vertical room this screen does not have
         * at 800x600 — the footer would be overwritten. At scale 1 each cell
         * is 128 px of digits in a 180 px column, so four columns end at
         * 60 + 540 + 128 = 728 px and fit inside the narrowest mode the
         * kernel will accept. Two rows of four is the whole dump.
         *
         * Clipped by HEIGHT too: nothing is drawn that would land on or below
         * the footer. The serial log always has all eight either way, so a
         * short screen loses nothing that is not recorded elsewhere. */
        uint32_t stack_y = sy + rowh*(row + 1) + 8;
        int rowh1 = FONT_HEIGHT + 4;
        if (stack_y + (uint32_t)(rowh1 * 3) < fy) {
            fb_puts_x(60, stack_y, "stack at RSP (who called the code at RIP):",
                      COL_PANIC_ACC, 1);
            for (int i = 0; i < PANIC_STACK_WORDS; i++) {
                uint32_t cx = 60 + (uint32_t)(i % 4) * 180;
                uint32_t cy = stack_y + (uint32_t)(1 + i / 4) * (uint32_t)rowh1;
                if (cy + (uint32_t)rowh1 >= fy) break;
                int ok = 0;
                uint64_t v = peek_qword(r->rsp + (uint64_t)i * 8, &ok);
                if (ok) fb_put_hex64_x(cx, cy, v, COL_WHITE, 1);
                else    fb_puts_x(cx, cy, "unreadable", COL_ICE, 1);
            }
        }

        fb_puts_x(60, fy, "system halted - power-cycle to recover",
                  COL_ICE, 2);
    }

    /* Halt forever. */
    for (;;) __asm__ volatile("cli; hlt");
}
