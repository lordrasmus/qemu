/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Simulated virtually indexed, virtually tagged write-back data cache.
 * See include/exec/vivt-cache.h.
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/error-report.h"
#include "qemu/host-utils.h"
#include "exec/vivt-cache.h"
#include "system/memory.h"
#include "system/address-spaces.h"

bool vivt_cache_on;
bool vivt_cache_trace;
/*
 * Whether a write miss takes a line.  The Marvell Sheeva PJ1 (Feroceon,
 * ARMv5TE, the part this was written for) allocates on a write; a plain
 * ARM926EJ-S allocates on a read miss only and sends a write miss to memory
 * through the write buffer.  Getting this wrong in either direction invents
 * or hides stale aliases, so it follows the part being modelled.
 */
bool vivt_cache_write_allocate = true;
unsigned vivt_cache_size = VIVT_DEFAULT_SIZE;
unsigned vivt_cache_ways = VIVT_DEFAULT_WAYS;

static VivtCache cache;

void vivt_cache_init(void)
{
    unsigned nlines;

    if (!vivt_cache_on || cache.lines) {
        return;
    }
    /*
     * Powers of two only.  Maintenance by set and way takes the way from the
     * top bits of the operand and the set from where the index sits in an
     * address; with any other geometry those fields overlap and the
     * operation lands on the wrong line.
     */
    nlines = vivt_cache_size / VIVT_LINE_SIZE;
    if (!is_power_of_2(vivt_cache_ways) ||
        !is_power_of_2(vivt_cache_size) ||
        vivt_cache_size % VIVT_LINE_SIZE ||
        nlines < vivt_cache_ways ||
        !is_power_of_2(nlines / vivt_cache_ways)) {
        error_report("vivt-cache: size %u and ways %u do not give a power of "
                     "two number of sets of %u byte lines",
                     vivt_cache_size, vivt_cache_ways, VIVT_LINE_SIZE);
        exit(1);
    }
    cache.ways = vivt_cache_ways;
    cache.sets = nlines / cache.ways;
    cache.lines = g_new0(VivtCacheLine, nlines);

    if (vivt_cache_size != VIVT_DEFAULT_SIZE ||
        vivt_cache_ways != VIVT_DEFAULT_WAYS) {
        /*
         * The cache type register still says whatever the CPU model says.
         * A guest that sizes its maintenance loops from it then walks the
         * wrong number of sets and leaves part of the model dirty, which
         * looks like a guest bug and is not one.  Linux' proc-feroceon
         * reads it in cpu_feroceon_proc_init(); proc-arm926 does not, it
         * cleans the whole cache with the test-and-clean loop and works on
         * ranges by address, so it does not care.
         */
        warn_report("vivt-cache: geometry differs from the cache type "
                    "register of the CPU model; a guest that sizes its "
                    "maintenance from that register will not cover all of it");
    }

    qemu_log("vivt-cache: %u bytes, %u-way, %u sets, %u byte lines, "
             "%s-allocate\n",
             cache.sets * cache.ways * VIVT_LINE_SIZE, cache.ways, cache.sets,
             VIVT_LINE_SIZE, vivt_cache_write_allocate ? "write" : "read");
}

static inline unsigned set_of(vaddr addr)
{
    return (addr >> VIVT_LINE_BITS) % cache.sets;
}

static inline vaddr tag_of(vaddr addr)
{
    return addr & ~(vaddr)(VIVT_LINE_SIZE - 1);
}

static void writeback(VivtCacheLine *l)
{
    if (!l->valid || !l->dirty) {
        return;
    }
    /*
     * Through the memory API, not a host pointer: dirty tracking has to see
     * the write and any translated code on the page has to be thrown away.
     */
    /*
     * A failure here cannot be carried: the caller is about to drop or
     * overwrite the line, so the data would be gone and every later answer
     * from the model would be built on it.  On ordinary RAM this does not
     * happen, and if it does the run is worthless anyway.
     */
    if (address_space_write(&address_space_memory, l->paddr,
                            MEMTXATTRS_UNSPECIFIED, l->data,
                            VIVT_LINE_SIZE) != MEMTX_OK) {
        error_report("vivt-cache: writing line 0x%" VADDR_PRIx " back to "
                     "0x%" HWADDR_PRIx " failed", l->tag, l->paddr);
        abort();
    }
    l->dirty = false;
    cache.writebacks++;
    if (vivt_cache_trace) {
        qemu_log("vivt-cache: writeback va=0x%" VADDR_PRIx "\n", l->tag);
    }
}

/*
 * Find the line for @addr.  Returns NULL on a miss when @allocate is false,
 * which is what a write miss does on a read-allocate cache.
 */
static VivtCacheLine *lookup(vaddr addr, hwaddr paddr, bool allocate)
{
    unsigned s = set_of(addr), w;
    vaddr tag = tag_of(addr);
    VivtCacheLine *set = &cache.lines[s * cache.ways];
    VivtCacheLine *victim = NULL;

    for (w = 0; w < cache.ways; w++) {
        VivtCacheLine *l = &set[w];

        if (l->valid && l->tag == tag) {
            l->lru = ++cache.stamp;
            cache.hits++;
            return l;
        }
        if (!l->valid && !victim) {
            victim = l;
        }
    }
    if (!allocate) {
        cache.misses++;
        return NULL;
    }
    if (!victim) {
        victim = &set[0];
        for (w = 1; w < cache.ways; w++) {
            if (set[w].lru < victim->lru) {
                victim = &set[w];
            }
        }
        writeback(victim);
    }

    cache.misses++;
    victim->tag = tag;
    victim->paddr = paddr - (addr - tag);
    victim->valid = true;
    victim->dirty = false;
    victim->lru = ++cache.stamp;
    if (address_space_read(&address_space_memory, victim->paddr,
                           MEMTXATTRS_UNSPECIFIED, victim->data,
                           VIVT_LINE_SIZE) != MEMTX_OK) {
        error_report("vivt-cache: filling line 0x%" VADDR_PRIx " from "
                     "0x%" HWADDR_PRIx " failed", tag, victim->paddr);
        abort();
    }
    if (vivt_cache_trace) {
        qemu_log("vivt-cache: fill va=0x%" VADDR_PRIx " set=%u\n", tag, s);
    }
    return victim;
}

/*
 * One access may straddle two lines, but never two pages: the caller has
 * already split those, so the physical address can be advanced along with
 * the virtual one.
 */
void vivt_cache_read(vaddr addr, hwaddr paddr, void *buf, unsigned size)
{
    uint8_t *dst = buf;

    while (size) {
        unsigned off = addr & (VIVT_LINE_SIZE - 1);
        unsigned n = MIN(size, VIVT_LINE_SIZE - off);
        VivtCacheLine *l = lookup(addr, paddr, true);

        memcpy(dst, l->data + off, n);
        addr += n; paddr += n; dst += n; size -= n;
    }
}

void vivt_cache_write(vaddr addr, hwaddr paddr, const void *buf, unsigned size)
{
    const uint8_t *src = buf;

    while (size) {
        unsigned off = addr & (VIVT_LINE_SIZE - 1);
        unsigned n = MIN(size, VIVT_LINE_SIZE - off);
        VivtCacheLine *l = lookup(addr, paddr, vivt_cache_write_allocate);

        if (l) {
            memcpy(l->data + off, src, n);
            l->dirty = true;
        } else {
            /* Write miss without allocation: straight to memory. */
            if (address_space_write(&address_space_memory, paddr,
                                    MEMTXATTRS_UNSPECIFIED, src,
                                    n) != MEMTX_OK) {
                error_report("vivt-cache: write-through to 0x%" HWADDR_PRIx
                             " failed", paddr);
                abort();
            }
        }
        addr += n; paddr += n; src += n; size -= n;
    }
}

void vivt_cache_maint_mva(vaddr addr, int op)
{
    unsigned s = set_of(addr), w;
    vaddr tag = tag_of(addr);
    VivtCacheLine *set = &cache.lines[s * cache.ways];

    cache.maint_ops++;
    for (w = 0; w < cache.ways; w++) {
        VivtCacheLine *l = &set[w];

        if (!l->valid || l->tag != tag) {
            continue;
        }
        if (vivt_cache_trace) {
            qemu_log("vivt-cache: maint%s%s va=0x%" VADDR_PRIx "%s\n",
                     op & VIVT_CLEAN ? " clean" : "",
                     op & VIVT_INVALIDATE ? " inval" : "", tag,
                     l->dirty ? " (dirty)" : "");
        }
        if (op & VIVT_CLEAN) {
            writeback(l);
        }
        if (op & VIVT_INVALIDATE) {
            l->valid = false;
            l->dirty = false;
        }
        return;
    }
    if (vivt_cache_trace) {
        qemu_log("vivt-cache: maint va=0x%" VADDR_PRIx " (not present)\n", tag);
    }
}

/*
 * Maintenance by set and way.  ARM926 puts the way in the top bits of the
 * operand and the index where the set index sits in an address, so this acts
 * on exactly one line, as the hardware does.  Treating it as the whole cache
 * would be destructive for a plain invalidate: it would throw away dirty
 * lines the hardware keeps, and report data loss that does not happen.
 */
void vivt_cache_maint_set_way(uint32_t rd, int op)
{
    unsigned ways_bits = 31 - __builtin_clz(cache.ways ? cache.ways : 1);
    unsigned way = ways_bits ? (rd >> (32 - ways_bits)) : 0;
    unsigned s = (rd >> VIVT_LINE_BITS) % cache.sets;
    VivtCacheLine *l;

    cache.maint_ops++;
    if (way >= cache.ways) {
        return;
    }
    l = &cache.lines[s * cache.ways + way];
    if (!l->valid) {
        return;
    }
    if (vivt_cache_trace) {
        qemu_log("vivt-cache: maint set=%u way=%u va=0x%" VADDR_PRIx "%s\n",
                 s, way, l->tag, l->dirty ? " (dirty)" : "");
    }
    if (op & VIVT_CLEAN) {
        writeback(l);
    }
    if (op & VIVT_INVALIDATE) {
        l->valid = false;
        l->dirty = false;
    }
}

void vivt_cache_maint_all(int op)
{
    unsigned i, n = cache.sets * cache.ways;

    cache.maint_ops++;
    if (vivt_cache_trace) {
        qemu_log("vivt-cache: maint all%s%s\n",
                 op & VIVT_CLEAN ? " clean" : "",
                 op & VIVT_INVALIDATE ? " inval" : "");
    }
    for (i = 0; i < n; i++) {
        VivtCacheLine *l = &cache.lines[i];

        if (!l->valid) {
            continue;
        }
        if (op & VIVT_CLEAN) {
            writeback(l);
        }
        if (op & VIVT_INVALIDATE) {
            l->valid = false;
            l->dirty = false;
        }
    }
}

void vivt_cache_reset(void)
{
    unsigned i, n = cache.sets * cache.ways;

    for (i = 0; i < n; i++) {
        cache.lines[i].valid = false;
        cache.lines[i].dirty = false;
    }
}

void vivt_cache_dump_stats(void)
{
    qemu_log("vivt-cache: hits=%" PRIu64 " misses=%" PRIu64
             " writebacks=%" PRIu64 " maint=%" PRIu64 "\n",
             cache.hits, cache.misses, cache.writebacks, cache.maint_ops);
}
