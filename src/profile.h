#ifndef WGP_PROFILE_H
#define WGP_PROFILE_H

#include <stdint.h>

/* Wall-clock time per emulator component, enabled with --profile. */
enum { PROF_MAIN_CPU, PROF_SUB_CPU, PROF_SOUND_Z80, PROF_SOUND_YM, PROF_RENDER, PROF_COUNT };

extern int prof_enabled;
extern uint64_t prof_acc[PROF_COUNT], prof_start[PROF_COUNT];
uint64_t prof_now(void);

static inline void prof_begin(int section)
{
    if (prof_enabled)
        prof_start[section] = prof_now();
}

static inline void prof_end(int section)
{
    if (prof_enabled)
        prof_acc[section] += prof_now() - prof_start[section];
}

/* Print each component's share of `total_ticks` (from prof_now) over `frames`. */
void prof_report(long frames, uint64_t total_ticks);

#endif
