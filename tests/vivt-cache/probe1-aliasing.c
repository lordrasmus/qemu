/*
 * Bare-metal ARM926 probe for the simulated VIVT data cache.
 *
 * versatilepb: RAM at 0x00000000, PL011 UART at 0x101f1000.
 *
 * Builds a one-level page table with 1 MB sections:
 *   0x00000000..   identity, cacheable  (code, stack, page table)
 *   0x10000000..   identity, device     (UART)
 *   0x40000000     alias of physical 0x00200000, cacheable
 *   0x00200000     is also mapped identity above, so one physical page has
 *                  two cached virtual aliases, which is the situation a
 *                  virtually indexed cache gets wrong without maintenance.
 */

#define UART0 0x101f1000
#define PT_BASE   0x00100000UL      /* 16 KB aligned, inside RAM */
#define TEST_PA   0x00200000UL
#define ALIAS_VA  0x40000000UL

static volatile unsigned int * const uart = (volatile unsigned int *)UART0;

static void putc_(char c)
{
    while (uart[0x18 / 4] & (1 << 5)) {     /* UARTFR, TXFF */
        ;
    }
    uart[0] = c;
}

static void puts_(const char *s)
{
    while (*s) {
        if (*s == '\n') {
            putc_('\r');
        }
        putc_(*s++);
    }
}

static void puthex(unsigned int v)
{
    const char *h = "0123456789abcdef";
    int i;

    for (i = 28; i >= 0; i -= 4) {
        putc_(h[(v >> i) & 0xf]);
    }
}

/* ---- cache maintenance, ARM926 ---- */
static inline void clean_inval_line(unsigned long va)
{
    __asm__ volatile ("mcr p15, 0, %0, c7, c14, 1" :: "r"(va) : "memory");
}

static inline void inval_line(unsigned long va)
{
    __asm__ volatile ("mcr p15, 0, %0, c7, c6, 1" :: "r"(va) : "memory");
}

static inline void drain_wb(void)
{
    unsigned long z = 0;
    __asm__ volatile ("mcr p15, 0, %0, c7, c10, 4" :: "r"(z) : "memory");
}

static void clean_inval_range(unsigned long va, unsigned int len)
{
    unsigned long end = (va + len + 31) & ~31UL;

    for (va &= ~31UL; va < end; va += 32) {
        clean_inval_line(va);
    }
    drain_wb();
}

static void inval_range(unsigned long va, unsigned int len)
{
    unsigned long end = (va + len + 31) & ~31UL;

    for (va &= ~31UL; va < end; va += 32) {
        inval_line(va);
    }
    drain_wb();
}

/* ---- MMU ---- */
#define SECT_CACHED   (2 | (3 << 10) | (1 << 3) | (1 << 2))  /* AP=11, C=1, B=1 */
#define SECT_DEVICE   (2 | (3 << 10))                        /* AP=11, C=0, B=0 */

static void mmu_init(void)
{
    unsigned long *pt = (unsigned long *)PT_BASE;
    unsigned int i;

    for (i = 0; i < 4096; i++) {
        pt[i] = 0;
    }
    /* identity map the low 512 MB, cacheable */
    for (i = 0; i < 512; i++) {
        pt[i] = (i << 20) | SECT_CACHED;
    }
    /* UART and the rest of the peripheral window, device */
    for (i = 0x100; i < 0x110; i++) {
        pt[i] = (i << 20) | SECT_DEVICE;
    }
    /* the alias: VA 0x40000000 -> PA TEST_PA, cacheable */
    pt[ALIAS_VA >> 20] = TEST_PA | SECT_CACHED;

    __asm__ volatile (
        "mcr p15, 0, %0, c2, c0, 0\n"       /* TTBR0 */
        "mvn r0, #0\n"
        "mcr p15, 0, r0, c3, c0, 0\n"       /* DACR: manager everywhere */
        "mov r0, #0\n"
        "mcr p15, 0, r0, c8, c7, 0\n"       /* invalidate TLBs */
        "mcr p15, 0, r0, c7, c7, 0\n"       /* invalidate caches */
        "mrc p15, 0, r0, c1, c0, 0\n"
        "orr r0, r0, #(1 << 0)\n"           /* M: MMU */
        "orr r0, r0, #(1 << 2)\n"           /* C: D-cache */
        "orr r0, r0, #(1 << 12)\n"          /* I: I-cache */
        "mcr p15, 0, r0, c1, c0, 0\n"
        "nop\n nop\n nop\n"
        :: "r"(PT_BASE) : "r0", "memory");
}

static int fails;

static void expect(const char *what, unsigned int got, unsigned int want)
{
    puts_(what);
    puts_(" got=0x"); puthex(got);
    puts_(" want=0x"); puthex(want);
    if (got == want) {
        puts_("  OK\n");
    } else {
        puts_("  FAIL\n");
        fails++;
    }
}

void main_(void)
{
    volatile unsigned int *ident = (volatile unsigned int *)TEST_PA;
    volatile unsigned int *alias = (volatile unsigned int *)ALIAS_VA;

    puts_("\n=== vivt cache probe ===\n");
    mmu_init();
    puts_("mmu on\n");

    /* Put a known value in memory through one alias and push it out. */
    ident[0] = 0x11111111;
    clean_inval_range((unsigned long)ident, 4);
    inval_range((unsigned long)alias, 4);
    expect("baseline, both aliases agree:", alias[0], 0x11111111);

    /*
     * 1. Write through the identity mapping without maintenance.  The line
     *    is dirty in the cache under that virtual address; the alias has a
     *    line of its own, so it must still read the old value.
     */
    inval_range((unsigned long)alias, 4);   /* alias line out of the way */
    (void)ident[0];                         /* read-allocate: the cache only
                                             * takes a line on a read miss */
    ident[0] = 0x22222222;
    expect("1 alias without maintenance:", alias[0], 0x11111111);

    /*
     * 2. Clean the writing alias, drop the reading one, read again: now it
     *    has to see the new value.
     */
    clean_inval_range((unsigned long)ident, 4);
    inval_range((unsigned long)alias, 4);
    expect("2 alias after maintenance:  ", alias[0], 0x22222222);

    /*
     * 3. The other direction: write through the alias, read through the
     *    identity mapping.
     */
    inval_range((unsigned long)ident, 4);
    (void)alias[0];                         /* read-allocate */
    alias[0] = 0x33333333;
    expect("3 ident without maintenance:", ident[0], 0x22222222);
    clean_inval_range((unsigned long)alias, 4);
    inval_range((unsigned long)ident, 4);
    expect("4 ident after maintenance:  ", ident[0], 0x33333333);

    /*
     * 5. A dirty line that is dropped instead of cleaned must lose its data.
     */
    clean_inval_range((unsigned long)ident, 4);
    (void)ident[0];                         /* read-allocate */
    ident[0] = 0x44444444;
    inval_range((unsigned long)ident, 4);   /* discard, do not write back */
    expect("5 discarded dirty line:     ", ident[0], 0x33333333);

    if (fails) {
        puts_("\nRESULT: "); puthex(fails); puts_(" FAILED\n");
    } else {
        puts_("\nRESULT: all checks passed\n");
    }
    puts_("PROBE DONE\n");
    for (;;) {
        __asm__ volatile ("mcr p15, 0, %0, c7, c0, 4" :: "r"(0));
    }
}
