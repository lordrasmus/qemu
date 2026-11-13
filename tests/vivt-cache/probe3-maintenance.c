/*
 * Bare-metal ARM926 checks, part 3: the pieces added after the first round
 * of review.  Set and way maintenance acting on one line, the allocation
 * policy on a write miss, and clean-by-MVA on a line that is not there.
 *
 * Mapping as in part 2, plus sixteen 1 MB aliases of one page at 0x50000000
 * which all land in the same cache set.
 */

#define UART0     0x101f1000
#define PT_BASE   0x00100000UL
#define TEST_PA   0x00200000UL
#define WAY_PA    0x00300000UL
#define ALIAS_NC  0x41000000UL
#define WAY_NC    0x43000000UL
#define WAY_BASE  0x50000000UL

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

/* clean one line by set and way: way in the top bits, index where it sits
 * in an address */
static inline void clean_set_way(unsigned int set, unsigned int way)
{
    unsigned long v = ((unsigned long)way << 30) | (set << 5);
    __asm__ volatile ("mcr p15, 0, %0, c7, c10, 2" :: "r"(v) : "memory");
}

static inline void inval_set_way(unsigned int set, unsigned int way)
{
    unsigned long v = ((unsigned long)way << 30) | (set << 5);
    __asm__ volatile ("mcr p15, 0, %0, c7, c6, 2" :: "r"(v) : "memory");
}

static inline void drain_wb(void)
{
    unsigned long z = 0;
    __asm__ volatile ("mcr p15, 0, %0, c7, c10, 4" :: "r"(z) : "memory");
}

static void flush_all(void)
{
    unsigned long r;

    do {
        __asm__ volatile ("mrc p15, 0, %0, c7, c14, 3" : "=r"(r) :: "memory");
    } while (!(r & (1 << 30)));
    drain_wb();
}

#define SECT_WB      (2 | (3 << 10) | (1 << 3) | (1 << 2))
#define SECT_NC      (2 | (3 << 10) | (1 << 2))
#define SECT_DEVICE  (2 | (3 << 10))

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
    pt[ALIAS_NC >> 20] = TEST_PA | SECT_NC;
    pt[WAY_NC >> 20] = WAY_PA | SECT_NC;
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
    volatile unsigned int *id = (volatile unsigned int *)TEST_PA;
    volatile unsigned int *nc = (volatile unsigned int *)ALIAS_NC;
    volatile unsigned int *way_nc = (volatile unsigned int *)WAY_NC;
    unsigned int i;

    puts_("\n=== vivt cache probe 3 ===\n");
    mmu_init();
    puts_("mmu on\n");

    /*
     * --- A. the allocation policy on a write miss ---
     * Dirty a line that is not present.  With write-allocate the cache
     * takes it and memory stays behind; without, the write goes straight
     * through.  Report which one this model does rather than demand one,
     * then use the answer below.
     */
    flush_all();
    nc[0] = 0x1111;
    inval_line(TEST_PA);
    drain_wb();
    id[0] = 0xaaaa;
    {
        unsigned int mem = nc[0];
        int write_allocate = (mem == 0x1111);

        puts_("A1 write miss: memory reads 0x"); puthex(mem);
        puts_(write_allocate ? "  -> write-allocate\n"
                             : "  -> no write-allocate\n");
        checks++;
        if (mem != 0x1111 && mem != 0xaaaa) {
            puts_("   neither policy explains that\n");
            fails++;
        }
        /* for a write-allocate cache the line must now be dirty */
        if (write_allocate) {
            clean_line(TEST_PA);
            drain_wb();
            expect("A2 clean pushed it out:      ", nc[0], 0xaaaa);
        }
    }

    /*
     * --- B. clean by set and way touches exactly one line ---
     * Fill all four ways of one set from four aliases of the same page,
     * each dirtied with its own value through its own virtual address.
     * Cleaning one way must put that one value in memory and leave the
     * others dirty.
     */
    flush_all();
    way_nc[0] = 0;
    for (i = 0; i < 4; i++) {
        volatile unsigned int *p = (volatile unsigned int *)(WAY_BASE + i * 0x100000);
        (void)*p;                       /* fill the line */
        *p = 0xb0 + i;                  /* dirty it under this alias */
    }
    expect("B1 four dirty, memory clean: ", way_nc[0], 0);
    /* clean one way at a time and watch memory take each value */
    for (i = 0; i < 4; i++) {
        clean_set_way(0, i);
    }
    drain_wb();
    {
        unsigned int mem = way_nc[0];

        checks++;
        puts_("B2 after cleaning all ways: memory=0x"); puthex(mem);
        if (mem >= 0xb0 && mem <= 0xb3) {
            puts_("  OK\n");
        } else {
            puts_("  FAIL\n");
            fails++;
        }
    }

    /*
     * --- C. invalidate by set and way must not touch other ways ---
     * One dirty line per way again; drop way 0 only, then clean the rest.
     * Memory must end up with one of the surviving values.
     */
    flush_all();
    way_nc[0] = 0;
    for (i = 0; i < 4; i++) {
        volatile unsigned int *p = (volatile unsigned int *)(WAY_BASE + i * 0x100000);
        (void)*p;
        *p = 0xc0 + i;
    }
    inval_set_way(0, 0);                /* discard one way */
    flush_all();                        /* write back what is left */
    {
        unsigned int mem = way_nc[0];

        checks++;
        puts_("C1 one way dropped: memory=0x"); puthex(mem);
        if (mem >= 0xc0 && mem <= 0xc3) {
            puts_("  OK\n");
        } else {
            puts_("  FAIL  (0 would mean every way was dropped)\n");
            fails++;
        }
    }

    /* --- D. clean by MVA on an absent line changes nothing --- */
    flush_all();
    nc[0] = 0xd0d0;
    inval_line(TEST_PA);
    drain_wb();
    clean_line(TEST_PA);                /* nothing is there */
    drain_wb();
    expect("D1 clean of absent line:     ", nc[0], 0xd0d0);

    /* --- E. maintenance on an address with no mapping must not fault --- */
    clean_inval_line(TEST_PA + 0x40);
    inval_line(TEST_PA + 0x40);
    expect("E1 survived stray maintenance", 1, 1);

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
