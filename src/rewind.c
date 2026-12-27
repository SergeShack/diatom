/* Rewind: the last minutes of a game, kept in memory to be played backwards.
 *
 * Every few frames the core writes its state. Two in a row are nearly the
 * same, so only the newest is kept whole, and the ones behind it as what
 * changed: the XOR of the two, with the runs that didn't change left out.
 * Going back a step applies the newest change to the whole one, which makes it
 * the one before.
 *
 * The core has to write its state on the frame loop's thread. Finding what
 * changed is the longer half and is done on a thread of its own; a capture
 * that comes while that one is busy is left out.
 *
 * What it costs is measured as the game runs: a core that takes too much of
 * the frame's time to write its state is asked less often, and one that takes
 * too much even so has no rewind. Nor has one whose state is over STATE_MAX,
 * the PlayStation's and the Saturn's.
 */
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include "diatom.h"

#define RING_BYTES   (64u << 20)
#define MAX_STEPS    32768           /* 18 minutes, a step every two frames */
#define STATE_MAX    (2u << 20)
#define INTERVAL_MIN 2               /* frames from one capture to the next */
#define INTERVAL_MAX 8
#define MAX_SHARE    0.06            /* of the game's time, for writing states */
#define SETTLE       8               /* captures before the cost is believed */

/* One change in the ring: from the state after it back to the one before,
 * which was `len` bytes. */
struct step {
	uint32_t off, size;
	uint32_t len;
};

static uint8_t     *g_ring;
static uint32_t     g_head;                  /* where the next change goes */
static struct step *g_steps;
static unsigned     g_first, g_count;        /* the oldest, and how many */

static uint8_t *g_cur, *g_next;              /* the newest state, and the one coming */
static size_t   g_cap;                       /* what both hold, whole words */
static size_t   g_cur_len, g_next_len;
static bool     g_have_cur;
static bool     g_at_cur;                    /* the game is at g_cur: step past it */

static pthread_t       g_thread;
static pthread_mutex_t g_mx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_cv = PTHREAD_COND_INITIALIZER;
static bool            g_thread_up, g_work, g_quit;

static bool     g_on;
static double   g_frame_us;
static int      g_interval, g_since, g_seen, g_failures;
static double   g_cost_us;
static uint64_t g_captures, g_bytes;

static void logf_(const char *fmt, ...)
{
	char buf[256];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(buf, sizeof buf, fmt, ap);
	va_end(ap);
	diatom_port_log(DIATOM_LOG_INFO, buf);
}

/* ---- what changed ---------------------------------------------------------
 *
 * In 8-byte words: how many to leave, how many to change, and those, XORed. A
 * single unchanged word between two changed ones is kept with them, which
 * takes no more room than starting again and keeps the size within
 * delta_bound. */
static size_t delta_bound(size_t bytes) { return bytes + 16; }

static size_t delta_make(const uint64_t *a, const uint64_t *b, size_t words, uint8_t *out)
{
	uint8_t *p = out;
	size_t i = 0;

	while (i < words) {
		size_t from = i, start, end;
		uint32_t head[2];

		while (i < words && a[i] == b[i]) i++;
		if (i == words) break;
		start = i;
		while (i < words && (a[i] != b[i] || (i + 1 < words && a[i + 1] != b[i + 1]))) i++;
		end = i;

		head[0] = (uint32_t)(start - from);
		head[1] = (uint32_t)(end - start);
		memcpy(p, head, sizeof head);
		p += sizeof head;
		for (i = start; i < end; i++, p += 8) {
			uint64_t x = a[i] ^ b[i];
			memcpy(p, &x, 8);
		}
	}
	/* Nothing changed is still a step, and takes room in the ring as one. */
	if (p == out) { memset(p, 0, 8); p += 8; }
	return (size_t)(p - out);
}

static void delta_apply(uint64_t *a, const uint8_t *d, size_t size)
{
	const uint8_t *end = d + size;

	while (d < end) {
		uint32_t head[2], k;

		memcpy(head, d, sizeof head);
		d += sizeof head;
		a += head[0];
		for (k = 0; k < head[1]; k++, a++, d += 8) {
			uint64_t x;
			memcpy(&x, d, 8);
			*a ^= x;
		}
	}
}

/* ---- the ring ------------------------------------------------------------- */

/* Room for `need` bytes in one piece at g_head, the oldest steps making way. */
static void ring_room(uint32_t need)
{
	if (g_head + need > RING_BYTES) {
		/* Those left behind between here and the end are the oldest. */
		while (g_count && g_steps[g_first].off >= g_head) {
			g_first = (g_first + 1) % MAX_STEPS;
			g_count--;
		}
		g_head = 0;
	}
	while (g_count && (g_count == MAX_STEPS ||
	                   (g_steps[g_first].off >= g_head &&
	                    g_steps[g_first].off < g_head + need))) {
		g_first = (g_first + 1) % MAX_STEPS;
		g_count--;
	}
}

static void keep(void)
{
	uint8_t *t;
	size_t   n;

	if (g_have_cur) {
		size_t longest = g_cur_len > g_next_len ? g_cur_len : g_next_len;
		struct step *s;

		ring_room((uint32_t)delta_bound((longest + 7) & ~(size_t)7));
		n = delta_make((const uint64_t *)g_cur, (const uint64_t *)g_next,
		               (longest + 7) / 8, g_ring + g_head);
		s = &g_steps[(g_first + g_count) % MAX_STEPS];
		s->off  = g_head;
		s->size = (uint32_t)n;
		s->len  = (uint32_t)g_cur_len;
		g_count++;
		g_head += (uint32_t)n;
		g_bytes += n;
	}
	t = g_cur; g_cur = g_next; g_next = t;
	g_cur_len = g_next_len;
	g_have_cur = true;
}

static void *worker(void *arg)
{
	pthread_mutex_lock(&g_mx);
	for (;;) {
		while (!g_work && !g_quit) pthread_cond_wait(&g_cv, &g_mx);
		if (g_quit) break;
		pthread_mutex_unlock(&g_mx);
		keep();
		pthread_mutex_lock(&g_mx);
		g_work = false;
		pthread_cond_broadcast(&g_cv);
	}
	pthread_mutex_unlock(&g_mx);
	return arg;
}

/* Everything the thread touches is the caller's once this returns. */
static void settle(void)
{
	pthread_mutex_lock(&g_mx);
	while (g_work) pthread_cond_wait(&g_cv, &g_mx);
	pthread_mutex_unlock(&g_mx);
}

static bool busy(void)
{
	bool v;
	pthread_mutex_lock(&g_mx);
	v = g_work;
	pthread_mutex_unlock(&g_mx);
	return v;
}

/* ---- the game's side ------------------------------------------------------ */

void diatom_rewind_clear(void)
{
	if (g_thread_up) settle();
	g_first = g_count = 0;
	g_head = 0;
	g_have_cur = g_at_cur = false;
	g_since = 0;
}

static void release(void)
{
	if (g_thread_up) {
		settle();
		pthread_mutex_lock(&g_mx);
		g_quit = true;
		pthread_cond_broadcast(&g_cv);
		pthread_mutex_unlock(&g_mx);
		pthread_join(g_thread, NULL);
		g_thread_up = false;
	}
	if (g_ring) munmap(g_ring, RING_BYTES);
	free(g_steps); free(g_cur); free(g_next);
	g_ring = g_cur = g_next = NULL;
	g_steps = NULL;
	g_cap = 0;
	g_on = false;
	diatom_rewind_clear();
}

static void give_up(const char *why)
{
	logf_("rewind: off, %s", why);
	release();
}

void diatom_rewind_start(double frame_us)
{
	release();
	g_on = true;
	g_frame_us = frame_us;
	g_interval = INTERVAL_MIN;
	g_seen = g_failures = 0;
	g_cost_us = 0.0;
	g_captures = g_bytes = 0;
}

void diatom_rewind_stop(void)
{
	if (g_on && g_captures) {
		settle();
		logf_("rewind: %llu states of %zu bytes, one every %d frames, %.2f ms each; "
		      "%.1f KB a step, %u steps held",
		      (unsigned long long)g_captures, g_cur_len, g_interval, g_cost_us / 1000.0,
		      (double)g_bytes / (double)g_captures / 1024.0, g_count);
	}
	release();
}

bool   diatom_rewind_available(void) { return g_on && g_have_cur; }
double diatom_rewind_cost_us(void)   { return g_on ? g_cost_us : 0.0; }

/* Memory for states of `n` bytes, with room for one that grows, as mGBA's
 * do. The history starts again when it has to be made larger. */
static bool make_room(size_t n)
{
	size_t cap = (n + n / 4 + 4096) & ~(size_t)7;

	diatom_rewind_clear();
	free(g_cur); free(g_next);
	g_cur  = calloc(1, cap);
	g_next = calloc(1, cap);
	g_cap  = cap;
	if (!g_ring) {
		void *m = mmap(NULL, RING_BYTES, PROT_READ | PROT_WRITE,
		               MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		g_ring  = m == MAP_FAILED ? NULL : m;
		g_steps = malloc(MAX_STEPS * sizeof *g_steps);
	}
	if (!g_cur || !g_next || !g_ring || !g_steps) return false;
	if (!g_thread_up) {
		g_quit = g_work = false;
		g_thread_up = pthread_create(&g_thread, NULL, worker, NULL) == 0;
	}
	return g_thread_up;
}

/* A state too slow to write this often is written less often. */
static void pace(double took)
{
	if (++g_seen <= 2) return;      /* the first ones fault their memory in */
	g_cost_us = g_seen == 3 ? took : g_cost_us + (took - g_cost_us) / 8.0;
	if (g_seen < SETTLE || g_cost_us <= MAX_SHARE * g_interval * g_frame_us) return;
	if (g_interval >= INTERVAL_MAX) {
		give_up("this core takes too long to write its state");
		return;
	}
	g_interval += 2;
	g_seen = 3;                      /* the average stands, and settles again */
}

void diatom_rewind_frames(diatom_core *c, int frames, bool late)
{
	uint64_t t0;
	size_t   n;

	if (!g_on) return;
	g_at_cur = false;
	g_since += frames;
	if (g_since < g_interval || late) return;
	if (g_thread_up && busy()) return;

	/* Asked every time, as diatom_state_save does, and why is there. */
	if (!c->serialize_size || !c->serialize || !c->unserialize) {
		give_up("this core has no state");
		return;
	}
	t0 = diatom_port_now_us();
	n = c->serialize_size();
	if (n > STATE_MAX) { give_up("this core's state is too large"); return; }
	if (n > g_cap && !make_room(n)) { give_up("no memory for it"); return; }
	if (!n || !c->serialize(g_next, n)) {
		/* Some have none until the game is under way. */
		g_since = 0;
		if (++g_failures >= 300) give_up("this core gives no state");
		return;
	}
	memset(g_next + n, 0, g_cap - n);
	g_next_len = n;
	g_since = 0;
	g_captures++;

	pthread_mutex_lock(&g_mx);
	g_work = true;
	pthread_cond_broadcast(&g_cv);
	pthread_mutex_unlock(&g_mx);

	pace((double)(diatom_port_now_us() - t0));
}

int diatom_rewind_turns(void) { return g_interval / 2; }

bool diatom_rewind_back(diatom_core *c)
{
	if (!g_on) return false;
	settle();
	if (!g_have_cur) return false;

	if (g_at_cur) {
		const struct step *s;

		if (!g_count) return false;
		g_count--;
		s = &g_steps[(g_first + g_count) % MAX_STEPS];
		delta_apply((uint64_t *)g_cur, g_ring + s->off, s->size);
		g_cur_len = s->len;
		g_head = s->off;
	}
	if (!c->unserialize(g_cur, g_cur_len)) {
		give_up("the core refused its own state");
		return false;
	}
	g_at_cur = true;
	g_since = 0;
	return true;
}
