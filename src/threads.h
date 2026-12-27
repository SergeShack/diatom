/* Where a game's time went, for the log: the processor each of this process's
 * threads used, a core's own among them. Linux only; nothing elsewhere. */
#ifndef DIATOM_THREADS_H
#define DIATOM_THREADS_H

void diatom_threads_mark(void);
void diatom_threads_report(void);

#endif
