/* Rewind against a core that is a block of bytes.
 *
 * rewind.c is built into this file. Each frame's state is made from its number alone, so any state the
 * core is put back to can be checked whole.
 *
 *     make check-rewind
 */
#include "../src/rewind.c"

static int      g_failed;
static uint64_t g_clock;
static uint64_t g_write_us;          /* what the core's serialize takes */

void     diatom_port_log(diatom_log_level lvl, const char *msg) { (void)lvl; (void)msg; }
uint64_t diatom_port_now_us(void) { return g_clock; }

static void expect(bool ok, const char *what)
{
	if (ok) return;
	printf("FAIL: %s\n", what);
	g_failed++;
}

static uint32_t g_frame;
static size_t   g_base = 40001;      /* not a whole number of words */
static bool     g_grows, g_still, g_noisy;
static bool     g_refuses;
static bool     g_whole = true;      /* every state put back was as it was made */

static size_t size_at(uint32_t f) { return g_base + (g_grows ? (f / 50 % 7) * 3001 : 0); }

static uint8_t byte_at(uint32_t f, size_t i)
{
	if (i < 4) return (uint8_t)(f >> (8 * i));
	if (g_still) return (uint8_t)i;
	if (g_noisy) return (uint8_t)((f * 2654435761u + i * 40503u) >> 13);
	/* Mostly what it was, with a stretch that moves */
	return (uint8_t)(i / 300 == f % 97 ? f + i : i * 7);
}

static size_t size_now(void) { return size_at(g_frame); }
static bool write_state(void *d, size_t n)
{
	size_t i;
	g_clock += g_write_us;
	if (n < size_now()) return false;
	for (i = 0; i < size_now(); i++) ((uint8_t *)d)[i] = byte_at(g_frame, i);
	return true;
}
static bool read_state(const void *d, size_t n)
{
	const uint8_t *b = d;
	uint32_t f;
	size_t i;

	if (g_refuses) return false;
	memcpy(&f, b, 4);
	if (n != size_at(f)) g_whole = false;
	for (i = 0; i < n; i++) if (b[i] != byte_at(f, i)) { g_whole = false; break; }
	g_frame = f;
	return true;
}

static diatom_core g_core = {
	.serialize_size = size_now, .serialize = write_state, .unserialize = read_state,
};

static void play(int frames)
{
	while (frames--) {
		g_frame++;
		diatom_rewind_frames(&g_core, 1, false);
		if (g_thread_up) settle();      /* so that none is left out */
	}
}

static void fresh(void)
{
	g_frame = 0;
	g_grows = g_still = g_noisy = g_refuses = false;
	g_whole = true;
	g_write_us = 0;
	diatom_rewind_start(16667.0);
}

/* Back to the start; how many steps, and each two frames before the last. */
static int all_the_way(bool *even)
{
	uint32_t last = 0;
	int n = 0;

	*even = true;
	while (diatom_rewind_back(&g_core)) {
		if (n && last - g_frame != 2) *even = false;
		last = g_frame;
		g_frame++;                      /* the frame run for its picture */
		n++;
	}
	return n;
}

int main(void)
{
	bool even;
	int  n;

	fresh();
	expect(!diatom_rewind_available() && !diatom_rewind_back(&g_core), "nothing before the first state");
	play(601);
	expect(diatom_rewind_available(), "available once there is one");
	expect(diatom_rewind_back(&g_core) && g_frame == 600, "the first step is the newest state");
	expect(diatom_rewind_back(&g_core) && g_frame == 598, "the next is the one before");

	/* Played on from there, and back past the place it was left */
	play(101);
	expect(diatom_rewind_back(&g_core) && g_frame == 698, "played on after a rewind");
	n = all_the_way(&even);
	expect(n == 348 && even && g_whole, "back to the start, through the rewind");

	fresh(); g_still = true;
	play(400);
	n = all_the_way(&even);
	expect(n == 200 && g_whole, "a game standing still has steps too");

	fresh(); g_grows = true;
	play(2000);
	n = all_the_way(&even);
	/* A state past the room there is starts the history again, early on */
	expect(n > 800 && even && g_whole, "states that grow and shrink");

	/* Every byte changes: 40 KB a step, so the ring holds about 1600 */
	fresh(); g_noisy = true;
	play(12000);
	expect(g_count > 1500 && g_count < 1700, "a full ring drops the oldest");
	n = all_the_way(&even);
	expect(n > 1500 && even && g_whole, "and what it holds is whole");
	play(4000);
	n = all_the_way(&even);
	expect(n > 1500 && even && g_whole, "and again, filled after being emptied");

	fresh();
	play(100);
	diatom_rewind_clear();
	expect(!diatom_rewind_back(&g_core), "nothing once cleared");
	play(100);
	expect(diatom_rewind_back(&g_core), "and it starts again");

	fresh(); g_write_us = 3000;
	play(200);
	expect(diatom_rewind_available() && g_interval == 4, "a slower core is asked less often");
	fresh(); g_write_us = 12000;
	play(400);
	expect(!diatom_rewind_available(), "one much too slow has none");
	play(10);

	fresh();
	g_base = STATE_MAX + 1;
	play(10);
	expect(!diatom_rewind_available(), "nor has one with a large state");
	g_base = 40001;

	fresh();
	play(100);
	g_refuses = true;
	expect(!diatom_rewind_back(&g_core) && !diatom_rewind_available(), "a state refused ends it");

	fresh();
	play(100);
	diatom_rewind_stop();
	expect(!diatom_rewind_available(), "nothing after the game");

	if (g_failed) return 1;
	printf("ok: rewind goes back through every state it kept\n");
	return 0;
}
