/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Simulated virtually indexed, virtually tagged data cache.
 *
 * Debug aid: it exists so that a guest which forgets its cache maintenance
 * misbehaves under TCG the way it would on hardware whose data cache is
 * indexed by virtual address.  Shaped after the Marvell Sheeva PJ1
 * (Feroceon, ARMv5TE): 16 KB, 4-way, 32 byte lines, write-back,
 * write-allocate, with a physical tag per line so that a clean knows where
 * to put it.  Geometry and allocation policy are properties, so a plain
 * ARM926EJ-S can be had by switching write-allocate off.
 *
 * Off unless the CPU property asks for it, since every access to a
 * simulated page then leaves the TCG fast path.
 *
 * What it does not model: there is no write buffer, so a missing drain
 * after a clean is invisible here -- the write-back lands immediately.
 * The cache type register still reports what the CPU model always
 * reported, so a guest sizing its maintenance loops from
 * CTR will cover more than there is, which is harmless.  Feroceon's own
 * range operations (cp15, opc1 5, c15) are not implemented; a kernel built
 * for proc-feroceon rather than proc-arm926 would use them and its
 * maintenance would be lost.
 */
#ifndef EXEC_VIVT_CACHE_H
#define EXEC_VIVT_CACHE_H

#include "exec/vaddr.h"
#include "exec/hwaddr.h"

#define VIVT_LINE_BITS   5
#define VIVT_LINE_SIZE   (1u << VIVT_LINE_BITS)

/* What the arm926 CPU model's cache type register describes. */
#define VIVT_DEFAULT_SIZE  (16 * 1024)
#define VIVT_DEFAULT_WAYS  4

typedef struct VivtCacheLine {
    vaddr tag;              /* virtual address of the line, or 0 if !valid */
    hwaddr paddr;           /* physical address it was filled from */
    uint64_t lru;           /* access stamp, for replacement */
    bool valid;
    bool dirty;
    uint8_t data[VIVT_LINE_SIZE];
} VivtCacheLine;

typedef struct VivtCache {
    VivtCacheLine *lines;   /* sets * ways */
    unsigned sets;
    unsigned ways;
    uint64_t stamp;
    /* statistics */
    uint64_t hits, misses, writebacks, maint_ops;
} VivtCache;

/* Global switch and geometry, set from the CPU properties. */
extern bool vivt_cache_on;
extern bool vivt_cache_trace;
extern bool vivt_cache_write_allocate;
extern unsigned vivt_cache_size;
extern unsigned vivt_cache_ways;

void vivt_cache_init(void);

/* Data path, called from the softmmu load/store helpers. */
void vivt_cache_read(vaddr addr, hwaddr paddr, void *buf, unsigned size);
void vivt_cache_write(vaddr addr, hwaddr paddr, const void *buf, unsigned size);

/*
 * Maintenance.  @op is a bitmask: clean writes dirty lines back, invalidate
 * drops them.  Both together is the usual clean+invalidate.
 */
#define VIVT_CLEAN      1
#define VIVT_INVALIDATE 2

void vivt_cache_maint_mva(vaddr addr, int op);
void vivt_cache_maint_set_way(uint32_t rd, int op);
void vivt_cache_maint_all(int op);
void vivt_cache_reset(void);
void vivt_cache_dump_stats(void);

#endif /* EXEC_VIVT_CACHE_H */
