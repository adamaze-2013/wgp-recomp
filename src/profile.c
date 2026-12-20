#include "profile.h"

#include <SDL.h>
#include <stdio.h>

int prof_enabled;
uint64_t prof_acc[PROF_COUNT], prof_start[PROF_COUNT];

uint64_t prof_now(void)
{
    return SDL_GetPerformanceCounter();
}

void prof_report(long frames, uint64_t total_ticks)
{
    static const char *names[PROF_COUNT] = { "main 68000", "sub 68000", "sound Z80", "YM2610", "renderer" };
    double freq = (double)SDL_GetPerformanceFrequency();
    uint64_t counted = 0;
    printf("profile over %ld frames, %.2f s:\n", frames, total_ticks / freq);
    for (int i = 0; i < PROF_COUNT; i++) {
        counted += prof_acc[i];
        printf("  %-12s %6.2f s  %5.1f%%  %7.1f us/frame\n", names[i], prof_acc[i] / freq,
               100.0 * prof_acc[i] / total_ticks, 1e6 * prof_acc[i] / freq / frames);
    }
    uint64_t rest = total_ticks > counted ? total_ticks - counted : 0;
    printf("  %-12s %6.2f s  %5.1f%%  %7.1f us/frame\n", "other", rest / freq, 100.0 * rest / total_ticks,
           1e6 * rest / freq / frames);
}
