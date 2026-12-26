/* What an analog stick's readings mean: its calibration and its dead zones.
 *
 * The same file in TortOS (src/stick.h) and in Diatom (port/stick.h), so a
 * stick does the same in the menus and in games. TortOS measures and keeps the
 * settings and writes them to STICK_FILE; Diatom reads them there when a game
 * starts and when its menu closes. Change both copies together.
 *
 * No SDL and no device here: tools/sticks-check.c runs all of it. */
#ifndef STICK_H
#define STICK_H

#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

/* In memory, not on the card: written whenever TortOS starts or a setting
 * changes. No file, or no line for a stick, is that stick as it comes. */
#define STICK_FILE "/tmp/tortos-sticks"

/* As they come: nothing in the first 15% of the way, where a worn stick
 * rests, and all of it in the last 10%, which one that stops short reaches */
#define STICK_CENTER_DEF 15
#define STICK_EDGE_DEF   10
#define STICK_CENTER_MAX 40
#define STICK_EDGE_MAX   30

/* One axis: what it reads at one end, at rest and at the other end */
typedef struct { int lo, mid, hi; } stick_axis;

typedef struct {
	stick_axis a[2];     /* x, y */
	int center, edge;    /* the dead zones, in percent of the way */
} stick_cal;

/* As the kernel says the axis is, with the middle of its range for rest */
static inline stick_axis stick_axis_range(int min, int max)
{
	stick_axis a = { min < max ? min : max, 0, min < max ? max : min };

	a.mid = a.lo + (a.hi - a.lo) / 2;
	return a;
}

/* -1 to 1, each side over its own length: rest is seldom in the middle */
static inline float stick_axis_unit(const stick_axis *a, int v)
{
	int side = v < a->mid ? a->mid - a->lo : a->hi - a->mid;
	float u;

	if (side <= 0) return 0.0f;
	u = (float)(v - a->mid) / (float)side;
	return u < -1.0f ? -1.0f : u > 1.0f ? 1.0f : u;
}

/* The stick, dead zones taken off: nothing up to the center's, everything from
 * the edge's, and even in between. By how far it is pushed, not by axis, so a
 * push keeps its direction. */
static inline void stick_apply(const stick_cal *c, int vx, int vy, float out[2])
{
	float x = stick_axis_unit(&c->a[0], vx), y = stick_axis_unit(&c->a[1], vy);
	float len = sqrtf(x * x + y * y);
	float in = c->center / 100.0f, way = 1.0f - in - c->edge / 100.0f;
	float k = len <= in || len <= 0.0f || way <= 0.0f ? 0.0f : (len - in) / way / len;

	x *= k;
	y *= k;
	out[0] = x < -1.0f ? -1.0f : x > 1.0f ? 1.0f : x;
	out[1] = y < -1.0f ? -1.0f : y > 1.0f ? 1.0f : y;
}

/* An axis as a d-pad's two buttons: pushed past half of its way, and let go of
 * again below 40%, so a thumb resting at the edge doesn't flicker. `was` and
 * the answer are -1, 0 or 1. */
static inline int stick_way(float v, int was)
{
	if (v <= -0.5f) return -1;
	if (v >= 0.5f)  return 1;
	if (v > -0.4f && v < 0.4f) return 0;
	/* between the two: held if it was held this way */
	return (was < 0 && v < 0.0f) || (was > 0 && v > 0.0f) ? was : 0;
}

/* A stick's settings as text: "center edge", then the two axes if it has been
 * calibrated. */
static inline void stick_format(const stick_cal *c, bool calibrated, char *out, size_t n)
{
	if (calibrated)
		snprintf(out, n, "%d %d %d %d %d %d %d %d", c->center, c->edge,
		         c->a[0].lo, c->a[0].mid, c->a[0].hi,
		         c->a[1].lo, c->a[1].mid, c->a[1].hi);
	else
		snprintf(out, n, "%d %d", c->center, c->edge);
}

/* The other way, over a `c` that holds the stick as it comes. Text that makes
 * no sense changes nothing. Returns whether there was a calibration in it. */
static inline bool stick_parse(const char *s, stick_cal *c)
{
	stick_cal r = *c;
	int n = sscanf(s, "%d %d %d %d %d %d %d %d", &r.center, &r.edge,
	               &r.a[0].lo, &r.a[0].mid, &r.a[0].hi,
	               &r.a[1].lo, &r.a[1].mid, &r.a[1].hi);

	if (n != 2 && n != 8) return false;
	if (r.center < 0 || r.center > STICK_CENTER_MAX ||
	    r.edge < 0 || r.edge > STICK_EDGE_MAX) return false;
	if (n == 8 && (r.a[0].lo >= r.a[0].mid || r.a[0].mid >= r.a[0].hi ||
	               r.a[1].lo >= r.a[1].mid || r.a[1].mid >= r.a[1].hi)) return false;
	*c = r;
	return n == 8;
}

/* STICK_FILE, over the two sticks as they come: left, then right */
static inline void stick_file_read(const char *path, stick_cal c[2])
{
	char line[128];
	FILE *f = fopen(path, "r");

	if (!f) return;
	while (fgets(line, sizeof line, f)) {
		if (!strncmp(line, "left ", 5))       stick_parse(line + 5, &c[0]);
		else if (!strncmp(line, "right ", 6)) stick_parse(line + 6, &c[1]);
	}
	fclose(f);
}

#endif
