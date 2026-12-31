#include <citro3d.h>
#include <stdio.h>
#include <string.h>

#include "input.h"
#include "uiprof.h"

u32 uiprof_ticks[UIPROF_COUNT];
u32 uiprof_calls[UIPROF_COUNT];

static volatile u32 uiprof_frames = 0;
static volatile u32 uiprof_late = 0;      // Frames that came more than 20 ms after the one before.
static volatile u32 uiprof_cpu = 0;
static volatile u32 uiprof_cpu_max = 0;
static volatile u32 uiprof_gap_max = 0;
static u64 uiprof_last = 0;

void uiprof_frame(u32 ticks) {
    u64 now = svcGetSystemTick();
    u32 gap = (u32) (now - uiprof_last);
    uiprof_last = now;
    uiprof_frames++;
    uiprof_cpu += ticks;
    if(ticks > uiprof_cpu_max) {
        uiprof_cpu_max = ticks;
    }

    if(gap > SYSCLOCK_ARM11 / 50 && gap < SYSCLOCK_ARM11) {
        uiprof_late++;
    }

    if(gap > uiprof_gap_max && gap < SYSCLOCK_ARM11) {
        uiprof_gap_max = gap;
    }
}

static u32 uiprof_us(u32 ticks) {
    return (u32) ((u64) ticks * 1000000 / SYSCLOCK_ARM11);
}

void uiprof_measure(u32 ms, char* out, size_t size) {
    static const char* names[UIPROF_COUNT] = {"update", "begin", "submit", "top", "bottom", "quads", "draws", "layout", "text", "fit", "visible", "wifi", "storage", "press", "back", "view", "dir", "name", "loaded"};
    memset(uiprof_ticks, 0, sizeof(uiprof_ticks));
    memset(uiprof_calls, 0, sizeof(uiprof_calls));
    uiprof_frames = uiprof_late = uiprof_cpu = uiprof_cpu_max = uiprof_gap_max = 0;
    svcSleepThread((s64) ms * 1000000);

    u32 frames = uiprof_frames > 0 ? uiprof_frames : 1;
    int len = snprintf(out, size, "frames=%lu in %lu ms late=%lu cpu=%lu us max=%lu gapmax=%lu", (u32) uiprof_frames, ms, (u32) uiprof_late,
                       uiprof_us(uiprof_cpu / frames), uiprof_us(uiprof_cpu_max), uiprof_us(uiprof_gap_max));
    // The last frame's: the GPU's own time, and the time to write its commands.
    len += snprintf(out + len, size - len, " hidgap=%lu ms gpu=%lu us commands=%lu us", input_take_max_gap(), (u32) (C3D_GetDrawingTime() * 1000), (u32) (C3D_GetProcessingTime() * 1000));
    for(u32 i = 0; i < UIPROF_COUNT && len > 0 && (size_t) len < size; i++) {
        len += snprintf(out + len, size - len, " %s=%lu/%lu", names[i], uiprof_us(uiprof_ticks[i] / frames), uiprof_calls[i] / frames);
    }
}
