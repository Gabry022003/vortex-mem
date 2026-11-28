#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>
#include <stdbool.h>
#include <fcntl.h>
#include <signal.h>

#define COLOR_GREEN "\x1b[32m"
#define COLOR_RED "\x1b[31m"
#define COLOR_RESET "\x1b[0m"

static int tests_passed = 0;
static int tests_failed = 0;

static char *read_file(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    long length = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *buffer = malloc(length + 1);
    if (buffer)
    {
        size_t read_bytes = fread(buffer, 1, length, f);
        if (read_bytes < (size_t)length)
        {
            buffer[read_bytes] = '\0';
        }
        else
        {
            buffer[length] = '\0';
        }
    }
    fclose(f);
    return buffer;
}

static void assert_contains(const char *test_name, const char *json, const char *expected)
{
    if (strstr(json, expected) != NULL)
    {
        printf(COLOR_GREEN "[PASS]" COLOR_RESET " %s (Found: '%s')\n", test_name, expected);
        tests_passed++;
    }
    else
    {
        printf(COLOR_RED "[FAIL]" COLOR_RESET " %s (Missing: '%s')\n", test_name, expected);
        tests_failed++;
    }
}

static void assert_not_contains(const char *test_name, const char *json, const char *unexpected)
{
    if (strstr(json, unexpected) == NULL)
    {
        printf(COLOR_GREEN "[PASS]" COLOR_RESET " %s (Absent: '%s')\n", test_name, unexpected);
        tests_passed++;
    }
    else
    {
        printf(COLOR_RED "[FAIL]" COLOR_RESET " %s (Unexpected: '%s')\n", test_name, unexpected);
        tests_failed++;
    }
}

static int last_scenario_status = 0;

static char *run_scenario_ex(const char *scenario, const char *out_json, bool heavy, const char *sample, const char *guard, bool guard_exact)
{
    remove(out_json);
    pid_t pid = fork();
    if (pid == 0)
    {
        setenv("VORTEX_OUTPUT", out_json, 1);
        setenv("LD_PRELOAD", "./bin/libvortex.so", 1);
        if (heavy)
        {
            setenv("VORTEX_RED_ZONES", "1", 1);
            setenv("VORTEX_QUARANTINE", "1", 1);
        }
        if (sample)
            setenv("VORTEX_SAMPLE", sample, 1);
        if (guard)
            setenv("VORTEX_GUARD", guard, 1);
        if (guard_exact)
            setenv("VORTEX_GUARD_EXACT", "1", 1);

        int fd = open("/dev/null", O_WRONLY);
        dup2(fd, STDOUT_FILENO);
        dup2(fd, STDERR_FILENO);
        close(fd);
        execl("./bin/test_regress", "./bin/test_regress", scenario, (char *)NULL);
        _exit(1);
    }
    int status;
    waitpid(pid, &status, 0);
    last_scenario_status = status;
    return read_file(out_json);
}

static void check(const char *test_name, bool ok)
{
    if (ok)
    {
        printf(COLOR_GREEN "[PASS]" COLOR_RESET " %s\n", test_name);
        tests_passed++;
    }
    else
    {
        printf(COLOR_RED "[FAIL]" COLOR_RESET " %s\n", test_name);
        tests_failed++;
    }
}

static int count_occurrences(const char *hay, const char *needle)
{
    int n = 0;
    for (const char *p = hay; p && (p = strstr(p, needle)); p += strlen(needle))
        n++;
    return n;
}

static char *run_exe_arg(const char *exe, const char *arg, const char *out_json, bool heavy)
{
    remove(out_json);
    pid_t pid = fork();
    if (pid == 0)
    {
        setenv("VORTEX_OUTPUT", out_json, 1);
        setenv("LD_PRELOAD", "./bin/libvortex.so", 1);
        if (heavy)
        {
            setenv("VORTEX_RED_ZONES", "1", 1);
            setenv("VORTEX_QUARANTINE", "1", 1);
        }
        int fd = open("/dev/null", O_WRONLY);
        dup2(fd, STDOUT_FILENO);
        dup2(fd, STDERR_FILENO);
        close(fd);
        execl(exe, exe, arg, (char *)NULL);
        _exit(1);
    }
    int status;
    waitpid(pid, &status, 0);
    last_scenario_status = status;
    return read_file(out_json);
}

static char *run_scenario(const char *scenario, const char *out_json, bool heavy, const char *sample)
{
    return run_scenario_ex(scenario, out_json, heavy, sample, NULL, false);
}

static void run_target_with_vortex(const char *target_exe, const char *out_json)
{
    pid_t pid = fork();
    if (pid == 0)
    {
        setenv("VORTEX_OUTPUT", out_json, 1);
        setenv("LD_PRELOAD", "./bin/libvortex.so", 1);
        setenv("VORTEX_RED_ZONES", "1", 1);
        setenv("VORTEX_QUARANTINE", "1", 1);

        int fd = open("/dev/null", O_WRONLY);
        dup2(fd, STDOUT_FILENO);
        dup2(fd, STDERR_FILENO);
        close(fd);

        execl(target_exe, target_exe, (char *)NULL);
        exit(1);
    }
    else if (pid > 0)
    {
        int status;
        waitpid(pid, &status, 0);
    }
    else
    {
        perror("fork failed");
        exit(1);
    }
}

int main()
{
    printf("========================================\n");
    printf("   VORTEX MEMORY PROFILER - TEST SUITE  \n");
    printf("========================================\n\n");

    const char *out_json = "test_report.json";

    printf("Running target: bin/test_leaks ...\n");
    remove(out_json);
    run_target_with_vortex("./bin/test_leaks", out_json);

    char *json = read_file(out_json);
    if (!json)
    {
        printf(COLOR_RED "[FATAL FAIL]" COLOR_RESET " Failed to read %s\n", out_json);
        exit(1);
    }

    assert_contains("Leak Detection", json, "\"size\": 1024");
    assert_contains("Double Free Detection", json, "\"type\": \"Double Free\"");
    assert_contains("Buffer Overflow Detection", json, "\"type\": \"Buffer Overflow (Red Zone)\"");
    assert_contains("Buffer Underflow Detection", json, "\"type\": \"Buffer Underflow (Red Zone)\"");
    assert_contains("Use-After-Free Detection", json, "\"type\": \"Use-After-Free (Quarantine)\"");

    free(json);
    printf("\n");

    printf("Running target: bin/test_multithread ...\n");
    remove(out_json);
    run_target_with_vortex("./bin/test_multithread", out_json);

    json = read_file(out_json);
    if (!json)
    {
        printf(COLOR_RED "[FATAL FAIL]" COLOR_RESET " Failed to read %s\n", out_json);
        exit(1);
    }

    assert_contains("Multithread Intentional Leak", json, "\"size\": 4096");
    assert_contains("No Race Condition Errors", json, "\"errors\": 0");

    free(json);
    printf("\n");

    printf("Running target: bin/test_cpp ...\n");
    remove(out_json);
    run_target_with_vortex("./bin/test_cpp", out_json);

    json = read_file(out_json);
    if (!json)
    {
        printf(COLOR_RED "[FATAL FAIL]" COLOR_RESET " Failed to read %s\n", out_json);
        exit(1);
    }

    assert_contains("C++ Intentional Leak Detection", json, "\"size\": 2048");
    assert_contains("C++ New/Delete & Aligned Success", json, "\"errors\": 0");

    free(json);
    printf("\n");

    printf("Running target: bin/test_mode ...\n");
    remove(out_json);
    run_target_with_vortex("./bin/test_mode", out_json);

    json = read_file(out_json);
    if (!json)
    {
        printf(COLOR_RED "[FATAL FAIL]" COLOR_RESET " Failed to read %s\n", out_json);
        exit(1);
    }

    assert_contains("Heavy Mode Leak (512KB)", json, "\"size\": 524288");
    assert_contains("Heavy Mode Double Free", json, "\"type\": \"Double Free\"");
    assert_contains("Heavy Mode Buffer Overflow", json, "\"type\": \"Buffer Overflow (Red Zone)\"");
    assert_contains("Heavy Mode Buffer Underflow", json, "\"type\": \"Buffer Underflow (Red Zone)\"");

    free(json);
    printf("\n");

    printf("Running target: bin/test_robustness ...\n");
    remove(out_json);
    run_target_with_vortex("./bin/test_robustness", out_json);

    json = read_file(out_json);
    if (!json)
    {
        printf(COLOR_RED "[FATAL FAIL]" COLOR_RESET " Failed to read %s\n", out_json);
        exit(1);
    }

    assert_contains("Reallocarray Tracking (1280 bytes)", json, "\"size\": 1280");
    assert_contains("Active Leak Redzone Detection", json, "\"type\": \"Buffer Overflow (Red Zone)\"");
    assert_contains("Calloc Redzone Overflow Detection", json, "\"size\": 16");

    free(json);
    printf("\n");

    printf("Running target: bin/benchmark ...\n");
    pid_t pid = fork();
    if (pid == 0)
    {
        setenv("VORTEX_OUTPUT", out_json, 1);
        setenv("LD_PRELOAD", "./bin/libvortex.so", 1);
        execl("./bin/benchmark", "./bin/benchmark", (char *)NULL);
        exit(1);
    }
    else
    {
        int status;
        waitpid(pid, &status, 0);
    }
    printf("\n");

    json = read_file(out_json);
    if (json)
    {
        if (strstr(json, "src/preload.c") == NULL)
        {
            printf(COLOR_GREEN "[PASS]" COLOR_RESET " No Self-Profiling Leak from vortex_init\n");
            tests_passed++;
        }
        else
        {
            printf(COLOR_RED "[FAIL]" COLOR_RESET " Found Self-Profiling Leak from vortex_init in benchmark\n");
            tests_failed++;
        }
        free(json);
    }

    printf("Running target: Crash Handling (SIGSEGV)...\n");
    remove(out_json);
    pid_t crash_pid = fork();
    if (crash_pid == 0)
    {
        setenv("VORTEX_OUTPUT", out_json, 1);
        setenv("LD_PRELOAD", "./bin/libvortex.so", 1);
        int fd = open("/dev/null", O_WRONLY);
        dup2(fd, STDOUT_FILENO);
        dup2(fd, STDERR_FILENO);
        close(fd);

        execl("./bin/test_robustness", "./bin/test_robustness", "--crash", (char *)NULL);
        exit(1);
    }
    else
    {
        int st;
        waitpid(crash_pid, &st, 0);
    }

    json = read_file(out_json);
    if (json)
    {
        assert_contains("Crash (SIGSEGV): report is written", json, "\"name\": \"SIGSEGV\"");
        assert_contains("Crash (SIGSEGV): crash block present", json, "\"crash\": {");
        free(json);
    }
    else
    {
        printf(COLOR_RED "[FAIL]" COLOR_RESET " Crash (SIGSEGV): no report produced\n");
        tests_failed++;
    }
    printf("\n");

    printf("Running target: bin/test_regress (regression scenarios) ...\n");

    json = run_scenario("balanced", out_json, false, NULL);
    if (!json)
    {
        printf(COLOR_RED "[FAIL]" COLOR_RESET " Balanced program: no report produced\n");
        tests_failed++;
    }
    else
    {
        assert_contains("Balanced program has 0 leaks", json, "\"leaks\": 0,");
        assert_not_contains("Balanced program: no false Loop Leak", json, "\"pattern\": \"loop_leak\"");
        assert_not_contains("Balanced program: no critical finding", json, "\"severity\": \"critical\"");
        assert_not_contains("Balanced program: no heap retention warning", json, "\"pattern\": \"heap_retention\"");
        assert_contains("Guard pages are off by default", json, "\"guarded_allocations\": 0,");
        free(json);
    }

    json = run_scenario("overflow", out_json, true, NULL);
    if (!json)
    {
        printf(COLOR_RED "[FAIL]" COLOR_RESET " Overflow scenario: no report produced\n");
        tests_failed++;
    }
    else
    {
        assert_contains("Overflow detected", json, "\"type\": \"Buffer Overflow (Red Zone)\"");
        assert_contains("Overflow reports the allocation stack", json, "\"alloc_stacktrace\": \"");
        assert_contains("Overflow stack points at the test binary", json, "test_regress");
        free(json);
    }

    json = run_scenario("uaf", out_json, true, NULL);
    if (!json)
    {
        printf(COLOR_RED "[FAIL]" COLOR_RESET " UAF scenario: no report produced\n");
        tests_failed++;
    }
    else
    {
        assert_contains("UAF detected", json, "\"type\": \"Use-After-Free (Quarantine)\"");
        assert_contains("UAF reports the allocation stack", json, "\"alloc_stacktrace\": \"");
        free(json);
    }

    json = run_scenario("leaks", out_json, false, "8");
    if (!json)
    {
        printf(COLOR_RED "[FAIL]" COLOR_RESET " Sampling scenario: no report produced\n");
        tests_failed++;
    }
    else
    {
        assert_contains("Sampling keeps leak count exact", json, "\"leaks\": 100,");
        assert_contains("Sampling rate is reported", json, "\"rate\": 8");
        free(json);
    }
    printf("\n");


    printf("Running target: guard pages, crash reports, heap retention ...\n");

    json = run_scenario_ex("guard_overflow", out_json, false, NULL, "1", false);
    if (!json)
    {
        printf(COLOR_RED "[FAIL]" COLOR_RESET " Guard overflow: no report produced\n");
        tests_failed++;
    }
    else
    {
        assert_contains("Guard: overflow caught at the access", json, "\"type\": \"Heap Overflow (Guard Page, at access)\"");
        assert_contains("Guard: overflow has the allocation stack", json, "\"alloc_stacktrace\": \"test_regress(scenario_guard_overflow)");
        assert_contains("Guard: overflow has the access stack", json, "\"stacktrace\": \"test_regress(scenario_guard_overflow)");
        free(json);
    }

    json = run_scenario_ex("guard_underflow", out_json, false, NULL, "1", false);
    if (!json)
    {
        printf(COLOR_RED "[FAIL]" COLOR_RESET " Guard underflow: no report produced\n");
        tests_failed++;
    }
    else
    {
        assert_contains("Guard: underflow caught at the access", json, "\"type\": \"Heap Underflow (Guard Page, at access)\"");
        free(json);
    }

    json = run_scenario_ex("guard_uaf_read", out_json, false, NULL, "1", false);
    if (!json)
    {
        printf(COLOR_RED "[FAIL]" COLOR_RESET " Guard UAF read: no report produced\n");
        tests_failed++;
    }
    else
    {
        assert_contains("Guard: read of freed memory caught", json, "\"type\": \"Use-After-Free Read (Guard Page, at access)\"");
        assert_contains("Guard: UAF has the free stack", json, "\"free_stacktrace\": \"test_regress(scenario_guard_uaf_read)");
        free(json);
    }

    json = run_scenario_ex("guard_uaf_write", out_json, false, NULL, "1", false);
    if (!json)
    {
        printf(COLOR_RED "[FAIL]" COLOR_RESET " Guard UAF write: no report produced\n");
        tests_failed++;
    }
    else
    {
        assert_contains("Guard: write to freed memory caught", json, "\"type\": \"Use-After-Free Write (Guard Page, at access)\"");
        free(json);
    }

    json = run_scenario_ex("guard_double_free", out_json, false, NULL, "1", false);
    if (!json)
    {
        printf(COLOR_RED "[FAIL]" COLOR_RESET " Guard double free: no report produced\n");
        tests_failed++;
    }
    else
    {
        assert_contains("Guard: double free caught", json, "\"type\": \"Double Free\"");
        assert_contains("Guard: double free has the first free stack", json, "\"free_stacktrace\": \"test_regress(scenario_guard_double_free)");
        free(json);
    }

    json = run_scenario_ex("guard_exact", out_json, false, NULL, "1", true);
    if (!json)
    {
        printf(COLOR_RED "[FAIL]" COLOR_RESET " Guard exact: no report produced\n");
        tests_failed++;
    }
    else
    {
        assert_contains("Guard (exact): 1-byte overflow of a 13-byte block caught", json, "\"type\": \"Heap Overflow (Guard Page, at access)\"");
        free(json);
    }

    json = run_scenario_ex("guard_clean", out_json, false, NULL, "1", false);
    if (!json)
    {
        printf(COLOR_RED "[FAIL]" COLOR_RESET " Guard clean: no report produced\n");
        tests_failed++;
    }
    else
    {
        assert_contains("Guard: correct program has 0 errors", json, "\"errors\": 0,");
        assert_not_contains("Guard: blocks were really guarded", json, "\"guarded_allocations\": 0,");
        free(json);
    }

    json = run_scenario_ex("guard_realloc", out_json, false, NULL, "1", false);
    if (!json)
    {
        printf(COLOR_RED "[FAIL]" COLOR_RESET " Guard realloc/calloc: no report produced\n");
        tests_failed++;
    }
    else
    {
        assert_contains("Guard: realloc/calloc keep data, 0 errors", json, "\"errors\": 0,");
        if (WIFEXITED(last_scenario_status) && WEXITSTATUS(last_scenario_status) == 0)
        {
            printf(COLOR_GREEN "[PASS]" COLOR_RESET " Guard: realloc/calloc program exited normally\n");
            tests_passed++;
        }
        else
        {
            printf(COLOR_RED "[FAIL]" COLOR_RESET " Guard: realloc/calloc program exit status %d\n", last_scenario_status);
            tests_failed++;
        }
        free(json);
    }

    json = run_scenario("crash_null", out_json, false, NULL);
    if (!json)
    {
        printf(COLOR_RED "[FAIL]" COLOR_RESET " Crash (null deref): no report produced\n");
        tests_failed++;
    }
    else
    {
        assert_contains("Crash: signal reported", json, "\"name\": \"SIGSEGV\"");
        assert_contains("Crash: stack points at the faulting function", json, "crash_null_deref");
        assert_contains("Crash: live blocks are not reported as leaks", json, "\"leaks\": 0,");
        assert_contains("Crash: live blocks summarised", json, "\"live_blocks\": 10,");
        if (WIFSIGNALED(last_scenario_status) && WTERMSIG(last_scenario_status) == SIGSEGV)
        {
            printf(COLOR_GREEN "[PASS]" COLOR_RESET " Crash: process still ends with SIGSEGV\n");
            tests_passed++;
        }
        else
        {
            printf(COLOR_RED "[FAIL]" COLOR_RESET " Crash: process did not end with SIGSEGV (status %d)\n", last_scenario_status);
            tests_failed++;
        }
        free(json);
    }

    json = run_scenario("crash_abort", out_json, false, NULL);
    if (!json)
    {
        printf(COLOR_RED "[FAIL]" COLOR_RESET " Crash (abort): no report produced\n");
        tests_failed++;
    }
    else
    {
        assert_contains("Crash: abort() reported as SIGABRT", json, "\"name\": \"SIGABRT\"");
        assert_contains("Crash: abort stack reaches the caller", json, "scenario_crash_abort");
        free(json);
    }

    json = run_scenario("heap_bloat", out_json, false, NULL);
    if (!json)
    {
        printf(COLOR_RED "[FAIL]" COLOR_RESET " Heap bloat: no report produced\n");
        tests_failed++;
    }
    else
    {
        assert_contains("Heap: retention reported in Smart Analysis", json, "\"pattern\": \"heap_retention\"");
        assert_not_contains("Heap: peak trapped bytes recorded", json, "\"peak_trapped_free_bytes\": 0,");
        free(json);
    }
    printf("\n");

    printf("Running target: pause/resume bookkeeping ...\n");
    for (int heavy = 0; heavy <= 1; heavy++)
    {
        char name[128];
        json = run_scenario("pause_free", out_json, heavy, NULL);
        snprintf(name, sizeof(name), "Pause%s: report produced", heavy ? " (heavy)" : "");
        check(name, json != NULL);
        if (json)
        {
            snprintf(name, sizeof(name), "Pause%s: no false errors", heavy ? " (heavy)" : "");
            assert_contains(name, json, "\"errors\": 0,");
            snprintf(name, sizeof(name), "Pause%s: blocks allocated while paused are not leaks", heavy ? " (heavy)" : "");
            assert_contains(name, json, "\"leaks\": 0,");
            free(json);
        }
        snprintf(name, sizeof(name), "Pause%s: program exited normally", heavy ? " (heavy)" : "");
        check(name, WIFEXITED(last_scenario_status) && WEXITSTATUS(last_scenario_status) == 0);
    }
    printf("\n");

    printf("Running target: 8 threads, concurrent tracker resizes ...\n");
    for (int heavy = 0; heavy <= 1; heavy++)
    {
        char name[128];
        json = run_scenario("mt_stress", out_json, heavy, NULL);
        /* + up to one glibc TLS block per cached thread stack */
        snprintf(name, sizeof(name), "MT stress%s: exact leak count (8 x 3000)", heavy ? " (heavy)" : "");
        long leaks = -1;
        const char *lp = json ? strstr(json, "\"leaks\": ") : NULL;
        if (lp)
            leaks = strtol(lp + 9, NULL, 10);
        int ours = 0;
        if (json)
        {
            char *end = strstr(json, "\"callsite_stats\"");
            char saved = 0;
            if (end)
            {
                saved = *end;
                *end = '\0';
            }
            for (int sz = 16; sz <= 64; sz += 8)
            {
                char pat[32];
                snprintf(pat, sizeof(pat), "\"size\": %d,", sz);
                ours += count_occurrences(json, pat);
            }
            if (end)
                *end = saved;
        }
        check(name, ours == 24000 && leaks >= 24000 && leaks <= 24000 + 8);
        snprintf(name, sizeof(name), "MT stress%s: no false errors", heavy ? " (heavy)" : "");
        if (json)
        {
            assert_contains(name, json, "\"errors\": 0,");
            free(json);
        }
        else
            check(name, false);
    }
    printf("\n");

    printf("Running target: realloc(p, 0) ...\n");
    json = run_scenario("realloc_zero", out_json, false, NULL);
    check("realloc(p, 0) returns NULL (glibc semantics)", WIFEXITED(last_scenario_status) && WEXITSTATUS(last_scenario_status) == 0);
    if (json)
    {
        assert_contains("realloc(p, 0) frees the block", json, "\"leaks\": 0,");
        free(json);
    }
    printf("\n");

    printf("Running target: child process reports ...\n");
    system("rm -f test_report_[0-9]*.json");
    json = run_scenario("child_report", out_json, false, NULL);
    if (json)
    {
        assert_contains("Child: parent report is its own (0 leaks)", json, "\"leaks\": 0,");
        assert_not_contains("Child: parent report not overwritten by the child", json, "\"size\": 88");
        free(json);
    }
    else
        check("Child: parent report produced", false);
    {
        FILE *p = popen("cat test_report_[0-9]*.json 2>/dev/null", "r");
        char buf[65536];
        size_t n = p ? fread(buf, 1, sizeof(buf) - 1, p) : 0;
        buf[n] = '\0';
        if (p)
            pclose(p);
        check("Child: the exec'd child wrote test_report_<pid>.json with its own leak", strstr(buf, "\"size\": 88") != NULL);
        system("rm -f test_report_[0-9]*.json");
    }
    printf("\n");

    printf("Running target: SIGTERM ...\n");
    json = run_scenario("sigterm", out_json, false, NULL);
    check("SIGTERM: report written", json != NULL);
    if (json)
    {
        assert_contains("SIGTERM: leaks included", json, "\"size\": 333");
        free(json);
    }
    check("SIGTERM: process still ends with SIGTERM", WIFSIGNALED(last_scenario_status) && WTERMSIG(last_scenario_status) == SIGTERM);
    printf("\n");

    printf("Running target: abort() inside glibc free (heap corruption) ...\n");
    json = run_scenario("heap_corrupt", out_json, false, NULL);
    check("Heap corruption: report written although glibc's arena lock is held", json != NULL);
    if (json)
    {
        assert_contains("Heap corruption: SIGABRT reported", json, "\"name\": \"SIGABRT\"");
        assert_contains("Heap corruption: no bogus fault address for abort()", json, "\"address\": \"0x0\"");
        assert_contains("Heap corruption: crash stack reaches the program", json, "scenario_heap_corrupt");
        size_t len = strlen(json);
        check("Heap corruption: report is complete JSON", len > 2 && json[len - 2] == '}' && json[len - 1] == '\n');
        free(json);
    }
    check("Heap corruption: process still ends with SIGABRT", WIFSIGNALED(last_scenario_status) && WTERMSIG(last_scenario_status) == SIGABRT);
    printf("\n");

    printf("Running target: C++ new/delete/free mismatches ...\n");
    json = run_exe_arg("./bin/test_cpp", "mismatch", out_json, false);
    if (json)
    {
        check("Mismatch: new+free, new[]+delete, malloc+delete all reported", count_occurrences(json, "\"type\": \"Mismatched Free") == 3);
        assert_contains("Mismatch: exactly 3 errors", json, "\"errors\": 3,");
        free(json);
    }
    else
        check("Mismatch: report produced", false);
    printf("\n");

    printf("Running target: SARIF export check ...\n");
    const char *sarif_out = "test_report.sarif";
    remove(sarif_out);
    pid_t sarif_pid = fork();
    if (sarif_pid == 0)
    {
        setenv("VORTEX_OUTPUT", out_json, 1);
        setenv("VORTEX_SARIF", sarif_out, 1);
        setenv("LD_PRELOAD", "./bin/libvortex.so", 1);
        /* test_leaks needs red zones, it corrupts the heap otherwise */
        setenv("VORTEX_RED_ZONES", "1", 1);
        setenv("VORTEX_QUARANTINE", "1", 1);
        int fd = open("/dev/null", O_WRONLY);
        dup2(fd, STDOUT_FILENO);
        dup2(fd, STDERR_FILENO);
        close(fd);
        execl("./bin/test_leaks", "./bin/test_leaks", (char *)NULL);
        exit(1);
    }
    else
    {
        int st;
        waitpid(sarif_pid, &st, 0);
    }
    char *sarif_content = read_file(sarif_out);
    if (sarif_content)
    {
        assert_contains("SARIF: Schema v2.1.0", sarif_content, "sarif-schema-2.1.0.json");
        assert_contains("SARIF: Tool Name", sarif_content, "Vortex Memory Profiler");
        assert_contains("SARIF: Memory Leak Rule", sarif_content, "VORTEX001");
        assert_contains("SARIF: Mismatched Free Rule", sarif_content, "VORTEX007");
        assert_contains("SARIF: Double Free result", sarif_content, "\"ruleId\": \"VORTEX005\"");
        free(sarif_content);
        remove(sarif_out);
    }
    else
    {
        printf(COLOR_RED "[FAIL]" COLOR_RESET " SARIF export: file not generated\n");
        tests_failed++;
    }
    printf("\n");

    printf("Running target: Programmatic C API check ...\n");
    json = run_scenario("api", out_json, false, NULL);
    if (!json)
    {
        printf(COLOR_RED "[FAIL]" COLOR_RESET " API: no report produced\n");
        tests_failed++;
    }
    else
    {
        assert_contains("API: Custom milestone 1 recorded", json, "milestone_init");
        assert_contains("API: Custom milestone 2 recorded", json, "milestone_resumed");
        assert_contains("API: Resumed allocation tracked", json, "\"leaked_bytes\": 2048");
        free(json);
    }
    printf("\n");

    printf("Running target: Suppression rules check ...\n");
    const char *supp_file = "test_suppress.txt";
    FILE *sf = fopen(supp_file, "w");
    if (sf)
    {
        fprintf(sf, "# Test suppression rule\ncause_leak\n");
        fclose(sf);
    }
    pid_t supp_pid = fork();
    if (supp_pid == 0)
    {
        setenv("VORTEX_OUTPUT", out_json, 1);
        setenv("VORTEX_SUPPRESS", supp_file, 1);
        setenv("LD_PRELOAD", "./bin/libvortex.so", 1);
        setenv("VORTEX_RED_ZONES", "1", 1);
        setenv("VORTEX_QUARANTINE", "1", 1);
        int fd = open("/dev/null", O_WRONLY);
        dup2(fd, STDOUT_FILENO);
        dup2(fd, STDERR_FILENO);
        close(fd);
        execl("./bin/test_leaks", "./bin/test_leaks", (char *)NULL);
        exit(1);
    }
    else
    {
        int st;
        waitpid(supp_pid, &st, 0);
    }
    remove(supp_file);
    json = read_file(out_json);
    if (json)
    {
        assert_contains("Suppression: Ignored leaks counted", json, "\"ignored_leaks\": 1");
        assert_contains("Suppression: Leaks count reduced to zero", json, "\"leaks\": 0");
        free(json);
    }
    else
    {
        printf(COLOR_RED "[FAIL]" COLOR_RESET " Suppression: file not generated\n");
        tests_failed++;
    }
    printf("\n");

    {
        FILE *p = popen("ls test_report*.tmp.* vortex_report*.tmp.* 2>/dev/null | wc -l", "r");
        int leftovers = -1;
        if (p)
        {
            if (fscanf(p, "%d", &leftovers) != 1)
                leftovers = -1;
            pclose(p);
        }
        check("Atomic reports: no temporary files left behind", leftovers == 0);
    }

    printf("========================================\n");
    printf("Tests Passed: " COLOR_GREEN "%d" COLOR_RESET "\n", tests_passed);
    printf("Tests Failed: " COLOR_RED "%d" COLOR_RESET "\n", tests_failed);
    printf("========================================\n");

    if (tests_failed > 0)
    {
        return 1;
    }
    return 0;
}
