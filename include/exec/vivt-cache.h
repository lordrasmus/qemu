/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Simulated virtually indexed, virtually tagged data cache.
 *
 * Debug aid, not a model of any particular part: it exists so that a guest
 * which forgets its cache maintenance misbehaves under TCG the way it would
 * on hardware whose data cache is indexed by virtual address.  Off unless
 * the CPU property asks for it, since every access to a simulated page then
 * leaves the TCG fast path.
 */
#ifndef EXEC_VIVT_CACHE_H
#define EXEC_VIVT_CACHE_H

#include "exec/vaddr.h"
#include "exec/hwaddr.h"

#define VIVT_LINE_BITS   5
#define VIVT_LINE_SIZE   (1u << VIVT_LINE_BITS)

typedef struct VivtCacheLine {
    vaddr tag;              /* virtual address of the line, or 0 if !valid */
    hwaddr paddr;           /* physical address it was filled from */
    uint8_t *haddr;         /* host address of the same line */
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
extern unsigned vivt_cache_size;
extern unsigned vivt_cache_ways;

void vivt_cache_init(void);

/* Data path, called from the softmmu load/store helpers. */
void vivt_cache_read(vaddr addr, hwaddr paddr, void *haddr,
                     void *buf, unsigned size);
void vivt_cache_write(vaddr addr, hwaddr paddr, void *haddr,
                      const void *buf, unsigned size);

/*
 * Maintenance.  @op is a bitmask: clean writes dirty lines back, invalidate
 * drops them.  Both together is the usual clean+invalidate.
 */
#define VIVT_CLEAN      1
#define VIVT_INVALIDATE 2

void vivt_cache_maint_mva(vaddr addr, int op);
void vivt_cache_maint_all(int op);
void vivt_cache_dump_stats(void);

#endif /* EXEC_VIVT_CACHE_H */
