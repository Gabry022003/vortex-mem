/* LD_PRELOAD allocator hooks */
#include "internal.h"
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <stdarg.h>
#include <wchar.h>
#include <execinfo.h>
#include <ucontext.h>

void *(*real_malloc)(size_t) = NULL;
void (*real_free)(void *) = NULL;
void *(*real_calloc)(size_t, size_t) = NULL;
void *(*real_realloc)(void *, size_t) = NULL;
int (*real_posix_memalign)(void **, size_t, size_t) = NULL;
void *(*real_aligned_alloc)(size_t, size_t) = NULL;
void *(*real_memalign)(size_t, size_t) = NULL;
void *(*real_valloc)(size_t) = NULL;
void *(*real_pvalloc)(size_t) = NULL;
size_t (*real_malloc_usable_size)(void *) = NULL;
void *(*real_reallocarray)(void *, size_t, size_t) = NULL;

VX_TLS bool vx_in_hook = false;
VX_TLS bool vx_in_symbolize = false;
VX_TLS uint8_t vx_alloc_kind = VX_KIND_MALLOC;
VX_TLS uint8_t vx_dealloc_kind = VX_KIND_MALLOC;
atomic_bool vx_paused = false;
volatile int vx_emergency = 0;
VxConfig vx_config;
size_t vx_total_memory = 0;
static pthread_once_t init_once = PTHREAD_ONCE_INIT;

int vx_sig_pipe[2] = {-1, -1};
static volatile sig_atomic_t vx_in_sig_handler = 0;
static void *sig_altstack_mem = NULL;
static size_t sig_altstack_size = 64 * 1024;

static int boot_posix_memalign(void **memptr, size_t alignment, size_t size)
{
    void *p = vx_boot_memalign(alignment, size);
    if (!p)
        return 12; /* ENOMEM */
    *memptr = p;
    return 0;
}

static void *boot_valloc(size_t size)
{
    long ps = sysconf(_SC_PAGESIZE);
    return vx_boot_memalign(ps > 0 ? (size_t)ps : 4096, size);
}

/* signal-safe: plain stores only */
void vx_enter_emergency_mode(void)
{
    vx_emergency = 1;
    real_malloc = vx_boot_alloc;
    real_calloc = vx_boot_calloc;
    real_realloc = vx_boot_realloc;
    real_free = vx_boot_free;
    real_posix_memalign = boot_posix_memalign;
    real_aligned_alloc = vx_boot_memalign;
    real_memalign = vx_boot_memalign;
    real_valloc = boot_valloc;
    real_pvalloc = boot_valloc;
}

/* the telemetry thread writes the report and exits; returns only on timeout */
static void wait_for_report(unsigned ms)
{
    struct timespec ts = {0, 10 * 1000 * 1000};
    for (unsigned waited = 0; waited < ms; waited += 10)
        nanosleep(&ts, NULL);
}

static void setup_sigaltstack(void)
{
    sig_altstack_mem = mmap(NULL, sig_altstack_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (sig_altstack_mem != MAP_FAILED)
    {
        stack_t ss;
        ss.ss_sp = sig_altstack_mem;
        ss.ss_size = sig_altstack_size;
        ss.ss_flags = 0;
        sigaltstack(&ss, NULL);
    }
}

void vx_sig_init(void)
{
    if (pipe(vx_sig_pipe) == 0)
    {
        fcntl(vx_sig_pipe[0], F_SETFD, FD_CLOEXEC);
        fcntl(vx_sig_pipe[1], F_SETFD, FD_CLOEXEC);
        int flags0 = fcntl(vx_sig_pipe[0], F_GETFL, 0);
        fcntl(vx_sig_pipe[0], F_SETFL, flags0 | O_NONBLOCK);
        int flags1 = fcntl(vx_sig_pipe[1], F_GETFL, 0);
        fcntl(vx_sig_pipe[1], F_SETFL, flags1 | O_NONBLOCK);
    }
}

/* sig is blocked while its handler runs: unblock it, or raise() only marks it
 * pending and the process ends with _exit() instead of the signal */
static void reraise_default(int sig)
{
    signal(sig, SIG_DFL);
    sigset_t one;
    sigemptyset(&one);
    sigaddset(&one, sig);
    sigprocmask(SIG_UNBLOCK, &one, NULL);
    raise(sig);
    _exit(128 + sig);
}

static void sig_handler(int sig)
{
    if (vx_in_sig_handler)
    {
        _exit(128 + sig);
    }
    vx_in_sig_handler = 1;
    bool was_in_hook = vx_in_hook;
    atomic_store(&vx_config.track_allocs, false);
    vx_in_hook = true;

    /* interrupted inside malloc: arena lock may be held */
    if (was_in_hook)
        vx_enter_emergency_mode();

    if (vx_config.symbol_timeout_ms > 8000)
        vx_config.symbol_timeout_ms = 8000;

    bool pipe_written = false;
    if (vx_sig_pipe[1] >= 0)
    {
        int s = sig;
        ssize_t w = write(vx_sig_pipe[1], &s, sizeof(s));
        if (w == (ssize_t)sizeof(s))
        {
            pipe_written = true;
        }
    }

    if (pipe_written)
    {
        wait_for_report(15000);
        const char late_msg[] = "\n[Vortex] Report not completed in time after the termination signal.\n";
        ssize_t wr = write(STDERR_FILENO, late_msg, sizeof(late_msg) - 1);
        (void)wr;
    }
    else
    {
        const char term_msg[] = "Vortex: Termination signal caught, report generation skipped (pipe unavailable).\n";
        ssize_t wr = write(STDERR_FILENO, term_msg, sizeof(term_msg) - 1);
        (void)wr;
    }
    reraise_default(sig);
}

/* fatal signals: save pc/stack here, the telemetry thread writes the report (best effort) */
volatile int vx_crash_signal = 0;
void *vx_crash_address = NULL;
void *vx_crash_frames[VX_MAX_STACK_FRAMES + 8];
int vx_crash_depth = 0;

static void *crash_pc(void *uctx)
{
    if (!uctx)
        return NULL;
#if defined(__x86_64__)
    return (void *)((ucontext_t *)uctx)->uc_mcontext.gregs[REG_RIP];
#elif defined(__aarch64__)
    return (void *)((ucontext_t *)uctx)->uc_mcontext.pc;
#else
    return NULL;
#endif
}

static const char *crash_signal_name(int sig)
{
    switch (sig)
    {
    case SIGSEGV:
        return "SIGSEGV";
    case SIGBUS:
        return "SIGBUS";
    case SIGABRT:
        return "SIGABRT";
    case SIGFPE:
        return "SIGFPE";
    case SIGILL:
        return "SIGILL";
    default:
        return "signal";
    }
}

const char *vx_crash_signal_name(int sig)
{
    return crash_signal_name(sig);
}

static void crash_handler(int sig, siginfo_t *si, void *uctx)
{
    /* guard page hit: record and continue */
    if ((sig == SIGSEGV || sig == SIGBUS) && vx_guard_hi && si && vx_guard_handle_fault(si->si_addr, uctx))
        return;

    if (vx_in_sig_handler)
        reraise_default(sig);
    vx_in_sig_handler = 1;
    atomic_store(&vx_config.track_allocs, false);
    vx_enter_emergency_mode();
    if (vx_config.symbol_timeout_ms > 5000)
        vx_config.symbol_timeout_ms = 5000;

    /* si_addr is meaningless for raise()/kill() */
    vx_crash_address = (si && si->si_code > 0) ? si->si_addr : NULL;
    int depth = backtrace(vx_crash_frames, VX_MAX_STACK_FRAMES + 8);
    void *pc = crash_pc(uctx);
    int start = 0;
    bool pc_found = false;
    if (pc)
    {
        for (int i = 0; i < depth; i++)
        {
            uintptr_t a = (uintptr_t)vx_crash_frames[i], b = (uintptr_t)pc;
            if ((a > b ? a - b : b - a) <= 16)
            {
                start = i;
                pc_found = true;
                break;
            }
        }
    }
    if (start > 0)
    {
        memmove(vx_crash_frames, vx_crash_frames + start, (size_t)(depth - start) * sizeof(void *));
        depth -= start;
    }
    if (pc_found && depth > 0)
        vx_crash_frames[0] = (void *)((uintptr_t)vx_crash_frames[0] + 1); /* not a return address */
    vx_crash_depth = depth;
    vx_crash_signal = sig;

    char msg[160];
    int n = snprintf(msg, sizeof(msg), "\n[Vortex] %s caught: writing the report (best effort)...\n", crash_signal_name(sig));
    if (n > 0)
    {
        ssize_t wr = write(STDERR_FILENO, msg, (size_t)n);
        (void)wr;
    }

    if (vx_sig_pipe[1] >= 0)
    {
        int sg = sig;
        if (write(vx_sig_pipe[1], &sg, sizeof(sg)) == (ssize_t)sizeof(sg))
            wait_for_report(10000);
    }
    reraise_default(sig);
}

uint64_t vx_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + ts.tv_nsec;
}

static void load_config(void)
{
    const char *out = getenv("VORTEX_OUTPUT");
    if (out && *out)
    {
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wformat-truncation"
        if (out[0] == '/')
        {
            strncpy(vx_config.output_file, out, sizeof(vx_config.output_file) - 1);
        }
        else
        {
            char cwd[512];
            if (getcwd(cwd, sizeof(cwd)))
            {
                snprintf(vx_config.output_file, sizeof(vx_config.output_file), "%s/%s", cwd, out);
            }
            else
            {
                strncpy(vx_config.output_file, out, sizeof(vx_config.output_file) - 1);
            }
        }
    }
    else
    {
        char cwd[512];
        if (getcwd(cwd, sizeof(cwd)))
        {
            snprintf(vx_config.output_file, sizeof(vx_config.output_file), "%s/vortex_report.json", cwd);
        }
        else
        {
            strcpy(vx_config.output_file, "vortex_report.json");
        }
    }
#pragma GCC diagnostic pop
    vx_config.output_file[sizeof(vx_config.output_file) - 1] = '\0';

    const char *depth = getenv("VORTEX_STACK_DEPTH");
    vx_config.stack_depth = depth ? atoi(depth) : 16;
    if (vx_config.stack_depth > VX_MAX_STACK_FRAMES)
    {
        vx_config.stack_depth = VX_MAX_STACK_FRAMES;
    }

    const char *rz = getenv("VORTEX_RED_ZONES");
    vx_config.use_red_zones = rz ? (atoi(rz) != 0) : false;

    const char *quar = getenv("VORTEX_QUARANTINE");
    vx_config.use_quarantine = quar ? (atoi(quar) != 0) : false;

    const char *v = getenv("VORTEX_VERBOSE");
    vx_config.verbose = v ? (atoi(v) != 0) : true;

    /* VORTEX_TRACK_ALLOCS=0 = start paused */
    const char *t = getenv("VORTEX_TRACK_ALLOCS");
    atomic_store(&vx_config.track_allocs, true);
    atomic_store(&vx_paused, t ? (atoi(t) == 0) : false);

    /* stacks for 1 alloc out of N; leak counts stay exact */
    const char *smp = getenv("VORTEX_SAMPLE");
    long smp_n = smp ? atol(smp) : 1;
    vx_config.sample_rate = smp_n > 1 ? (size_t)smp_n : 1;

    const char *sym = getenv("VORTEX_SYMBOLIZE");
    vx_config.symbolize = sym ? (atoi(sym) != 0) : true;

    const char *gd = getenv("VORTEX_GUARD");
    long gd_n = gd ? atol(gd) : 0;
    vx_config.guard_rate = gd_n > 0 ? (size_t)gd_n : 0;
    const char *gs = getenv("VORTEX_GUARD_SLOTS");
    long gs_n = gs ? atol(gs) : 1024;
    vx_config.guard_slots = gs_n > 0 ? (size_t)gs_n : 1024;
    const char *gx = getenv("VORTEX_GUARD_EXACT");
    vx_config.guard_exact = gx ? (atoi(gx) != 0) : false;

    const char *symt = getenv("VORTEX_SYMBOL_TIMEOUT_MS");
    long symt_n = symt ? atol(symt) : 30000;
    vx_config.symbol_timeout_ms = symt_n > 0 ? (size_t)symt_n : 30000;

    const char *sarif = getenv("VORTEX_SARIF");
    if (sarif && *sarif && strcmp(sarif, "0") != 0)
    {
        vx_config.generate_sarif = true;
        if (strcmp(sarif, "1") != 0)
            strncpy(vx_config.sarif_file, sarif, sizeof(vx_config.sarif_file) - 1);
        else
            strcpy(vx_config.sarif_file, "vortex_report.sarif");
        vx_config.sarif_file[sizeof(vx_config.sarif_file) - 1] = '\0';
    }
    else
    {
        vx_config.generate_sarif = false;
        vx_config.sarif_file[0] = '\0';
    }

    const char *supp = getenv("VORTEX_SUPPRESS");
    if (supp && *supp)
    {
        strncpy(vx_config.suppress_file, supp, sizeof(vx_config.suppress_file) - 1);
        vx_config.suppress_file[sizeof(vx_config.suppress_file) - 1] = '\0';
    }
    else if (access(".vortexignore", R_OK) == 0)
    {
        strcpy(vx_config.suppress_file, ".vortexignore");
    }
    else
    {
        vx_config.suppress_file[0] = '\0';
    }
}

/* name.json -> name_<pid>.json */
static void suffix_with_pid(char *path, size_t cap, const char *ext, pid_t pid)
{
    if (!path[0])
        return;
    char base[512];
    strncpy(base, path, sizeof(base) - 1);
    base[sizeof(base) - 1] = '\0';
    size_t bl = strlen(base), el = strlen(ext);
    if (bl > el && strcmp(base + bl - el, ext) == 0)
        base[bl - el] = '\0';
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wformat-truncation"
    snprintf(path, cap, "%s_%d%s", base, (int)pid, ext);
#pragma GCC diagnostic pop
}

static void use_child_report_names(pid_t pid)
{
    suffix_with_pid(vx_config.output_file, sizeof(vx_config.output_file), ".json", pid);
    if (vx_config.generate_sarif)
        suffix_with_pid(vx_config.sarif_file, sizeof(vx_config.sarif_file), ".sarif", pid);
}

/* children inherit LD_PRELOAD: give them their own report file */
static void apply_process_role(void)
{
    char me[24];
    snprintf(me, sizeof(me), "%d", (int)getpid());
    const char *root = getenv("VORTEX_ROOT_PID");
    if (!root || !*root)
        setenv("VORTEX_ROOT_PID", me, 1);
    else if (strcmp(root, me) != 0)
        use_child_report_names(getpid());
}

static void do_init_real_functions(void)
{
    vx_in_hook = true;

    real_malloc = dlsym(RTLD_NEXT, "malloc");
    real_free = dlsym(RTLD_NEXT, "free");
    real_calloc = dlsym(RTLD_NEXT, "calloc");
    real_realloc = dlsym(RTLD_NEXT, "realloc");
    real_reallocarray = dlsym(RTLD_NEXT, "reallocarray");
    real_posix_memalign = dlsym(RTLD_NEXT, "posix_memalign");
    real_aligned_alloc = dlsym(RTLD_NEXT, "aligned_alloc");
    real_memalign = dlsym(RTLD_NEXT, "memalign");
    real_valloc = dlsym(RTLD_NEXT, "valloc");
    real_pvalloc = dlsym(RTLD_NEXT, "pvalloc");
    real_malloc_usable_size = dlsym(RTLD_NEXT, "malloc_usable_size");

    if (!real_malloc || !real_free || !real_calloc || !real_realloc)
    {
        fprintf(stderr, "Vortex: Failed to resolve libc symbols.\n");
        exit(1);
    }

    vx_in_hook = false;
}

static void init_real_functions(void)
{
    pthread_once(&init_once, do_init_real_functions);
}

static void vx_atfork_prepare(void)
{
    if (vx_in_symbolize)
        return;
    vx_boot_atfork_prepare();
    vx_guard_atfork_prepare();
    vx_tracker_atfork_prepare();
    vx_stacktrace_atfork_prepare();
}

static void vx_atfork_parent(void)
{
    if (vx_in_symbolize)
        return;
    vx_stacktrace_atfork_parent();
    vx_tracker_atfork_parent();
    vx_guard_atfork_parent();
    vx_boot_atfork_parent();
}

static void vx_atfork_child(void)
{
    if (vx_in_symbolize)
        return;
    vx_stacktrace_atfork_child();
    vx_tracker_atfork_child();
    vx_guard_atfork_child();
    vx_boot_atfork_child();
    if (vx_sig_pipe[0] >= 0)
        close(vx_sig_pipe[0]);
    if (vx_sig_pipe[1] >= 0)
        close(vx_sig_pipe[1]);
    vx_sig_init();
    use_child_report_names(getpid());
}

__attribute__((constructor)) static void vortex_init(void)
{
    init_real_functions();
    vx_in_hook = true;
    load_config();
    apply_process_role();
    vx_guard_init();
    vx_sig_init();
    vx_tracker_init(1024 * 1024);
    vx_stacktrace_init();

    void *dummy[1];
    backtrace(dummy, 1);

    vx_telemetry_init();

    pthread_atfork(vx_atfork_prepare, vx_atfork_parent, vx_atfork_child);

    setup_sigaltstack();

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = sig_handler;
    sa.sa_flags = SA_ONSTACK;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    struct sigaction sc;
    memset(&sc, 0, sizeof(sc));
    sc.sa_sigaction = crash_handler;
    sc.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigaction(SIGSEGV, &sc, NULL);
    sigaction(SIGBUS, &sc, NULL);
    sigaction(SIGABRT, &sc, NULL);
    sigaction(SIGFPE, &sc, NULL);
    sigaction(SIGILL, &sc, NULL);

    vx_in_hook = false;

    if (vx_config.verbose)
    {
        fprintf(stderr, "Vortex Profiler Loaded (PID: %d, output: %s)\n", getpid(), vx_config.output_file);
    }
}

__attribute__((destructor)) static void vortex_fini(void)
{
    unsetenv("LD_PRELOAD");
    atomic_store(&vx_config.track_allocs, false);
    vx_telemetry_cleanup();
    if (vx_sig_pipe[0] >= 0)
    {
        close(vx_sig_pipe[0]);
        vx_sig_pipe[0] = -1;
    }
    if (vx_sig_pipe[1] >= 0)
    {
        close(vx_sig_pipe[1]);
        vx_sig_pipe[1] = -1;
    }
    vx_report_generate();
    vx_analyzer_cleanup();
    vx_tracker_cleanup();
    vx_stacktrace_cleanup();
    vx_boot_cleanup();
}

/* guarded blocks always get a stack (not sampled) */
static void *guard_finish(void *gp, size_t size)
{
    uint32_t stack_id = vx_stacktrace_register();
    VxStackEntry *entry = vx_stacktrace_get(stack_id);
    if (entry)
    {
        __atomic_add_fetch(&entry->total_bytes_allocated, size, __ATOMIC_RELAXED);
        __atomic_add_fetch(&entry->current_bytes_allocated, size, __ATOMIC_RELAXED);
    }
    vx_guard_set_alloc_stack(gp, stack_id);
    vx_tracker_record(gp, size, stack_id, false);
    vx_in_hook = false;
    return gp;
}

static void check_dealloc_kind(void *ptr, size_t size, uint8_t alloc_kind, uint8_t dealloc_kind, uint32_t alloc_stack_id, bool was_in_hook)
{
    if (VX_LIKELY(alloc_kind == dealloc_kind) || was_in_hook || !vx_reporting())
        return;
    uint32_t stack_id = vx_stacktrace_register_event();
    vx_tracker_record_error(VX_ERR_MISMATCHED_FREE, ptr, size, stack_id, alloc_stack_id);
}

/* keep early returns VX_UNLIKELY: if gcc places them before the backtrace call the unwinder
 * has to replay extra CFI on every frame (~80ns/alloc) */
VX_EXPORT void *malloc(size_t size)
{
    if (VX_UNLIKELY(vx_in_hook || !real_malloc || vx_emergency))
    {
        return vx_boot_alloc(size);
    }

    if (VX_UNLIKELY(vx_in_symbolize || !vx_config.track_allocs))
    {
        return real_malloc(size);
    }

    vx_in_hook = true;

    if (VX_UNLIKELY(vx_guard_hi) && !atomic_load_explicit(&vx_paused, memory_order_relaxed))
    {
        void *gp = vx_guard_try_alloc(size);
        if (gp)
            return guard_finish(gp, size);
    }

    size_t actual_size = size;
    if (vx_config.use_red_zones)
    {
        if (VX_UNLIKELY(size > SIZE_MAX - 2 * VX_RED_ZONE_SIZE))
        {
            vx_in_hook = false;
            return NULL;
        }
        actual_size += 2 * VX_RED_ZONE_SIZE;
    }

    void *ptr = real_malloc(actual_size);

    if (VX_LIKELY(ptr && vx_config.track_allocs))
    {
        void *user_ptr = ptr;
        if (vx_config.use_red_zones)
        {
            vx_write_redzone(ptr, VX_RED_ZONE_SIZE);
            user_ptr = (char *)ptr + VX_RED_ZONE_SIZE;
            vx_write_redzone((char *)user_ptr + size, VX_RED_ZONE_SIZE);
        }

        uint32_t stack_id = vx_stacktrace_register_alloc(size);
        VxStackEntry *entry = vx_stacktrace_get(stack_id);
        if (entry)
        {
            __atomic_add_fetch(&entry->total_bytes_allocated, size, __ATOMIC_RELAXED);
            __atomic_add_fetch(&entry->current_bytes_allocated, size, __ATOMIC_RELAXED);
        }

        vx_tracker_record(user_ptr, size, stack_id, vx_config.use_red_zones);

        vx_in_hook = false;
        return user_ptr;
    }

    vx_in_hook = false;
    return ptr;
}

VX_EXPORT void free(void *ptr)
{
    uint8_t dealloc_kind = vx_dealloc_kind;
    vx_dealloc_kind = VX_KIND_MALLOC;

    if (!ptr)
        return;

    if (vx_is_boot_ptr(ptr))
    {
        return;
    }

    if (VX_UNLIKELY(vx_emergency))
        return;

    if (VX_UNLIKELY(vx_guard_hi) && vx_guard_owns(ptr))
    {
        vx_guard_free(ptr, dealloc_kind);
        return;
    }

    if (!real_free)
    {
        return;
    }

    bool was_in_hook = vx_in_hook;
    vx_in_hook = true;

    VxErrorType err;
    size_t alloc_size = 0;
    uint32_t alloc_stack_id = 0;
    bool has_redzone = false;
    uint8_t alloc_kind = VX_KIND_MALLOC;
    if (vx_tracker_remove(ptr, &err, &alloc_size, &alloc_stack_id, &has_redzone, &alloc_kind))
    {
        VxStackEntry *entry = vx_stacktrace_get(alloc_stack_id);
        if (entry)
        {
            __atomic_sub_fetch(&entry->current_bytes_allocated, alloc_size, __ATOMIC_RELAXED);
        }
        check_dealloc_kind(ptr, alloc_size, alloc_kind, dealloc_kind, alloc_stack_id, was_in_hook);

        void *real_ptr = ptr;
        if (has_redzone)
        {
            real_ptr = (char *)ptr - VX_RED_ZONE_SIZE;
            bool front_ok = vx_check_redzone(real_ptr, VX_RED_ZONE_SIZE);
            bool back_ok = vx_check_redzone((char *)ptr + alloc_size, VX_RED_ZONE_SIZE);
            if (!front_ok || !back_ok)
            {
                if (!was_in_hook && vx_reporting())
                {
                    uint32_t stack_id = vx_stacktrace_register_event();
                    VxErrorType err_type = (!front_ok) ? VX_ERR_UNDERFLOW : VX_ERR_OVERFLOW;
                    vx_tracker_record_error(err_type, ptr, alloc_size, stack_id, alloc_stack_id);
                }
            }
        }

        if (!was_in_hook)
        {
            vx_in_hook = false;
        }
        /* free stack only matters for quarantine UAF reports */
        uint32_t free_stack_id = (!was_in_hook && vx_reporting() && vx_config.use_quarantine) ? vx_stacktrace_register_event() : 0;
        vx_tracker_quarantine_free(real_ptr, ptr, alloc_size, alloc_stack_id, free_stack_id);
        return;
    }
    else
    {
        if (err == VX_ERR_DOUBLE_FREE)
        {
            if (!was_in_hook && vx_reporting())
            {
                uint32_t stack_id = vx_stacktrace_register_event();
                vx_tracker_record_error(err, ptr, 0, stack_id, 0);
            }
        }
        else
        {
            if (!was_in_hook && vx_reporting())
            {
                uint32_t stack_id = vx_stacktrace_register_event();
                vx_tracker_record_error(VX_ERR_INVALID_FREE, ptr, 0, stack_id, 0);
            }
            real_free(ptr);
        }

        if (!was_in_hook)
        {
            vx_in_hook = false;
        }
        return;
    }

    vx_in_hook = was_in_hook;
}

VX_EXPORT void *calloc(size_t nmemb, size_t size)
{
    if (VX_UNLIKELY(vx_in_hook || !real_calloc || vx_emergency))
    {
        return vx_boot_calloc(nmemb, size);
    }

    if (VX_UNLIKELY(vx_in_symbolize || !vx_config.track_allocs))
    {
        return real_calloc(nmemb, size);
    }

    vx_in_hook = true;

    if (VX_UNLIKELY(size && nmemb > ~(size_t)0 / size))
    {
        vx_in_hook = false;
        return NULL;
    }

    size_t total_size = nmemb * size;

    if (VX_UNLIKELY(vx_guard_hi) && !atomic_load_explicit(&vx_paused, memory_order_relaxed))
    {
        void *gp = vx_guard_try_alloc(total_size);
        if (gp)
        {
            memset(gp, 0, total_size);
            return guard_finish(gp, total_size);
        }
    }

    if (vx_config.use_red_zones)
    {
        if (VX_UNLIKELY(total_size > SIZE_MAX - 2 * VX_RED_ZONE_SIZE))
        {
            vx_in_hook = false;
            return NULL;
        }
        size_t actual_size = total_size + 2 * VX_RED_ZONE_SIZE;
        void *ptr = real_malloc(actual_size);
        if (ptr)
        {
            vx_write_redzone(ptr, VX_RED_ZONE_SIZE);
            void *user_ptr = (char *)ptr + VX_RED_ZONE_SIZE;
            memset(user_ptr, 0, total_size);
            vx_write_redzone((char *)user_ptr + total_size, VX_RED_ZONE_SIZE);

            uint32_t stack_id = vx_stacktrace_register_alloc(total_size);
            VxStackEntry *entry = vx_stacktrace_get(stack_id);
            if (entry)
            {
                __atomic_add_fetch(&entry->total_bytes_allocated, total_size, __ATOMIC_RELAXED);
                __atomic_add_fetch(&entry->current_bytes_allocated, total_size, __ATOMIC_RELAXED);
            }
            vx_tracker_record(user_ptr, total_size, stack_id, true);
            vx_in_hook = false;
            return user_ptr;
        }
        vx_in_hook = false;
        return NULL;
    }

    void *ptr = real_calloc(nmemb, size);
    if (ptr)
    {
        uint32_t stack_id = vx_stacktrace_register_alloc(total_size);
        VxStackEntry *entry = vx_stacktrace_get(stack_id);
        if (entry)
        {
            __atomic_add_fetch(&entry->total_bytes_allocated, total_size, __ATOMIC_RELAXED);
            __atomic_add_fetch(&entry->current_bytes_allocated, total_size, __ATOMIC_RELAXED);
        }
        vx_tracker_record(ptr, total_size, stack_id, false);
    }
    vx_in_hook = false;
    return ptr;
}

VX_EXPORT void *realloc(void *ptr, size_t size)
{
    if (!ptr)
        return malloc(size);
    if (VX_UNLIKELY(vx_emergency))
        return vx_boot_realloc(ptr, size);
    if (size == 0)
    {
        /* glibc behaviour */
        free(ptr);
        return NULL;
    }
    if (vx_is_boot_ptr(ptr))
    {
        void *new_ptr = malloc(size);
        if (new_ptr)
        {
            size_t old_size = vx_boot_ptr_size(ptr);
            size_t copy_size = (old_size > 0 && old_size < size) ? old_size : size;
            memcpy(new_ptr, ptr, copy_size);
        }
        return new_ptr;
    }
    if (VX_UNLIKELY(vx_guard_hi) && vx_guard_owns(ptr))
    {
        size_t old_size = vx_guard_size(ptr);
        void *np = malloc(size);
        if (!np)
            return NULL;
        memcpy(np, ptr, old_size < size ? old_size : size);
        free(ptr);
        return np;
    }
    if (vx_in_hook || !real_realloc)
        return NULL;
    if (vx_in_symbolize || !vx_config.track_allocs)
        return real_realloc(ptr, size);

    if (vx_config.use_quarantine)
    {
        void *new_ptr = malloc(size);
        if (new_ptr)
        {
            vx_in_hook = true;
            VxErrorType err;
            size_t old_size = 0;
            uint32_t old_stack_id = 0;
            bool has_redzone = false;
            uint8_t old_kind = VX_KIND_MALLOC;
            if (vx_tracker_remove(ptr, &err, &old_size, &old_stack_id, &has_redzone, &old_kind))
            {
                size_t copy_size = old_size < size ? old_size : size;
                memcpy(new_ptr, ptr, copy_size);
                VxStackEntry *old_entry = vx_stacktrace_get(old_stack_id);
                if (old_entry)
                    __atomic_sub_fetch(&old_entry->current_bytes_allocated, old_size, __ATOMIC_RELAXED);
                check_dealloc_kind(ptr, old_size, old_kind, VX_KIND_MALLOC, old_stack_id, false);
                void *real_old_ptr = ptr;
                if (has_redzone)
                {
                    real_old_ptr = (char *)ptr - VX_RED_ZONE_SIZE;
                    bool front_ok = vx_check_redzone(real_old_ptr, VX_RED_ZONE_SIZE);
                    bool back_ok = vx_check_redzone((char *)ptr + old_size, VX_RED_ZONE_SIZE);
                    if ((!front_ok || !back_ok) && vx_reporting())
                    {
                        uint32_t stack_id = vx_stacktrace_register_event();
                        VxErrorType err_type = (!front_ok) ? VX_ERR_UNDERFLOW : VX_ERR_OVERFLOW;
                        vx_tracker_record_error(err_type, ptr, old_size, stack_id, old_stack_id);
                    }
                }
                uint32_t realloc_free_stack_id = vx_reporting() ? vx_stacktrace_register_event() : 0;
                vx_tracker_quarantine_free(real_old_ptr, ptr, old_size, old_stack_id, realloc_free_stack_id);
            }
            else
            {
                vx_in_hook = false;
                free(new_ptr);
                return real_realloc(ptr, size);
            }
            vx_in_hook = false;
            return new_ptr;
        }
        return NULL;
    }

    if (vx_config.use_red_zones && size > SIZE_MAX - 2 * VX_RED_ZONE_SIZE)
        return NULL;

    vx_in_hook = true;
    VxErrorType err;
    size_t old_size = 0;
    uint32_t old_stack_id = 0;
    bool has_redzone = false;
    uint8_t old_kind = VX_KIND_MALLOC;
    if (!vx_tracker_remove(ptr, &err, &old_size, &old_stack_id, &has_redzone, &old_kind))
    {
        vx_in_hook = false;
        return real_realloc(ptr, size);
    }
    check_dealloc_kind(ptr, old_size, old_kind, VX_KIND_MALLOC, old_stack_id, false);

    void *real_old_ptr = ptr;
    if (has_redzone)
    {
        real_old_ptr = (char *)ptr - VX_RED_ZONE_SIZE;
        bool front_ok = vx_check_redzone(real_old_ptr, VX_RED_ZONE_SIZE);
        bool back_ok = vx_check_redzone((char *)ptr + old_size, VX_RED_ZONE_SIZE);
        if ((!front_ok || !back_ok) && vx_reporting())
        {
            uint32_t stack_id = vx_stacktrace_register_event();
            VxErrorType err_type = (!front_ok) ? VX_ERR_UNDERFLOW : VX_ERR_OVERFLOW;
            vx_tracker_record_error(err_type, ptr, old_size, stack_id, old_stack_id);
        }
    }

    size_t actual_new_size = vx_config.use_red_zones ? size + 2 * VX_RED_ZONE_SIZE : size;
    void *new_real_ptr = real_realloc(real_old_ptr, actual_new_size);
    if (!new_real_ptr)
    {
        vx_alloc_kind = old_kind;
        vx_tracker_record(ptr, old_size, old_stack_id, has_redzone);
        vx_alloc_kind = VX_KIND_MALLOC;
        vx_in_hook = false;
        return NULL;
    }

    VxStackEntry *old_entry = vx_stacktrace_get(old_stack_id);
    if (old_entry)
        __atomic_sub_fetch(&old_entry->current_bytes_allocated, old_size, __ATOMIC_RELAXED);

    void *user_ptr = new_real_ptr;
    if (vx_config.use_red_zones)
    {
        user_ptr = (char *)new_real_ptr + VX_RED_ZONE_SIZE;
        if (!has_redzone)
        {
            size_t copy_size = old_size < size ? old_size : size;
            memmove(user_ptr, new_real_ptr, copy_size);
        }
        vx_write_redzone(new_real_ptr, VX_RED_ZONE_SIZE);
        vx_write_redzone((char *)user_ptr + size, VX_RED_ZONE_SIZE);
    }
    else if (has_redzone)
    {
        size_t copy_size = old_size < size ? old_size : size;
        memmove(new_real_ptr, (char *)new_real_ptr + VX_RED_ZONE_SIZE, copy_size);
        user_ptr = new_real_ptr;
    }

    uint32_t stack_id = vx_stacktrace_register_alloc(size);
    VxStackEntry *entry = vx_stacktrace_get(stack_id);
    if (entry)
    {
        __atomic_add_fetch(&entry->total_bytes_allocated, size, __ATOMIC_RELAXED);
        __atomic_add_fetch(&entry->current_bytes_allocated, size, __ATOMIC_RELAXED);
    }
    vx_tracker_record(user_ptr, size, stack_id, vx_config.use_red_zones);

    vx_in_hook = false;
    return user_ptr;
}

VX_EXPORT void *reallocarray(void *ptr, size_t nmemb, size_t size)
{
    if (size && nmemb > ~(size_t)0 / size)
    {
        return NULL;
    }
    return realloc(ptr, nmemb * size);
}

VX_EXPORT int posix_memalign(void **memptr, size_t alignment, size_t size)
{
    if (vx_in_hook || !real_posix_memalign || VX_UNLIKELY(vx_emergency))
    {
        if (alignment < sizeof(void *) || (alignment & (alignment - 1)) != 0)
            return 22; /* EINVAL */
        return boot_posix_memalign(memptr, alignment, size);
    }
    if (!vx_config.track_allocs)
    {
        return real_posix_memalign(memptr, alignment, size);
    }
    vx_in_hook = true;
    int res = real_posix_memalign(memptr, alignment, size);
    if (res == 0 && *memptr)
    {
        uint32_t stack_id = vx_stacktrace_register_alloc(size);
        VxStackEntry *entry = vx_stacktrace_get(stack_id);
        if (entry)
        {
            __atomic_add_fetch(&entry->total_bytes_allocated, size, __ATOMIC_RELAXED);
            __atomic_add_fetch(&entry->current_bytes_allocated, size, __ATOMIC_RELAXED);
        }
        vx_tracker_record(*memptr, size, stack_id, false);
    }
    vx_in_hook = false;
    return res;
}

static void *track_aligned_alloc_common(void *ptr, size_t size)
{
    if (ptr)
    {
        uint32_t stack_id = vx_stacktrace_register_alloc(size);
        VxStackEntry *entry = vx_stacktrace_get(stack_id);
        if (entry)
        {
            __atomic_add_fetch(&entry->total_bytes_allocated, size, __ATOMIC_RELAXED);
            __atomic_add_fetch(&entry->current_bytes_allocated, size, __ATOMIC_RELAXED);
        }
        vx_tracker_record(ptr, size, stack_id, false);
    }
    vx_in_hook = false;
    return ptr;
}

VX_EXPORT void *aligned_alloc(size_t alignment, size_t size)
{
    if (vx_in_hook || !real_aligned_alloc || VX_UNLIKELY(vx_emergency))
        return vx_boot_memalign(alignment, size);
    if (!vx_config.track_allocs)
        return real_aligned_alloc(alignment, size);
    vx_in_hook = true;
    void *ptr = real_aligned_alloc(alignment, size);
    return track_aligned_alloc_common(ptr, size);
}

VX_EXPORT void *memalign(size_t alignment, size_t size)
{
    if (vx_in_hook || !real_memalign || VX_UNLIKELY(vx_emergency))
        return vx_boot_memalign(alignment, size);
    if (!vx_config.track_allocs)
        return real_memalign(alignment, size);
    vx_in_hook = true;
    void *ptr = real_memalign(alignment, size);
    return track_aligned_alloc_common(ptr, size);
}

VX_EXPORT void *valloc(size_t size)
{
    if (vx_in_hook || !real_valloc || VX_UNLIKELY(vx_emergency))
        return boot_valloc(size);
    if (!vx_config.track_allocs)
        return real_valloc(size);
    vx_in_hook = true;
    void *ptr = real_valloc(size);
    return track_aligned_alloc_common(ptr, size);
}

VX_EXPORT void *pvalloc(size_t size)
{
    if (vx_in_hook || !real_pvalloc || VX_UNLIKELY(vx_emergency))
        return boot_valloc(size);
    if (!vx_config.track_allocs)
        return real_pvalloc(size);
    vx_in_hook = true;
    void *ptr = real_pvalloc(size);
    return track_aligned_alloc_common(ptr, size);
}

VX_EXPORT size_t malloc_usable_size(void *ptr)
{
    if (!ptr)
        return 0;

    if (vx_is_boot_ptr(ptr))
    {
        return vx_boot_ptr_size(ptr);
    }

    if (vx_in_hook)
    {
        if (real_malloc_usable_size)
            return real_malloc_usable_size(ptr);
        return 0;
    }

    size_t sz = vx_tracker_get_size(ptr);
    if (sz > 0)
        return sz;

    if (real_malloc_usable_size)
        return real_malloc_usable_size(ptr);

    return 0;
}

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wnonnull-compare"
VX_EXPORT char *strdup(const char *s)
{
    if (!s)
        return NULL;
    size_t len = strlen(s) + 1;
    char *dup = malloc(len);
    if (dup)
        memcpy(dup, s, len);
    return dup;
}

VX_EXPORT char *strndup(const char *s, size_t n)
{
    if (!s)
        return NULL;
    size_t len = strnlen(s, n);
    char *dup = malloc(len + 1);
    if (dup)
    {
        memcpy(dup, s, len);
        dup[len] = '\0';
    }
    return dup;
}
#pragma GCC diagnostic pop

VX_EXPORT void cfree(void *ptr)
{
    free(ptr);
}

VX_EXPORT int vasprintf(char **strp, const char *fmt, va_list ap)
{
    if (!strp || !fmt)
        return -1;
    va_list ap_copy;
    va_copy(ap_copy, ap);
    int len = vsnprintf(NULL, 0, fmt, ap_copy);
    va_end(ap_copy);
    if (len < 0)
        return -1;

    char *buf = (char *)malloc((size_t)len + 1);
    if (!buf)
        return -1;

    int written = vsnprintf(buf, (size_t)len + 1, fmt, ap);
    if (written < 0)
    {
        free(buf);
        return -1;
    }
    *strp = buf;
    return written;
}

VX_EXPORT int asprintf(char **strp, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int res = vasprintf(strp, fmt, ap);
    va_end(ap);
    return res;
}

VX_EXPORT wchar_t *wcsdup(const wchar_t *s)
{
    if (!s)
        return NULL;
    size_t len = wcslen(s) + 1;
    size_t bytes = len * sizeof(wchar_t);
    wchar_t *dup = (wchar_t *)malloc(bytes);
    if (dup)
    {
        memcpy(dup, s, bytes);
    }
    return dup;
}

/* public API (vortex.h) */
VX_EXPORT int vortex_is_active(void)
{
    return 1;
}

VX_EXPORT void vortex_pause(void)
{
    atomic_store(&vx_paused, true);
}

VX_EXPORT void vortex_resume(void)
{
    atomic_store(&vx_paused, false);
}

/* called from preload_cpp.cpp */
VX_EXPORT void vx_cpp_set_alloc_kind(int kind)
{
    vx_alloc_kind = (uint8_t)kind;
}

VX_EXPORT void vx_cpp_set_dealloc_kind(int kind)
{
    vx_dealloc_kind = (uint8_t)kind;
}

VX_EXPORT void vortex_checkpoint(const char *name)
{
    if (name)
    {
        vx_analyzer_add_custom_event(name);
    }
}

VX_EXPORT void vortex_dump_report(const char *path)
{
    if (path && *path)
    {
        strncpy(vx_config.output_file, path, sizeof(vx_config.output_file) - 1);
        vx_config.output_file[sizeof(vx_config.output_file) - 1] = '\0';
    }
    vx_report_generate();
}
