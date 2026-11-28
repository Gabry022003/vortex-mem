/* call stack capture, dedup table, symbolization */
#include "internal.h"
#include <execinfo.h>
#include <string.h>
#include <pthread.h>
#include <dlfcn.h>
#include <stdlib.h>
#include <stdio.h>
#include <sys/mman.h>
#include <unistd.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <signal.h>
#include <errno.h>
#include <elf.h>
#include <link.h>

extern char **environ;

/* always sampled */
#define VX_SAMPLE_ALWAYS_BYTES (16 * 1024)

#define VX_STACK_CHUNK_SIZE 1024
#define VX_MAX_CHUNKS_PER_STRIPE 256

static VxStackEntry *stack_chunks[VX_STRIPE_COUNT][VX_MAX_CHUNKS_PER_STRIPE] = {{NULL}};
static size_t stack_chunk_counts[VX_STRIPE_COUNT] = {0};
static size_t stack_counts[VX_STRIPE_COUNT] = {0};

static uint32_t *stack_hash_slots[VX_STRIPE_COUNT] = {NULL};
static size_t stack_hash_capacities[VX_STRIPE_COUNT] = {0};

static pthread_mutex_t stack_locks[VX_STRIPE_COUNT];

static uint32_t hash_frames(void **frames, int depth)
{
    uint64_t h = 5381;
    for (int i = 0; i < depth; i++)
        h = ((h << 5) + h) ^ (uint64_t)(uintptr_t)frames[i];
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33;
    return (uint32_t)h;
}

/* low bits pick the stripe, see slot_of() in tracker.c */
static inline uint32_t stack_slot_of(uint32_t hash, size_t cap)
{
    return (uint32_t)((hash / VX_STRIPE_COUNT) % cap);
}

/* emergency mode: the crashed thread may own the lock, give up after 1s */
static bool stack_lock(uint32_t s);
static void stack_unlock(uint32_t s, bool held);

static inline VxStackEntry *get_entry_in_stripe(uint32_t stripe, size_t idx)
{
    if (stripe >= VX_STRIPE_COUNT)
        return NULL;
    size_t chunk_idx = idx / VX_STACK_CHUNK_SIZE;
    size_t offset = idx % VX_STACK_CHUNK_SIZE;
    if (chunk_idx >= stack_chunk_counts[stripe])
        return NULL;
    VxStackEntry *chunk = stack_chunks[stripe][chunk_idx];
    if (!chunk)
        return NULL;
    return &chunk[offset];
}

static int self_range_cb(struct dl_phdr_info *info, size_t size, void *data);

void vx_stacktrace_init(void)
{
    dl_iterate_phdr(self_range_cb, (void *)&vx_stacktrace_register_event);
    for (int i = 0; i < VX_STRIPE_COUNT; i++)
    {
        for (int c = 0; c < VX_MAX_CHUNKS_PER_STRIPE; c++)
        {
            stack_chunks[i][c] = NULL;
        }
        stack_chunk_counts[i] = 0;
        stack_counts[i] = 0;

        size_t entries_size = VX_STACK_CHUNK_SIZE * sizeof(VxStackEntry);
        VxStackEntry *first_chunk = mmap(NULL, entries_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (first_chunk != MAP_FAILED)
        {
            memset(first_chunk, 0, entries_size);
            stack_chunks[i][0] = first_chunk;
            stack_chunk_counts[i] = 1;
        }

        stack_hash_capacities[i] = 2048;
        size_t hash_size = stack_hash_capacities[i] * sizeof(uint32_t);
        stack_hash_slots[i] = mmap(NULL, hash_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (stack_hash_slots[i] == MAP_FAILED)
            stack_hash_slots[i] = NULL;
        else
            memset(stack_hash_slots[i], 0, hash_size);

        pthread_mutex_init(&stack_locks[i], NULL);
    }
}

static bool stack_lock(uint32_t s)
{
    if (VX_LIKELY(!vx_emergency))
    {
        pthread_mutex_lock(&stack_locks[s]);
        return true;
    }
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += 1;
    return pthread_mutex_timedlock(&stack_locks[s], &deadline) == 0;
}

static void stack_unlock(uint32_t s, bool held)
{
    if (held)
        pthread_mutex_unlock(&stack_locks[s]);
}

static void resize_stack_hash(uint32_t stripe)
{
    size_t old_cap = stack_hash_capacities[stripe];
    size_t new_cap = old_cap * 2;
    size_t new_size = new_cap * sizeof(uint32_t);
    uint32_t *new_slots = mmap(NULL, new_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (new_slots == MAP_FAILED)
        return;
    memset(new_slots, 0, new_size);

    for (size_t entry_idx = 0; entry_idx < stack_counts[stripe]; entry_idx++)
    {
        VxStackEntry *e = get_entry_in_stripe(stripe, entry_idx);
        if (!e)
            continue;
        uint32_t h = e->hash;
        uint32_t slot = stack_slot_of(h, new_cap);
        while (new_slots[slot] != 0)
        {
            slot = (slot + 1) % new_cap;
        }
        new_slots[slot] = entry_idx + 1;
    }

    if (stack_hash_slots[stripe])
    {
        munmap(stack_hash_slots[stripe], old_cap * sizeof(uint32_t));
    }
    stack_hash_slots[stripe] = new_slots;
    stack_hash_capacities[stripe] = new_cap;
}

/* our own address range, to strip libvortex frames without calling dladdr() per alloc */
static uintptr_t self_lo = 0, self_hi = 0;

static int self_range_cb(struct dl_phdr_info *info, size_t size, void *data)
{
    (void)size;
    uintptr_t probe = (uintptr_t)data;
    uintptr_t lo = (uintptr_t)-1, hi = 0;
    bool contains = false;
    for (int i = 0; i < info->dlpi_phnum; i++)
    {
        const ElfW(Phdr) *ph = &info->dlpi_phdr[i];
        if (ph->p_type != PT_LOAD)
            continue;
        uintptr_t seg_lo = info->dlpi_addr + ph->p_vaddr;
        uintptr_t seg_hi = seg_lo + ph->p_memsz;
        if (seg_lo < lo)
            lo = seg_lo;
        if (seg_hi > hi)
            hi = seg_hi;
        if (probe >= seg_lo && probe < seg_hi)
            contains = true;
    }
    if (contains)
    {
        self_lo = lo;
        self_hi = hi;
        return 1;
    }
    return 0;
}

static inline bool frame_is_internal(void *addr)
{
    uintptr_t a = (uintptr_t)addr;
    return a >= self_lo && a < self_hi;
}

static _Atomic size_t vx_sampled_out_allocs = 0;

size_t vx_stacktrace_unsampled_count(void)
{
    return atomic_load_explicit(&vx_sampled_out_allocs, memory_order_relaxed);
}

static uint32_t stacktrace_register_impl(bool is_alloc, void *pc);
static uint32_t register_actual(void **actual_frames, int actual_depth, bool is_alloc);

/* returns 0 when not sampled */
uint32_t vx_stacktrace_register_alloc(size_t size)
{
    if (atomic_load_explicit(&vx_paused, memory_order_relaxed))
        return 0;
    static VX_TLS uint32_t sample_counter = 0;
    size_t rate = vx_config.sample_rate;
    if (rate > 1 && size < VX_SAMPLE_ALWAYS_BYTES)
    {
        if ((++sample_counter % rate) != 0)
        {
            atomic_fetch_add_explicit(&vx_sampled_out_allocs, 1, memory_order_relaxed);
            return 0;
        }
    }
    return stacktrace_register_impl(true, NULL);
}

uint32_t vx_stacktrace_register_event(void)
{
    return stacktrace_register_impl(false, NULL);
}

/* signal handler: start at the interrupted pc */
uint32_t vx_stacktrace_register_event_at(void *pc)
{
    return stacktrace_register_impl(false, pc);
}

uint32_t vx_stacktrace_register_frames(void **frames, int depth)
{
    if (!frames || depth <= 0)
        return 0;
    if (depth > VX_MAX_STACK_FRAMES)
        depth = VX_MAX_STACK_FRAMES;
    return register_actual(frames, depth, false);
}

uint32_t vx_stacktrace_register(void)
{
    return stacktrace_register_impl(true, NULL);
}

static uint32_t stacktrace_register_impl(bool is_alloc, void *pc)
{
    if (!vx_config.stack_depth)
        return 0;

    void *frames[VX_MAX_STACK_FRAMES + 8];
    int depth = backtrace(frames, vx_config.stack_depth + 8);

    /* skip our own frames */
    int skip = 0;
    if (self_hi)
    {
        while (skip < depth && frame_is_internal(frames[skip]))
            skip++;
    }
    else
    {
        skip = 2;
    }

    bool pc_matched = false;
    if (pc)
    {
        for (int i = 0; i < depth; i++)
        {
            uintptr_t d = (uintptr_t)frames[i] > (uintptr_t)pc ? (uintptr_t)frames[i] - (uintptr_t)pc : (uintptr_t)pc - (uintptr_t)frames[i];
            if (d <= 16)
            {
                skip = i;
                pc_matched = true;
                break;
            }
        }
    }

    int actual_depth = depth - skip;
    if (actual_depth <= 0)
        return 0;
    if (actual_depth > VX_MAX_STACK_FRAMES)
        actual_depth = VX_MAX_STACK_FRAMES;

    void *actual_frames[VX_MAX_STACK_FRAMES];
    for (int i = 0; i < actual_depth; i++)
        actual_frames[i] = frames[i + skip];
    /* symbolization uses addr-1; the faulting pc is not a return address */
    if (pc_matched)
        actual_frames[0] = (void *)((uintptr_t)actual_frames[0] + 1);

    return register_actual(actual_frames, actual_depth, is_alloc);
}

static uint32_t register_actual(void **actual_frames, int actual_depth, bool is_alloc)
{
    uint32_t hash = hash_frames(actual_frames, actual_depth);
    uint32_t stripe = hash % VX_STRIPE_COUNT;

    bool held = stack_lock(stripe);
    if (!stack_hash_slots[stripe] || stack_chunk_counts[stripe] == 0)
    {
        stack_unlock(stripe, held);
        return 0;
    }

    uint32_t hcap = stack_hash_capacities[stripe];
    uint32_t slot = stack_slot_of(hash, hcap);
    uint32_t start_slot = slot;

    while (stack_hash_slots[stripe][slot] != 0)
    {
        uint32_t entry_idx = stack_hash_slots[stripe][slot] - 1;
        VxStackEntry *e = get_entry_in_stripe(stripe, entry_idx);
        if (e && e->depth == (uint32_t)actual_depth &&
            memcmp(e->frames, actual_frames, actual_depth * sizeof(void *)) == 0)
        {
            if (is_alloc)
                e->alloc_count++;
            stack_unlock(stripe, held);
            return ((stripe & 0xFF) << 24) | (entry_idx + 1);
        }
        slot = (slot + 1) % hcap;
        if (slot == start_slot)
            break;
    }

    if (stack_counts[stripe] * 2 >= stack_hash_capacities[stripe])
    {
        resize_stack_hash(stripe);
        hcap = stack_hash_capacities[stripe];
        slot = stack_slot_of(hash, hcap);
        while (stack_hash_slots[stripe][slot] != 0)
        {
            slot = (slot + 1) % hcap;
        }
    }

    size_t new_idx = stack_counts[stripe];
    size_t chunk_idx = new_idx / VX_STACK_CHUNK_SIZE;
    size_t offset = new_idx % VX_STACK_CHUNK_SIZE;

    if (chunk_idx >= VX_MAX_CHUNKS_PER_STRIPE)
    {
        stack_unlock(stripe, held);
        return 0;
    }

    if (chunk_idx >= stack_chunk_counts[stripe])
    {
        size_t entries_size = VX_STACK_CHUNK_SIZE * sizeof(VxStackEntry);
        VxStackEntry *new_chunk = mmap(NULL, entries_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (new_chunk == MAP_FAILED)
        {
            stack_unlock(stripe, held);
            return 0;
        }
        memset(new_chunk, 0, entries_size);
        __atomic_store_n(&stack_chunks[stripe][chunk_idx], new_chunk, __ATOMIC_RELEASE);
        stack_chunk_counts[stripe] = chunk_idx + 1;
    }

    VxStackEntry *e = &stack_chunks[stripe][chunk_idx][offset];
    memset(e, 0, sizeof(VxStackEntry));
    e->depth = actual_depth;
    e->hash = hash;
    e->alloc_count = is_alloc ? 1 : 0;
    memcpy(e->frames, actual_frames, actual_depth * sizeof(void *));

    stack_counts[stripe]++;
    stack_hash_slots[stripe][slot] = new_idx + 1;

    stack_unlock(stripe, held);
    return ((stripe & 0xFF) << 24) | (new_idx + 1);
}

VxStackEntry *vx_stacktrace_get(uint32_t id)
{
    if (id == 0)
        return NULL;
    uint32_t stripe = (id >> 24) & 0xFF;
    uint32_t idx = (id & 0xFFFFFF) - 1;
    if (stripe >= VX_STRIPE_COUNT || idx >= stack_counts[stripe])
        return NULL;

    size_t chunk_idx = idx / VX_STACK_CHUNK_SIZE;
    size_t offset = idx % VX_STACK_CHUNK_SIZE;
    if (chunk_idx >= VX_MAX_CHUNKS_PER_STRIPE)
        return NULL;

    VxStackEntry *chunk = __atomic_load_n(&stack_chunks[stripe][chunk_idx], __ATOMIC_ACQUIRE);
    if (!chunk)
        return NULL;
    return &chunk[offset];
}

void vx_stacktrace_get_all(VxStackEntry **entries, size_t *count)
{
    size_t total = 0;
    for (int i = 0; i < VX_STRIPE_COUNT; i++)
        total += stack_counts[i];
    if (total == 0)
    {
        *entries = NULL;
        *count = 0;
        return;
    }
    size_t size = total * sizeof(VxStackEntry);
    VxStackEntry *arr = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (arr == MAP_FAILED)
    {
        *entries = NULL;
        *count = 0;
        return;
    }
    size_t j = 0;
    for (int s = 0; s < VX_STRIPE_COUNT; s++)
    {
        bool held = stack_lock((uint32_t)s);
        for (size_t i = 0; i < stack_counts[s]; i++)
        {
            VxStackEntry *e = get_entry_in_stripe(s, i);
            if (e && j < total)
            {
                arr[j] = *e;
                arr[j].hash = ((s & 0xFF) << 24) | (i + 1);
                j++;
            }
        }
        stack_unlock((uint32_t)s, held);
    }
    *entries = arr;
    *count = j;
}

void vx_stacktrace_free_all(VxStackEntry *entries, size_t count)
{
    if (entries && count > 0)
    {
        munmap(entries, count * sizeof(VxStackEntry));
    }
}

typedef char *(*cxa_demangle_fn)(const char *, char *, size_t *, int *);
static cxa_demangle_fn p_cxa_demangle = NULL;
static pthread_once_t demangle_once = PTHREAD_ONCE_INIT;

static void init_demangle(void)
{
    p_cxa_demangle = (cxa_demangle_fn)dlsym(RTLD_DEFAULT, "__cxa_demangle");
}

char *vx_demangle(const char *mangled, char *buf, size_t buf_len)
{
    pthread_once(&demangle_once, init_demangle);
    if (!p_cxa_demangle || !mangled)
        return NULL;
    int status = 0;
    char *demangled = p_cxa_demangle(mangled, NULL, NULL, &status);
    if (status == 0 && demangled)
    {
        if (buf && buf_len > 0)
        {
            strncpy(buf, demangled, buf_len - 1);
            buf[buf_len - 1] = '\0';
            if (real_free)
                real_free(demangled);
            else
                free(demangled);
            return buf;
        }
        return demangled;
    }
    if (demangled)
    {
        if (real_free)
            real_free(demangled);
        else
            free(demangled);
    }
    return NULL;
}

/*
 * Symbolization. dladdr() is too slow on big binaries (linear symbol scan per call), so:
 * objects indexed once with dl_iterate_phdr, one `addr2line -f -C` per binary in chunks
 * under VORTEX_SYMBOL_TIMEOUT_MS, results cached per address. Fallback: module(+0xOFFSET).
 */

typedef struct
{
    uintptr_t lo, hi;
    uint32_t obj;
} SegRange;

typedef struct
{
    char *name;
    uintptr_t bias;
} ObjInfo;

static SegRange *seg_ranges = NULL;
static size_t seg_count = 0, seg_cap = 0;
static ObjInfo *obj_table = NULL;
static size_t obj_count = 0, obj_cap = 0;
static bool obj_index_ok = false;

static char *dup_str(const char *s)
{
    size_t n = strlen(s) + 1;
    char *d = real_malloc(n);
    if (d)
        memcpy(d, s, n);
    return d;
}

static void free_object_index(void)
{
    for (size_t i = 0; i < obj_count; i++)
        real_free(obj_table[i].name);
    real_free(obj_table);
    real_free(seg_ranges);
    obj_table = NULL;
    seg_ranges = NULL;
    obj_count = obj_cap = seg_count = seg_cap = 0;
    obj_index_ok = false;
}

static int phdr_cb(struct dl_phdr_info *info, size_t size, void *data)
{
    (void)size;
    (void)data;
    char exe[4096];
    const char *name = info->dlpi_name ? info->dlpi_name : "";
    if (!*name)
    {
        /* main program has an empty name */
        ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
        if (n > 0)
        {
            exe[n] = '\0';
            name = exe;
        }
    }

    if (obj_count == obj_cap)
    {
        size_t nc = obj_cap ? obj_cap * 2 : 64;
        ObjInfo *t = real_realloc(obj_table, nc * sizeof(ObjInfo));
        if (!t)
            return 1;
        obj_table = t;
        obj_cap = nc;
    }
    char *nm = dup_str(name);
    if (!nm)
        return 1;
    uint32_t oi = (uint32_t)obj_count;
    obj_table[obj_count].name = nm;
    obj_table[obj_count].bias = info->dlpi_addr;
    obj_count++;

    for (int i = 0; i < info->dlpi_phnum; i++)
    {
        const ElfW(Phdr) *ph = &info->dlpi_phdr[i];
        if (ph->p_type != PT_LOAD)
            continue;
        if (seg_count == seg_cap)
        {
            size_t nc = seg_cap ? seg_cap * 2 : 256;
            SegRange *t = real_realloc(seg_ranges, nc * sizeof(SegRange));
            if (!t)
                return 1;
            seg_ranges = t;
            seg_cap = nc;
        }
        seg_ranges[seg_count].lo = info->dlpi_addr + ph->p_vaddr;
        seg_ranges[seg_count].hi = seg_ranges[seg_count].lo + ph->p_memsz;
        seg_ranges[seg_count].obj = oi;
        seg_count++;
    }
    return 0;
}

static int seg_cmp(const void *x, const void *y)
{
    const SegRange *a = x, *b = y;
    return (a->lo > b->lo) - (a->lo < b->lo);
}

static void build_object_index(void)
{
    free_object_index();
    dl_iterate_phdr(phdr_cb, NULL);
    qsort(seg_ranges, seg_count, sizeof(SegRange), seg_cmp);
    obj_index_ok = true;
}

static const ObjInfo *find_object(uintptr_t addr)
{
    size_t lo = 0, hi = seg_count;
    while (lo < hi)
    {
        size_t mid = lo + (hi - lo) / 2;
        if (seg_ranges[mid].lo <= addr)
            lo = mid + 1;
        else
            hi = mid;
    }
    if (lo == 0)
        return NULL;
    const SegRange *r = &seg_ranges[lo - 1];
    if (addr >= r->hi)
        return NULL;
    return &obj_table[r->obj];
}

/* symbol cache, keyed by frame address */

typedef struct SymNode
{
    void *addr;
    char *func;
    char *text;
    struct SymNode *next;
} SymNode;

#define VX_SYM_CACHE_SIZE 32768 /* 2^15, see sym_hash() */
static SymNode *sym_cache[VX_SYM_CACHE_SIZE] = {NULL};
static pthread_mutex_t sym_lock = PTHREAD_MUTEX_INITIALIZER;

static inline uint32_t sym_hash(void *a)
{
    return (uint32_t)(((uint64_t)(uintptr_t)a * 0x9E3779B97F4A7C15ULL) >> 49);
}

static SymNode *sym_find(void *addr)
{
    uint32_t h = sym_hash(addr);
    pthread_mutex_lock(&sym_lock);
    SymNode *n = sym_cache[h];
    while (n && n->addr != addr)
        n = n->next;
    pthread_mutex_unlock(&sym_lock);
    return n;
}

static SymNode *sym_put(void *addr, const char *func, const char *text)
{
    uint32_t h = sym_hash(addr);
    pthread_mutex_lock(&sym_lock);
    for (SymNode *n = sym_cache[h]; n; n = n->next)
    {
        if (n->addr == addr)
        {
            pthread_mutex_unlock(&sym_lock);
            return n;
        }
    }
    SymNode *node = real_malloc(sizeof(SymNode));
    if (node)
    {
        node->addr = addr;
        node->func = func ? dup_str(func) : NULL;
        node->text = dup_str(text);
        node->next = sym_cache[h];
        sym_cache[h] = node;
    }
    pthread_mutex_unlock(&sym_lock);
    return node;
}

/* paths under cwd are printed relative */
static char cwd_prefix[4096];
static size_t cwd_prefix_len = 0;

static void init_cwd_prefix(void)
{
    cwd_prefix_len = 0;
    if (getcwd(cwd_prefix, sizeof(cwd_prefix) - 2))
    {
        cwd_prefix_len = strlen(cwd_prefix);
        if (cwd_prefix_len <= 1)
            cwd_prefix_len = 0;
        else
            cwd_prefix[cwd_prefix_len++] = '/';
    }
}

static void format_frame_text(char *out, size_t cap, void *frame, const ObjInfo *o,
                              const char *func, const char *fileline)
{
    int n;
    const char *mod = "";
    if (o)
    {
        const char *slash = strrchr(o->name, '/');
        mod = slash ? slash + 1 : o->name;
    }
    if (o && func)
        n = snprintf(out, cap, "%s(%.1024s) [%p]\n", mod, func, frame);
    else if (o)
        n = snprintf(out, cap, "%s(+0x%lx) [%p]\n", mod,
                     (unsigned long)((uintptr_t)frame - o->bias), frame);
    else
        n = snprintf(out, cap, "[%p]\n", frame);
    if (n < 0)
        n = 0;
    if ((size_t)n >= cap)
        n = (int)cap - 1;
    if (fileline && fileline[0] && fileline[0] != '?')
    {
        if (cwd_prefix_len && strncmp(fileline, cwd_prefix, cwd_prefix_len) == 0)
            fileline += cwd_prefix_len;
        snprintf(out + n, cap - (size_t)n, "    at %.1024s\n", fileline);
    }
}

static SymNode *sym_resolve_cheap(void *frame)
{
    const ObjInfo *o = obj_index_ok ? find_object((uintptr_t)frame) : NULL;
    char text[3072];
    format_frame_text(text, sizeof(text), frame, o, NULL, NULL);
    return sym_put(frame, NULL, text);
}

/* flame graph label */
void vx_stacktrace_frame_label(void *ip, char *buf, size_t cap)
{
    SymNode *n = sym_find(ip);
    if (n && n->func)
    {
        snprintf(buf, cap, "%.*s", (int)(cap - 1), n->func);
        return;
    }
    const ObjInfo *o = obj_index_ok ? find_object((uintptr_t)ip) : NULL;
    if (o)
    {
        const char *base = strrchr(o->name, '/');
        snprintf(buf, cap, "%s+0x%lx", base ? base + 1 : o->name,
                 (unsigned long)((uintptr_t)ip - o->bias));
    }
    else
    {
        snprintf(buf, cap, "%p", ip);
    }
}


#define VX_ADDR2LINE_CHUNK 2048
#define VX_DEFAULT_SYMBOL_TIMEOUT_MS 30000

static bool addr2line_spawn_failed = false;

/* addr2line prints 2 lines per address: lines[2i] = function, lines[2i+1] = file:line.
 * The child is killed after timeout_ms. */
static char *run_addr2line(const char *binary, const uintptr_t *offs, size_t n,
                           char **lines, int timeout_ms)
{
    for (size_t i = 0; i < 2 * n; i++)
        lines[i] = NULL;
    if (!binary || n == 0 || timeout_ms <= 0)
        return NULL;

    char **argv = real_malloc((n + 6) * sizeof(char *));
    char *strbuf = real_malloc(n * 24 + 1);
    size_t env_count = 0;
    while (environ && environ[env_count])
        env_count++;
    char **envp = real_malloc((env_count + 1) * sizeof(char *));
    char *out = NULL;
    if (!argv || !strbuf || !envp)
        goto done;

    argv[0] = "addr2line";
    argv[1] = "-f";
    argv[2] = "-C";
    argv[3] = "-e";
    argv[4] = (char *)binary;
    char *w = strbuf;
    for (size_t i = 0; i < n; i++)
    {
        argv[5 + i] = w;
        w += snprintf(w, 24, "0x%lx", (unsigned long)offs[i]) + 1;
    }
    argv[5 + n] = NULL;

    size_t ei = 0;
    for (size_t i = 0; i < env_count; i++)
    {
        /* no LD_PRELOAD for addr2line */
        if (strncmp(environ[i], "LD_PRELOAD=", 11) != 0)
            envp[ei++] = environ[i];
    }
    envp[ei] = NULL;

    int pipefd[2];
    if (pipe2(pipefd, O_CLOEXEC) != 0)
        goto done;

    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, pipefd[1], STDOUT_FILENO);
    posix_spawn_file_actions_addopen(&fa, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addopen(&fa, STDIN_FILENO, "/dev/null", O_RDONLY, 0);

    pid_t pid = 0;
    int rc = posix_spawnp(&pid, "addr2line", &fa, NULL, argv, envp);
    if (rc != 0)
        rc = posix_spawn(&pid, "/usr/bin/addr2line", &fa, NULL, argv, envp);
    posix_spawn_file_actions_destroy(&fa);
    close(pipefd[1]);
    if (rc != 0)
    {
        addr2line_spawn_failed = true;
        close(pipefd[0]);
        goto done;
    }

    size_t cap = n * 128 + 256, len = 0;
    out = real_malloc(cap);
    uint64_t deadline = vx_now_ns() + (uint64_t)timeout_ms * 1000000ULL;
    bool timed_out = false;
    while (out)
    {
        uint64_t now = vx_now_ns();
        if (now >= deadline)
        {
            timed_out = true;
            break;
        }
        int remain_ms = (int)((deadline - now) / 1000000ULL) + 1;
        struct pollfd pfd = {.fd = pipefd[0], .events = POLLIN, .revents = 0};
        int pr = poll(&pfd, 1, remain_ms);
        if (pr < 0)
        {
            if (errno == EINTR)
                continue;
            break;
        }
        if (pr == 0)
        {
            timed_out = true;
            break;
        }
        if (len + 4096 >= cap)
        {
            char *bigger = real_realloc(out, cap * 2);
            if (!bigger)
                break;
            out = bigger;
            cap *= 2;
        }
        ssize_t k = read(pipefd[0], out + len, cap - len - 1);
        if (k <= 0)
            break;
        len += (size_t)k;
    }
    if (timed_out)
        kill(pid, SIGKILL);
    close(pipefd[0]);
    int st;
    waitpid(pid, &st, 0);

    if (out)
    {
        out[len] = '\0';
        size_t li = 0;
        char *p = out;
        while (li < 2 * n && p < out + len)
        {
            char *nl = memchr(p, '\n', (size_t)(out + len - p));
            if (!nl)
                break;
            *nl = '\0';
            lines[li++] = p;
            p = nl + 1;
        }
    }

done:
    real_free(argv);
    real_free(strbuf);
    real_free(envp);
    return out;
}

typedef struct
{
    uint32_t obj;
    uintptr_t off;
    void *frame;
} PendingAddr;

static int pending_cmp(const void *x, const void *y)
{
    const PendingAddr *a = x, *b = y;
    if (a->obj != b->obj)
        return a->obj < b->obj ? -1 : 1;
    if (a->frame != b->frame)
        return (uintptr_t)a->frame < (uintptr_t)b->frame ? -1 : 1;
    return 0;
}

void vx_stacktrace_prefetch_symbols(void)
{
    bool prev_sym = vx_in_symbolize;
    vx_in_symbolize = true;

    build_object_index();
    init_cwd_prefix();

    VxStackEntry *entries = NULL;
    size_t count = 0;
    vx_stacktrace_get_all(&entries, &count);

    size_t total = 0;
    for (size_t i = 0; i < count; i++)
        total += entries[i].depth;

    PendingAddr *pend = total ? real_malloc(total * sizeof(PendingAddr)) : NULL;
    size_t np = 0;
    if (pend)
    {
        for (size_t i = 0; i < count; i++)
        {
            for (uint32_t j = 0; j < entries[i].depth; j++)
            {
                void *fr = entries[i].frames[j];
                if (sym_find(fr))
                    continue;
                const ObjInfo *o = find_object((uintptr_t)fr);
                if (!o || !vx_config.symbolize)
                {
                    sym_resolve_cheap(fr);
                    continue;
                }
                pend[np].obj = (uint32_t)(o - obj_table);
                pend[np].off = (uintptr_t)fr - 1 - o->bias;
                pend[np].frame = fr;
                np++;
            }
        }
        qsort(pend, np, sizeof(PendingAddr), pending_cmp);

        size_t u = 0;
        for (size_t k = 0; k < np; k++)
        {
            if (u > 0 && pend[u - 1].frame == pend[k].frame)
                continue;
            pend[u++] = pend[k];
        }
        np = u;
    }

    uintptr_t *offs = real_malloc(VX_ADDR2LINE_CHUNK * sizeof(uintptr_t));
    void **frs = real_malloc(VX_ADDR2LINE_CHUNK * sizeof(void *));
    char **lines = real_malloc(2 * VX_ADDR2LINE_CHUNK * sizeof(char *));
    if (!offs || !frs || !lines)
        np = 0;

    uint64_t budget_ms = vx_config.symbol_timeout_ms ? vx_config.symbol_timeout_ms
                                                     : VX_DEFAULT_SYMBOL_TIMEOUT_MS;
    uint64_t t_start = vx_now_ns();
    bool budget_exhausted = false;

    size_t i = 0;
    while (i < np)
    {
        size_t g_end = i;
        while (g_end < np && pend[g_end].obj == pend[i].obj)
            g_end++;
        const ObjInfo *o = &obj_table[pend[i].obj];

        for (size_t c = i; c < g_end; c += VX_ADDR2LINE_CHUNK)
        {
            size_t n = (g_end - c < VX_ADDR2LINE_CHUNK) ? g_end - c : VX_ADDR2LINE_CHUNK;
            for (size_t k = 0; k < n; k++)
            {
                offs[k] = pend[c + k].off;
                frs[k] = pend[c + k].frame;
            }

            uint64_t elapsed_ms = (vx_now_ns() - t_start) / 1000000ULL;
            int remain = (elapsed_ms >= budget_ms) ? 0 : (int)(budget_ms - elapsed_ms);
            if (remain == 0)
                budget_exhausted = true;

            char *buf = run_addr2line(o->name, offs, n, lines, remain);
            for (size_t k = 0; k < n; k++)
            {
                const char *func = lines[2 * k];
                if (func && (!*func || func[0] == '?'))
                    func = NULL;
                char text[3072];
                format_frame_text(text, sizeof(text), frs[k], o, func, lines[2 * k + 1]);
                sym_put(frs[k], func, text);
            }
            real_free(buf);
        }
        i = g_end;
    }

    if (vx_config.verbose)
    {
        if (addr2line_spawn_failed)
            fprintf(stderr, "[Vortex] addr2line not found: install binutils to get function names and file:line.\n");
        else if (budget_exhausted)
            fprintf(stderr, "[Vortex] Symbol resolution hit VORTEX_SYMBOL_TIMEOUT_MS; remaining frames are shown as module+offset.\n");
    }

    real_free(offs);
    real_free(frs);
    real_free(lines);
    real_free(pend);
    vx_stacktrace_free_all(entries, count);
    vx_in_symbolize = prev_sym;
}

/* caller frees with real_free */
char *vx_stacktrace_symbolize(uint32_t id)
{
    VxStackEntry *entry = vx_stacktrace_get(id);
    if (!entry)
        return NULL;

    bool prev_sym = vx_in_symbolize;
    vx_in_symbolize = true;

    if (!obj_index_ok)
        build_object_index();

    size_t cap = 4096, len = 0;
    char *result = real_malloc(cap);
    if (!result)
    {
        vx_in_symbolize = prev_sym;
        return NULL;
    }
    result[0] = '\0';

    for (uint32_t i = 0; i < entry->depth; i++)
    {
        SymNode *n = sym_find(entry->frames[i]);
        if (!n)
            n = sym_resolve_cheap(entry->frames[i]);
        if (!n || !n->text)
            continue;

        /* stop at libc start-up code */
        if (n->func && (strcmp(n->func, "__libc_start_call_main") == 0 ||
                        strcmp(n->func, "__libc_start_main_impl") == 0 ||
                        strcmp(n->func, "__libc_start_main") == 0 ||
                        strcmp(n->func, "_start") == 0))
            break;

        size_t blen = strlen(n->text);
        if (len + blen + 1 >= cap)
        {
            while (len + blen + 1 >= cap)
                cap *= 2;
            char *bigger = real_realloc(result, cap);
            if (!bigger)
                break;
            result = bigger;
        }
        memcpy(result + len, n->text, blen + 1);
        len += blen;
    }

    vx_in_symbolize = prev_sym;
    return result;
}

void vx_stacktrace_atfork_prepare(void)
{
    pthread_mutex_lock(&sym_lock);
    for (int i = 0; i < VX_STRIPE_COUNT; i++)
    {
        pthread_mutex_lock(&stack_locks[i]);
    }
}

void vx_stacktrace_atfork_parent(void)
{
    for (int i = 0; i < VX_STRIPE_COUNT; i++)
    {
        pthread_mutex_unlock(&stack_locks[i]);
    }
    pthread_mutex_unlock(&sym_lock);
}

void vx_stacktrace_atfork_child(void)
{
    for (int i = 0; i < VX_STRIPE_COUNT; i++)
    {
        pthread_mutex_unlock(&stack_locks[i]);
    }
    pthread_mutex_unlock(&sym_lock);
}

void vx_stacktrace_cleanup(void)
{
    pthread_mutex_lock(&sym_lock);
    for (int i = 0; i < VX_SYM_CACHE_SIZE; i++)
    {
        SymNode *n = sym_cache[i];
        while (n)
        {
            SymNode *next = n->next;
            if (real_free)
            {
                real_free(n->func);
                real_free(n->text);
                real_free(n);
            }
            n = next;
        }
        sym_cache[i] = NULL;
    }
    pthread_mutex_unlock(&sym_lock);
    free_object_index();

    for (int s = 0; s < VX_STRIPE_COUNT; s++)
    {
        pthread_mutex_lock(&stack_locks[s]);
        for (size_t c = 0; c < stack_chunk_counts[s]; c++)
        {
            if (stack_chunks[s][c])
            {
                munmap(stack_chunks[s][c], VX_STACK_CHUNK_SIZE * sizeof(VxStackEntry));
                stack_chunks[s][c] = NULL;
            }
        }
        stack_chunk_counts[s] = 0;
        stack_counts[s] = 0;
        if (stack_hash_slots[s])
        {
            munmap(stack_hash_slots[s], stack_hash_capacities[s] * sizeof(uint32_t));
            stack_hash_slots[s] = NULL;
            stack_hash_capacities[s] = 0;
        }
        pthread_mutex_unlock(&stack_locks[s]);
    }
}
