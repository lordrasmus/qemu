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

    qemu_log("vivt-cache: %u bytes, %u-way, %u sets, %u byte lines\n",
             vivt_cache_size, cache.ways, cache.sets, VIVT_LINE_SIZE);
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
    address_space_write(&address_space_memory, l->paddr,
                        MEMTXATTRS_UNSPECIFIED, l->data, VIVT_LINE_SIZE);
    l->dirty = false;
    cache.writebacks++;
    if (vivt_cache_trace) {
        qemu_log("vivt-cache: writeback va=0x%" VADDR_PRIx "\n", l->tag);
    }
}

/* Find the line for @addr, filling it from memory on a miss. */
static VivtCacheLine *lookup(vaddr addr, hwaddr paddr, uint8_t *haddr)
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
    victim->haddr = haddr - (addr - tag);
    victim->valid = true;
    victim->dirty = false;
    victim->lru = ++cache.stamp;
    memcpy(victim->data, victim->haddr, VIVT_LINE_SIZE);
    if (vivt_cache_trace) {
        qemu_log("vivt-cache: fill va=0x%" VADDR_PRIx " set=%u\n", tag, s);
    }
    return victim;
}

/*
 * One access may straddle two lines; a line never straddles a page, so the
 * host address stays contiguous and can be advanced along with the guest one.
 */
void vivt_cache_read(vaddr addr, hwaddr paddr, void *haddr,
                     void *buf, unsigned size)
{
    uint8_t *dst = buf, *h = haddr;

    while (size) {
        unsigned off = addr & (VIVT_LINE_SIZE - 1);
        unsigned n = MIN(size, VIVT_LINE_SIZE - off);
        VivtCacheLine *l = lookup(addr, paddr, h);

        memcpy(dst, l->data + off, n);
        addr += n; paddr += n; dst += n; h += n; size -= n;
    }
}

void vivt_cache_write(vaddr addr, hwaddr paddr, void *haddr,
                      const void *buf, unsigned size)
{
    const uint8_t *src = buf;
    uint8_t *h = haddr;

    while (size) {
        unsigned off = addr & (VIVT_LINE_SIZE - 1);
        unsigned n = MIN(size, VIVT_LINE_SIZE - off);
        VivtCacheLine *l = lookup(addr, paddr, h);

        memcpy(l->data + off, src, n);
        l->dirty = true;
        addr += n; paddr += n; src += n; h += n; size -= n;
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

void vivt_cache_dump_stats(void)
{
    qemu_log("vivt-cache: hits=%" PRIu64 " misses=%" PRIu64
             " writebacks=%" PRIu64 " maint=%" PRIu64 "\n",
             cache.hits, cache.misses, cache.writebacks, cache.maint_ops);
}
