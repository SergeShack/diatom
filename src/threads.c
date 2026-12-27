/* See threads.h */
#include "threads.h"

#ifdef __linux__
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define MAX_THREADS 48

struct used { int tid; char name[20]; unsigned long ticks; };

static struct used     g_then[MAX_THREADS];
static int             g_nthen;
static struct timespec g_since;

static int look(struct used *out)
{
	DIR *d = opendir("/proc/self/task");
	struct dirent *e;
	int n = 0;

	while (d && n < MAX_THREADS && (e = readdir(d))) {
		char path[64], line[512], *from, *to;
		unsigned long user, sys;
		FILE *f;

		if (e->d_name[0] < '1' || e->d_name[0] > '9') continue;
		snprintf(path, sizeof path, "/proc/self/task/%.12s/stat", e->d_name);
		if (!(f = fopen(path, "r"))) continue;
		if (!fgets(line, sizeof line, f)) line[0] = 0;
		fclose(f);
		/* 14 and 15, counted from after the name, which may hold anything */
		from = strchr(line, '(');
		to = strrchr(line, ')');
		if (!from || !to ||
		    sscanf(to + 1, " %*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %lu %lu",
		           &user, &sys) != 2) continue;
		*to = 0;
		out[n].tid = atoi(e->d_name);
		snprintf(out[n].name, sizeof out[n].name, "%.19s", from + 1);
		out[n++].ticks = user + sys;
	}
	if (d) closedir(d);
	return n;
}

void diatom_threads_mark(void)
{
	g_nthen = look(g_then);
	clock_gettime(CLOCK_MONOTONIC, &g_since);
}

void diatom_threads_report(void)
{
	struct used now[MAX_THREADS];
	struct timespec t;
	double secs;
	int n = look(now), i, j;

	clock_gettime(CLOCK_MONOTONIC, &t);
	secs = (double)(t.tv_sec - g_since.tv_sec) + (t.tv_nsec - g_since.tv_nsec) / 1e9;
	if (secs <= 0) return;
	printf("diatom: processor by thread, over %.1f s:", secs);
	for (i = 0; i < n; i++) {
		double share;

		for (j = 0; j < g_nthen && g_then[j].tid != now[i].tid; j++) ;
		share = (double)(now[i].ticks - (j < g_nthen ? g_then[j].ticks : 0)) /
		        (double)sysconf(_SC_CLK_TCK) / secs;
		if (share >= 0.01) printf(" %s %.0f%%", now[i].name, share * 100);
	}
	printf("\n");
}

#else
void diatom_threads_mark(void) { }
void diatom_threads_report(void) { }
#endif
