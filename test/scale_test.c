/* Where a game goes on a television, which only a screen on HDMI would show
 * otherwise. scale.c alone: no SDL and no core. */
#include <stdio.h>

#include "diatom.h"

static int fails;

static void ck(const char *what, diatom_tv_shape shape, diatom_scale_mode mode,
               double aspect, int src_w, int src_h, int tv_w, int tv_h,
               diatom_rect want, diatom_rect want_clip)
{
	diatom_tv tv = { shape, mode == DIATOM_SCALE_STRETCH || mode == DIATOM_SCALE_ASPECT_FIT,
	                 mode == DIATOM_SCALE_STRETCH, aspect };
	diatom_rect clip, r = diatom_tv_rect(&tv,
		diatom_scale_rect(mode, src_w, src_h, aspect, 640, 480), 640, 480, tv_w, tv_h, &clip);
	bool ok = r.x == want.x && r.y == want.y && r.w == want.w && r.h == want.h &&
	          clip.x == want_clip.x && clip.y == want_clip.y &&
	          clip.w == want_clip.w && clip.h == want_clip.h;

	printf("  %s  %s: %dx%d+%d+%d in %dx%d+%d+%d\n", ok ? "ok  " : "FAIL", what,
	       r.w, r.h, r.x, r.y, clip.w, clip.h, clip.x, clip.y);
	if (!ok) fails++;
}

int main(void)
{
	const diatom_rect tv43 = { 240, 0, 1440, 1080 }, tv149 = { 120, 0, 1680, 1080 },
	                  tv169 = { 0, 0, 1920, 1080 }, gba = { 150, 0, 1620, 1080 },
	                  gb = { 360, 0, 1200, 1080 }, snes = { 301, 0, 1317, 1080 };
	const double A43 = 4.0 / 3.0;

	printf("a game on a 1080-line television:\n");
#define CK(what, shape, mode, a, w, h, want, clip) \
	ck(what, DIATOM_TV_##shape, DIATOM_SCALE_##mode, a, w, h, 1920, 1080, want, clip)
	CK("a 4:3 console", ORIGINAL, STRETCH, A43, 320, 240, tv43, tv43);
	CK("one whose core says 1.219 is 4:3 as well", ORIGINAL, STRETCH, 1.219, 256, 224, tv43, tv43);
	CK("but its core's shape with Aspect", ORIGINAL, ASPECT_FIT, 1.219, 256, 224, snes, snes);
	CK("a Game Boy Advance", ORIGINAL, STRETCH, 1.5, 240, 160, gba, gba);
	CK("a Game Boy", ORIGINAL, STRETCH, 10.0 / 9.0, 160, 144, gb, gb);
	CK("14:9", WIDE, STRETCH, A43, 320, 240, tv149, tv149);
	CK("16:9", FULL, STRETCH, A43, 320, 240, tv169, tv169);
	CK("16:9 with Aspect, a Game Boy", FULL, ASPECT_FIT, 10.0 / 9.0, 160, 144, tv169, tv169);
	CK("Integer keeps its bars", ORIGINAL, INTEGER, A43, 256, 224,
	   ((diatom_rect){ 384, 36, 1152, 1008 }), tv43);
	CK("and is widened by as much", FULL, INTEGER, A43, 256, 224,
	   ((diatom_rect){ 192, 36, 1536, 1008 }), tv169);
	CK("Overscale is cropped at 4:3", ORIGINAL, INTEGER_OVER, A43, 256, 224,
	   ((diatom_rect){ 96, -216, 1728, 1512 }), tv43);
	ck("a 4:3 screen has no room to widen", DIATOM_TV_FULL, DIATOM_SCALE_STRETCH, A43, 320, 240,
	   1024, 768, (diatom_rect){ 0, 0, 1024, 768 }, (diatom_rect){ 0, 0, 1024, 768 });
	if (fails) { printf("%d television check(s) FAILED\n", fails); return 1; }
	printf("ok: a game sits on a television as asked\n");
	return 0;
}
