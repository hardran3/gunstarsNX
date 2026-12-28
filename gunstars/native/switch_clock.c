/* Handheld GPU clock request for the Switch build.
 *
 * APM's official handheld configurations (switchbrew PPC services):
 *   0x00020003  CPU 1020  GPU 307.2  memory 1331.2  (handheld default)
 *   0x00020004  CPU 1020  GPU 384.0  memory 1331.2
 *   0x92220008  CPU 1020  GPU 460.8  memory 1331.2  (the one we ask for)
 * The 460 MHz profile with memory at 1600 MHz (0x92220007) is avoided on purpose:
 * the memory clock stays at 1331.2 MHz, and only the GPU rises.
 *
 * This is the same API commercial games use. No sysmodule or sys-clk is needed.
 * It needs application mode; in applet mode APM refuses the request and the
 * system clocks stay as they are. Docked mode (ApmPerformanceMode_Boost) is left
 * alone; APM keeps one configuration per mode and switches on dock/undock.
 * The handheld configuration found at startup is restored at exit. */
#include "switch_clock.h"

#ifdef __SWITCH__
#include <switch.h>
#include <stdio.h>
#include <stdlib.h>

static int g_init, g_ready, g_applied, g_want;
static u32 g_saved = 0x00020003u;
static u64 g_check_at;
static int g_checked;

static void restore_saved(void)
{
    if (!g_ready || !g_applied) return;
    Result rc = apmSetPerformanceConfiguration(ApmPerformanceMode_Normal, g_saved);
    fprintf(stderr, "[clock] handheld configuration 0x%08x restored: rc 0x%x\n", g_saved, (unsigned)rc);
    g_applied = 0;
}

static void restore_atexit(void)
{
    restore_saved();
}

static int clock_init(void)
{
    if (g_init) return g_ready;
    g_init = 1;
    AppletType type = appletGetAppletType();
    if (type != AppletType_Application && type != AppletType_SystemApplication) {
        fprintf(stderr, "[clock] GPU request skipped: application mode is needed (applet type %d)\n", (int)type);
        return 0;
    }
    Result rc = apmInitialize();
    if (R_FAILED(rc)) {
        fprintf(stderr, "[clock] apmInitialize failed: rc 0x%x; clocks stay at the system default\n", (unsigned)rc);
        return 0;
    }
    rc = apmGetPerformanceConfiguration(ApmPerformanceMode_Normal, &g_saved);
    if (R_FAILED(rc)) g_saved = 0x00020003u;
    fprintf(stderr, "[clock] handheld configuration at start: 0x%08x (rc 0x%x)\n", g_saved, (unsigned)rc);
    atexit(restore_atexit);
    g_ready = 1;
    return 1;
}
#else
void gunstars_clock_set(int high) { (void)high; }
void gunstars_clock_poll(void) {}
void gunstars_clock_shutdown(void) {}
#endif

#ifdef __SWITCH__
void gunstars_clock_set(int high)
{
    high = high ? 1 : 0;
    if (!clock_init()) return;
    if (high == g_want) return;
    g_want = high;
    g_checked = 0;
    g_check_at = 0;
    if (!high) {
        restore_saved();
        return;
    }
    static const u32 chain[] = { 0x92220008u, 0x00020004u };   /* 460.8, then 384.0 */
    for (unsigned i = 0; i < sizeof chain / sizeof *chain; i++) {
        Result rc = apmSetPerformanceConfiguration(ApmPerformanceMode_Normal, chain[i]);
        if (R_SUCCEEDED(rc)) {
            g_applied = 1;
            const u64 freq = armGetSystemTickFreq();
            if (freq) g_check_at = armGetSystemTick() + freq;
            fprintf(stderr, "[clock] handheld GPU request: configuration 0x%08x (%s): rc 0x%x\n",
                    chain[i], i ? "384.0 MHz" : "460.8 MHz", (unsigned)rc);
            return;
        }
        fprintf(stderr, "[clock] configuration 0x%08x (%s) refused: rc 0x%x\n",
                chain[i], i ? "384.0 MHz" : "460.8 MHz", (unsigned)rc);
    }
    fprintf(stderr, "[clock] no higher handheld configuration accepted; system default kept\n");
}

void gunstars_clock_poll(void)
{
    if (!g_ready || !g_applied || g_checked || !g_check_at) return;
    if (armGetSystemTick() < g_check_at) return;
    g_checked = 1;
    u32 gpu = 0, emc = 0;
    ClkrstSession ses;
    if (R_FAILED(clkrstInitialize())) return;
    if (R_SUCCEEDED(clkrstOpenSession(&ses, PcvModuleId_GPU, 3))) {
        clkrstGetClockRate(&ses, &gpu);
        clkrstCloseSession(&ses);
    }
    if (R_SUCCEEDED(clkrstOpenSession(&ses, PcvModuleId_EMC, 3))) {
        clkrstGetClockRate(&ses, &emc);
        clkrstCloseSession(&ses);
    }
    clkrstExit();
    fprintf(stderr, "[clock] real clocks now: GPU %.1f MHz, memory %.1f MHz\n",
            (double)gpu / 1000000.0, (double)emc / 1000000.0);
}

void gunstars_clock_shutdown(void)
{
    restore_saved();
    g_want = 0;
}
#endif
