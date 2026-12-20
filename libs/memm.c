// vim: set sw=8 ts=8 et:
/* selsh 内存管理 */

#include "memm.h"
#include "selshgeneral.h"

static void memory_abort(const char * nonnull name) {
        perror(name);
        abort();
}

static void memory_error(const char * nonnull msg) {
        fputs(msg, stderr);
        abort();
}

/* discard ok */ static size_t stfreeblocks(STBLOCK_T * nonnull block) {
        auto this         = block;
        auto next         = block->next;
        size_t total_size = 0;
        while (next) {
                total_size += this->capa - this->body;
                xfree(this);
                this = next;
                next = this->next;
        }
        total_size += this->capa - this->body;
        xfree(this);
        return total_size;
}

/* 返回的这个block的top事实上直接是8字节对齐(libc malloc()保证,STBLOCK_T是
 * 4*8=32字节) */
nodiscard static STBLOCK_T * nonnull stnewblk(size_t size) {
        STBLOCK_T * nonnull block = xmalloc(sizeof(STBLOCK_T) + size);
        block->capa = (block->body = (uint8_t * nonnull)(block + 1)) + size;
        block->next = nullptr;
        block->top  = block->body;
        return block;
}

/* ----------------------------------------------------------------------------------------------------------------------------------
 */
nodiscard STAREA_T * nonnull stnew(void) {
        auto area       = (STAREA_T * nonnull) xmalloc(sizeof(STAREA_T));
        area->lastblock = area->blocks = stnewblk(STALLOC_BLOCK_SIZE);
        area->flush_size               = STALLOC_BLOCK_SIZE;
        return area;
}

/* 暂不考虑size溢出问题,因为触发过于困难. */
nodiscard void * nonnull stalloc(STAREA_T * nonnull area, size_t size) {
        if (UNLIKELY(area->lastblock->top + size > area->lastblock->capa)) {
                if (UNLIKELY(area->lastblock->next) &&
                    LIKELY(
                        area->lastblock->next->body + size <=
                        area->lastblock->next
                            ->capa)) { // for
                                       // checkpoint,所有被rewind经过的块top==body，由strewind保证
                        area->lastblock = area->lastblock->next;
                } else {
                        auto subsequent = area->lastblock->next;
                        area->lastblock = area->lastblock->next = stnewblk(
                            size > area->flush_size ? size : area->flush_size);
                        area->lastblock->next = subsequent;
                }
        }
        auto ptr = area->lastblock->top;
        area->lastblock->top += size;
        return ptr;
}

nodiscard STCHECKPOINT_T stcheckpoint(STAREA_T * nonnull area) {
        return (STCHECKPOINT_T){area->lastblock, area->lastblock->top};
}

void strewind(STAREA_T * nonnull area, STCHECKPOINT_T cp) {
        area->lastblock      = cp.blk;
        area->lastblock->top = cp.ptr;
        auto theblock        = area->lastblock->next;
        while (theblock) {
                theblock->top = theblock->body;
                theblock      = theblock->next;
        }
}

/* 同stalloc但剩余空间不足时不链新块,直接返回nullptr.
 * 非常适合用在字符串或者数组增长上，由于不对齐，是接续分配，新分配区域与前面的连续。
 * 注意:只对最后一次stalloc/stgrow的区域生效,中途插入别的分配会换目标. */
// 有个非常重要的standard
// fallback:如果在尝试增长newrequired字节时失败，然后你确实需要增长，那么你得先stalloc(size+newrequired)块然后再memcpy()过去.
// 否则强行访问更高一点的内存算越界访问
// 其实就是让你自己实现realloc()的memcpy()那一步.
// 对了这个时候你获得的空间其实是size+newrequired也就是你传进realloc()里的那个参数了.你不需要再stgrow(newrequired)一次了.
nodiscard void * nullable stgrow(STAREA_T * nonnull area, size_t size) {
        if (UNLIKELY(area->lastblock->top + size > area->lastblock->capa)) {
                return nullptr;
        }
        auto ptr = area->lastblock->top;
        area->lastblock->top += size;
        return ptr;
}

/* Note: 1 <= align <= 8 */
nodiscard always_inline void * nonnull stalignalloc(STAREA_T * nonnull area,
                                                    size_t size,
                                                    uint8_t align) {

        area->lastblock->top = (uint8_t * nonnull)(
            ((uint64_t)area->lastblock->top + align - 1) & ~(align - 1));
        // 先对齐再尝试分配

        // 由于如果不够那么新获得的直接8字节对齐所以可以直接在这里调用.这也是 1
        // <= align <= 8的原因
        return stalloc(area, size);
}

void stflush(STAREA_T * nonnull area) {
        if (UNLIKELY(area->blocks->next)) {
                area->flush_size = stfreeblocks(area->blocks);
                area->flush_size = area->flush_size > (8UL << 20)
                                       ? (8UL << 20)
                                       : area->flush_size;
                area->lastblock = area->blocks = stnewblk(area->flush_size);
        } else {
                area->blocks->top = area->blocks->body;
        }
}

void stdestroy(STAREA_T * nonnull area) {
        stfreeblocks(area->blocks);
        xfree(area);
}

nodiscard void * nonnull xmalloc(size_t size) {
        void * ptr = malloc(size);
        if (UNLIKELY(ptr == nullptr)) {
                memory_abort("xmalloc");
        }
        return ptr;
}

nodiscard void * nonnull xaligned_alloc(size_t alignment, size_t size) {
        void * ptr = aligned_alloc(alignment, size);
        if (UNLIKELY(ptr == nullptr)) {
                memory_abort("xaligned_alloc");
        }
        return ptr;
}

nodiscard void * nonnull xcalloc(size_t count, size_t size) {
        void * ptr = calloc(count, size);
        if (ptr == nullptr) {
                memory_abort("xcalloc");
        }
        return ptr;
}

nodiscard void * nonnull xrealloc(void * nonnull ptr, size_t size) {
        if (UNLIKELY(size == 0)) {
                memory_error("xmalloc: size cannot be zero.");
        }
        void * new_ptr = realloc(ptr, size);
        if (UNLIKELY(new_ptr == nullptr)) {
                memory_abort("xrealloc");
        }
        return new_ptr;
}

void xfree(void * nonnull ptr) { // nonnull wrapper
        free(ptr);
}
