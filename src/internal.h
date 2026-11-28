/* internal types and declarations */
#pragma once

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <pthread.h>
#include <time.h>

#define VX_LIKELY(x) __builtin_expect(!!(x), 1)
#define VX_UNLIKELY(x) __builtin_expect(!!(x), 0)
#define VX_EXPORT __attribute__((visibility("default")))
/* initial-exec: we are always LD_PRELOADed, avoids __tls_get_addr on every malloc */
#define VX_TLS _Thread_local __attribute__((tls_model("initial-exec")))

#define VORTEX_VERSION "1.3.0"
#define VX_RED_ZONE_SIZE 16
#define VX_RED_ZONE_PATTERN 0xFD
#define VX_MAX_STACK_FRAMES 32
#define VX_STRIPE_COUNT 64

#include <string.h>
#include <stdatomic.h>

static inline void vx_write_redzone(void *ptr, size_t size)
{
    memset(ptr, VX_RED_ZONE_PATTERN, size);
}

static inline bool vx_check_redzone(const void *ptr, size_t size)
{
    const unsigned char *p = (const unsigned char *)ptr;
    for (size_t i = 0; i < size; i++)
    {
        if (p[i] != VX_RED_ZONE_PATTERN)
            return false;
    }
    return true;
}

#include <stdatomic.h>

typedef struct
{
    char output_file[512];
    char sarif_file[512];
    char suppress_file[512];
    bool generate_sarif;
    size_t stack_depth;
    bool use_red_zones;
    bool use_quarantine;
    bool verbose;
    /* cleared at shutdown / on fatal signals (pause uses vx_paused) */
    atomic_bool track_allocs;
    size_t sample_rate;       /* stack for 1 alloc out of N */
    bool symbolize;           /* addr2line at exit */
    size_t symbol_timeout_ms;
    size_t guard_rate;        /* 0 = off */
    size_t guard_slots;       /* max live guarded blocks */
    bool guard_exact;         /* natural alignment instead of 16 */
} VxConfig;

extern VxConfig vx_config;
void vx_config_init(void);

typedef enum
{
    VX_STATE_ACTIVE = 1,
    VX_STATE_FREED = 2
} VxAllocState;

enum
{
    VX_KIND_MALLOC = 0,
    VX_KIND_NEW = 1,
    VX_KIND_NEW_ARRAY = 2
};

typedef struct
{
    void *ptr;
    size_t size;
    uint32_t stack_id;
    pthread_t thread_id;
    uint64_t timestamp_ns;
    VxAllocState state;
    bool has_redzone;
    bool ignored;  /* allocated while paused */
    uint8_t kind;
} VxAllocRecord;

typedef struct
{
    size_t total_bytes_allocated;
    size_t current_bytes_allocated;
    void *frames[VX_MAX_STACK_FRAMES];
    uint32_t depth;
    uint32_t hash;
    size_t alloc_count;
    size_t free_count;
    uint64_t total_lifetime_ns;
    uint64_t min_lifetime_ns;
    uint64_t max_lifetime_ns;
    size_t min_size;
    size_t max_size;
} VxStackEntry;

typedef enum
{
    VX_ERR_LEAK,
    VX_ERR_DOUBLE_FREE,
    VX_ERR_OVERFLOW,
    VX_ERR_UNDERFLOW,
    VX_ERR_USE_AFTER_FREE,
    VX_ERR_INVALID_FREE,
    VX_ERR_GUARD_OVERFLOW,
    VX_ERR_GUARD_UNDERFLOW,
    VX_ERR_GUARD_UAF_READ,
    VX_ERR_GUARD_UAF_WRITE,
    VX_ERR_GUARD_UAF,        /* read/write unknown */
    VX_ERR_MISMATCHED_FREE
} VxErrorType;

typedef struct
{
    VxErrorType type;
    void *ptr;
    size_t size;
    uint32_t stack_id;       /* detected at, 0 = at exit */
    uint32_t alloc_stack_id;
    uint32_t free_stack_id;
} VxError;

void *vx_boot_alloc(size_t size);
void *vx_boot_calloc(size_t nmemb, size_t size);
void *vx_boot_realloc(void *ptr, size_t size);
void *vx_boot_memalign(size_t alignment, size_t size);
void vx_boot_free(void *ptr);
void vx_boot_cleanup(void);
bool vx_is_boot_ptr(void *ptr);
size_t vx_boot_ptr_size(void *ptr);
void vx_boot_atfork_prepare(void);
void vx_boot_atfork_parent(void);
void vx_boot_atfork_child(void);

void vx_tracker_init(size_t capacity);
void vx_tracker_record(void *ptr, size_t size, uint32_t stack_id, bool has_redzone);
bool vx_tracker_remove(void *ptr, VxErrorType *out_err, size_t *out_size, uint32_t *out_stack_id, bool *out_has_redzone, uint8_t *out_kind);
size_t vx_tracker_get_size(void *ptr);
void vx_tracker_get_leaks(VxAllocRecord **leaks, size_t *count);
void vx_tracker_free_leaks(VxAllocRecord *leaks, size_t count);
size_t vx_tracker_get_total_memory(void);
void vx_tracker_record_error(VxErrorType type, void *ptr, size_t size, uint32_t stack_id, uint32_t alloc_stack_id);
void vx_tracker_record_error_ex(VxErrorType type, void *ptr, size_t size, uint32_t stack_id, uint32_t alloc_stack_id, uint32_t free_stack_id);
void vx_tracker_get_errors(VxError **errors, size_t *count);
void vx_tracker_cleanup(void);
void vx_tracker_quarantine_free(void *real_ptr, void *user_ptr, size_t size, uint32_t alloc_stack_id, uint32_t free_stack_id);
void vx_tracker_check_active_redzones(void);

void vx_tracker_atfork_prepare(void);
void vx_tracker_atfork_parent(void);
void vx_tracker_atfork_child(void);

void vx_report_generate(void);

/* guard.c */
extern uintptr_t vx_guard_lo, vx_guard_hi; /* 0 = off */
static inline bool vx_guard_owns(const void *p)
{
    uintptr_t a = (uintptr_t)p;
    return a >= vx_guard_lo && a < vx_guard_hi;
}
void vx_guard_init(void);
void *vx_guard_try_alloc(size_t size);
void vx_guard_set_alloc_stack(void *ptr, uint32_t stack_id);
size_t vx_guard_size(const void *ptr);
void vx_guard_free(void *ptr, uint8_t dealloc_kind);
bool vx_guard_handle_fault(void *fault_addr, void *ucontext);
void vx_guard_atfork_prepare(void);
void vx_guard_atfork_parent(void);
void vx_guard_atfork_child(void);
size_t vx_guard_stat_guarded(void);
size_t vx_guard_stat_faults(void);
size_t vx_guard_stat_slots(void);

/* set by the crash handler */
extern volatile int vx_crash_signal;
extern void *vx_crash_address;
extern void *vx_crash_frames[];
extern int vx_crash_depth;
const char *vx_crash_signal_name(int sig);

typedef enum
{
    VX_PATTERN_LOOP_LEAK,
    VX_PATTERN_GROWING_CONTAINER,
    VX_PATTERN_SHORT_LIVED_HEAP,
    VX_PATTERN_POOL_CANDIDATE,
    VX_PATTERN_SINGLE_LEAK,
    VX_PATTERN_HIGH_CHURN,
    VX_PATTERN_HEAP_RETENTION,
} VxPatternType;

typedef enum
{
    VX_SEVERITY_INFO,
    VX_SEVERITY_WARNING,
    VX_SEVERITY_CRITICAL
} VxSeverity;

typedef struct
{
    VxPatternType pattern;
    VxSeverity severity;
    uint32_t stack_id;
    size_t alloc_count;
    size_t free_count;
    size_t total_bytes;
    double avg_lifetime_ms;
    char title[128];
    char description[512];
    char suggestion[512];
} VxAnalysis;

typedef struct
{
    uint64_t timestamp_ms;
    char label[256];
    char event_type[32];
} VxTimelineEvent;

void vx_analyzer_run(void);
void vx_analyzer_add_custom_event(const char *name);
void vx_analyzer_get_results(VxAnalysis **results, size_t *count);
void vx_analyzer_get_events(VxTimelineEvent **events, size_t *count);
void vx_analyzer_cleanup(void);

typedef struct
{
    uint64_t timestamp_ms;
    size_t memory_used;
} VxTimelinePoint;

void vx_timeline_get(VxTimelinePoint **points, size_t *count);

/* mallinfo2 samples; trapped = free bytes minus the releasable top chunk (estimate) */
typedef struct
{
    bool available;
    size_t samples;
    size_t peak_trapped;
    size_t arena_at_peak;
    size_t in_use_at_peak;
    uint64_t peak_time_ms;
    size_t final_arena;
    size_t final_free;
    size_t final_trapped;
} VxHeapStats;
void vx_heap_sample(void);
void vx_heap_get_stats(VxHeapStats *out);

void vx_telemetry_init(void);
void vx_telemetry_cleanup(void);
void vx_telemetry_send(const char *json_payload);

void vx_stacktrace_init(void);
uint32_t vx_stacktrace_register(void);
uint32_t vx_stacktrace_register_alloc(size_t size); /* sampled */
uint32_t vx_stacktrace_register_event(void);
uint32_t vx_stacktrace_register_event_at(void *pc);  /* from a signal handler */
uint32_t vx_stacktrace_register_frames(void **frames, int depth);
size_t vx_stacktrace_unsampled_count(void);
void vx_stacktrace_prefetch_symbols(void);
void vx_stacktrace_frame_label(void *ip, char *buf, size_t cap);
VxStackEntry *vx_stacktrace_get(uint32_t id);
void vx_stacktrace_get_all(VxStackEntry **entries, size_t *count);
void vx_stacktrace_free_all(VxStackEntry *entries, size_t count);
char *vx_stacktrace_symbolize(uint32_t id);
char *vx_demangle(const char *mangled, char *buf, size_t buf_len);
void vx_stacktrace_atfork_prepare(void);
void vx_stacktrace_atfork_parent(void);
void vx_stacktrace_atfork_child(void);
void vx_stacktrace_cleanup(void);

extern VX_TLS bool vx_in_hook;
extern VX_TLS bool vx_in_symbolize;
extern VX_TLS uint8_t vx_alloc_kind; /* set by the C++ operators */
extern VX_TLS uint8_t vx_dealloc_kind;

/* paused blocks are still recorded (marked ignored) so freeing them later is not an error */
extern atomic_bool vx_paused;

/* after a fatal signal the heap may be corrupt or locked: allocate from the boot allocator only */
extern volatile int vx_emergency;
void vx_enter_emergency_mode(void);

static inline bool vx_reporting(void)
{
    return atomic_load_explicit(&vx_config.track_allocs, memory_order_relaxed) &&
           !atomic_load_explicit(&vx_paused, memory_order_relaxed);
}
extern size_t vx_total_memory;
extern int vx_sig_pipe[2];
void vx_sig_init(void);

uint64_t vx_now_ns(void);

extern void *(*real_malloc)(size_t);
extern void (*real_free)(void *);
extern void *(*real_calloc)(size_t, size_t);
extern void *(*real_realloc)(void *, size_t);
extern void *(*real_reallocarray)(void *, size_t, size_t);
extern int (*real_posix_memalign)(void **, size_t, size_t);
extern size_t (*real_malloc_usable_size)(void *);
