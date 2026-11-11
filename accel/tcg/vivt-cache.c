/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Simulated virtually indexed, virtually tagged write-back data cache.
 * See include/exec/vivt-cache.h.
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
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
unsigned vivt_cache_size = 16 * 1024;   /* ARM926 default */
unsigned vivt_cache_ways = 4;

static VivtCache cache;

void vivt_cache_init(void)
{
    unsigned nlines;

    if (!vivt_cache_on || cache.lines) {
        return;
    }
    if (vivt_cache_ways < 1) {
        vivt_cache_ways = 1;
    }
    nlines = vivt_cache_size / VIVT_LINE_SIZE;
    if (nlines < vivt_cache_ways) {
        nlines = vivt_cache_ways;
        vivt_cache_size = nlines * VIVT_LINE_SIZE;
    }
    nlines -= nlines % vivt_cache_ways;
    cache.ways = vivt_cache_ways;
    cache.sets = nlines / cache.ways;
    cache.lines = g_new0(VivtCacheLine, nlines);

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
     * Not a memcpy to the host pointer: the write has to go through the
     * memory API so that dirty tracking sees it and any translated code on
     * the page is thrown away.  The host pointer is kept only to fill lines.
     */
    if (address_space_write(&address_space_memory, l->paddr,
                            MEMTXATTRS_UNSPECIFIED, l->data,
                            VIVT_LINE_SIZE) != MEMTX_OK) {
        qemu_log("vivt-cache: writeback of 0x%" VADDR_PRIx " failed\n", l->tag);
        return;                 /* keep it dirty, do not pretend it landed */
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
    address_space_read(&address_space_memory, victim->paddr,
                       MEMTXATTRS_UNSPECIFIED, victim->data, VIVT_LINE_SIZE);
    if (vivt_cache_trace) {
        qemu_log("vivt-cache: fill va=0x%" VADDR_PRIx " set=%u\n", tag, s);
    }
    return victim;
}

/*
 * One access may straddle two lines; a line never straddles a page, so the
 * host address stays contiguous and can be advanced along with the guest one.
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
            address_space_write(&address_space_memory, paddr,
                                MEMTXATTRS_UNSPECIFIED, src, n);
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
