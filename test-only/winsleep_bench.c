/*
 * winsleep_bench.c - how precisely can a thread wait for less than ~1.25 ms
 * on Windows, and what would a "sleep, then spin" main loop gain?
 *
 * Single file, no dependencies. Everything outside kernel32 (winmm, ntdll,
 * avrt, advapi32) is looked up at run time, so no extra import libraries
 * are needed:
 *
 *   x86_64-w64-mingw32-gcc  -O2 -Wall -o winsleep_bench.exe winsleep_bench.c
 *   aarch64-w64-mingw32-clang -O2 -Wall -o winsleep_bench.exe winsleep_bench.c
 *   cl /O2 /W3 winsleep_bench.c
 *
 * Run it from a console that stays visible and in the foreground, on AC
 * power, with as little else running as is practical, then again in the
 * situations of interest (see --help): on battery, with --timer-res ignore
 * (what Windows 11 may do to a process whose windows are all occluded or
 * minimised), with --ecoqos, with --load N, with --priority highest.
 *
 * Part 1 prints, for each way of waiting and each requested duration, the
 * distribution of the overshoot (actual - requested, in microseconds) as
 * measured with QueryPerformanceCounter. It is repeated under three timer
 * resolution settings for this process: none requested, timeBeginPeriod(1)
 * (what xemu does at startup today, see os-win32.c), and
 * NtSetTimerResolution(0.5 ms).
 *
 * Part 2 runs a loop with a deadline every millisecond, like xemu's main
 * loop with the guest's 1 kHz timer, and compares pure busy-waiting with
 * "sleep on a timer until deadline - margin, then busy-wait", for an adaptive
 * margin (the algorithm of the macOS change), the same asking only for whole
 * clock intervals, and a fixed margin.
 *
 * Before every measured wait in part 1 the thread spins for a pseudo-random
 * 0..700 us. Without that, each wait would begin right after the previous
 * one ended, which is right after a clock tick, and the tick-aligned
 * mechanisms would look better than they are for a caller that starts
 * waiting at an arbitrary moment. --no-jitter turns it off.
 */

#define WIN32_LEAN_AND_MEAN
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0602 /* what xemu builds with (include/qemu/osdep.h) */
#endif
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

typedef long long i64;

/* PROCESS_POWER_THROTTLING_STATE, spelled out for old headers. */
typedef struct BenchPowerThrottling {
    ULONG Version;
    ULONG ControlMask;
    ULONG StateMask;
} BenchPowerThrottling;
#define BENCH_PROCESS_POWER_THROTTLING_CLASS 4 /* ProcessPowerThrottling */
#define BENCH_PPT_VERSION 1
#define BENCH_PPT_EXECUTION_SPEED 0x1
#define BENCH_PPT_IGNORE_TIMER_RESOLUTION 0x4

typedef LONG(NTAPI *NtQueryTimerResolutionFn)(PULONG coarsest, PULONG finest,
                                              PULONG current);
typedef LONG(NTAPI *NtSetTimerResolutionFn)(ULONG desired, BOOLEAN set,
                                            PULONG actual);
typedef LONG(NTAPI *NtDelayExecutionFn)(BOOLEAN alertable,
                                        PLARGE_INTEGER interval);
typedef LONG(NTAPI *RtlGetVersionFn)(OSVERSIONINFOW *info);
typedef UINT(WINAPI *TimePeriodFn)(UINT period_ms);
typedef BOOL(WINAPI *SetProcessInformationFn)(HANDLE process, int info_class,
                                              LPVOID info, DWORD size);
typedef HANDLE(WINAPI *AvSetMmThreadCharacteristicsWFn)(LPCWSTR task,
                                                        LPDWORD index);
typedef BOOL(WINAPI *IsWow64Process2Fn)(HANDLE process, USHORT *process_machine,
                                        USHORT *native_machine);
typedef LONG(WINAPI *RegGetValueWFn)(HKEY key, LPCWSTR subkey, LPCWSTR value,
                                     DWORD flags, LPDWORD type, PVOID data,
                                     LPDWORD size);

static NtQueryTimerResolutionFn pNtQueryTimerResolution;
static NtSetTimerResolutionFn pNtSetTimerResolution;
static NtDelayExecutionFn pNtDelayExecution;
static RtlGetVersionFn pRtlGetVersion;
static TimePeriodFn pTimeBeginPeriod, pTimeEndPeriod;
static SetProcessInformationFn pSetProcessInformation;

typedef void (*AnyFn)(void);

static AnyFn lookup(const char *dll, const char *name)
{
    HMODULE m = LoadLibraryA(dll);
    return m ? (AnyFn)GetProcAddress(m, name) : NULL;
}

/* ------------------------------------------------------------------ */
/* Clock                                                               */

static i64 qpc_freq;

static i64 now_ns(void)
{
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return (c.QuadPart / qpc_freq) * 1000000000LL +
           (c.QuadPart % qpc_freq) * 1000000000LL / qpc_freq;
}

static void spin_until(i64 end)
{
    while (now_ns() < end) {
        YieldProcessor();
    }
}

/* ------------------------------------------------------------------ */
/* Options                                                             */

static int opt_iters = 2000;
static int opt_budget_ms = 1500;
static int opt_loop_secs = 5;
static int opt_period_us = 1000;
static int opt_fixed_margin_us = 600;
static int opt_jitter = 1;
static int opt_table = 1;
static int opt_loop = 1;
static int opt_load;
static int opt_mmcss;
static int opt_ecoqos;
static const char *opt_priority = "normal";
static const char *opt_timer_res = "default";

static const int requests_us[] = { 50, 100, 250, 500, 1000, 1250 };
#define N_REQUESTS ((int)(sizeof(requests_us) / sizeof(requests_us[0])))

/* ------------------------------------------------------------------ */
/* Ways of waiting                                                     */

static HANDLE normal_timer;   /* CreateWaitableTimerExW, no flags */
static HANDLE hires_timer;    /* ... CREATE_WAITABLE_TIMER_HIGH_RESOLUTION */
static HANDLE never_event;    /* stands in for the main loop's other handles */
static unsigned backstop_hits; /* waits ended by the ms timeout instead */

static void wait_spin(i64 ns)
{
    spin_until(now_ns() + ns);
}

/* Sleep() takes whole milliseconds: 50 us -> Sleep(1), 1250 us -> Sleep(2). */
static void wait_sleep(i64 ns)
{
    Sleep((DWORD)((ns + 999999) / 1000000));
}

/*
 * A wait on a handle with a millisecond timeout, rounded up. This is what
 * g_poll() does in xemu's main loop when the XBOX busy-wait is not taken.
 */
static void wait_ms_timeout(i64 ns)
{
    WaitForSingleObjectEx(never_event, (DWORD)((ns + 999999) / 1000000),
                          FALSE);
}

static void wait_on_timer(HANDLE timer, i64 ns)
{
    LARGE_INTEGER due;

    due.QuadPart = -(ns / 100); /* negative: relative, in 100 ns units */
    if (due.QuadPart == 0) {
        return;
    }
    if (SetWaitableTimerEx(timer, &due, 0, NULL, NULL, NULL, 0)) {
        WaitForSingleObject(timer, INFINITE);
    }
}

static void wait_normal_timer(i64 ns)
{
    wait_on_timer(normal_timer, ns);
}

static void wait_hires_timer(i64 ns)
{
    wait_on_timer(hires_timer, ns);
}

/*
 * The shape proposed for the main loop: the high-resolution timer is one
 * more handle in the set the loop already waits on, and the millisecond
 * timeout is only a backstop.
 */
static DWORD wait_hires_in_set(i64 ns)
{
    HANDLE handles[2];
    LARGE_INTEGER due;
    DWORD r;

    due.QuadPart = -(ns / 100);
    if (due.QuadPart == 0) {
        return WAIT_OBJECT_0 + 1;
    }
    if (!SetWaitableTimerEx(hires_timer, &due, 0, NULL, NULL, NULL, 0)) {
        return WAIT_FAILED;
    }
    handles[0] = never_event;
    handles[1] = hires_timer;
    r = WaitForMultipleObjectsEx(2, handles, FALSE,
                                 (DWORD)(ns / 1000000) + 2, FALSE);
    if (r != WAIT_OBJECT_0 + 1) {
        CancelWaitableTimer(hires_timer);
        backstop_hits++;
    }
    return r;
}

static void wait_hires_wfmo(i64 ns)
{
    wait_hires_in_set(ns);
}

static void wait_nt_delay(i64 ns)
{
    LARGE_INTEGER interval;

    interval.QuadPart = -(ns / 100);
    pNtDelayExecution(FALSE, &interval);
}

typedef struct Mechanism {
    const char *name;
    void (*wait)(i64 ns);
    int available;
} Mechanism;

static Mechanism mechanisms[] = {
    { "spin (reference)", wait_spin, 1 },
    { "Sleep(ceil ms)", wait_sleep, 1 },
    { "wait, ms timeout", wait_ms_timeout, 1 },
    { "waitable timer", wait_normal_timer, 0 },
    { "hi-res waitable timer", wait_hires_timer, 0 },
    { "hi-res timer in WFMO", wait_hires_wfmo, 0 },
    { "NtDelayExecution", wait_nt_delay, 0 },
};
#define N_MECHANISMS ((int)(sizeof(mechanisms) / sizeof(mechanisms[0])))

/* ------------------------------------------------------------------ */
/* Statistics                                                          */

static int cmp_i64(const void *a, const void *b)
{
    i64 x = *(const i64 *)a, y = *(const i64 *)b;
    return (x > y) - (x < y);
}

static i64 percentile(const i64 *sorted, int n, double p)
{
    int i = (int)(p * (n - 1) + 0.5);
    return sorted[i < 0 ? 0 : i >= n ? n - 1 : i];
}

static unsigned lcg_state = 12345;

static unsigned lcg(void)
{
    lcg_state = lcg_state * 1664525u + 1013904223u;
    return lcg_state >> 8;
}

/* ------------------------------------------------------------------ */
/* Timer resolution of this process                                    */

typedef enum { RES_DEFAULT, RES_TBP1, RES_NT_HALF, N_RES } ResMode;

static const char *res_names[N_RES] = {
    "no timer resolution requested by this process",
    "timeBeginPeriod(1)",
    "NtSetTimerResolution(0.5 ms)",
};

static void print_resolution(const char *prefix)
{
    ULONG coarsest = 0, finest = 0, current = 0;

    if (pNtQueryTimerResolution &&
        pNtQueryTimerResolution(&coarsest, &finest, &current) >= 0) {
        printf("%sNtQueryTimerResolution: current %.4f ms "
               "(finest %.4f ms, coarsest %.4f ms)\n",
               prefix, current / 10000.0, finest / 10000.0,
               coarsest / 10000.0);
    } else {
        printf("%sNtQueryTimerResolution: not available\n", prefix);
    }
}

static int res_enter(ResMode mode)
{
    ULONG actual = 0;

    switch (mode) {
    case RES_DEFAULT:
        return 1;
    case RES_TBP1:
        return pTimeBeginPeriod && pTimeBeginPeriod(1) == 0;
    case RES_NT_HALF:
        return pNtSetTimerResolution &&
               pNtSetTimerResolution(5000, TRUE, &actual) >= 0;
    default:
        return 0;
    }
}

static void res_leave(ResMode mode)
{
    ULONG actual = 0;

    if (mode == RES_TBP1 && pTimeEndPeriod) {
        pTimeEndPeriod(1);
    } else if (mode == RES_NT_HALF && pNtSetTimerResolution) {
        pNtSetTimerResolution(5000, FALSE, &actual);
    }
    Sleep(50); /* let the change take effect before the next section */
}

/* ------------------------------------------------------------------ */
/* Part 1: overshoot of single waits                                   */

static void run_table(ResMode mode)
{
    i64 *samples = malloc(sizeof(i64) * (size_t)opt_iters);
    int m, r;

    printf("\n== Part 1, %s ==\n", res_names[mode]);
    if (!res_enter(mode)) {
        printf("   could not be set, skipped\n");
        free(samples);
        return;
    }
    Sleep(50);
    print_resolution("   ");
    printf("   overshoot = actual - requested, microseconds; "
           "early = waits that returned before the requested time\n\n");
    printf("   %-22s %7s %6s %8s %8s %8s %8s %8s %6s\n", "mechanism", "req us",
           "n", "min", "p50", "p90", "p99", "max", "early");

    for (m = 0; m < N_MECHANISMS; m++) {
        if (!mechanisms[m].available) {
            printf("   %-22s not available on this system\n",
                   mechanisms[m].name);
            continue;
        }
        for (r = 0; r < N_REQUESTS; r++) {
            i64 req = requests_us[r] * 1000LL;
            i64 budget_end = now_ns() + opt_budget_ms * 1000000LL;
            int n = 0, early = 0;
            unsigned hits_before = backstop_hits;

            while (n < opt_iters && now_ns() < budget_end) {
                i64 t0, t1;

                if (opt_jitter) {
                    spin_until(now_ns() + (lcg() % 700) * 1000LL);
                }
                t0 = now_ns();
                mechanisms[m].wait(req);
                t1 = now_ns();
                samples[n] = (t1 - t0) - req;
                early += samples[n] < 0;
                n++;
            }
            qsort(samples, (size_t)n, sizeof(i64), cmp_i64);
            printf("   %-22s %7d %6d %8.1f %8.1f %8.1f %8.1f %8.1f %6d",
                   mechanisms[m].name, requests_us[r], n, samples[0] / 1e3,
                   percentile(samples, n, 0.50) / 1e3,
                   percentile(samples, n, 0.90) / 1e3,
                   percentile(samples, n, 0.99) / 1e3, samples[n - 1] / 1e3,
                   early);
            if (backstop_hits != hits_before) {
                printf("  (%u ended by the ms timeout)",
                       backstop_hits - hits_before);
            }
            printf("\n");
            fflush(stdout);
        }
        printf("\n");
    }
    res_leave(mode);
    free(samples);
}

/* ------------------------------------------------------------------ */
/* Part 2: a deadline every millisecond                                */

#define MARGIN_MIN_NS 100000
#define MARGIN_MAX_NS 1250000

typedef enum {
    STRAT_SPIN,
    STRAT_HIRES_ADAPTIVE,
    STRAT_HIRES_QUANTISED,
    STRAT_HIRES_FIXED,
    STRAT_NORMAL_ADAPTIVE,
    N_STRAT
} Strategy;

static const char *strat_names[N_STRAT] = {
    "busy-wait only (today)",
    "hi-res timer, adaptive margin",
    "hi-res, adaptive, quantised",
    "hi-res timer, fixed margin",
    "plain timer, adaptive margin",
};

/* Finest interval of the system clock, from NtQueryTimerResolution. */
static i64 finest_tick_ns = 500000;

typedef struct Sleeper {
    HANDLE timer;
    int adaptive;
    i64 quantum; /* if set, only sleep for whole multiples of this */
    i64 margin;
    i64 slept_ns;
    unsigned sleeps;
    unsigned timeouts;
} Sleeper;

/*
 * Port of xbox_sleep_before() from the macOS change: sleep until
 * (end - margin), where margin follows a decaying maximum of how late the
 * timer has recently been, with 25% headroom, a floor of 100 us and a cap
 * of 1.25 ms. The timer sits in a wait set next to another handle, as it
 * would in the main loop.
 *
 * The quantised variant asks only for whole multiples of the finest clock
 * interval, in case the timer rounds what it is asked for up to one, counted
 * from the moment it is set. Lateness is then judged against what was asked
 * for, not against (end - margin).
 */
static void sleep_before(Sleeper *s, i64 now, i64 end)
{
    i64 target = end - s->margin;
    HANDLE handles[2];
    LARGE_INTEGER due;
    DWORD r;
    i64 after, late;

    if (target <= now) {
        if (s->adaptive) {
            s->margin -= s->margin / 64;
            if (s->margin < MARGIN_MIN_NS) {
                s->margin = MARGIN_MIN_NS;
            }
        }
        return;
    }
    if (s->quantum) {
        target = now + (target - now) / s->quantum * s->quantum;
    }
    due.QuadPart = -((target - now) / 100);
    if (due.QuadPart == 0 ||
        !SetWaitableTimerEx(s->timer, &due, 0, NULL, NULL, NULL, 0)) {
        return;
    }
    handles[0] = never_event;
    handles[1] = s->timer;
    r = WaitForMultipleObjectsEx(2, handles, FALSE,
                                 (DWORD)((target - now) / 1000000) + 2, FALSE);
    after = now_ns();
    if (r != WAIT_OBJECT_0 + 1) {
        CancelWaitableTimer(s->timer);
        s->timeouts++;
    }
    s->sleeps++;
    s->slept_ns += after - now;

    if (s->adaptive) {
        late = after - target;
        late += late / 4;
        if (late < MARGIN_MIN_NS) {
            late = MARGIN_MIN_NS;
        }
        if (late > s->margin) {
            s->margin = late < MARGIN_MAX_NS ? late : MARGIN_MAX_NS;
        } else {
            s->margin -= (s->margin - late) / 64;
        }
    }
}

static double cycles_per_ns; /* of this thread while it is spinning */

static void calibrate_cycles(void)
{
    ULONG64 c0 = 0, c1 = 0;
    i64 t0 = now_ns(), t1;

    QueryThreadCycleTime(GetCurrentThread(), &c0);
    spin_until(t0 + 200000000LL);
    QueryThreadCycleTime(GetCurrentThread(), &c1);
    t1 = now_ns();
    cycles_per_ns = (double)(c1 - c0) / (double)(t1 - t0);
}

static void run_loop(Strategy strat)
{
    i64 period = opt_period_us * 1000LL;
    int cap = (int)(opt_loop_secs * 1000000LL / opt_period_us) + 16;
    i64 *late = malloc(sizeof(i64) * (size_t)cap);
    Sleeper s;
    ULONG64 c0 = 0, c1 = 0;
    i64 start, stop, next, spun = 0, margin_sum = 0;
    int n = 0, over100 = 0, resyncs = 0;

    memset(&s, 0, sizeof(s));
    s.timer = strat == STRAT_NORMAL_ADAPTIVE ? normal_timer : hires_timer;
    s.adaptive = strat != STRAT_HIRES_FIXED;
    s.quantum = strat == STRAT_HIRES_QUANTISED ? finest_tick_ns : 0;
    s.margin = s.adaptive ? MARGIN_MIN_NS : opt_fixed_margin_us * 1000LL;

    if (strat != STRAT_SPIN && !s.timer) {
        printf("   %-30s not available on this system\n", strat_names[strat]);
        free(late);
        return;
    }

    QueryThreadCycleTime(GetCurrentThread(), &c0);
    start = now_ns();
    stop = start + opt_loop_secs * 1000000000LL;
    next = start + period;

    while (n < cap) {
        i64 now = now_ns(), t;

        if (now >= stop) {
            break;
        }
        if (now < next) {
            if (strat != STRAT_SPIN) {
                sleep_before(&s, now, next);
                now = now_ns();
            }
            if (now < next) {
                spin_until(next);
                spun += next - now;
            }
        }
        t = now_ns();
        late[n] = t - next;
        over100 += late[n] > 100000;
        margin_sum += s.margin;
        n++;

        /* Stand-in for the work the loop does at each deadline. */
        spin_until(t + 20000);

        next += period;
        if (t > next + period) {
            next = t + period;
            resyncs++;
        }
    }
    stop = now_ns();
    QueryThreadCycleTime(GetCurrentThread(), &c1);
    if (n == 0) {
        free(late);
        return;
    }

    qsort(late, (size_t)n, sizeof(i64), cmp_i64);
    printf("   %-30s %6d %7.1f %7.1f %7.1f %8.1f %7.2f%% %6.1f%% %6.1f%% %7.0f",
           strat_names[strat], n, percentile(late, n, 0.50) / 1e3,
           percentile(late, n, 0.90) / 1e3, percentile(late, n, 0.99) / 1e3,
           late[n - 1] / 1e3, 100.0 * over100 / n,
           100.0 * (double)spun / (double)(stop - start),
           100.0 * (double)(c1 - c0) / (cycles_per_ns * (double)(stop - start)),
           strat == STRAT_SPIN ? 0.0 : margin_sum / 1e3 / n);
    if (s.timeouts || resyncs) {
        printf("  (%u sleeps ended by the ms timeout, %d resyncs)", s.timeouts,
               resyncs);
    }
    printf("\n");
    fflush(stdout);
    free(late);
}

static void run_loops(ResMode mode)
{
    int i;

    printf("\n== Part 2, %s ==\n", res_names[mode]);
    if (!res_enter(mode)) {
        printf("   could not be set, skipped\n");
        return;
    }
    Sleep(50);
    print_resolution("   ");
    printf("   a deadline every %d us for %d s, 20 us of work after each; "
           "fixed margin is %d us\n",
           opt_period_us, opt_loop_secs, opt_fixed_margin_us);
    printf("   late = wake - deadline, microseconds; spin = share of wall "
           "time spent busy-waiting;\n"
           "   cpu = thread cycles relative to spinning the whole time; "
           "margin = mean sleep margin, microseconds\n\n");
    printf("   %-30s %6s %7s %7s %7s %8s %8s %7s %7s %7s\n", "strategy", "n",
           "p50", "p90", "p99", "max", ">100us", "spin", "cpu", "margin");
    for (i = 0; i < N_STRAT; i++) {
        run_loop((Strategy)i);
    }
    res_leave(mode);
}

/* ------------------------------------------------------------------ */
/* Environment                                                         */

static DWORD WINAPI load_thread(LPVOID arg)
{
    volatile unsigned x = 0;

    (void)arg;
    for (;;) {
        x++;
    }
    return 0;
}

static void print_environment(void)
{
    OSVERSIONINFOW vi;
    SYSTEM_INFO si;
    SYSTEM_POWER_STATUS ps;
    RegGetValueWFn reg_get =
        (RegGetValueWFn)lookup("advapi32.dll", "RegGetValueW");
    const WCHAR *key = L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion";
    DWORD ubr = 0, size = sizeof(ubr);
    WCHAR display[64] = L"";
    IsWow64Process2Fn is_wow64_2 =
        (IsWow64Process2Fn)lookup("kernel32.dll", "IsWow64Process2");
    USHORT process_machine = 0, native_machine = 0;
    int host_is_arm64 = 0;
    const char *arch;

    memset(&vi, 0, sizeof(vi));
    vi.dwOSVersionInfoSize = sizeof(vi);
    if (pRtlGetVersion) {
        pRtlGetVersion(&vi);
    }
    if (reg_get) {
        reg_get(HKEY_LOCAL_MACHINE, key, L"UBR", 0x10 /* RRF_RT_REG_DWORD */,
                NULL, &ubr, &size);
        size = sizeof(display);
        reg_get(HKEY_LOCAL_MACHINE, key, L"DisplayVersion",
                0x2 /* RRF_RT_REG_SZ */, NULL, display, &size);
    }
    GetNativeSystemInfo(&si);
    switch (si.wProcessorArchitecture) {
    case 9:
        arch = "x64";
        break;
    case 12:
        arch = "ARM64";
        break;
    case 0:
        arch = "x86";
        break;
    default:
        arch = "other";
        break;
    }
    /* An x64 program emulated on ARM64 is told "x64" above. */
    if (is_wow64_2 && is_wow64_2(GetCurrentProcess(), &process_machine,
                                 &native_machine) &&
        native_machine == 0xAA64 /* IMAGE_FILE_MACHINE_ARM64 */) {
        arch = "ARM64";
        host_is_arm64 = 1;
    }

    printf("Windows %lu.%lu build %lu.%lu %ls, %s host, %lu logical CPUs\n",
           (unsigned long)vi.dwMajorVersion, (unsigned long)vi.dwMinorVersion,
           (unsigned long)vi.dwBuildNumber, (unsigned long)ubr, display, arch,
           (unsigned long)si.dwNumberOfProcessors);
#if defined(_M_ARM64) || defined(__aarch64__)
    (void)host_is_arm64;
    printf("This program: ARM64\n");
#elif defined(_M_X64) || defined(__x86_64__)
    printf("This program: x64%s\n",
           host_is_arm64 ? " (emulated on ARM64)" : "");
#else
    printf("This program: x86%s\n",
           host_is_arm64 ? " (emulated on ARM64)" : "");
#endif
    printf("QueryPerformanceFrequency: %.0f Hz\n", (double)qpc_freq);
    print_resolution("");
    if (GetSystemPowerStatus(&ps)) {
        printf("Power: %s, battery saver %s\n",
               ps.ACLineStatus == 1   ? "AC"
               : ps.ACLineStatus == 0 ? "battery"
                                      : "unknown",
               /* SystemStatusFlag; older headers call it Reserved1 */
               (((const BYTE *)&ps)[3] & 1) ? "on" : "off");
    }
    printf("High-resolution waitable timer: %s\n",
           hires_timer ? "available" : "NOT available");
    printf("Options: iters %d, budget %d ms, priority %s, mmcss %s, "
           "timer-res %s, ecoqos %s, load %d, jitter %s\n",
           opt_iters, opt_budget_ms, opt_priority, opt_mmcss ? "on" : "off",
           opt_timer_res, opt_ecoqos ? "on" : "off", opt_load,
           opt_jitter ? "on" : "off");
}

static void apply_power_throttling(ULONG control, ULONG state,
                                   const char *what)
{
    BenchPowerThrottling pt;

    pt.Version = BENCH_PPT_VERSION;
    pt.ControlMask = control;
    pt.StateMask = state;
    if (!pSetProcessInformation ||
        !pSetProcessInformation(GetCurrentProcess(),
                                BENCH_PROCESS_POWER_THROTTLING_CLASS, &pt,
                                sizeof(pt))) {
        printf("WARNING: %s could not be set (error %lu); results below are "
               "without it\n",
               what, (unsigned long)GetLastError());
    }
}

static void usage(void)
{
    printf(
        "winsleep_bench [options]\n"
        "  --iters N          waits per table cell (default 2000)\n"
        "  --budget-ms N      time limit per table cell (default 1500)\n"
        "  --loop-secs N      length of each part 2 run (default 5)\n"
        "  --period-us N      deadline period in part 2 (default 1000)\n"
        "  --fixed-margin-us N  margin of the fixed strategy (default 600)\n"
        "  --priority P       normal | highest | critical (this thread)\n"
        "  --mmcss            join the MMCSS \"Pro Audio\" task\n"
        "  --timer-res M      default | ignore | honor\n"
        "                     ignore: PROCESS_POWER_THROTTLING_IGNORE_TIMER_"
        "RESOLUTION on,\n"
        "                     what Windows 11 may apply to a process with no "
        "visible window\n"
        "                     honor: explicitly off, so requests are always "
        "honoured\n"
        "  --ecoqos           PROCESS_POWER_THROTTLING_EXECUTION_SPEED on\n"
        "  --load N           run N busy threads alongside\n"
        "  --no-jitter        do not randomise the start of each wait\n"
        "  --skip-table       skip part 1\n"
        "  --skip-loop        skip part 2\n");
}

int main(int argc, char **argv)
{
    LARGE_INTEGER f;
    int i;

    for (i = 1; i < argc; i++) {
        const char *a = argv[i];
        const char *v = i + 1 < argc ? argv[i + 1] : NULL;

        if (!strcmp(a, "--iters") && v) {
            opt_iters = atoi(v), i++;
        } else if (!strcmp(a, "--budget-ms") && v) {
            opt_budget_ms = atoi(v), i++;
        } else if (!strcmp(a, "--loop-secs") && v) {
            opt_loop_secs = atoi(v), i++;
        } else if (!strcmp(a, "--period-us") && v) {
            opt_period_us = atoi(v), i++;
        } else if (!strcmp(a, "--fixed-margin-us") && v) {
            opt_fixed_margin_us = atoi(v), i++;
        } else if (!strcmp(a, "--priority") && v) {
            opt_priority = v, i++;
        } else if (!strcmp(a, "--timer-res") && v) {
            opt_timer_res = v, i++;
        } else if (!strcmp(a, "--load") && v) {
            opt_load = atoi(v), i++;
        } else if (!strcmp(a, "--mmcss")) {
            opt_mmcss = 1;
        } else if (!strcmp(a, "--ecoqos")) {
            opt_ecoqos = 1;
        } else if (!strcmp(a, "--no-jitter")) {
            opt_jitter = 0;
        } else if (!strcmp(a, "--skip-table")) {
            opt_table = 0;
        } else if (!strcmp(a, "--skip-loop")) {
            opt_loop = 0;
        } else {
            usage();
            return strcmp(a, "--help") ? 1 : 0;
        }
    }
    if (opt_iters < 10 || opt_budget_ms < 10 || opt_loop_secs < 1 ||
        opt_period_us < 100 || opt_fixed_margin_us < 0 || opt_load < 0) {
        usage();
        return 1;
    }

    pNtQueryTimerResolution = (NtQueryTimerResolutionFn)lookup(
        "ntdll.dll", "NtQueryTimerResolution");
    pNtSetTimerResolution =
        (NtSetTimerResolutionFn)lookup("ntdll.dll", "NtSetTimerResolution");
    pNtDelayExecution =
        (NtDelayExecutionFn)lookup("ntdll.dll", "NtDelayExecution");
    pRtlGetVersion = (RtlGetVersionFn)lookup("ntdll.dll", "RtlGetVersion");
    pTimeBeginPeriod = (TimePeriodFn)lookup("winmm.dll", "timeBeginPeriod");
    pTimeEndPeriod = (TimePeriodFn)lookup("winmm.dll", "timeEndPeriod");
    pSetProcessInformation = (SetProcessInformationFn)lookup(
        "kernel32.dll", "SetProcessInformation");

    QueryPerformanceFrequency(&f);
    qpc_freq = f.QuadPart;

    never_event = CreateEventW(NULL, TRUE, FALSE, NULL);
    normal_timer = CreateWaitableTimerExW(NULL, NULL, 0, TIMER_ALL_ACCESS);
    hires_timer =
        CreateWaitableTimerExW(NULL, NULL,
                               CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                               TIMER_ALL_ACCESS);
    mechanisms[3].available = normal_timer != NULL;
    mechanisms[4].available = hires_timer != NULL;
    mechanisms[5].available = hires_timer != NULL;
    mechanisms[6].available = pNtDelayExecution != NULL;

    if (!strcmp(opt_timer_res, "ignore")) {
        apply_power_throttling(BENCH_PPT_IGNORE_TIMER_RESOLUTION,
                               BENCH_PPT_IGNORE_TIMER_RESOLUTION,
                               "--timer-res ignore");
    } else if (!strcmp(opt_timer_res, "honor")) {
        apply_power_throttling(BENCH_PPT_IGNORE_TIMER_RESOLUTION, 0,
                               "--timer-res honor");
    } else if (strcmp(opt_timer_res, "default")) {
        usage();
        return 1;
    }
    if (opt_ecoqos) {
        apply_power_throttling(BENCH_PPT_EXECUTION_SPEED,
                               BENCH_PPT_EXECUTION_SPEED, "--ecoqos");
    }
    if (!strcmp(opt_priority, "highest")) {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    } else if (!strcmp(opt_priority, "critical")) {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    } else if (strcmp(opt_priority, "normal")) {
        usage();
        return 1;
    }
    if (opt_mmcss) {
        AvSetMmThreadCharacteristicsWFn av =
            (AvSetMmThreadCharacteristicsWFn)lookup(
                "avrt.dll", "AvSetMmThreadCharacteristicsW");
        DWORD index = 0;

        if (!av || !av(L"Pro Audio", &index)) {
            printf("WARNING: --mmcss could not be set (error %lu)\n",
                   (unsigned long)GetLastError());
        }
    }
    for (i = 0; i < opt_load; i++) {
        HANDLE t = CreateThread(NULL, 0, load_thread, NULL, 0, NULL);

        if (t) {
            CloseHandle(t);
        }
    }

    print_environment();

    if (opt_table) {
        for (i = 0; i < N_RES; i++) {
            run_table((ResMode)i);
        }
    }
    if (opt_loop) {
        ULONG coarsest = 0, finest = 0, current = 0;

        if (pNtQueryTimerResolution &&
            pNtQueryTimerResolution(&coarsest, &finest, &current) >= 0 &&
            finest > 0) {
            finest_tick_ns = finest * 100LL;
        }
        calibrate_cycles();
        for (i = 0; i < N_RES; i++) {
            run_loops((ResMode)i);
        }
    }
    return 0;
}
