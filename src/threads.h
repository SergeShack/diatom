/* Where a game's time went, for the log: the processor each of this process's
 * threads used, a core's own among them. Linux only; nothing elsewhere. */
#ifndef DIATOM_THREADS_H
#define DIATOM_THREADS_H

#include <stdbool.h>

void diatom_threads_mark(void);
void diatom_threads_report(void);

/* Frames that took long, and where in the game they were: `ms` for the whole of
 * one, `core_ms` for the core's part. And how often the sound ran dry. */
void diatom_slow_reset(void);
void diatom_slow_frame(double at_s, double ms, double core_ms);
void diatom_slow_sound(bool dry);
void diatom_slow_report(void);

#endif
