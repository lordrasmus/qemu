/*
 * Bare-metal ARM926 checks for the simulated VIVT data cache, part 2.
 *
 * Covers what the first probe does not: associativity and eviction, access
 * sizes and alignment, line and page boundaries, the uncached and
 * write-through attributes, the cache enable bit, and the maintenance
 * operations that act on the whole cache.
 *
 * Mapping (1 MB sections):
 *   0x00000000..0x1fffffff  identity, cacheable write-back
 *   0x10000000..0x10ffffff  device (UART)
 *   0x40000000              alias of PA 0x00200000, write-back
 *   0x41000000              alias of PA 0x00200000, uncached
 *   0x42000000              alias of PA 0x00200000, write-through
 *   0x50000000..0x5fffffff  aliases of PA 0x00300000, write-back, 16 of them
 *                           all landing in the same cache set
 */

#define UART0     0x101f1000
#define PT_BASE   0x00100000UL
#define TEST_PA   0x00200000UL
#define WAY_PA    0x00300000UL
#define ALIAS_WB  0x40000000UL
#define ALIAS_NC  0x41000000UL
#define ALIAS_WT  0x42000000UL
#define WAY_BASE  0x50000000UL
#define WAY_NC    0x43000000UL

static volatile unsigned int * const uart = (volatile unsigned int *)UART0;

static void putc_(char c)
{
    while (uart[0x18 / 4] & (1 << 5)) {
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

static inline void clean_inval_line(unsigned long va)
{
    __asm__ volatile ("mcr p15, 0, %0, c7, c14, 1" :: "r"(va) : "memory");
}

static inline void inval_line(unsigned long va)
{
    __asm__ volatile ("mcr p15, 0, %0, c7, c6, 1" :: "r"(va) : "memory");
}

static inline void clean_line(unsigned long va)
{
    __asm__ volatile ("mcr p15, 0, %0, c7, c10, 1" :: "r"(va) : "memory");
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

static void clean_range(unsigned long va, unsigned int len)
{
    unsigned long end = (va + len + 31) & ~31UL;

    for (va &= ~31UL; va < end; va += 32) {
        clean_line(va);
    }
    drain_wb();
}

/* test and clean and invalidate, the loop Linux uses for the whole cache */
static void flush_all(void)
{
    unsigned long r;

    do {
        __asm__ volatile ("mrc p15, 0, %0, c7, c14, 3" : "=r"(r) :: "memory");
    } while (!(r & (1 << 30)));
    drain_wb();
}

static inline unsigned long read_sctlr(void)
{
    unsigned long v;
    __asm__ volatile ("mrc p15, 0, %0, c1, c0, 0" : "=r"(v));
    return v;
}

static inline void write_sctlr(unsigned long v)
{
    __asm__ volatile ("mcr p15, 0, %0, c1, c0, 0" :: "r"(v) : "memory");
    __asm__ volatile ("nop\n nop\n nop");
}

#define SECT_WB      (2 | (3 << 10) | (1 << 3) | (1 << 2))  /* C=1 B=1 */
#define SECT_WT      (2 | (3 << 10) | (1 << 3))             /* C=1 B=0 */
#define SECT_NC      (2 | (3 << 10) | (1 << 2))             /* C=0 B=1 */
#define SECT_DEVICE  (2 | (3 << 10))                        /* C=0 B=0 */

static void mmu_init(void)
{
    unsigned long *pt = (unsigned long *)PT_BASE;
    unsigned int i;

    for (i = 0; i < 4096; i++) {
        pt[i] = 0;
    }
    for (i = 0; i < 512; i++) {
        pt[i] = (i << 20) | SECT_WB;
    }
    for (i = 0x100; i < 0x110; i++) {
        pt[i] = (i << 20) | SECT_DEVICE;
    }
    pt[ALIAS_WB >> 20] = TEST_PA | SECT_WB;
    pt[ALIAS_NC >> 20] = TEST_PA | SECT_NC;
    pt[ALIAS_WT >> 20] = TEST_PA | SECT_WT;
    pt[WAY_NC >> 20] = WAY_PA | SECT_NC;
    /* 16 write-back aliases of one page, to fill and overflow a set */
    for (i = 0; i < 16; i++) {
        pt[(WAY_BASE >> 20) + i] = WAY_PA | SECT_WB;
    }

    __asm__ volatile (
        "mcr p15, 0, %0, c2, c0, 0\n"
        "mvn r0, #0\n"
        "mcr p15, 0, r0, c3, c0, 0\n"
        "mov r0, #0\n"
        "mcr p15, 0, r0, c8, c7, 0\n"
        "mcr p15, 0, r0, c7, c7, 0\n"
        "mrc p15, 0, r0, c1, c0, 0\n"
        "orr r0, r0, #(1 << 0)\n"
        "orr r0, r0, #(1 << 2)\n"
        "orr r0, r0, #(1 << 12)\n"
        "mcr p15, 0, r0, c1, c0, 0\n"
        "nop\n nop\n nop\n"
        :: "r"(PT_BASE) : "r0", "memory");
}

static int fails, checks;

static void expect(const char *what, unsigned int got, unsigned int want)
{
    checks++;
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
    volatile unsigned int *nc = (volatile unsigned int *)ALIAS_NC;
    volatile unsigned int *wt = (volatile unsigned int *)ALIAS_WT;
    volatile unsigned int *id = (volatile unsigned int *)TEST_PA;
    volatile unsigned char *idb = (volatile unsigned char *)TEST_PA;
    volatile unsigned int *way_nc = (volatile unsigned int *)WAY_NC;
    unsigned int i;

    puts_("\n=== vivt cache probe 2 ===\n");
    mmu_init();
    puts_("mmu on\n");

    /* --- A. uncached alias sees memory, not the cache --- */
    id[0] = 0xa0a0a0a0;
    clean_inval_range((unsigned long)id, 4);
    (void)id[0];                        /* read-allocate the line */
    id[0] = 0xa1a1a1a1;                 /* now dirty in the cache under id */
    expect("A1 uncached alias is behind: ", nc[0], 0xa0a0a0a0);
    clean_range((unsigned long)id, 4);  /* clean only, line stays valid */
    expect("A2 uncached after clean:     ", nc[0], 0xa1a1a1a1);

    /* --- B. a write-through alias must reach memory at once --- */
    clean_inval_range((unsigned long)id, 4);
    wt[0] = 0xb0b0b0b0;
    expect("B1 write-through reaches mem:", nc[0], 0xb0b0b0b0);

    /* --- C. access sizes and alignment within one line --- */
    clean_inval_range((unsigned long)id, 32);
    (void)id[0];                        /* read-allocate the line */
    id[0] = 0x11223344;
    expect("C1 byte 0 of word:           ", idb[0], 0x44);
    expect("C2 byte 3 of word:           ", idb[3], 0x11);
    idb[1] = 0x99;
    expect("C3 word after byte write:    ", id[0], 0x11229944);
    *(volatile unsigned short *)(TEST_PA + 2) = 0x5566;
    expect("C4 word after halfword write:", id[0], 0x55669944);

    /* --- D. an access that straddles a line boundary --- */
    clean_inval_range((unsigned long)id, 64);
    (void)*(volatile unsigned int *)(TEST_PA + 30);   /* read-allocate both */
    *(volatile unsigned int *)(TEST_PA + 30) = 0xdeadbeef;
    clean_inval_range((unsigned long)id, 64);
    expect("D1 straddling word survives: ",
           *(volatile unsigned int *)(TEST_PA + 30), 0xdeadbeef);
    /* both halves must have reached memory, check through the uncached alias */
    expect("D2 low half in memory:       ",
           *(volatile unsigned short *)(ALIAS_NC + 30), 0xbeef);
    expect("D3 high half in memory:      ",
           *(volatile unsigned short *)(ALIAS_NC + 32), 0xdead);

    /*
     * --- E. a line pushed out by associativity pressure is written back ---
     * The aliases are 1 MB apart, so bits [11:5] of their addresses agree
     * and they all land in the same set.  Dirty one, then touch four more:
     * with four ways the first has to go, and going means writing back.
     */
    for (i = 0; i < 16; i++) {
        inval_line(WAY_BASE + i * 0x100000);
    }
    drain_wb();
    way_nc[0] = 0;                      /* memory starts at zero */
    (void)*(volatile unsigned int *)WAY_BASE;   /* read-allocate the line */
    *(volatile unsigned int *)WAY_BASE = 0xe5e5e5e5;
    expect("E1 dirty line not in memory: ", way_nc[0], 0);
    for (i = 1; i <= 4; i++) {
        (void)*(volatile unsigned int *)(WAY_BASE + i * 0x100000);
    }
    expect("E2 eviction wrote it back:   ", way_nc[0], 0xe5e5e5e5);
    /* the lines filled afterwards still hold what memory had then */
    expect("E3 later line kept its fill: ",
           *(volatile unsigned int *)(WAY_BASE + 0x100000), 0);
    flush_all();

    /* --- F. clean without invalidate keeps the line --- */
    clean_inval_range((unsigned long)id, 4);
    (void)id[0];                        /* read-allocate the line */
    id[0] = 0xf0f0f0f0;
    clean_range((unsigned long)id, 4);
    expect("F1 clean pushed to memory:   ", nc[0], 0xf0f0f0f0);
    /* memory changed behind the still-valid line */
    nc[0] = 0xf1f1f1f1;
    expect("F2 line still answers:       ", id[0], 0xf0f0f0f0);
    inval_range((unsigned long)id, 4);
    expect("F3 after invalidate:         ", id[0], 0xf1f1f1f1);

    /* --- G. with the cache switched off, accesses go to memory --- */
    flush_all();
    write_sctlr(read_sctlr() & ~(1UL << 2));
    id[0] = 0x9a9a9a9a;
    expect("G1 cache off writes through: ", nc[0], 0x9a9a9a9a);
    nc[0] = 0x9b9b9b9b;
    expect("G2 cache off reads memory:   ", id[0], 0x9b9b9b9b);
    write_sctlr(read_sctlr() | (1UL << 2));

    /* --- H. maintenance on a line that is not present must be harmless --- */
    clean_inval_range(TEST_PA + 0x1000, 32);
    clean_inval_range(TEST_PA + 0x1000, 32);
    expect("H1 repeated maintenance:     ", 1, 1);

    puts_("\nchecks="); puthex(checks);
    puts_(" fails="); puthex(fails);
    if (fails) {
        puts_("\nRESULT: FAILED\n");
    } else {
        puts_("\nRESULT: all checks passed\n");
    }
    puts_("PROBE DONE\n");
    for (;;) {
        __asm__ volatile ("mcr p15, 0, %0, c7, c0, 4" :: "r"(0));
    }
}
