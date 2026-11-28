/*
 * Sampled guard-page allocator (VORTEX_GUARD=N).
 * slot = [guard][16 data pages][guard]. Blocks are right-aligned (1 in 4 left-aligned for
 * underflows); freed blocks become PROT_NONE and slots are reused FIFO.
 */
#include "internal.h"
#include <sys/mman.h>
#include <unistd.h>
#include <signal.h>
#include <ucontext.h>
#include <sched.h>
#include <stdatomic.h>

#define VX_GUARD_DATA_PAGES 16
#define VX_GUARD_MAX_REPORTS 1000

enum
{
    GS_AVAILABLE = 0,
    GS_LIVE = 1,
    GS_FREEING = 2,
    GS_FREED = 3
};

typedef struct
{
    uint8_t state;
    uint8_t reported;
    uint8_t dirty;    /* pages reopened by a fault */
    uint8_t right_aligned;
    size_t size;
    uintptr_t ptr;
    uintptr_t rw_lo;
    uintptr_t rw_hi;
    uint32_t alloc_stack;
    uint32_t free_stack;
} GuardSlot;

uintptr_t vx_guard_lo = 0;
uintptr_t vx_guard_hi = 0;

static size_t page_size;
static size_t stride_bytes;
static size_t nslots;
static GuardSlot *slots;
static uint32_t *ring; /* free slots, FIFO */
static size_t ring_head, ring_tail, ring_count;
static size_t guard_seq;
static atomic_flag guard_lock = ATOMIC_FLAG_INIT;
static _Atomic size_t stat_guarded = 0;
static _Atomic size_t stat_faults = 0;
static _Atomic size_t stat_reports = 0;

static void glock(void)
{
    while (atomic_flag_test_and_set_explicit(&guard_lock, memory_order_acquire))
        sched_yield();
}

static void gunlock(void)
{
    atomic_flag_clear_explicit(&guard_lock, memory_order_release);
}

void vx_guard_atfork_prepare(void)
{
    if (vx_guard_hi)
        glock();
}

void vx_guard_atfork_parent(void)
{
    if (vx_guard_hi)
        gunlock();
}

void vx_guard_atfork_child(void)
{
    if (vx_guard_hi)
        gunlock();
}

size_t vx_guard_stat_guarded(void) { return atomic_load(&stat_guarded); }
size_t vx_guard_stat_faults(void) { return atomic_load(&stat_faults); }
size_t vx_guard_stat_slots(void) { return nslots; }

void vx_guard_init(void)
{
    if (vx_config.guard_rate == 0)
        return;

    long ps = sysconf(_SC_PAGESIZE);
    page_size = ps > 0 ? (size_t)ps : 4096;
    nslots = vx_config.guard_slots;
    if (nslots < 16)
        nslots = 16;
    if (nslots > 16384)
        nslots = 16384;
    stride_bytes = (VX_GUARD_DATA_PAGES + 2) * page_size;

    size_t total = nslots * stride_bytes;
    void *base = mmap(NULL, total, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (base == MAP_FAILED)
        return;
    slots = mmap(NULL, nslots * sizeof(GuardSlot), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    ring = mmap(NULL, nslots * sizeof(uint32_t), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (slots == MAP_FAILED || ring == MAP_FAILED)
    {
        munmap(base, total);
        return;
    }
    for (size_t i = 0; i < nslots; i++)
        ring[i] = (uint32_t)i;
    ring_head = 0;
    ring_tail = 0;
    ring_count = nslots;

    vx_guard_lo = (uintptr_t)base;
    vx_guard_hi = (uintptr_t)base + total;
}

static inline size_t slot_index(uintptr_t addr)
{
    return (addr - vx_guard_lo) / stride_bytes;
}

void *vx_guard_try_alloc(size_t size)
{
    if (!vx_guard_hi || size == 0 || size > VX_GUARD_DATA_PAGES * page_size)
        return NULL;

    static VX_TLS uint32_t counter = 0;
    size_t rate = vx_config.guard_rate;
    if (rate > 1 && (++counter % rate) != 0)
        return NULL;

    glock();
    if (ring_count == 0)
    {
        gunlock();
        return NULL;
    }
    uint32_t i = ring[ring_head];
    ring_head = (ring_head + 1) % nslots;
    ring_count--;
    GuardSlot *s = &slots[i];

    uintptr_t slot_base = vx_guard_lo + (uintptr_t)i * stride_bytes;
    uintptr_t dstart = slot_base + page_size;
    uintptr_t dend = dstart + VX_GUARD_DATA_PAGES * page_size;
    bool right = (guard_seq++ % 4) != 3;
    uintptr_t ptr, rw_lo, rw_hi;
    if (right)
    {
        /* 16-byte alignment leaves up to 15 bytes before the guard; GUARD_EXACT trades that
         * for possible faults in code that assumes 16-byte alignment */
        size_t align = 16;
        if (vx_config.guard_exact)
        {
            align = size & (~size + 1);
            if (align > 16)
                align = 16;
        }
        ptr = (dend - size) & ~(uintptr_t)(align - 1);
        rw_lo = ptr & ~(uintptr_t)(page_size - 1);
        rw_hi = dend;
    }
    else
    {
        ptr = dstart;
        rw_lo = dstart;
        rw_hi = (dstart + size + page_size - 1) & ~(uintptr_t)(page_size - 1);
    }

    if (s->dirty)
    {
        mprotect((void *)slot_base, stride_bytes, PROT_NONE);
        s->dirty = 0;
    }
    if (mprotect((void *)rw_lo, rw_hi - rw_lo, PROT_READ | PROT_WRITE) != 0)
    {
        ring[ring_tail] = i;
        ring_tail = (ring_tail + 1) % nslots;
        ring_count++;
        gunlock();
        return NULL;
    }

    s->state = GS_LIVE;
    s->reported = 0;
    s->right_aligned = right;
    s->size = size;
    s->ptr = ptr;
    s->rw_lo = rw_lo;
    s->rw_hi = rw_hi;
    s->alloc_stack = 0;
    s->free_stack = 0;
    gunlock();

    atomic_fetch_add_explicit(&stat_guarded, 1, memory_order_relaxed);
    return (void *)ptr;
}

void vx_guard_set_alloc_stack(void *ptr, uint32_t stack_id)
{
    if (!vx_guard_owns(ptr))
        return;
    slots[slot_index((uintptr_t)ptr)].alloc_stack = stack_id;
}

size_t vx_guard_size(const void *ptr)
{
    if (!vx_guard_owns(ptr))
        return 0;
    GuardSlot *s = &slots[slot_index((uintptr_t)ptr)];
    return (s->state == GS_LIVE && s->ptr == (uintptr_t)ptr) ? s->size : 0;
}

void vx_guard_free(void *ptr, uint8_t dealloc_kind)
{
    bool was_in_hook = vx_in_hook;
    vx_in_hook = true;

    uintptr_t a = (uintptr_t)ptr;
    size_t i = slot_index(a);
    GuardSlot *s = &slots[i];

    glock();
    uint8_t st = s->state;
    bool match = (s->ptr == a);
    size_t size = s->size;
    uint32_t alloc_stack = s->alloc_stack;
    uint32_t old_free_stack = s->free_stack;
    uintptr_t rw_lo = s->rw_lo, rw_hi = s->rw_hi;
    if (st == GS_LIVE && match)
        s->state = GS_FREEING;
    gunlock();

    if (st == GS_LIVE && match)
    {
        uint32_t free_stack = 0;
        if (vx_config.track_allocs)
        {
            VxErrorType err;
            size_t tracked_size = 0;
            uint32_t tracked_stack = 0;
            bool has_redzone = false;
            uint8_t alloc_kind = VX_KIND_MALLOC;
            if (vx_tracker_remove(ptr, &err, &tracked_size, &tracked_stack, &has_redzone, &alloc_kind))
            {
                VxStackEntry *entry = vx_stacktrace_get(tracked_stack);
                if (entry)
                    __atomic_sub_fetch(&entry->current_bytes_allocated, tracked_size, __ATOMIC_RELAXED);
            }
            if (vx_reporting())
            {
                free_stack = vx_stacktrace_register_event();
                if (alloc_kind != dealloc_kind && !was_in_hook)
                    vx_tracker_record_error(VX_ERR_MISMATCHED_FREE, ptr, size, free_stack, alloc_stack);
            }
        }

        mprotect((void *)rw_lo, rw_hi - rw_lo, PROT_NONE);
        madvise((void *)rw_lo, rw_hi - rw_lo, MADV_DONTNEED);

        glock();
        s->free_stack = free_stack;
        s->state = GS_FREED;
        ring[ring_tail] = (uint32_t)i;
        ring_tail = (ring_tail + 1) % nslots;
        ring_count++;
        gunlock();
    }
    else if ((st == GS_FREED || st == GS_FREEING) && match)
    {
        if (vx_reporting())
            vx_tracker_record_error_ex(VX_ERR_DOUBLE_FREE, ptr, size, vx_stacktrace_register_event(), alloc_stack, old_free_stack);
    }
    else if (vx_reporting())
    {
        vx_tracker_record_error_ex(VX_ERR_INVALID_FREE, ptr, 0, vx_stacktrace_register_event(), 0, 0);
    }

    vx_in_hook = was_in_hook;
}

static void *fault_pc(void *uctx)
{
    if (!uctx)
        return NULL;
    ucontext_t *uc = (ucontext_t *)uctx;
#if defined(__x86_64__)
    return (void *)uc->uc_mcontext.gregs[REG_RIP];
#elif defined(__aarch64__)
    return (void *)uc->uc_mcontext.pc;
#else
    (void)uc;
    return NULL;
#endif
}

#if defined(__aarch64__)
/* ESR record in uc_mcontext.__reserved (asm/sigcontext.h conflicts with signal.h) */
struct vx_a64_ctx
{
    uint32_t magic;
    uint32_t size;
};
struct vx_a64_esr
{
    struct vx_a64_ctx head;
    uint64_t esr;
};
#define VX_A64_ESR_MAGIC 0x45535201u
#endif

/* 1 = write, 0 = read, -1 = unknown */
static int fault_is_write(void *uctx)
{
#if defined(__x86_64__)
    if (uctx)
        return (((ucontext_t *)uctx)->uc_mcontext.gregs[REG_ERR] & 2) ? 1 : 0;
#elif defined(__aarch64__)
    if (uctx)
    {
        ucontext_t *uc = (ucontext_t *)uctx;
        unsigned char *base = (unsigned char *)uc->uc_mcontext.__reserved;
        size_t cap = sizeof(uc->uc_mcontext.__reserved), off = 0;
        while (off + sizeof(struct vx_a64_ctx) <= cap)
        {
            struct vx_a64_ctx *c = (struct vx_a64_ctx *)(base + off);
            if (c->magic == 0 || c->size < sizeof(struct vx_a64_ctx) || off + c->size > cap)
                break;
            if (c->magic == VX_A64_ESR_MAGIC && c->size >= sizeof(struct vx_a64_esr))
            {
                uint64_t esr = ((struct vx_a64_esr *)c)->esr;
                unsigned ec = (unsigned)(esr >> 26) & 0x3f;
                if (ec == 0x24 || ec == 0x25) /* data abort */
                    return (esr & (1u << 6)) ? 1 : 0; /* WnR */
                return -1;
            }
            off += c->size;
        }
    }
#else
    (void)uctx;
#endif
    return -1;
}

/* called from the SIGSEGV handler. backtrace() and the stack mutex are not signal-safe, but
 * guard faults only happen in user code, never inside Vortex */
bool vx_guard_handle_fault(void *fault_addr, void *uctx)
{
    uintptr_t addr = (uintptr_t)fault_addr;
    if (!vx_guard_hi || addr < vx_guard_lo || addr >= vx_guard_hi)
        return false;

    size_t i = slot_index(addr);
    GuardSlot *s = &slots[i];

    glock();
    uint8_t st = s->state;
    uint8_t already = s->reported;
    uintptr_t bstart = s->ptr;
    size_t bsize = s->size;
    uint32_t alloc_stack = s->alloc_stack;
    uint32_t free_stack = s->free_stack;
    uintptr_t rw_lo = s->rw_lo, rw_hi = s->rw_hi;
    if (st != GS_AVAILABLE)
    {
        s->reported = 1;
        s->dirty = 1;
    }
    gunlock();

    if (st == GS_AVAILABLE)
        return false; /* never-used slot */

    uintptr_t bend = bstart + bsize;
    bool freed = (st != GS_LIVE);
    bool uaf = freed && addr >= rw_lo && addr < rw_hi;
    if (!freed && addr >= bstart && addr < bend)
        return false;

    VxErrorType type;
    if (uaf)
    {
        int w = fault_is_write(uctx);
        type = (w == 1) ? VX_ERR_GUARD_UAF_WRITE : (w == 0 ? VX_ERR_GUARD_UAF_READ : VX_ERR_GUARD_UAF);
    }
    else
    {
        type = (addr >= bend) ? VX_ERR_GUARD_OVERFLOW : VX_ERR_GUARD_UNDERFLOW;
    }

    atomic_fetch_add_explicit(&stat_faults, 1, memory_order_relaxed);

    if (!already && vx_reporting() && atomic_fetch_add_explicit(&stat_reports, 1, memory_order_relaxed) < VX_GUARD_MAX_REPORTS)
    {
        bool was_in_hook = vx_in_hook;
        vx_in_hook = true;
        uint32_t access_stack = vx_stacktrace_register_event_at(fault_pc(uctx));
        vx_tracker_record_error_ex(type, (void *)bstart, bsize, access_stack, alloc_stack, free_stack);
        vx_in_hook = was_in_hook;
    }

    /* reopen and continue; whole block on UAF so a loop reports once */
    uintptr_t page = addr & ~(uintptr_t)(page_size - 1);
    if (uaf)
        mprotect((void *)rw_lo, rw_hi - rw_lo, PROT_READ | PROT_WRITE);
    else
        mprotect((void *)page, page_size, PROT_READ | PROT_WRITE);
    return true;
}
