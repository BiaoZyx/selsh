// vim: set sw=8 ts=8 et:
/* selsh 内存管理器 头文件 */
#ifndef SH_MEMM_H
#define SH_MEMM_H

#include "selshgeneral.h"
#include <stddef.h>

#define STALLOC_BLOCK_SIZE (size_t)4096
#define ST_PAGESIZE (size_t)4096

typedef struct stblock_str {
        uint8_t * nonnull capa;
        uint8_t * nonnull top;
        uint8_t * nonnull body;
        struct stblock_str * nullable next;
} STBLOCK_T;

typedef struct starea_str {
        STBLOCK_T * nonnull blocks;
        STBLOCK_T * nonnull
            lastblock; // 在stnew()和stflush()时设为blocks的值(第一个块)
        size_t flush_size;
} STAREA_T;

/* O(1) mark/release.  Rewind keeps the blocks and resets their tops, so the
   next allocations reuse them without going back to malloc().  A checkpoint is
   invalidated by stflush() or stdestroy(). */
typedef struct stcp_str {
        STBLOCK_T * nonnull blk;
        uint8_t * nonnull ptr;
} STCHECKPOINT_T;

nodiscard STAREA_T * nonnull stnew(void);
void stdestroy(STAREA_T * nonnull area);
nodiscard void * nonnull stalloc(STAREA_T * nonnull area, size_t size);
nodiscard void * nullable stgrow(STAREA_T * nonnull area, size_t size);
void stflush(STAREA_T * nonnull area);
nodiscard void * nonnull stalignalloc(STAREA_T * nonnull area,
                                      size_t size,
                                      uint8_t align);
nodiscard STCHECKPOINT_T stcheckpoint(STAREA_T * nonnull area);
void strewind(STAREA_T * nonnull area, STCHECKPOINT_T cp);

nodiscard static always_inline void * nonnull __attribute__((assume_aligned(2)))
stalloc2(STAREA_T * nonnull area, size_t size) {
        return stalignalloc(area, size, 2);
}

nodiscard static always_inline void * nonnull __attribute__((assume_aligned(4)))
stalloc4(STAREA_T * nonnull area, size_t size) {
        return stalignalloc(area, size, 4);
}

nodiscard static always_inline void * nonnull __attribute__((assume_aligned(8)))
stalloc8(STAREA_T * nonnull area, size_t size) {
        return stalignalloc(area, size, 8);
}

nodiscard void * nonnull xmalloc(size_t size);
nodiscard void * nonnull xaligned_alloc(size_t alignment, size_t size);
nodiscard void * nonnull xcalloc(size_t count, size_t size);
nodiscard void * nonnull xrealloc(void * nonnull ptr, size_t size);
void xfree(void * nonnull ptr);

#endif /* SH_MEMM_H */
