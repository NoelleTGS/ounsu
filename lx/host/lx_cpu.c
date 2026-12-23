/*
 * CPU boost (ABI 9): runs the CPU at the rate of the system's own loading boost through the clock service (clkrst).
 *
 * Normal rates: 998.4 MHz docked, 1100.8 MHz handheld. appletSetCpuBoostMode would raise the CPU to 1523.2 MHz but
 * also slow the GPU to 306 MHz, which is no use while a game is drawing. Setting only the CPU's rate keeps the GPU as
 * it is; it takes more power than the system's own modes do, so it is off unless the program asks for it.
 *
 * The rate is never above the range the service offers. The system sets its own rate again when the console is docked
 * or undocked (and may at other times), so lx_cpu_tick checks once a second. Off, and at exit, the rate found before
 * comes back: hbmenu runs in this same process.
 */
#include <switch.h>

#include "lx_host.h"

#define BOOST_HZ 1523200000u

static Mutex g_lock;
static uint32_t g_mode; /* 0 off, 1 docked only, 2 always */
static int g_open;      /* 1 open, -1 not available (not tried again) */
static ClkrstSession g_cpu;
static uint32_t g_raised;                                /* the rate is ours */
static uint32_t g_normal[2] = {1100800000u, 998400000u}; /* the system's rate, handheld and docked; updated when read */
static uint64_t g_last_tick;
static uint32_t g_reapplied;

/* With g_lock held. */
static int open_cpu(void) {
    if (g_open) return g_open > 0;
    g_open = -1;
    Result rc = clkrstInitialize();
    if (R_FAILED(rc)) {
        lx_logf("lx-cpu: no clock service (0x%x): no CPU boost", rc);
        return 0;
    }
    u32 range[2] = {0, 0};
    s32 count = 0;
    PcvClockRatesListType type = PcvClockRatesListType_Invalid;
    rc = clkrstOpenSession(&g_cpu, PcvModuleId_CpuBus, 3);
    if (R_SUCCEEDED(rc)) {
        rc = clkrstGetPossibleClockRates(&g_cpu, range, 2, &type, &count);
        if (R_SUCCEEDED(rc) && type == PcvClockRatesListType_Range && count == 2 && BOOST_HZ >= range[0] &&
            BOOST_HZ <= range[1]) {
            g_open = 1;
            return 1;
        }
        clkrstCloseSession(&g_cpu);
    }
    clkrstExit();
    lx_logf("lx-cpu: rate not offered (0x%x, list type %d, %u to %u Hz): no CPU boost", rc, (int)type,
            (unsigned)range[0], (unsigned)range[1]);
    return 0;
}

/* With g_lock held: makes the rate match the mode. */
static void apply(void) {
    int docked = appletGetOperationMode() == AppletOperationMode_Console;
    int want = g_mode == 2 || (g_mode == 1 && docked);
    if ((!want && !g_raised) || !open_cpu()) return;
    u32 now = 0, after = 0;
    if (R_FAILED(clkrstGetClockRate(&g_cpu, &now))) return;
    if (now != BOOST_HZ) g_normal[docked] = now;
    if (want ? now == BOOST_HZ : now != BOOST_HZ) {
        g_raised = want;
        return;
    }
    uint32_t hz = want ? BOOST_HZ : g_normal[docked];
    Result rc = clkrstSetClockRate(&g_cpu, hz);
    clkrstGetClockRate(&g_cpu, &after);
    if (want && g_raised) g_reapplied++;
    /* The system can take the rate back often: only the first few times are worth a line. */
    if (!(want && g_raised) || g_reapplied <= 5)
        lx_logf("lx-cpu: %s, CPU %u -> %u kHz: 0x%x, reads %u kHz", docked ? "docked" : "handheld",
                (unsigned)(now / 1000), (unsigned)(hz / 1000), rc, (unsigned)(after / 1000));
    if (want && R_FAILED(rc)) g_mode = 0; /* refused: don't ask every second */
    g_raised = after == BOOST_HZ;
}

void lx_cpu_boost_set(uint32_t mode) {
    mutexLock(&g_lock);
    g_mode = mode;
    apply();
    mutexUnlock(&g_lock);
}

/* Called about once per frame (lx_display_get). */
void lx_cpu_tick(void) {
    mutexLock(&g_lock);
    uint64_t now = armGetSystemTick();
    if ((g_mode || g_raised) && now - g_last_tick >= armNsToTicks(1000000000)) {
        g_last_tick = now;
        apply();
    }
    mutexUnlock(&g_lock);
}

void lx_cpu_shutdown(void) {
    mutexLock(&g_lock);
    g_mode = 0;
    apply();
    if (g_open > 0) {
        clkrstCloseSession(&g_cpu);
        clkrstExit();
    }
    g_open = 0;
    if (g_reapplied) lx_logf("lx-cpu: the system had changed the rate back %u time(s)", (unsigned)g_reapplied);
    mutexUnlock(&g_lock);
}
