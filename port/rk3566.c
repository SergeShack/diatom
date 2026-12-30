/* Anbernic RG353VS and RG ARC-D port.
 *
 * Both are an RK3566 with a Mali-G52 and the RK817 codec; the system is
 * plastron: mainline Linux, Mesa's Panfrost, SDL2 with ALSA, no udev, no fbdev.
 * This file started as the GKD Pixel 2's (pixel2.c), which says why each part
 * is as it is and what was measured there. What differs here:
 *
 *   - the panel: the RG353VS's is 640x480 as mounted, the RG ARC-D's 480x640
 *     and turned, the other way from the Pixel 2's. Told by the panel's own mode.
 *   - the buttons: MENU is the Function key, on an input device of its own
 *     (adc-keys), and the left stick works as the d-pad.
 *   - the backlight's scale.
 *   - an HDMI output (hdmi_out.h): with a screen plugged in, the game is there
 *     and the panel is dark.
 *
 * Presentation is OpenGL ES 3 on a GBM surface, page-flipped through KMS by a
 * thread of its own. present() copies the core's frame into a latest-wins
 * mailbox and returns; the thread uploads it as a texture, draws it scaled in
 * one quad, turned if the panel is, and flips at the panel's rate.
 *
 * The display is shared with the launcher by DRM master, held only between the
 * first present after a stop and the end of the next present_stop.
 *
 * SDL2 provides audio and the clock only. Buttons are read straight from the
 * kernel's input devices, found by what they report.
 *
 * This file does not include libretro.h and must never need to.
 */
#include <SDL.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <drm_fourcc.h>
#include <gbm.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "diatom_port.h"
#include "hdmi_out.h"
#include "hw_gl.h"
#include "ladder.h"
#include "port_clock.h"
#include "port_cpufreq.h"
#include "stick.h"

#define AUDIO_RATE 48000
/* Capacity in FRAMES, the Brick's figure: 4096 at 48 kHz is about 85 ms, with
 * rate control holding it near half. Measured here 2026-10-01 through the
 * desktop port and the system's dmix: 1,200 frames of Contra, nothing dropped,
 * the queue between 131 and 2912. */
#define AUDIO_BUFFER_FRAMES 4096
#define AUDIO_DEEP_FRAMES   8192    /* diatom_port_audio_deep */
#define AUDIO_FRAME_BYTES   (2 * (int)sizeof(int16_t))

/* 2 dB down for the RK817, the speaker and headphone jack. Sound near full
 * scale is clipped past Diatom on its way out: Metroid Zero Mission's intro
 * peaks at -1.8 dB and crackled on and off on the speaker, 20 clicks in 17 s
 * on a recording, none of them in what Diatom handed over, no underruns, the
 * Brick clean with the same game. Two volume steps lower still crackled, so
 * the clipping comes before the volume; 2 dB less going in did not crackle
 * (2026-10-30). Muse plays everything 2 dB down too (for its own overs, in
 * October), so a game and a song sound alike. Not HDMI, which has its
 * own path. */
#define RK817_HEADROOM 0.7943f
/* 5 dB down for a core that draws with GL, the Nintendo 64's: its games mix
 * their sound up to full scale and past it, cut flat there, and a peak cut flat
 * comes out higher than any of its samples once it is filtered, by 2.6 dB in
 * the one that crackled on the speaker with 2 dB down. */
#define RK817_HEADROOM_LOUD 0.5623f

/* ---------- the display ---------------------------------------------------- */

static int                 g_drm_fd = -1;
static struct gbm_device  *g_gbm;
static struct gbm_surface *g_gbm_surface;
static struct gbm_bo      *g_shown_bo;      /* on glass, released after the next flip */
static uint32_t            g_crtc_id, g_connector_id;
static int                 g_crtc_pipe;     /* index in the resources, for vblank waits */
static drmModeModeInfo     g_mode;
static bool                g_crtc_lit;      /* something already scans out on the CRTC */
static bool                g_have_master;
static struct hdmi_out     g_hdmi;          /* the thread's; up while it has the picture */
static bool                g_hdmi_failed;   /* this screen would not open: not again */
static bool                g_hdmi_ask;      /* the display was just taken: look now */

static EGLDisplay g_egl_display = EGL_NO_DISPLAY;
static EGLContext g_egl_context = EGL_NO_CONTEXT;
static EGLSurface g_egl_surface = EGL_NO_SURFACE;
static EGLConfig  g_egl_config;

/* The panel in its own terms, and the surface as the host sees it, always
 * landscape. g_turned says the two differ, as on the RG ARC-D. */
static int  g_panel_w, g_panel_h;
static int  g_surface_w, g_surface_h;
static bool g_turned;

/* Frames handed over by present(). Three, with the Brick's roles: front is
 * the last one drawn (kept for a capture), inflight is being drawn now,
 * pending is published and waiting. present() writes into whichever holds no
 * role and steals pending when all three are taken. Latest wins. */
#define MAILBOX_FRAMES HW_GL_FRAMES
typedef struct {
	bool          gl;       /* in texture g_gl.out[] of the same number, not in pixels */
	uint8_t      *pixels;
	size_t        cap;
	int           w, h;
	size_t        pitch;
	diatom_pixfmt fmt;
	diatom_rect   dst;
	diatom_filter filter;
	diatom_tv     tv;       /* and where it goes on HDMI */
} mailbox_frame;

static diatom_tv g_tv;      /* for the next frames; the host's thread's */

static mailbox_frame    g_frames[MAILBOX_FRAMES];
static pthread_t        g_thread;
static pthread_mutex_t  g_mx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t   g_cv = PTHREAD_COND_INITIALIZER;     /* work for the thread */
static pthread_cond_t   g_idle = PTHREAD_COND_INITIALIZER;   /* the thread went idle */
static int              g_front = -1, g_inflight = -1, g_pending = -1;
static bool             g_thread_running, g_thread_stop;
static bool             g_want_blank;       /* present_stop(BLANK) asked for black */
static bool             g_blanking;
static const char      *g_capture_path;     /* a capture asked for, and its answer */
static bool             g_capture_ok;
static bool             g_presented;        /* anything presented since the last stop */

/* Startup handshake: the EGL context belongs to the thread, so the thread
 * builds it and init waits to hear whether that worked. */
static int              g_thread_ready;     /* 0 waiting, 1 ok, -1 failed */

static bool g_present_debug;

/* The game's own GL, where it draws with one: the main thread's, sharing with
 * the thread's context. Its frames go through the same mailbox. */
static struct hw_gl     g_gl;

/* GL objects, all owned by the thread. */
static GLuint g_prog_plain, g_prog_sharp, g_prog_solid;
static GLuint g_frame_tex, g_overlay_tex;
static int    g_tex_w = -1, g_tex_h = -1;
static diatom_pixfmt g_tex_fmt;

/* ---------- the overlay and the level bar ----------------------------------- */

/* The overlay from diatom_port_overlay: a borrowed pointer, not a copy (see
 * diatom_port.h). The thread uploads it under g_mx, and the host's next call
 * takes g_mx first, so the buffer is never read after the host lets go of it. */
static const uint8_t *g_ov;
static int            g_ov_w, g_ov_h;
static uint64_t       g_ov_until;
static bool           g_ov_dirty;           /* a new image to upload */

static uint64_t g_osd_until;
static int      g_osd_level, g_osd_max, g_osd_kind;   /* kind 0 volume, 1 brightness */
static bool     g_lowbat, g_lowbat_blink;   /* the low-battery disc; under g_mx */

/* ---------- levels ---------------------------------------------------------- */

/* Output gain, by ioctl on /dev/snd/controlC0, with the kernel's struct
 * vendored the way the Brick port does it (see port/brick.c for why a raw
 * ioctl and not alsa-lib). The RK817's "Master Playback Volume" is 0-255, two
 * channels, and not inverted: 255 is 0 dB, 0 is -95 dB (the driver's own
 * scale, read with amixer 2026-10-01). It has no switch; speaker or headphones
 * is "Playback Mux", which the system's jackswitch daemon drives, not us. */
struct dm_ctl_elem_id {
	unsigned int numid; int iface; unsigned int device, subdevice;
	unsigned char name[44]; unsigned int index;
};
struct dm_aes_iec958 {
	unsigned char status[24], subcode[147], pad, dig_subframe[4];
};
struct dm_ctl_elem_value {
	struct dm_ctl_elem_id id;
	unsigned int indirect: 1;
	union {
		union { long value[128]; long *value_ptr; } integer;
		union { long long value[64]; long long *value_ptr; } integer64;
		union { unsigned int item[128]; unsigned int *item_ptr; } enumerated;
		union { unsigned char data[512]; unsigned char *data_ptr; } bytes;
		struct dm_aes_iec958 iec958;
	} value;
	unsigned char reserved[128];
};
#define DM_CTL_ELEM_READ   _IOWR('U', 0x12, struct dm_ctl_elem_value)
#define DM_CTL_ELEM_WRITE  _IOWR('U', 0x13, struct dm_ctl_elem_value)

#define GAIN_CTL     "Master Playback Volume"
#define GAIN_LEVELS  20         /* what the USER moves in: 20 steps of 5% */

/* The windows the twenty levels spread over, as ATTENUATION from the
 * register's top: 0 is 255, 0 dB.
 *
 * Set by ear on 2026-10-02 with a game playing, the way the Brick's were; the
 * steps taken are in TortOS's src/device/rk3566.c. Speaker: level 20 on raw
 * 255, level 1 on raw 172, about 31 dB. Headphones (Apple EarPods): level 20
 * on raw 244, level 1 on raw 76, about 63 dB. The windows below are the ones
 * that land levels 1 and 20 exactly there with the rounding both sides share.
 *
 * Level 0 is raw 0, -95 dB, as the cut: the control has no switch. Whether
 * that is silent by ear is also unmeasured.
 *
 * Attenuation, not raw, because that is how TortOS's launcher holds it (its
 * src/device/rk3566.c): its shared ladder arithmetic was written for the
 * Brick's inverted register, loud end low, and attenuation is that shape. The
 * same numbers and the same rounding on both sides, for the reason brick.c
 * gives: a level that crosses the socket has to mean the same thing on both.
 * Change one, change the other. */
#define GAIN_RAW_MAX    255
#define SPK_ATT_TOP     0
#define SPK_ATT_BOTTOM  87
#define HP_ATT_TOP      11
#define HP_ATT_BOTTOM   188

/* The HDMI sound's volume: "HDMI Playback Volume" on the codec's card, a
 * software volume that plastron's ALSA config puts in front of it (its
 * pcm.hdmi), as HDMI has none of its own. TortOS makes the control at startup
 * (its src/device/rk3566.c says why it can't be left to alsa-lib) and writes
 * it with every level; so does this, both controls each time, so a screen
 * plugged in mid-game needs nothing re-applied. 0-255, 0.375 dB a step, the
 * codec's step; 0 is silence. The window is the speaker's: the top is all of
 * it, for the screen's own volume to turn down. Change one, change the other. */
#define HDMI_CTL        "HDMI Playback Volume"
#define HDMI_RAW_MAX    255
#define HDMI_ATT_TOP    0
#define HDMI_ATT_BOTTOM 87

static bool g_muted;                /* the launcher's */
static int  g_mixer_fd = -1;
static int  g_level = -1;           /* the position last read or written; -1 none */

/* Backlight, /sys/class/backlight/backlight, 0-1666. The device tree gives no
 * table, so the kernel makes its own along the CIE 1931 curve (its "scale"
 * reads non-linear): equal steps look equal, and 833, the middle, is 18% of
 * the light. The rungs are therefore evenly spaced. The floor is 6.7% of full
 * on the PWM, the Pixel 2's floor, not yet checked by eye here. TortOS's
 * src/device/rk3566.c holds the same rungs; change one, change the other. */
#define BACKLIGHT "/sys/class/backlight/backlight/brightness"
#define BACKLIGHT_POWER "/sys/class/backlight/backlight/bl_power"
static const int bright_ladder[] = {
	516, 621, 725, 830, 934, 1039, 1143, 1248, 1352, 1457, 1561, 1666
};
#define BRIGHT_LEVELS ((int)(sizeof bright_ladder / sizeof bright_ladder[0]) - 1)

/* ---------- input ----------------------------------------------------------- */

#define BITS_PER_LONG   (8 * (int)sizeof(long))
#define NLONGS(max)     (((max) + BITS_PER_LONG) / BITS_PER_LONG)
#define BIT_IS_SET(a,b) (((a)[(b) / BITS_PER_LONG] >> ((b) % BITS_PER_LONG)) & 1UL)

static int      g_pad_fd = -1;      /* the gamepad: "gpio-keys-control" */
static int      g_home_fd = -1;     /* Function: "adc-keys-home" */
static int      g_stick_fd = -1;    /* the sticks: "adc-joystick" */
static int      g_keys_fd = -1;     /* the volume keys: "gpio-keys-vol" */
static int      g_jack_fd = -1;     /* the codec's jack switch */
static int      g_touch_fd = -1;    /* the RG ARC-D's touchscreen */
static uint32_t g_buttons;
static uint32_t g_stick;            /* the left stick, as d-pad buttons */
static bool     g_sticks_used[2];   /* the core reads a player's: not the d-pad too */
static bool     g_input_debug;
static bool     g_has_cz;           /* six face buttons: the RG ARC-D's */
static bool     g_genesis;          /* and the game is for a pad with the same six */
static bool     g_n64;              /* the game is a Nintendo 64 one */
static uint8_t  g_n64_c;            /* the C buttons held: N64_C_* */
static bool     g_n64_dpad;         /* its d-pad is the pad's own, not the stick */
static bool     g_n64_tap;          /* SELECT is down, and nothing else has been */
static int64_t  g_n64_tap_us;       /* since when */
#define N64_TAP_US 400000           /* held longer, it was not a tap */
enum { N64_C_UP = 1, N64_C_DOWN = 2, N64_C_LEFT = 4, N64_C_RIGHT = 8 };

/* Kernel code -> Diatom button.
 *
 * The A cap sends EAST and B SOUTH, on both devices: pressed and read on an RG
 * ARC-D 2026-12-15, whose device tree has the two the other way round. Its C
 * and Z are R1 and L1 over again, which is where the Saturn core has them. Function is BTN_BACK
 * in the device tree, and is MENU. */
static struct { int code; int btn; } keymap[] = {
	{ BTN_EAST,       DIATOM_BTN_A },     { BTN_SOUTH,      DIATOM_BTN_B },
	{ BTN_DPAD_UP,    DIATOM_BTN_UP },    { BTN_DPAD_DOWN,  DIATOM_BTN_DOWN },
	{ BTN_DPAD_LEFT,  DIATOM_BTN_LEFT },  { BTN_DPAD_RIGHT, DIATOM_BTN_RIGHT },
	{ BTN_NORTH,      DIATOM_BTN_X },     { BTN_WEST,       DIATOM_BTN_Y },
	{ BTN_TL,         DIATOM_BTN_L1 },    { BTN_TR,         DIATOM_BTN_R1 },
	{ BTN_TL2,        DIATOM_BTN_L2 },    { BTN_TR2,        DIATOM_BTN_R2 },
	{ BTN_SELECT,     DIATOM_BTN_SELECT },{ BTN_START,      DIATOM_BTN_START },
	{ BTN_THUMBL,     DIATOM_BTN_L3 },    { BTN_THUMBR,     DIATOM_BTN_R3 },
	{ BTN_C,          DIATOM_BTN_R1 },    { BTN_Z,          DIATOM_BTN_L1 },
	{ BTN_BACK,       DIATOM_BTN_MENU },
};

/* The device's own key as a button. In a Genesis game the RG ARC-D's six are
 * the Genesis pad's by their labels, which the core has on Y, B and A for A, B
 * and C, and on L, X and R for X, Y and Z. L1 and R1 stay X and Z. A gamepad
 * isn't read through this: its buttons go by position, as on the RG353VS. */
static int own_btn(size_t k)
{
	if (g_genesis && g_has_cz)
		switch (keymap[k].code) {
		case BTN_EAST:  return DIATOM_BTN_Y;     /* A */
		case BTN_C:     return DIATOM_BTN_A;
		case BTN_NORTH: return DIATOM_BTN_L1;    /* X */
		case BTN_WEST:  return DIATOM_BTN_X;     /* Y */
		case BTN_Z:     return DIATOM_BTN_R1;
		}
	/* A Nintendo 64 pad has A and B, which its core has on B and Y, four C
	 * buttons, which are the other four here (n64_c), and Z, on either of the
	 * triggers: the core's own use for R2 is for pads with too few buttons. */
	if (g_n64 && g_has_cz)
		switch (keymap[k].code) {
		case BTN_EAST:  return DIATOM_BTN_B;     /* A */
		case BTN_SOUTH: return DIATOM_BTN_Y;     /* B */
		case BTN_TR2:   return DIATOM_BTN_L2;
		case BTN_C: case BTN_NORTH: case BTN_WEST: case BTN_Z: return -1;
		}
	return keymap[k].btn;
}

/* The C button a key of the RG ARC-D is in a Nintendo 64 game, or 0: X, Y and Z
 * above are left, up and right, and C is down. */
static uint8_t n64_c(size_t k)
{
	if (!g_n64 || !g_has_cz) return 0;
	switch (keymap[k].code) {
	case BTN_NORTH: return N64_C_LEFT;           /* X */
	case BTN_WEST:  return N64_C_UP;             /* Y */
	case BTN_Z:     return N64_C_RIGHT;
	case BTN_C:     return N64_C_DOWN;
	}
	return 0;
}

/* A key of the device's own went down or up */
static void own_key(size_t k, bool down)
{
	int b = own_btn(k);
	uint8_t c = n64_c(k);

	if (b >= 0) g_buttons = down ? g_buttons | DIATOM_BIT(b) : g_buttons & ~DIATOM_BIT(b);
	g_n64_c = down ? g_n64_c | c : g_n64_c & (uint8_t)~c;
}

/* The device's own sticks, left then right. What their readings mean is
 * stick.h's, which TortOS has a copy of; how they were calibrated is TortOS's
 * to know, and it leaves that in STICK_FILE. The RG ARC-D has no stick, and
 * its touchscreen, which has an ABS_X too, is not one. */
static stick_cal g_cal[2];
static int       g_stick_raw[2];   /* the left one's ABS_X, ABS_Y */
static int       g_stick_way[2];   /* the d-pad it is: -1, 0, 1 */

static void stick_dpad(void)
{
	static const int neg[2] = { DIATOM_BTN_LEFT, DIATOM_BTN_UP };
	static const int pos[2] = { DIATOM_BTN_RIGHT, DIATOM_BTN_DOWN };
	float v[2];
	int i;

	stick_apply(&g_cal[0], g_stick_raw[0], g_stick_raw[1], v);
	g_stick = 0;
	for (i = 0; i < 2; i++) {
		g_stick_way[i] = stick_way(v[i], g_stick_way[i]);
		if (g_stick_way[i])
			g_stick |= DIATOM_BIT(g_stick_way[i] < 0 ? neg[i] : pos[i]);
	}
}

/* Where the left stick is now */
static void stick_resync(void)
{
	struct input_absinfo info;
	int i;

	if (g_stick_fd < 0) return;
	for (i = 0; i < 2; i++)
		if (ioctl(g_stick_fd, EVIOCGABS(i == 0 ? ABS_X : ABS_Y), &info) == 0)
			g_stick_raw[i] = info.value;
	g_stick_way[0] = g_stick_way[1] = 0;
	stick_dpad();
}

/* A device's stick as it comes, by the ranges the kernel gives */
static bool stick_as_it_comes(int fd, int cx, int cy, stick_cal *c)
{
	const int codes[2] = { cx, cy };
	struct input_absinfo info;
	int i;

	c->center = STICK_CENTER_DEF;
	c->edge = STICK_EDGE_DEF;
	for (i = 0; i < 2; i++) {
		if (ioctl(fd, EVIOCGABS(codes[i]), &info) < 0 ||
		    info.maximum == info.minimum) return false;
		c->a[i] = stick_axis_range(info.minimum, info.maximum);
	}
	return true;
}

/* The settings as TortOS has them now */
static void sticks_settings(void)
{
	if (g_stick_fd < 0) return;
	memset(g_cal, 0, sizeof g_cal);
	stick_as_it_comes(g_stick_fd, ABS_X, ABS_Y, &g_cal[0]);
	stick_as_it_comes(g_stick_fd, ABS_RX, ABS_RY, &g_cal[1]);
	stick_file_read(STICK_FILE, g_cal);
	stick_resync();
}

/* ---------- audio ----------------------------------------------------------- */

static SDL_AudioDeviceID g_audio;
static char              g_audio_dev[128];

static void port_logf(diatom_log_level lvl, const char *fmt, ...)
	__attribute__((format(printf, 2, 3)));

static void port_logf(diatom_log_level lvl, const char *fmt, ...)
{
	char msg[256];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(msg, sizeof msg, fmt, ap);
	va_end(ap);
	diatom_port_log(lvl, msg);
}

/* ==================== levels ================================================ */

/* The touchscreen, one finger of it: the kernel gives the first one on ABS_X and
 * ABS_Y as well, whichever of them is on the glass. */
static int  g_touch_raw[2];
static int  g_touch_min[2], g_touch_max[2];
static bool g_touch_down;

static void touch_resync(void)
{
	unsigned long keys[NLONGS(KEY_MAX)];
	struct input_absinfo info;
	int a;

	g_touch_down = false;
	if (g_touch_fd < 0) return;
	memset(keys, 0, sizeof keys);
	if (ioctl(g_touch_fd, EVIOCGKEY(sizeof keys), keys) == 0)
		g_touch_down = BIT_IS_SET(keys, BTN_TOUCH);
	for (a = 0; a < 2; a++) {
		if (ioctl(g_touch_fd, EVIOCGABS(a ? ABS_Y : ABS_X), &info) < 0) continue;
		g_touch_raw[a] = info.value;
		g_touch_min[a] = info.minimum;
		g_touch_max[a] = info.maximum;
	}
}

static void touch_open(int fd)
{
	g_touch_fd = fd;
	touch_resync();
	port_logf(DIATOM_LOG_INFO, "rk3566: touchscreen, x %d to %d, y %d to %d",
	          g_touch_min[0], g_touch_max[0], g_touch_min[1], g_touch_max[1]);
}

/* A raw place on an axis of `size` pixels */
static int touch_scale(int a, int size)
{
	int range = g_touch_max[a] - g_touch_min[a];
	int v = range > 0 ? (int)((long)(g_touch_raw[a] - g_touch_min[a]) * (size - 1) / range) : 0;

	return v < 0 ? 0 : v >= size ? size - 1 : v;
}

/* Every input device this port reads, found by what each reports, not by
 * number, in one pass that closes only what it passes over (pixel2.c says what
 * closing one costs). */
static void input_scan(void)
{
	unsigned long keys[NLONGS(KEY_MAX)], sw[NLONGS(SW_MAX)], abs_[NLONGS(ABS_MAX)];
	char path[32];
	int i, fd;

	for (i = 0; i < 32; i++) {
		bool kept = true;

		snprintf(path, sizeof path, "/dev/input/event%d", i);
		if ((fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC)) < 0) continue;
		memset(keys, 0, sizeof keys);
		memset(sw, 0, sizeof sw);
		memset(abs_, 0, sizeof abs_);
		ioctl(fd, EVIOCGBIT(EV_KEY, sizeof keys), keys);
		ioctl(fd, EVIOCGBIT(EV_SW, sizeof sw), sw);
		ioctl(fd, EVIOCGBIT(EV_ABS, sizeof abs_), abs_);
		if (g_pad_fd < 0 && BIT_IS_SET(keys, BTN_SOUTH)) {
			g_pad_fd = fd;
			g_has_cz = BIT_IS_SET(keys, BTN_C) && BIT_IS_SET(keys, BTN_Z);
		}
		else if (g_home_fd < 0 && BIT_IS_SET(keys, BTN_BACK))           g_home_fd = fd;
		else if (g_stick_fd < 0 && BIT_IS_SET(abs_, ABS_X) &&
		         !BIT_IS_SET(keys, BTN_TOUCH))                          g_stick_fd = fd;
		else if (g_touch_fd < 0 && BIT_IS_SET(abs_, ABS_X) &&
		         BIT_IS_SET(keys, BTN_TOUCH))                           touch_open(fd);
		else if (g_keys_fd < 0 && BIT_IS_SET(keys, KEY_VOLUMEUP))       g_keys_fd = fd;
		else if (g_jack_fd < 0 && BIT_IS_SET(sw, SW_HEADPHONE_INSERT))  g_jack_fd = fd;
		else kept = false;
		if (!kept) close(fd);
	}
}

/* Is there a plug in the headphone jack? SW_HEADPHONE_INSERT on the codec's
 * input device ("rk817_int Headphones"), found by input_scan. */
static void jack_open(void)
{
	if (g_jack_fd < 0) input_scan();
	if (g_jack_fd < 0)
		diatom_port_log(DIATOM_LOG_WARN, "rk3566: no headphone jack input; "
		                "volume uses the speaker window");
}

static int jack_present(void)
{
	unsigned long bits[NLONGS(SW_MAX)];

	if (g_jack_fd < 0) return 0;
	memset(bits, 0, sizeof bits);
	if (ioctl(g_jack_fd, EVIOCGSW(sizeof bits), bits) < 0) return 0;
	return BIT_IS_SET(bits, SW_HEADPHONE_INSERT) ? 1 : 0;
}

static int att_top(void) { return jack_present() ? HP_ATT_TOP    : SPK_ATT_TOP; }
static int att_bot(void) { return jack_present() ? HP_ATT_BOTTOM : SPK_ATT_BOTTOM; }

/* The window is attenuation from the register's top (port/ladder.h), and
 * position 0 is then replaced by the cut. */
static int level_to_raw(int lv)
{
	if (lv <= 0) return 0;
	return GAIN_RAW_MAX - ladder_window_raw(lv, GAIN_LEVELS, att_top(), att_bot());
}

static int raw_to_level(int raw)
{
	return ladder_window_pos(GAIN_RAW_MAX - raw, GAIN_LEVELS, att_top(), att_bot());
}

static int ctl_io(const char *name, long *val, int write)
{
	struct dm_ctl_elem_value v;

	if (g_mixer_fd < 0) return -1;
	memset(&v, 0, sizeof v);
	v.id.iface = 2;                                 /* SNDRV_CTL_ELEM_IFACE_MIXER */
	snprintf((char *)v.id.name, sizeof v.id.name, "%s", name);
	if (write) {
		/* Both channels: a stereo control written in one leaves the other
		 * where it was, which reads as a balance problem. */
		v.value.integer.value[0] = *val;
		v.value.integer.value[1] = *val;
		if (ioctl(g_mixer_fd, DM_CTL_ELEM_WRITE, &v) < 0) {
			port_logf(DIATOM_LOG_WARN, "rk3566: mixer rejected '%s' = %ld",
			          name, *val);
			return -1;
		}
		return 0;
	}
	if (ioctl(g_mixer_fd, DM_CTL_ELEM_READ, &v) < 0) return -1;
	*val = v.value.integer.value[0];
	return 0;
}

static int gain_io(long *val, int write) { return ctl_io(GAIN_CTL, val, write); }

static int g_jack_was = -1;         /* jack state at the last write; -1 = never */

static void gain_apply(void)
{
	bool cut = g_level <= 0 || g_muted;
	long v   = cut ? 0 : level_to_raw(g_level);
	long hdmi = cut ? 0 : HDMI_RAW_MAX - ladder_window_raw(g_level, GAIN_LEVELS,
	                                                       HDMI_ATT_TOP, HDMI_ATT_BOTTOM);

	g_jack_was = jack_present();
	gain_io(&v, 1);
	ctl_io(HDMI_CTL, &hdmi, 1);
}

/* Re-apply when the plug goes in or out, as on the Brick: whoever pumps input
 * owns the level, and the windows differ by jack. */
static void gain_jack_poll(void)
{
	if (jack_present() == g_jack_was || g_level < 0) return;
	gain_apply();
}

static void osd_show(int kind, int level, int max)
{
	pthread_mutex_lock(&g_mx);
	g_osd_kind  = kind;
	g_osd_level = level;
	g_osd_max   = max;
	g_osd_until = diatom_port_now_us() + 1500000ull;
	pthread_mutex_unlock(&g_mx);
}

static int backlight_read(void)
{
	char buf[16];
	ssize_t n;
	int fd = open(BACKLIGHT, O_RDONLY | O_CLOEXEC);

	if (fd < 0) return -1;
	n = read(fd, buf, sizeof buf - 1);
	close(fd);
	if (n <= 0) return -1;
	buf[n] = '\0';
	return atoi(buf);
}

static void backlight_write(int raw)
{
	char buf[16];
	int fd = open(BACKLIGHT, O_WRONLY | O_CLOEXEC);
	int n = snprintf(buf, sizeof buf, "%d\n", raw);

	if (fd < 0) return;
	if (write(fd, buf, (size_t)n) != n)
		diatom_port_log(DIATOM_LOG_WARN, "rk3566: backlight write failed");
	close(fd);
}

/* The panel's light, off while the picture is on HDMI, by the backlight's own
 * switch: the level stays as it was. TortOS does the same with the same file. */
static void panel_light(bool on)
{
	int fd = open(BACKLIGHT_POWER, O_WRONLY | O_CLOEXEC);

	if (fd < 0) return;
	if (write(fd, on ? "0\n" : "4\n", 2) != 2)
		diatom_port_log(DIATOM_LOG_WARN, "rk3566: backlight switch failed");
	close(fd);
}

/* ==================== GL ==================================================== */

static const char *VERTEX_SHADER =
	"#version 300 es\n"
	"in vec2 a_pos;\n"
	"in vec2 a_src;\n"
	"out vec2 v_src;\n"
	"void main() { v_src = a_src; gl_Position = vec4(a_pos, 0.0, 1.0); }\n";

/* The panel's color matrix, applied in linear light: decoded from the
 * screen's gamma, mixed, encoded again. See matrix_load. */
#define PANEL_COLOR \
	"uniform mat3 u_matrix;\n" \
	"uniform bool u_panel;\n" \
	"vec4 panel(vec4 c) {\n" \
	"	if (!u_panel) return c;\n" \
	"	vec3 lin = pow(c.rgb, vec3(2.2));\n" \
	"	return vec4(pow(clamp(u_matrix * lin, 0.0, 1.0), vec3(1.0 / 2.2)), c.a);\n" \
	"}\n"

/* Nearest: the sampler's own, which picks the source pixel under the
 * destination pixel's centre - floor((i + 0.5) / scale), the same pixel
 * brick.c's map picks. */
static const char *PLAIN_SHADER =
	"#version 300 es\n"
	"precision highp float;\n"
	"uniform sampler2D u_tex;\n"
	"uniform vec2 u_size;\n"
	PANEL_COLOR
	"in vec2 v_src;\n"
	"out vec4 o_color;\n"
	"void main() { o_color = panel(texture(u_tex, v_src / u_size)); }\n";

/* Sharp-bilinear, brick.c's build_map in a shader: the bilinear weight,
 * steepened by the scale so the blend spans one destination pixel. Interior
 * pixels sample a texel centre exactly; only the pixel straddling a source
 * boundary mixes. At an integer factor every weight is 0 or 1, so it equals
 * nearest. The edges need no clamp of their own: CLAMP_TO_EDGE blends the
 * border texel with itself, which is brick.c's clamp. UNVERIFIED against
 * brick.c's output until a capture comparison. */
static const char *SHARP_SHADER =
	"#version 300 es\n"
	"precision highp float;\n"
	"uniform sampler2D u_tex;\n"
	"uniform vec2 u_size;\n"
	"uniform vec2 u_scale;\n"
	PANEL_COLOR
	"in vec2 v_src;\n"
	"out vec4 o_color;\n"
	"void main() {\n"
	"	vec2 c = v_src - 0.5;\n"
	"	vec2 p = floor(c);\n"
	"	vec2 f = clamp((c - p - 0.5) * u_scale + 0.5, 0.0, 1.0);\n"
	"	o_color = panel(texture(u_tex, (p + 0.5 + f) / u_size));\n"
	"}\n";

static const char *SOLID_SHADER =
	"#version 300 es\n"
	"precision mediump float;\n"
	"uniform vec4 u_color;\n"
	"out vec4 o_color;\n"
	"void main() { o_color = u_color; }\n";

static GLuint compile(GLenum type, const char *src)
{
	GLuint s = glCreateShader(type);
	GLint ok = 0;

	glShaderSource(s, 1, &src, NULL);
	glCompileShader(s);
	glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
	if (!ok) {
		char log[512];
		glGetShaderInfoLog(s, sizeof log, NULL, log);
		port_logf(DIATOM_LOG_ERROR, "rk3566: shader: %s", log);
		glDeleteShader(s);
		return 0;
	}
	return s;
}

static GLuint link_program(const char *fragment)
{
	GLuint vs = compile(GL_VERTEX_SHADER, VERTEX_SHADER);
	GLuint fs = compile(GL_FRAGMENT_SHADER, fragment);
	GLuint p;
	GLint ok = 0;

	if (!vs || !fs) return 0;
	p = glCreateProgram();
	glAttachShader(p, vs);
	glAttachShader(p, fs);
	glBindAttribLocation(p, 0, "a_pos");
	glBindAttribLocation(p, 1, "a_src");
	glLinkProgram(p);
	glDeleteShader(vs);
	glDeleteShader(fs);
	glGetProgramiv(p, GL_LINK_STATUS, &ok);
	if (!ok) {
		diatom_port_log(DIATOM_LOG_ERROR, "rk3566: program did not link");
		glDeleteProgram(p);
		return 0;
	}
	return p;
}

/* A rect in SURFACE coordinates (landscape, y down) to clip space on the
 * target being drawn. On a turned panel, the RG ARC-D's, the picture turns 90
 * degrees clockwise: landscape (x, y) lands on portrait (H - y, x). The Pixel
 * 2's turns the other way, though both panels report the same rotation. For a
 * capture the target is the surface itself and nothing turns. */
static void to_clip(float x, float y, bool turned, float *out)
{
	if (turned) {
		float px = (float)g_surface_h - y, py = x;
		out[0] = px / (float)g_panel_w * 2.0f - 1.0f;
		out[1] = 1.0f - py / (float)g_panel_h * 2.0f;
	} else {
		out[0] = x / (float)g_surface_w * 2.0f - 1.0f;
		out[1] = 1.0f - y / (float)g_surface_h * 2.0f;
	}
}

/* One textured or solid quad. `src` is in texels, matching the rect's corners:
 * top-left, top-right, bottom-left, bottom-right. */
static void draw_quad(float x, float y, float w, float h,
                      float sw, float sh, bool turned)
{
	float pos[8], src[8] = { 0, 0, sw, 0, 0, sh, sw, sh };

	to_clip(x,     y,     turned, &pos[0]);
	to_clip(x + w, y,     turned, &pos[2]);
	to_clip(x,     y + h, turned, &pos[4]);
	to_clip(x + w, y + h, turned, &pos[6]);
	glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, pos);
	glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 0, src);
	glEnableVertexAttribArray(0);
	glEnableVertexAttribArray(1);
	glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

static void solid(float x, float y, float w, float h,
                  float r, float g, float b, float a, bool turned)
{
	glUseProgram(g_prog_solid);
	glUniform4f(glGetUniformLocation(g_prog_solid, "u_color"), r, g, b, a);
	draw_quad(x, y, w, h, 0, 0, turned);
}

/* Upload a mailbox frame into the frame texture. RGB565 goes up as is;
 * XRGB8888 goes up as bytes and the texture's swizzle puts B and R back and
 * pins alpha, so no shader needs to know which format it is drawing. */
static void upload_frame(const mailbox_frame *f)
{
	size_t bpp = (f->fmt == DIATOM_PIX_RGB565) ? 2 : 4;
	bool realloc_tex = f->w != g_tex_w || f->h != g_tex_h || f->fmt != g_tex_fmt;

	glBindTexture(GL_TEXTURE_2D, g_frame_tex);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
	glPixelStorei(GL_UNPACK_ROW_LENGTH, (GLint)(f->pitch / bpp));
	if (f->fmt == DIATOM_PIX_RGB565) {
		if (realloc_tex)
			glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB565, f->w, f->h, 0,
			             GL_RGB, GL_UNSIGNED_SHORT_5_6_5, f->pixels);
		else
			glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, f->w, f->h,
			                GL_RGB, GL_UNSIGNED_SHORT_5_6_5, f->pixels);
	} else {
		if (realloc_tex) {
			glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, f->w, f->h, 0,
			             GL_RGBA, GL_UNSIGNED_BYTE, f->pixels);
		} else {
			glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, f->w, f->h,
			                GL_RGBA, GL_UNSIGNED_BYTE, f->pixels);
		}
	}
	if (realloc_tex) {
		bool xrgb = f->fmt == DIATOM_PIX_XRGB8888;
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_R, xrgb ? GL_BLUE : GL_RED);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_B, xrgb ? GL_RED : GL_BLUE);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_A, GL_ONE);
		g_tex_w = f->w;
		g_tex_h = f->h;
		g_tex_fmt = f->fmt;
	}
	glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
}

/* The level bar, the Brick's design so it reads the same on both devices and
 * on the shelf: a scrim across the top of the surface with a 6 px bar in it,
 * in the launcher's two colors. Blended, so "halve what is there" is black at
 * half alpha. */
static void draw_level_bar(int kind, int level, int max, bool turned)
{
	const float pad = 3, bar = 6, W = (float)g_surface_w;
	float fill = (level < 0 || max <= 0) ? 0 : W * (float)level / (float)max;

	solid(0, 0, W, pad, 0, 0, 0, 0.5f, turned);
	solid(0, pad + bar, W, pad, 0, 0, 0, 0.5f, turned);
	if (fill > 0) {
		if (kind) solid(0, pad, fill, bar, 255 / 255.f, 206 / 255.f, 128 / 255.f, 1, turned);
		else      solid(0, pad, fill, bar,  61 / 255.f, 214 / 255.f, 255 / 255.f, 1, turned);
	}
	if (fill < W)
		solid(fill, pad, W - fill, bar, 60 / 255.f, 62 / 255.f, 72 / 255.f, 1, turned);
}

/* The low-battery disc: the launcher's, in its place and color, as horizontal
 * spans so it matches TortOS's draw_low_battery_dot to the pixel: radius 9,
 * centered 34 px from the top and right edges of the surface. */
static void draw_low_battery(bool turned)
{
	const int r = 9, cx = g_surface_w - 34, cy = 34;
	int dy;

	for (dy = -r; dy <= r; dy++) {
		const int v = r * r - dy * dy;
		int dx = 0;

		/* sqrt(v) rounded, as the launcher's span is: the largest dx with
		 * (2dx - 1)^2 <= 4v. */
		while ((2 * (dx + 1) - 1) * (2 * (dx + 1) - 1) <= 4 * v) dx++;
		solid((float)(cx - dx), (float)(cy + dy), (float)(2 * dx + 1), 1,
		      224 / 255.f, 72 / 255.f, 72 / 255.f, 1, turned);
	}
}

/* The panel's color matrix, from /etc/panel-color where the system has one:
 * nine numbers, row by row, lines starting with # skipped. Neither device has
 * one so far; no file, no matrix, and the shaders skip the math. */
#define MATRIX_PATH "/etc/panel-color"
static float g_matrix[9];
static bool  g_matrix_on;

static void matrix_load(void)
{
	FILE *f = fopen(MATRIX_PATH, "r");
	char line[256];
	float m[9];
	int n = 0;

	if (!f) return;
	while (n < 9 && fgets(line, sizeof line, f)) {
		char *p = line, *end;

		if (line[0] == '#') continue;
		while (n < 9) {
			float v = strtof(p, &end);
			if (end == p) break;
			m[n++] = v;
			p = end;
		}
	}
	fclose(f);
	if (n != 9) {
		port_logf(DIATOM_LOG_WARN, "rk3566: %s has %d numbers, not 9; no matrix", MATRIX_PATH, n);
		return;
	}
	memcpy(g_matrix, m, sizeof g_matrix);
	g_matrix_on = true;
	port_logf(DIATOM_LOG_INFO, "rk3566: color matrix from %s", MATRIX_PATH);
}

/* The texture frame `i` is in, uploaded if it came as pixels. One the game drew
 * is there already; the GPU is told to finish it first. */
static GLuint frame_texture(int i)
{
	if (g_frames[i].gl) {
		glWaitSync(g_gl.fence[i], 0, GL_TIMEOUT_IGNORED);
		return g_gl.out[i];
	}
	upload_frame(&g_frames[i]);
	return g_frame_tex;
}

/* How large that texture is: a game's own holds its largest frame */
static float frame_w(int i) { return (float)(g_frames[i].gl ? g_gl.w : g_frames[i].w); }
static float frame_h(int i) { return (float)(g_frames[i].gl ? g_gl.h : g_frames[i].h); }

/* Draw one frame and whatever is over it, onto the current target: the HDMI
 * screen where `tv` says so. There the game has a place of its own, and what is
 * over it keeps the middle of the screen, in the panel's shape. */
static void draw_scene(const mailbox_frame *f, GLuint tex, float tex_w, float tex_h, bool overlay_live, bool osd_live,
                       int osd_kind, int osd_level, int osd_max, bool lowbat,
                       bool turned, const struct hdmi_out *tv)
{
	diatom_rect at = f->dst, clip;
	/* On HDMI no scale is a whole one: nearest would make some pixels wider
	 * than others, so it is always sharp. */
	bool   sharp = f->filter == DIATOM_FILTER_SHARP || tv;
	GLuint prog = sharp ? g_prog_sharp : g_prog_plain;
	GLint  filter = sharp ? GL_LINEAR : GL_NEAREST;

	if (tv)
		at = diatom_tv_rect(&f->tv, f->dst, g_surface_w, g_surface_h,
		                    tv->mode.hdisplay, tv->mode.vdisplay, &clip);

	glClearColor(0, 0, 0, 1);
	glClear(GL_COLOR_BUFFER_BIT);

	glBindTexture(GL_TEXTURE_2D, tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
	glUseProgram(prog);
	glUniform1i(glGetUniformLocation(prog, "u_tex"), 0);
	glUniform2f(glGetUniformLocation(prog, "u_size"), tex_w, tex_h);
	glUniformMatrix3fv(glGetUniformLocation(prog, "u_matrix"), 1, GL_TRUE, g_matrix);
	glUniform1i(glGetUniformLocation(prog, "u_panel"), g_matrix_on);
	if (prog == g_prog_sharp)
		glUniform2f(glGetUniformLocation(prog, "u_scale"),
		            (float)at.w / (float)f->w, (float)at.h / (float)f->h);
	if (tv) {
		/* The whole viewport is the game's; GL counts lines from below */
		glEnable(GL_SCISSOR_TEST);
		glScissor(clip.x, tv->mode.vdisplay - clip.y - clip.h, clip.w, clip.h);
		glViewport(at.x, tv->mode.vdisplay - at.y - at.h, at.w, at.h);
		draw_quad(0, 0, (float)g_surface_w, (float)g_surface_h,
		          (float)f->w, (float)f->h, false);
		glDisable(GL_SCISSOR_TEST);
		glViewport(tv->x, tv->y, tv->w, tv->h);
	} else {
		/* dst may reach past the surface (fill, overscale): GL clips it. */
		draw_quad((float)at.x, (float)at.y, (float)at.w, (float)at.h,
		          (float)f->w, (float)f->h, turned);
	}

	/* Alpha in the target stays 1 whatever is blended over it: the scanout
	 * format carries alpha, and this display controller is not trusted to
	 * ignore it (the Brick's composited per pixel - see brick.c, g_opaque). */
	glEnable(GL_BLEND);
	glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ZERO, GL_ONE);
	if (overlay_live) {
		float x0 = (float)((g_surface_w - g_ov_w) / 2);
		float y0 = (float)(g_surface_h - g_ov_h - g_surface_h / 24);

		glBindTexture(GL_TEXTURE_2D, g_overlay_tex);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER,
		                tv ? GL_LINEAR : GL_NEAREST);
		glUseProgram(g_prog_plain);
		glUniform1i(glGetUniformLocation(g_prog_plain, "u_tex"), 0);
		glUniform2f(glGetUniformLocation(g_prog_plain, "u_size"),
		            (float)g_ov_w, (float)g_ov_h);
		glUniformMatrix3fv(glGetUniformLocation(g_prog_plain, "u_matrix"), 1, GL_TRUE,
		                   g_matrix);
		glUniform1i(glGetUniformLocation(g_prog_plain, "u_panel"), g_matrix_on);
		draw_quad(x0, y0, (float)g_ov_w, (float)g_ov_h,
		          (float)g_ov_w, (float)g_ov_h, turned);
	}
	if (osd_live)
		draw_level_bar(osd_kind, osd_level, osd_max, turned);
	if (lowbat)
		draw_low_battery(turned);
	glDisable(GL_BLEND);
}

/* ==================== KMS =================================================== */

static void bo_destroyed(struct gbm_bo *bo, void *data)
{
	uint32_t fb = (uint32_t)(uintptr_t)data;

	if (fb) drmModeRmFB(gbm_device_get_fd(gbm_bo_get_device(bo)), fb);
}

/* The framebuffer for a GBM buffer, made once and kept with it. ARGB8888,
 * because a page flip cannot change format and the launcher's SDL scans out
 * ARGB8888 (measured as EINVAL otherwise). */
static uint32_t bo_fb(struct gbm_bo *bo)
{
	uint32_t fb = (uint32_t)(uintptr_t)gbm_bo_get_user_data(bo);
	uint32_t handles[4] = { gbm_bo_get_handle(bo).u32 };
	uint32_t pitches[4] = { gbm_bo_get_stride(bo) };
	uint32_t offsets[4] = { 0 };

	if (fb) return fb;
	if (drmModeAddFB2(g_drm_fd, gbm_bo_get_width(bo), gbm_bo_get_height(bo),
	                  DRM_FORMAT_ARGB8888, handles, pitches, offsets, &fb, 0)) {
		port_logf(DIATOM_LOG_ERROR, "rk3566: AddFB2: %s", strerror(errno));
		return 0;
	}
	gbm_bo_set_user_data(bo, (void *)(uintptr_t)fb, bo_destroyed);
	return fb;
}

/* Take the display, if it is not ours already, and find out whether anything
 * is scanning out. With the launcher or the boot splash in front, the CRTC is
 * lit and a flip is all it takes; standalone, nothing is, and the first frame
 * sets the mode. */
static bool take_display(void)
{
	drmModeCrtc *crtc;

	if (g_have_master) return true;
	if (drmSetMaster(g_drm_fd) != 0) {
		port_logf(DIATOM_LOG_ERROR, "rk3566: cannot take the display: %s",
		          strerror(errno));
		return false;
	}
	g_have_master = true;
	g_hdmi.lit = false;     /* the launcher's frame is there, if any */
	g_hdmi_ask = true;
	crtc = drmModeGetCrtc(g_drm_fd, g_crtc_id);
	g_crtc_lit = crtc && crtc->mode_valid && crtc->buffer_id;
	drmModeFreeCrtc(crtc);
	return true;
}

static void give_display(void)
{
	if (!g_have_master) return;
	if (drmDropMaster(g_drm_fd) != 0)
		port_logf(DIATOM_LOG_WARN, "rk3566: drop master: %s", strerror(errno));
	g_have_master = false;
}

static void flip_done(int fd, unsigned seq, unsigned sec, unsigned usec, void *data)
{
	*(bool *)data = true;
}

static void wait_vblank(void)
{
	drmVBlank vbl;

	memset(&vbl, 0, sizeof vbl);
	vbl.request.type = DRM_VBLANK_RELATIVE;
	if (g_crtc_pipe == 1)
		vbl.request.type |= DRM_VBLANK_SECONDARY;
	else if (g_crtc_pipe > 1)
		vbl.request.type |= (g_crtc_pipe << DRM_VBLANK_HIGH_CRTC_SHIFT) &
		                    DRM_VBLANK_HIGH_CRTC_MASK;
	vbl.request.sequence = 1;
	drmWaitVBlank(g_drm_fd, &vbl);
}

/* Put what was just swapped on glass, and wait until it is. */
static void show_frame(void)
{
	struct gbm_bo *bo = gbm_surface_lock_front_buffer(g_gbm_surface);
	uint32_t fb;
	bool done = false;
	int tries = 0, ret, flip_err;

	if (!bo) {
		diatom_port_log(DIATOM_LOG_ERROR, "rk3566: no front buffer after swap");
		return;
	}
	if (!(fb = bo_fb(bo)) || !take_display()) {
		gbm_surface_release_buffer(g_gbm_surface, bo);
		return;
	}

	if (!g_crtc_lit) {
		/* Standalone: nothing was lit, so this frame sets the mode. */
		if (drmModeSetCrtc(g_drm_fd, g_crtc_id, fb, 0, 0, &g_connector_id, 1,
		                   &g_mode) != 0) {
			port_logf(DIATOM_LOG_ERROR, "rk3566: set mode: %s", strerror(errno));
			gbm_surface_release_buffer(g_gbm_surface, bo);
			return;
		}
		g_crtc_lit = true;
		done = true;
	} else {
		/* The previous owner's last frame may still be queued, and the
		 * flip comes back busy until it lands: measured every time, one
		 * refresh. Wait a refresh and retry, a few times at most. */
		while ((ret = drmModePageFlip(g_drm_fd, g_crtc_id, fb,
		                              DRM_MODE_PAGE_FLIP_EVENT, &done)) != 0 &&
		       errno == EBUSY && tries++ < 5)
			wait_vblank();
		/* What is lit is in another format, and a flip cannot change it:
		 * the boot splash's frame is XRGB8888, and a game resumed at boot
		 * comes before the launcher has put up anything of its own. Every
		 * flip came back EINVAL until the launcher drew its resume menu,
		 * 8 to 11 frames, seen 2026-10-27 on the Pixel 2 and in a player's
		 * logs. A mode-set can change it, as the standalone path's does,
		 * and after it the frames flip as usual. */
		flip_err = errno;
		if (ret != 0 && flip_err == EINVAL &&
		    drmModeSetCrtc(g_drm_fd, g_crtc_id, fb, 0, 0, &g_connector_id, 1,
		                   &g_mode) == 0) {
			port_logf(DIATOM_LOG_INFO, "rk3566: what was lit would not take "
			          "a flip; set the mode with this frame instead");
			ret = 0;
			done = true;
		}
		if (ret != 0) {
			port_logf(DIATOM_LOG_WARN, "rk3566: page flip: %s", strerror(flip_err));
			gbm_surface_release_buffer(g_gbm_surface, bo);
			return;
		}
	}

	while (!done) {
		struct pollfd p = { .fd = g_drm_fd, .events = POLLIN };
		drmEventContext ev = { .version = 2, .page_flip_handler = flip_done };

		/* Bounded, so a flip that never completes costs a frame and a log
		 * line rather than the thread. */
		if (poll(&p, 1, 100) <= 0) {
			diatom_port_log(DIATOM_LOG_WARN, "rk3566: flip did not complete");
			break;
		}
		drmHandleEvent(g_drm_fd, &ev);
	}

	if (g_shown_bo) gbm_surface_release_buffer(g_gbm_surface, g_shown_bo);
	g_shown_bo = bo;
}

/* ==================== HDMI ================================================== */

/* Where the picture goes, looked at before each frame: to HDMI while a screen
 * is plugged in, with the panel dark, and back to the panel when it goes. The
 * launcher does the same between games. */
static void hdmi_follow(void)
{
	bool ask = g_hdmi_ask, plugged;
	const char *why;

	if (!g_have_master) return;
	g_hdmi_ask = false;
	plugged = hdmi_plugged(ask);
	if (g_hdmi.up && (!plugged || (ask && !hdmi_out_same(&g_hdmi)))) {
		eglMakeCurrent(g_egl_display, g_egl_surface, g_egl_surface, g_egl_context);
		/* Whoever lit it: with no picture coming, it goes off */
		g_hdmi.lit = true;
		hdmi_out_close(&g_hdmi);
		if (!plugged) diatom_port_log(DIATOM_LOG_INFO, "rk3566: HDMI unplugged; the panel again");
		ask = true;
	}
	if (!plugged) {
		g_hdmi_failed = false;
	} else if (!g_hdmi.up && !g_hdmi_failed) {
		if (hdmi_out_open(&g_hdmi, g_drm_fd, g_gbm, g_egl_display, g_egl_config,
		                  g_surface_w, g_surface_h, &why)) {
			port_logf(DIATOM_LOG_INFO, "rk3566: HDMI %dx%d at %u Hz, picture %dx%d",
			          g_hdmi.mode.hdisplay, g_hdmi.mode.vdisplay,
			          g_hdmi.mode.vrefresh, g_hdmi.w, g_hdmi.h);
		} else {
			port_logf(DIATOM_LOG_WARN, "rk3566: HDMI plugged in, not used: %s", why);
			g_hdmi_failed = true;
		}
		ask = true;
	}
	if (ask) panel_light(!g_hdmi.up);
}

/* The target of the next frame, made current */
static void target_begin(void)
{
	EGLSurface to;

	take_display();
	hdmi_follow();
	to = g_hdmi.up ? g_hdmi.egl : g_egl_surface;
	if (eglGetCurrentSurface(EGL_DRAW) != to)
		eglMakeCurrent(g_egl_display, to, to, g_egl_context);
	if (g_hdmi.up) glViewport(g_hdmi.x, g_hdmi.y, g_hdmi.w, g_hdmi.h);
	else           glViewport(0, 0, g_panel_w, g_panel_h);
}

/* And that frame, drawn and swapped, on it */
static void target_show(void)
{
	static bool said;

	if (!g_hdmi.up) { show_frame(); return; }
	if (g_have_master && !hdmi_out_show(&g_hdmi) && !said) {
		said = true;
		port_logf(DIATOM_LOG_WARN, "rk3566: HDMI: %s", strerror(errno));
	}
}

/* ==================== the presenting thread ================================= */

static bool gl_start(void)
{
	static const EGLint config_attribs[] = {
		EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
		EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
		EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
		EGL_NONE
	};
	static const EGLint context_attribs[] = {
		EGL_CONTEXT_MAJOR_VERSION, 3, EGL_NONE
	};
	PFNEGLGETPLATFORMDISPLAYEXTPROC get_platform_display =
		(PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
	EGLConfig configs[64], config = NULL;
	EGLint n = 0, i;

	g_egl_display = get_platform_display
		? get_platform_display(EGL_PLATFORM_GBM_KHR, g_gbm, NULL)
		: eglGetDisplay((EGLNativeDisplayType)g_gbm);
	if (g_egl_display == EGL_NO_DISPLAY || !eglInitialize(g_egl_display, NULL, NULL)) {
		diatom_port_log(DIATOM_LOG_ERROR, "rk3566: no EGL display");
		return false;
	}
	eglBindAPI(EGL_OPENGL_ES_API);

	/* The config whose native format is the scanout format exactly. */
	eglChooseConfig(g_egl_display, config_attribs, configs, 64, &n);
	for (i = 0; i < n; i++) {
		EGLint visual = 0;
		eglGetConfigAttrib(g_egl_display, configs[i], EGL_NATIVE_VISUAL_ID, &visual);
		if (visual == GBM_FORMAT_ARGB8888) { config = configs[i]; break; }
	}
	if (!config) {
		diatom_port_log(DIATOM_LOG_ERROR, "rk3566: no ARGB8888 EGL config");
		return false;
	}

	g_gbm_surface = gbm_surface_create(g_gbm, (uint32_t)g_panel_w, (uint32_t)g_panel_h,
	                                   GBM_FORMAT_ARGB8888,
	                                   GBM_BO_USE_SCANOUT | GBM_BO_USE_RENDERING);
	if (!g_gbm_surface) {
		diatom_port_log(DIATOM_LOG_ERROR, "rk3566: no GBM surface");
		return false;
	}
	g_egl_config = config;
	g_egl_context = eglCreateContext(g_egl_display, config, EGL_NO_CONTEXT, context_attribs);
	g_egl_surface = eglCreateWindowSurface(g_egl_display, config,
	                                       (EGLNativeWindowType)g_gbm_surface, NULL);
	if (g_egl_context == EGL_NO_CONTEXT || g_egl_surface == EGL_NO_SURFACE ||
	    !eglMakeCurrent(g_egl_display, g_egl_surface, g_egl_surface, g_egl_context)) {
		diatom_port_log(DIATOM_LOG_ERROR, "rk3566: no GLES 3 context");
		return false;
	}

	g_prog_plain = link_program(PLAIN_SHADER);
	g_prog_sharp = link_program(SHARP_SHADER);
	g_prog_solid = link_program(SOLID_SHADER);
	if (!g_prog_plain || !g_prog_sharp || !g_prog_solid) return false;
	matrix_load();

	glGenTextures(1, &g_frame_tex);
	glGenTextures(1, &g_overlay_tex);
	glBindTexture(GL_TEXTURE_2D, g_frame_tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	/* The overlay is BGRA straight alpha, uploaded as bytes: swizzled back. */
	glBindTexture(GL_TEXTURE_2D, g_overlay_tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_R, GL_BLUE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_B, GL_RED);
	glViewport(0, 0, g_panel_w, g_panel_h);
	return true;
}

static void gl_stop(void)
{
	if (g_egl_display == EGL_NO_DISPLAY) return;
	eglMakeCurrent(g_egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	if (g_hdmi.up) hdmi_out_close(&g_hdmi);
	if (g_egl_surface != EGL_NO_SURFACE) eglDestroySurface(g_egl_display, g_egl_surface);
	if (g_egl_context != EGL_NO_CONTEXT) eglDestroyContext(g_egl_display, g_egl_context);
	eglTerminate(g_egl_display);
	g_egl_display = EGL_NO_DISPLAY;
}

/* A capture: the front frame drawn again, unturned, into an offscreen target
 * the size of the surface, and read back. What the host asked for is the
 * picture as the player sees it, which is landscape. */
static bool capture_front(int front, const char *path)
{
	GLuint fbo, rb;
	uint8_t *rgba, *flipped;
	SDL_Surface *s, *rgb;
	size_t row = (size_t)g_surface_w * 4;
	bool ok = false;
	int y;

	if (front < 0) return false;
	rgba = malloc(row * (size_t)g_surface_h);
	flipped = malloc(row * (size_t)g_surface_h);
	if (!rgba || !flipped) { free(rgba); free(flipped); return false; }

	glGenFramebuffers(1, &fbo);
	glGenRenderbuffers(1, &rb);
	glBindRenderbuffer(GL_RENDERBUFFER, rb);
	glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, g_surface_w, g_surface_h);
	glBindFramebuffer(GL_FRAMEBUFFER, fbo);
	glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rb);
	glViewport(0, 0, g_surface_w, g_surface_h);

	draw_scene(&g_frames[front], frame_texture(front), frame_w(front), frame_h(front), false, false, 0, 0, 0, false, false, NULL);
	glReadPixels(0, 0, g_surface_w, g_surface_h, GL_RGBA, GL_UNSIGNED_BYTE, rgba);

	glBindFramebuffer(GL_FRAMEBUFFER, 0);
	glViewport(0, 0, g_panel_w, g_panel_h);
	glDeleteRenderbuffers(1, &rb);
	glDeleteFramebuffers(1, &fbo);

	/* GL reads bottom row first. */
	for (y = 0; y < g_surface_h; y++)
		memcpy(flipped + (size_t)y * row, rgba + (size_t)(g_surface_h - 1 - y) * row, row);

	s = SDL_CreateRGBSurfaceWithFormatFrom(flipped, g_surface_w, g_surface_h, 32,
	                                       (int)row, SDL_PIXELFORMAT_ABGR8888);
	if (s) {
		/* Plain 24-bit, as on the Brick: readers refuse 32-bit BMP headers. */
		rgb = SDL_ConvertSurfaceFormat(s, SDL_PIXELFORMAT_RGB24, 0);
		if (rgb) { ok = SDL_SaveBMP(rgb, path) == 0; SDL_FreeSurface(rgb); }
		SDL_FreeSurface(s);
	}
	free(rgba);
	free(flipped);
	return ok;
}

static void *present_thread(void *arg)
{
	bool ok = gl_start();

	pthread_mutex_lock(&g_mx);
	g_thread_ready = ok ? 1 : -1;
	pthread_cond_broadcast(&g_idle);
	if (!ok) { pthread_mutex_unlock(&g_mx); gl_stop(); return arg; }

	while (!g_thread_stop) {
		int frame;
		bool ov_live, osd_live, lowbat;
		int osd_kind, osd_level, osd_max;
		uint64_t now, t0 = 0;

		if (g_pending < 0 && !g_want_blank && !g_capture_path) {
			pthread_cond_wait(&g_cv, &g_mx);
			continue;
		}

		if (g_capture_path) {
			const char *path = g_capture_path;
			int front = g_front;

			pthread_mutex_unlock(&g_mx);
			ok = capture_front(front, path);
			pthread_mutex_lock(&g_mx);
			g_capture_ok = ok;
			g_capture_path = NULL;
			pthread_cond_broadcast(&g_idle);
			continue;
		}

		if (g_want_blank) {
			g_want_blank = false;
			g_blanking = true;
			pthread_mutex_unlock(&g_mx);
			target_begin();
			glClearColor(0, 0, 0, 1);
			glClear(GL_COLOR_BUFFER_BIT);
			eglSwapBuffers(g_egl_display, eglGetCurrentSurface(EGL_DRAW));
			target_show();
			pthread_mutex_lock(&g_mx);
			g_blanking = false;
			pthread_cond_broadcast(&g_idle);
			continue;
		}

		frame = g_pending;
		g_pending  = -1;
		g_inflight = frame;

		/* The overlay is read here, under the lock the host's next
		 * diatom_port_overlay takes, so the borrowed pointer is never read
		 * after the host has moved on. */
		now = diatom_port_now_us();
		ov_live = g_ov && now < g_ov_until;
		if (ov_live && g_ov_dirty) {
			glBindTexture(GL_TEXTURE_2D, g_overlay_tex);
			glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
			glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, g_ov_w, g_ov_h, 0,
			             GL_RGBA, GL_UNSIGNED_BYTE, g_ov);
			g_ov_dirty = false;
		}
		osd_live  = now < g_osd_until;
		osd_kind  = g_osd_kind;
		osd_level = g_osd_level;
		osd_max   = g_osd_max;
		/* Blinking: the even seconds, the launcher's rhythm. */
		lowbat    = g_lowbat && (!g_lowbat_blink || (now / 1000000u) % 2 == 0);
		pthread_mutex_unlock(&g_mx);

		if (g_present_debug) t0 = diatom_port_now_us();
		target_begin();
		draw_scene(&g_frames[frame], frame_texture(frame), frame_w(frame),
		           frame_h(frame), ov_live, osd_live, osd_kind, osd_level,
		           osd_max, lowbat, g_turned && !g_hdmi.up,
		           g_hdmi.up ? &g_hdmi : NULL);
		eglSwapBuffers(g_egl_display, eglGetCurrentSurface(EGL_DRAW));
		if (g_present_debug) {
			static int n;
			uint64_t t1 = diatom_port_now_us();
			if (++n >= 60) {
				n = 0;
				port_logf(DIATOM_LOG_DEBUG, "present: upload+draw+swap %llu us",
				          (unsigned long long)(t1 - t0));
			}
		}
		target_show();

		pthread_mutex_lock(&g_mx);
		g_front    = frame;
		g_inflight = -1;
		pthread_cond_broadcast(&g_idle);
	}
	pthread_mutex_unlock(&g_mx);
	gl_stop();
	return arg;
}

/* Until nothing is pending, nothing is being drawn and no request is open.
 * The thread keeps running: callers want quiescence, not teardown. */
static void drain(void)
{
	pthread_mutex_lock(&g_mx);
	while (g_thread_running &&
	       (g_pending >= 0 || g_inflight >= 0 || g_want_blank || g_blanking ||
	        g_capture_path))
		pthread_cond_wait(&g_idle, &g_mx);
	pthread_mutex_unlock(&g_mx);
}

/* ==================== the port interface ==================================== */

/* A frame of the mailbox to fill: whichever holds no role, or else the pending
 * one, taken back. */
static int mailbox_take(void)
{
	int i;

	pthread_mutex_lock(&g_mx);
	for (i = 0; i < MAILBOX_FRAMES; i++)
		if (i != g_front && i != g_inflight && i != g_pending) break;
	if (i == MAILBOX_FRAMES) {
		i = g_pending;
		g_pending = -1;
	}
	pthread_mutex_unlock(&g_mx);
	return i;
}

static void mailbox_put(int i)
{
	pthread_mutex_lock(&g_mx);
	g_presented = true;
	g_pending = i;
	pthread_cond_signal(&g_cv);
	pthread_mutex_unlock(&g_mx);
}

/* What the port was handed, once per change, as brick.c logs it. Against the
 * last frame logged, not the slot's old contents: the slots rotate. */
static void say_frame(int w, int h, size_t pitch, const char *fmt, diatom_rect dst,
                      diatom_filter filter)
{
	static int lw = -1, lh = -1;
	static size_t lpitch;
	static diatom_rect ldst;
	static diatom_filter lfilter;

	if (w == lw && h == lh && pitch == lpitch && filter == lfilter &&
	    memcmp(&dst, &ldst, sizeof dst) == 0) return;
	lw = w; lh = h; lpitch = pitch; ldst = dst; lfilter = filter;
	port_logf(DIATOM_LOG_INFO,
	          "present: src %dx%d pitch %zu fmt %s -> dst %dx%d at %d,%d "
	          "(surface %dx%d) %s",
	          w, h, pitch, fmt, dst.w, dst.h, dst.x, dst.y,
	          g_surface_w, g_surface_h,
	          filter == DIATOM_FILTER_SHARP ? "sharp" : "nearest");
}

void diatom_port_tv(const diatom_tv *tv)
{
	g_tv = *tv;
}

void diatom_port_present(const void *src, int w, int h, size_t pitch,
                         diatom_pixfmt fmt, diatom_rect dst, diatom_filter filter)
{
	mailbox_frame *f;
	size_t need;
	int i;

	/* Dupe frame: the panel already shows it. */
	if (!src || w <= 0 || h <= 0 || !g_thread_running) return;

	i = mailbox_take();
	f = &g_frames[i];
	need = pitch * (size_t)h;
	if (need > f->cap) {
		/* Grows only, and only when a core's geometry outgrows every frame so
		 * far: a few times per game at most, never per frame. */
		uint8_t *p = realloc(f->pixels, need);
		if (!p) {
			diatom_port_log(DIATOM_LOG_WARN, "present: no memory for the frame; dropped");
			return;
		}
		f->pixels = p;
		f->cap = need;
	}
	say_frame(w, h, pitch, fmt == DIATOM_PIX_RGB565 ? "0" : "1", dst, filter);
	memcpy(f->pixels, src, need);
	f->gl = false;
	f->w = w;
	f->h = h;
	f->pitch = pitch;
	f->fmt = fmt;
	f->dst = dst;
	f->filter = filter;
	f->tv = g_tv;
	mailbox_put(i);
}

/* ---------- GL for a core that draws with it -------------------------------- */

bool diatom_port_gl_open(int major, int minor)
{
	if (g_gl.up) diatom_port_gl_close();
	if (!g_thread_running) return false;
	if (!hw_gl_open(&g_gl, g_egl_display, g_egl_config, g_egl_context, major, minor)) {
		port_logf(DIATOM_LOG_ERROR, "rk3566: no GLES %d.%d for the core: 0x%x",
		          major, minor, (unsigned)eglGetError());
		return false;
	}
	port_logf(DIATOM_LOG_INFO, "rk3566: GL for the core: %s, %s",
	          (const char *)glGetString(GL_RENDERER), (const char *)glGetString(GL_VERSION));
	return true;
}

bool diatom_port_gl_target(int max_w, int max_h) { return hw_gl_target(&g_gl, max_w, max_h); }

unsigned diatom_port_gl_framebuffer(void) { return g_gl.fbo; }

diatom_gl_proc diatom_port_gl_proc(const char *name)
{
	return (diatom_gl_proc)eglGetProcAddress(name);
}

void diatom_port_gl_present(int w, int h, diatom_rect dst, diatom_filter filter)
{
	mailbox_frame *f;
	int i;

	if (!g_gl.fbo || w <= 0 || h <= 0 || w > g_gl.w || h > g_gl.h ||
	    !g_thread_running) return;
	i = mailbox_take();
	f = &g_frames[i];
	hw_gl_take(&g_gl, i, w, h);
	say_frame(w, h, 0, "GL", dst, filter);
	f->gl = true;
	f->w = w;
	f->h = h;
	f->dst = dst;
	f->filter = filter;
	f->tv = g_tv;
	mailbox_put(i);
}

bool diatom_port_gl_read(int w, int h, uint32_t *out) { return hw_gl_read(&g_gl, w, h, out); }

void diatom_port_gl_close(void)
{
	if (!g_gl.up) return;
	drain();
	pthread_mutex_lock(&g_mx);
	if (g_front >= 0 && g_frames[g_front].gl) g_front = -1;
	pthread_mutex_unlock(&g_mx);
	hw_gl_close(&g_gl);
}

void diatom_port_overlay(const uint8_t *bgra, int w, int h, unsigned ms)
{
	pthread_mutex_lock(&g_mx);
	if (!bgra || ms == 0 || w <= 0 || h <= 0) {
		g_ov = NULL;
		g_ov_until = 0;
	} else if (w > g_surface_w || h > g_surface_h) {
		/* Refused, not clipped: see diatom_port.h. */
		diatom_port_log(DIATOM_LOG_WARN, "overlay larger than the surface; ignored");
	} else {
		g_ov = bgra;
		g_ov_w = w;
		g_ov_h = h;
		g_ov_until = diatom_port_now_us() + (uint64_t)ms * 1000ull;
		g_ov_dirty = true;
	}
	pthread_mutex_unlock(&g_mx);
}

void diatom_port_present_stop(diatom_park park)
{
	bool was_presenting;

	if (!g_thread_running) return;
	drain();

	pthread_mutex_lock(&g_mx);
	was_presenting = g_presented;
	g_presented = false;
	pthread_mutex_unlock(&g_mx);

	/* Nothing presented since the last stop: the launcher has the display,
	 * and parking would take it (the Brick learned this the hard way, see
	 * brick.c). */
	if (!was_presenting) return;

	if (park == DIATOM_PARK_BLANK) {
		pthread_mutex_lock(&g_mx);
		g_want_blank = true;
		pthread_cond_signal(&g_cv);
		pthread_mutex_unlock(&g_mx);
		drain();
	}
	/* KEEP leaves the last frame on glass, and the buffer behind it stays
	 * allocated: removing a framebuffer that is on glass blanks the panel.
	 * The launcher's first flip replaces it. */
	give_display();
}

/* ---------- audio, as on the Brick ------------------------------------------ */

static bool audio_open(const char *name)
{
	SDL_AudioSpec want, have;

	if (g_audio) { SDL_CloseAudioDevice(g_audio); g_audio = 0; }
	if (name && *name) setenv("AUDIODEV", name, 1);
	else               unsetenv("AUDIODEV");

	SDL_memset(&want, 0, sizeof want);
	want.freq     = AUDIO_RATE;
	want.format   = AUDIO_S16SYS;
	want.channels = 2;
	want.samples  = 1024;

	if (SDL_WasInit(SDL_INIT_AUDIO) == 0 && SDL_InitSubSystem(SDL_INIT_AUDIO) != 0)
		return false;
	g_audio = SDL_OpenAudioDevice(NULL, 0, &want, &have, 0);
	if (!g_audio) return false;
	SDL_PauseAudioDevice(g_audio, 0);
	port_logf(DIATOM_LOG_INFO,
	          "audio: opened %s at %d Hz, %d ch, %d frames/period, %u byte buffer",
	          name && *name ? name : "the default device",
	          have.freq, have.channels, have.samples, have.size);
	return true;
}

bool diatom_port_audio_set(const char *name, char *actual, size_t cap)
{
	const char *want = name ? name : "";
	bool ok;

	if (g_audio && !strcmp(want, g_audio_dev)) {
		diatom_port_audio_get(actual, cap);
		return true;
	}
	ok = audio_open(name);
	if (!ok) {
		port_logf(DIATOM_LOG_WARN, "audio: %s unavailable (%s); using the default",
		          name && *name ? name : "the default device", SDL_GetError());
		if (audio_open(NULL)) g_audio_dev[0] = '\0';
	} else {
		snprintf(g_audio_dev, sizeof g_audio_dev, "%s", name ? name : "");
	}
	diatom_port_audio_get(actual, cap);
	return ok;
}

/* Not at init: see diatom_port_audio_start in diatom_port.h. NOT fatal when
 * it fails. A port that cannot open a sound device can still put pixels where
 * the device wants them, and silence costs far less than no emulator: the
 * write path drops, and the host configures the session with capacity 0, which
 * turns dynamic rate control off rather than leaving it correcting for a
 * buffer that does not exist. Tried again at the next start, which costs
 * nothing when it fails. */
bool diatom_port_audio_start(void)
{
	if (g_audio) return true;
	if (audio_open(NULL)) {
		g_audio_dev[0] = '\0';
		return true;
	}
	port_logf(DIATOM_LOG_WARN, "audio unavailable (%s); continuing without sound",
	          SDL_GetError());
	return false;
}

void diatom_port_audio_get(char *out, size_t cap)
{
	if (out && cap) snprintf(out, cap, "%s", g_audio_dev);
}

static int g_audio_frames = AUDIO_BUFFER_FRAMES;
static float g_headroom = RK817_HEADROOM;

int diatom_port_audio_deep(bool deep)
{
	g_audio_frames = deep ? AUDIO_DEEP_FRAMES : AUDIO_BUFFER_FRAMES;
	g_headroom = deep ? RK817_HEADROOM_LOUD : RK817_HEADROOM;
	return g_audio_frames;
}

size_t diatom_port_audio_write(const int16_t *frames, size_t n)
{
	size_t queued, room;

	if (g_audio && g_audio_dev[0] &&
	    SDL_GetAudioDeviceStatus(g_audio) == SDL_AUDIO_STOPPED) {
		diatom_port_log(DIATOM_LOG_WARN,
		                "audio: the sink went away; falling back to the default");
		g_audio_dev[0] = '\0';
		audio_open(NULL);
	}
	if (!g_audio || !frames || !n) return 0;
	queued = diatom_port_audio_queued();
	room   = queued >= (size_t)g_audio_frames ? 0 : (size_t)g_audio_frames - queued;
	if (n > room) n = room;
	if (!n) return 0;
	if (!g_audio_dev[0]) {
		static int16_t down[AUDIO_DEEP_FRAMES * 2];
		size_t i;

		for (i = 0; i < n * 2; i++) down[i] = (int16_t)(frames[i] * g_headroom);
		frames = down;
	}
	SDL_QueueAudio(g_audio, frames, (Uint32)(n * AUDIO_FRAME_BYTES));
	return n;
}

size_t diatom_port_audio_queued(void)
{
	if (!g_audio) return 0;
	return SDL_GetQueuedAudioSize(g_audio) / AUDIO_FRAME_BYTES;
}

/* ---------- input ----------------------------------------------------------- */

/* The pad's and Function's keys as they are right now, for a start or after the
 * kernel dropped events (SYN_DROPPED): the held-at-entry rule needs to know
 * about a key that was already down. And the stick. */
static void pad_resync(void)
{
	const int fds[2] = { g_pad_fd, g_home_fd };
	unsigned long keys[NLONGS(KEY_MAX)];
	size_t i, k;

	g_buttons = 0;
	g_n64_c = 0;
	g_n64_tap = false;
	for (i = 0; i < 2; i++) {
		if (fds[i] < 0) continue;
		memset(keys, 0, sizeof keys);
		if (ioctl(fds[i], EVIOCGKEY(sizeof keys), keys) < 0) continue;
		for (k = 0; k < sizeof keymap / sizeof keymap[0]; k++)
			if (BIT_IS_SET(keys, keymap[k].code))
				own_key(k, true);
	}
	stick_resync();
}

/* Normally found already, by jack_open's scan, which runs first. */
static void input_open(void)
{
	if (g_pad_fd < 0 || g_keys_fd < 0) input_scan();
	if (g_pad_fd < 0)
		diatom_port_log(DIATOM_LOG_WARN, "rk3566: no gamepad found; no game input");
	if (g_home_fd < 0)
		diatom_port_log(DIATOM_LOG_WARN, "rk3566: no Function key found; no MENU");
	if (g_keys_fd < 0)
		diatom_port_log(DIATOM_LOG_WARN, "rk3566: no volume keys found");
	sticks_settings();
	pad_resync();
}

/* The two volume keys, as level keys. What a key is, volume or brightness under
 * MENU, is settled when it goes down and kept while it is held, as TortOS keeps
 * it, so letting go of MENU mid-hold does not turn brightness into volume. A
 * press is latched until the host has read it, so a tap between two frames
 * counts; a key the events say is held is checked against the kernel, so a
 * release this port never saw cannot leave the host repeating. The stepping
 * and the repeat are the host's. */
static const int level_codes[2] = { KEY_VOLUMEUP, KEY_VOLUMEDOWN };
static struct {
	bool down;           /* held, by the events */
	bool pressed;        /* went down since the host last asked */
	bool bright;         /* went down with MENU held */
} g_level_key[2];

/* On a device with no stick, a tap of SELECT in a Nintendo 64 game swaps what
 * the d-pad is, for the games that read only the pad's own d-pad. Held, or with
 * any other key down, it is not a tap: that is dpad_is_stick's. Called before
 * the key is counted in g_buttons. */
static void n64_tap(const struct input_event *e)
{
	int64_t t = (int64_t)e->time.tv_sec * 1000000 + e->time.tv_usec;

	if (!g_n64 || g_stick_fd >= 0) return;
	if (e->value) {
		g_n64_tap = e->code == BTN_SELECT && !g_buttons && !g_n64_c;
		g_n64_tap_us = t;
	} else if (e->code == BTN_SELECT) {
		if (g_n64_tap && t - g_n64_tap_us < N64_TAP_US) {
			g_n64_dpad = !g_n64_dpad;
			port_logf(DIATOM_LOG_INFO, "rk3566: the d-pad is the %s",
			          g_n64_dpad ? "d-pad" : "stick");
		}
		g_n64_tap = false;
	}
}

static void poll_buttons(int fd)
{
	struct input_event ev[32];
	ssize_t n;
	size_t i, k;

	while (fd >= 0 && (n = read(fd, ev, sizeof ev)) > 0) {
		for (i = 0; i < (size_t)n / sizeof ev[0]; i++) {
			if (ev[i].type == EV_SYN && ev[i].code == SYN_DROPPED) {
				pad_resync();
				continue;
			}
			if (ev[i].type != EV_KEY || ev[i].value == 2) continue;
			if (g_input_debug)
				port_logf(DIATOM_LOG_DEBUG, "key %d -> %d", ev[i].code, ev[i].value);
			n64_tap(&ev[i]);
			for (k = 0; k < sizeof keymap / sizeof keymap[0]; k++) {
				if (keymap[k].code != ev[i].code) continue;
				own_key(k, ev[i].value != 0);
			}
		}
	}
}

static void poll_stick(void)
{
	struct input_event ev[32];
	ssize_t n;
	size_t i;

	while (g_stick_fd >= 0 && (n = read(g_stick_fd, ev, sizeof ev)) > 0)
		for (i = 0; i < (size_t)n / sizeof ev[0]; i++) {
			if (ev[i].type == EV_SYN && ev[i].code == SYN_DROPPED) stick_resync();
			if (ev[i].type != EV_ABS) continue;
			if      (ev[i].code == ABS_X) g_stick_raw[0] = ev[i].value;
			else if (ev[i].code == ABS_Y) g_stick_raw[1] = ev[i].value;
			else continue;
			stick_dpad();
		}
}

/* ---------- the touchscreen ------------------------------------------------- */

static bool g_touch_tapped;         /* down at some moment since the last poll */

static void poll_touch(void)
{
	struct input_event ev[64];
	ssize_t n;
	size_t i;

	g_touch_tapped = g_touch_down;
	while (g_touch_fd >= 0 && (n = read(g_touch_fd, ev, sizeof ev)) > 0)
		for (i = 0; i < (size_t)n / sizeof ev[0]; i++) {
			if (ev[i].type == EV_SYN && ev[i].code == SYN_DROPPED) touch_resync();
			else if (ev[i].type == EV_KEY && ev[i].code == BTN_TOUCH) {
				g_touch_down = ev[i].value != 0;
			} else if (ev[i].type == EV_ABS && ev[i].code == ABS_X) {
				g_touch_raw[0] = ev[i].value;
			} else if (ev[i].type == EV_ABS && ev[i].code == ABS_Y) {
				g_touch_raw[1] = ev[i].value;
			}
			if (g_touch_down) g_touch_tapped = true;
		}
}

/* The panel's own places are turned as its pixels are: the top of the picture
 * is at the right of the panel (to_clip). */
bool diatom_port_input_touch(int *x, int *y, bool *down)
{
	int px, py;

	if (g_touch_fd < 0 || g_hdmi.up) return false;
	px = touch_scale(0, g_panel_w);
	py = touch_scale(1, g_panel_h);
	*x = g_turned ? py : px;
	*y = g_turned ? g_panel_w - 1 - px : py;
	*down = g_touch_tapped;
	return true;
}

/* ---------- gamepads that come and go -------------------------------------- */

/* A Bluetooth or USB gamepad, added to the device's own as the same player:
 * its buttons and the device's are one set, as if either were the other. Or,
 * once the host has asked for a second player, one of them is that. Its
 * buttons by position, as Linux names a gamepad's, which is where they are on
 * this one: the one at the bottom is B, at the right A. Its d-pad is a hat on
 * most, its left stick a d-pad as the device's is, and its Home (PS, Guide)
 * MENU. Found when /dev/input changes, not by polling the devices, and gone
 * with everything it held when it reads as gone, so a pad switched off
 * mid-press leaves nothing held. */
#define EXT_MAX 4
static struct ext_pad {
	int      fd;
	dev_t    dev;
	uint32_t buttons, hat, stick;
	struct { int mid, half; } axis[2];
	bool     generic;   /* hid-generic's: its buttons in HID order */
	bool     second;    /* player 2's */
	unsigned since;     /* which connected first: lower is earlier */
} g_ext[EXT_MAX] = { { .fd = -1 }, { .fd = -1 }, { .fd = -1 }, { .fd = -1 } };
static struct timespec g_input_dir;   /* /dev/input's mtime, as last seen */
static bool     g_player2;            /* a gamepad is to be player 2 */
static unsigned g_ext_count;          /* gamepads ever connected */

static bool ext_second(void)
{
	int i;

	for (i = 0; i < EXT_MAX; i++)
		if (g_ext[i].fd >= 0 && g_ext[i].second) return true;
	return false;
}

/* Of the gamepads here already, the one that has been here longest. After
 * that only one that comes while nobody is player 2 is given the place
 * (ext_scan): a pad that drops out leaves the others who they were. */
void diatom_port_input_player2(bool on)
{
	struct ext_pad *first = NULL;
	int i;

	if (on == g_player2) return;
	g_player2 = on;
	for (i = 0; i < EXT_MAX; i++) {
		g_ext[i].second = false;
		if (g_ext[i].fd >= 0 && (!first || g_ext[i].since < first->since)) first = &g_ext[i];
	}
	if (on && first) first->second = true;
}

static dev_t fd_dev(int fd)
{
	struct stat st;

	return fd >= 0 && fstat(fd, &st) == 0 ? st.st_rdev : 0;
}

static bool dev_open(dev_t d)
{
	const int own[] = { g_pad_fd, g_home_fd, g_stick_fd, g_keys_fd, g_jack_fd, g_touch_fd };
	size_t i;

	for (i = 0; i < sizeof own / sizeof own[0]; i++)
		if (own[i] >= 0 && fd_dev(own[i]) == d) return true;
	for (i = 0; i < EXT_MAX; i++)
		if (g_ext[i].fd >= 0 && g_ext[i].dev == d) return true;
	return false;
}

/* hid-generic numbers a pad's buttons as its report does, and on the pads it
 * gets - Android ones, Xbox-lettered - that is the letters'
 * order: A, B, C, X, Y. A at the bottom and B at the right land where Linux
 * puts them, but X, at the left, comes as BTN_NORTH and Y, at the top, as
 * BTN_WEST. By position here, as the device's own: swapped back. The other
 * drivers (hid-playstation, hid-nintendo, ...) name them by position already */
static bool ext_generic(int i)
{
	char p[64], l[128];
	ssize_t n;

	snprintf(p, sizeof p, "/sys/class/input/event%d/device/device/driver", i);
	if ((n = readlink(p, l, sizeof l - 1)) <= 0) return false;
	l[n] = '\0';
	return strstr(l, "/hid-generic") != NULL;
}

/* The code a key is taken as, and the key a code is read from: one swap */
static int ext_code(const struct ext_pad *e, int code)
{
	if (!e->generic) return code;
	if (code == BTN_NORTH) return BTN_WEST;
	if (code == BTN_WEST)  return BTN_NORTH;
	return code;
}

static void ext_resync(struct ext_pad *e)
{
	unsigned long keys[NLONGS(KEY_MAX)];
	struct input_absinfo info;
	size_t k;
	int a;

	e->buttons = e->hat = e->stick = 0;
	memset(keys, 0, sizeof keys);
	if (ioctl(e->fd, EVIOCGKEY(sizeof keys), keys) == 0)
		for (k = 0; k < sizeof keymap / sizeof keymap[0]; k++)
			if (BIT_IS_SET(keys, ext_code(e, keymap[k].code)))
				e->buttons |= DIATOM_BIT(keymap[k].btn);
	for (a = 0; a < 2; a++) {
		e->axis[a].half = 0;
		if (ioctl(e->fd, EVIOCGABS(a == 0 ? ABS_X : ABS_Y), &info) < 0) continue;
		e->axis[a].mid  = (info.minimum + info.maximum) / 2;
		e->axis[a].half = abs(info.maximum - info.minimum) / 2;
	}
}

static void ext_scan(void)
{
	unsigned long keys[NLONGS(KEY_MAX)];
	struct stat st;
	char path[32], name[64];
	int i, fd, slot;

	if (stat("/dev/input", &st) != 0) return;
	if (st.st_mtim.tv_sec == g_input_dir.tv_sec && st.st_mtim.tv_nsec == g_input_dir.tv_nsec)
		return;
	g_input_dir = st.st_mtim;
	for (i = 0; i < 32; i++) {
		snprintf(path, sizeof path, "/dev/input/event%d", i);
		if (stat(path, &st) != 0 || dev_open(st.st_rdev)) continue;
		for (slot = 0; slot < EXT_MAX && g_ext[slot].fd >= 0; slot++) { }
		if (slot == EXT_MAX) return;
		if ((fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC)) < 0) continue;
		memset(keys, 0, sizeof keys);
		ioctl(fd, EVIOCGBIT(EV_KEY, sizeof keys), keys);
		if (!BIT_IS_SET(keys, BTN_SOUTH)) { close(fd); continue; }
		g_ext[slot].fd = fd;
		g_ext[slot].dev = st.st_rdev;
		g_ext[slot].generic = ext_generic(i);
		g_ext[slot].since = g_ext_count++;
		g_ext[slot].second = g_player2 && !ext_second();
		ext_resync(&g_ext[slot]);
		name[0] = '\0';
		ioctl(fd, EVIOCGNAME(sizeof name), name);
		port_logf(DIATOM_LOG_INFO, "rk3566: gamepad \"%s\" (event%d) as player %d", name, i,
		          g_ext[slot].second ? 2 : 1);
	}
}

static void ext_close(struct ext_pad *e)
{
	close(e->fd);
	e->fd = -1;
	e->second = false;
	e->buttons = e->hat = e->stick = 0;
	/* And look again at the next poll. A pad that drops and comes back
	 * gets the same event number, and so the same device number: seen
	 * before this one read as gone, it was taken for the one still open,
	 * and /dev/input did not change again after. On the RG353VS the pad
	 * was back in TortOS's menu and dead in the game */
	g_input_dir.tv_sec = g_input_dir.tv_nsec = 0;
	port_logf(DIATOM_LOG_INFO, "rk3566: a gamepad went");
}

static void ext_poll(struct ext_pad *e)
{
	struct input_event ev[32];
	ssize_t n;
	size_t i, k;

	while ((n = read(e->fd, ev, sizeof ev)) > 0)
		for (i = 0; i < (size_t)n / sizeof ev[0]; i++) {
			const struct input_event *v = &ev[i];

			if (v->type == EV_SYN && v->code == SYN_DROPPED) { ext_resync(e); continue; }
			if (v->type == EV_KEY && v->value != 2) {
				uint32_t b = 0;

				if (v->code == BTN_MODE) b = DIATOM_BIT(DIATOM_BTN_MENU);
				for (k = 0; k < sizeof keymap / sizeof keymap[0]; k++)
					if (keymap[k].code == ext_code(e, v->code) && keymap[k].code != BTN_BACK)
						b |= DIATOM_BIT(keymap[k].btn);
				if (v->value) e->buttons |= b; else e->buttons &= ~b;
			} else if (v->type == EV_ABS && (v->code == ABS_HAT0X || v->code == ABS_HAT0Y)) {
				int x = v->code == ABS_HAT0X;
				uint32_t neg = DIATOM_BIT(x ? DIATOM_BTN_LEFT : DIATOM_BTN_UP);
				uint32_t pos = DIATOM_BIT(x ? DIATOM_BTN_RIGHT : DIATOM_BTN_DOWN);

				e->hat &= ~(neg | pos);
				if (v->value < 0) e->hat |= neg;
				if (v->value > 0) e->hat |= pos;
			} else if (v->type == EV_ABS && (v->code == ABS_X || v->code == ABS_Y)) {
				int a = v->code == ABS_Y;
				uint32_t neg = DIATOM_BIT(a ? DIATOM_BTN_UP : DIATOM_BTN_LEFT);
				uint32_t pos = DIATOM_BIT(a ? DIATOM_BTN_DOWN : DIATOM_BTN_RIGHT);
				int off = (v->value - e->axis[a].mid) * 100;
				int on = e->axis[a].half * 50, out = e->axis[a].half * 40;

				if (e->axis[a].half <= 0) continue;
				if (off <= -on)      e->stick |= neg;
				else if (off > -out) e->stick &= ~neg;
				if (off >= on)       e->stick |= pos;
				else if (off < out)  e->stick &= ~pos;
			}
		}
	if (n < 0 && errno != EAGAIN) ext_close(e);    /* ENODEV: it went */
}

static uint32_t ext_state(int player)
{
	const uint32_t menu = DIATOM_BIT(DIATOM_BTN_MENU);
	uint32_t s = 0;
	int i;

	for (i = 0; i < EXT_MAX; i++) {
		const struct ext_pad *e = &g_ext[i];

		if (e->fd < 0) continue;
		if (e->second == (player == 1))
			s |= e->buttons | e->hat | (g_sticks_used[player] ? 0 : e->stick);
		else if (player == 0)
			s |= e->buttons & menu;      /* the host's, whoever presses it */
	}
	return player == 0 ? s : s & ~menu;
}

void diatom_port_input_poll(void)
{
	struct input_event ev[32];
	ssize_t n;
	size_t i;

	gain_jack_poll();
	/* Function first, so one that went down before a volume key is seen
	 * before it */
	poll_buttons(g_home_fd);
	poll_buttons(g_pad_fd);
	poll_stick();
	poll_touch();
	ext_scan();
	for (i = 0; i < EXT_MAX; i++)
		if (g_ext[i].fd >= 0) ext_poll(&g_ext[i]);

	/* The volume keys are level keys, never reported as buttons and never
	 * sent to a core. With MENU held they are brightness instead, the
	 * only way to it here; the host sees the level move and treats
	 * MENU's release as the end of a chord. */
	while (g_keys_fd >= 0 && (n = read(g_keys_fd, ev, sizeof ev)) > 0) {
		for (i = 0; i < (size_t)n / sizeof ev[0]; i++) {
			int key;

			if (ev[i].type != EV_KEY || ev[i].value == 2) continue;
			if      (ev[i].code == KEY_VOLUMEUP)   key = 0;
			else if (ev[i].code == KEY_VOLUMEDOWN) key = 1;
			else continue;
			if (!ev[i].value) {
				g_level_key[key].down = false;
				continue;
			}
			if (g_input_debug)
				port_logf(DIATOM_LOG_DEBUG, "level key %d", ev[i].code);
			g_level_key[key].down    = true;
			g_level_key[key].pressed = true;
			g_level_key[key].bright  = (g_buttons & DIATOM_BIT(DIATOM_BTN_MENU)) != 0;
		}
	}
}

#define DPAD_BITS (DIATOM_BIT(DIATOM_BTN_UP) | DIATOM_BIT(DIATOM_BTN_DOWN) | \
                   DIATOM_BIT(DIATOM_BTN_LEFT) | DIATOM_BIT(DIATOM_BTN_RIGHT))

/* Whether the device's own d-pad stands in for the stick it hasn't got: until a
 * tap of SELECT says otherwise (n64_tap), and the other way while it is held */
static bool dpad_is_stick(void)
{
	bool held = (g_buttons & DIATOM_BIT(DIATOM_BTN_SELECT)) != 0;

	return g_n64 && g_stick_fd < 0 && held == g_n64_dpad;
}

/* The device's own keys as a Nintendo 64 pad's stick and C buttons. All the way
 * out, and on a diagonal too: a stick's reach is a circle, not a square. */
static bool n64_sticks(int16_t axes[4])
{
	int x = 0, y = 0;

	if (!g_n64 || g_stick_fd >= 0) return false;
	if (dpad_is_stick()) {
		x = !!(g_buttons & DIATOM_BIT(DIATOM_BTN_RIGHT)) - !!(g_buttons & DIATOM_BIT(DIATOM_BTN_LEFT));
		y = !!(g_buttons & DIATOM_BIT(DIATOM_BTN_DOWN)) - !!(g_buttons & DIATOM_BIT(DIATOM_BTN_UP));
	}
	axes[0] = (int16_t)(x * (y ? 23170 : 32767));
	axes[1] = (int16_t)(y * (x ? 23170 : 32767));
	axes[2] = (int16_t)((!!(g_n64_c & N64_C_RIGHT) - !!(g_n64_c & N64_C_LEFT)) * 32767);
	axes[3] = (int16_t)((!!(g_n64_c & N64_C_DOWN) - !!(g_n64_c & N64_C_UP)) * 32767);
	return true;
}

uint32_t diatom_port_input_state(int player)
{
	if (player) return ext_state(1);
	return (dpad_is_stick() ? g_buttons & ~DPAD_BITS : g_buttons) | (g_sticks_used[0] ? 0 : g_stick) | ext_state(0);
}

/* ---------- the sticks, for a core that reads them -------------------------- */

/* A stick as it is now, by `cal`, or as it comes with none */
static bool stick_read(int fd, int cx, int cy, const stick_cal *cal, int16_t out[2])
{
	struct input_absinfo x, y;
	stick_cal c;
	float v[2];

	if (cal) c = *cal;
	else if (!stick_as_it_comes(fd, cx, cy, &c)) return false;
	if (ioctl(fd, EVIOCGABS(cx), &x) < 0 || ioctl(fd, EVIOCGABS(cy), &y) < 0) return false;
	stick_apply(&c, x.value, y.value, v);
	out[0] = (int16_t)(v[0] * 32767.0f);
	out[1] = (int16_t)(v[1] * 32767.0f);
	return true;
}

/* A device's two. The right one is RX and RY, or Z and RZ on a pad with no RX,
 * where some have it: with RX, Z is a trigger. */
static bool sticks_read(int fd, const stick_cal *cal, int16_t axes[4])
{
	unsigned long abs_[NLONGS(ABS_MAX)];
	bool rx;

	memset(abs_, 0, sizeof abs_);
	if (fd < 0 || ioctl(fd, EVIOCGBIT(EV_ABS, sizeof abs_), abs_) < 0) return false;
	if (!BIT_IS_SET(abs_, ABS_X) ||
	    !stick_read(fd, ABS_X, ABS_Y, cal, axes)) return false;
	rx = BIT_IS_SET(abs_, ABS_RX);
	if (rx || BIT_IS_SET(abs_, ABS_RZ))
		stick_read(fd, rx ? ABS_RX : ABS_Z, rx ? ABS_RY : ABS_RZ,
		           cal ? cal + 1 : NULL, axes + 2);
	return true;
}

/* The device's own and a gamepad's are one pair, as their buttons are one set:
 * whichever is pushed further. Player 2's are the gamepad's alone. */
bool diatom_port_input_sticks(int player, int16_t axes[4])
{
	bool any = false;
	int i, s;

	memset(axes, 0, 4 * sizeof *axes);
	for (i = -1; i < EXT_MAX; i++) {
		int16_t a[4] = { 0 };

		if ((i >= 0 && g_ext[i].second) != (player == 1)) continue;
		if (!(i < 0 ? n64_sticks(a) || sticks_read(g_stick_fd, g_cal, a)
		            : sticks_read(g_ext[i].fd, NULL, a))) continue;
		any = true;
		for (s = 0; s < 4; s += 2)
			if (abs(a[s]) + abs(a[s + 1]) > abs(axes[s]) + abs(axes[s + 1])) {
				axes[s] = a[s];
				axes[s + 1] = a[s + 1];
			}
	}
	return any;
}

/* Asked as each game starts, so what was changed in the menus since is read.
 * Only the first player has the device's own. */
void diatom_port_input_sticks_use(int player, bool on)
{
	g_sticks_used[player] = on;
	if (player == 0) sticks_settings();
}

void diatom_port_input_genesis(bool on)
{
	if (on == g_genesis) return;
	g_genesis = on;
	pad_resync();
}

void diatom_port_input_n64(bool on)
{
	g_n64_dpad = false;      /* every game starts with the stick */
	if (on == g_n64) return;
	g_n64 = on;
	pad_resync();
}

void diatom_port_input_reset(void)
{
	struct input_event ev[32];

	while (g_pad_fd >= 0 && read(g_pad_fd, ev, sizeof ev) > 0) { }
	while (g_home_fd >= 0 && read(g_home_fd, ev, sizeof ev) > 0) { }
	while (g_stick_fd >= 0 && read(g_stick_fd, ev, sizeof ev) > 0) { }
	while (g_keys_fd >= 0 && read(g_keys_fd, ev, sizeof ev) > 0) { }
	while (g_touch_fd >= 0 && read(g_touch_fd, ev, sizeof ev) > 0) { }
	touch_resync();
	memset(g_level_key, 0, sizeof g_level_key);
	sticks_settings();
	pad_resync();
	for (int i = 0; i < EXT_MAX; i++)
		if (g_ext[i].fd >= 0) {
			while (read(g_ext[i].fd, ev, sizeof ev) > 0) { }
			ext_resync(&g_ext[i]);
		}
}

/* ---------- levels: the hardware under them --------------------------------- */

void diatom_port_level_invalidate(void)
{
	g_level    = -1;
	g_jack_was = -1;
}

int diatom_port_level_positions(diatom_level_kind kind)
{
	/* Asked every frame, so the backlight is looked for once, not read each
	 * time. */
	static int have_backlight = -1;

	switch (kind) {
	case DIATOM_LEVEL_VOLUME:
		return g_mixer_fd >= 0 ? GAIN_LEVELS + 1 : 0;
	case DIATOM_LEVEL_BRIGHTNESS:
		if (have_backlight < 0) have_backlight = backlight_read() >= 0;
		return have_backlight ? BRIGHT_LEVELS + 1 : 0;
	default:
		return 0;
	}
}

int diatom_port_level_read(diatom_level_kind kind)
{
	long v;
	int raw, best, i;

	switch (kind) {
	case DIATOM_LEVEL_VOLUME:
		/* Kept as well as returned: the mute and the jack re-apply act on
		 * the level the hardware is at, read here the first frame after a
		 * handover, before any press writes one. */
		if (gain_io(&v, 0) < 0) return -1;
		g_level = raw_to_level((int)v);
		return g_level;
	case DIATOM_LEVEL_BRIGHTNESS:
		/* Nearest rung, so a level the launcher left between two reads as the
		 * closer one. */
		if ((raw = backlight_read()) < 0) return -1;
		for (best = 0, i = 1; i <= BRIGHT_LEVELS; i++)
			if (abs(bright_ladder[i] - raw) < abs(bright_ladder[best] - raw)) best = i;
		return best;
	default:
		return -1;
	}
}

void diatom_port_level_write(diatom_level_kind kind, int pos)
{
	switch (kind) {
	case DIATOM_LEVEL_VOLUME:
		g_level = pos;
		gain_apply();
		break;
	case DIATOM_LEVEL_BRIGHTNESS:
		if (pos < 0)             pos = 0;
		if (pos > BRIGHT_LEVELS) pos = BRIGHT_LEVELS;
		backlight_write(bright_ladder[pos]);
		break;
	default:
		break;
	}
}

uint32_t diatom_port_level_keys(void)
{
	static const uint32_t as_volume[2] = { DIATOM_LEVEL_KEY_VOLUME_UP, DIATOM_LEVEL_KEY_VOLUME_DOWN };
	static const uint32_t as_bright[2] = { DIATOM_LEVEL_KEY_BRIGHTNESS_UP, DIATOM_LEVEL_KEY_BRIGHTNESS_DOWN };
	unsigned long keys[NLONGS(KEY_MAX)];
	uint32_t out = 0;
	bool asked = false;
	int k;

	for (k = 0; k < 2; k++) {
		if (g_level_key[k].down) {
			if (!asked) {
				memset(keys, 0, sizeof keys);
				if (g_keys_fd < 0 || ioctl(g_keys_fd, EVIOCGKEY(sizeof keys), keys) < 0)
					memset(keys, 0, sizeof keys);
				asked = true;
			}
			if (!BIT_IS_SET(keys, level_codes[k])) g_level_key[k].down = false;
		}
		if (g_level_key[k].down || g_level_key[k].pressed)
			out |= g_level_key[k].bright ? as_bright[k] : as_volume[k];
		g_level_key[k].pressed = false;
	}
	return out;
}

void diatom_port_level_shown(diatom_level_kind kind, int pos, int positions)
{
	osd_show(kind == DIATOM_LEVEL_BRIGHTNESS ? 1 : 0, pos, positions - 1);
}

void diatom_port_low_battery(bool on, bool blink)
{
	pthread_mutex_lock(&g_mx);
	g_lowbat = on;
	g_lowbat_blink = blink;
	pthread_mutex_unlock(&g_mx);
}

/* No hardware mute on this device, but the launcher may still hold one:
 * while it does, the level never comes back on. */
void diatom_port_mute_set(bool on)
{
	if (on == g_muted) return;
	g_muted = on;
	if (g_mixer_fd >= 0 && g_level >= 0) gain_apply();
}

bool diatom_port_mute_get(void) { return g_muted; }

void diatom_port_fast_clock(bool on)
{
	static bool said;

	if (!diatom_cpufreq_hold_top(on, true) && !said) {
		said = true;
		diatom_port_log(DIATOM_LOG_WARN, "rk3566: could not set the CPU's clock");
	}
}

/* ---------- lifecycle ------------------------------------------------------- */

/* The panel's connector, the CRTC driving it and its mode; its preferred mode is
 * its only mode. HDMI, which comes first when a screen is plugged in, is not
 * it. */
static bool kms_find(void)
{
	drmModeRes *res = drmModeGetResources(g_drm_fd);
	drmModeConnector *conn = NULL;
	drmModeEncoder *enc = NULL;
	int i;

	if (!res) return false;
	for (i = 0; i < res->count_connectors && !conn; i++) {
		drmModeConnector *c = drmModeGetConnector(g_drm_fd, res->connectors[i]);
		if (c && c->connector_type != DRM_MODE_CONNECTOR_HDMIA &&
		    c->connection == DRM_MODE_CONNECTED && c->count_modes > 0) conn = c;
		else drmModeFreeConnector(c);
	}
	if (!conn) { drmModeFreeResources(res); return false; }

	g_connector_id = conn->connector_id;
	g_mode = conn->modes[0];
	for (i = 0; i < conn->count_modes; i++)
		if (conn->modes[i].type & DRM_MODE_TYPE_PREFERRED) { g_mode = conn->modes[i]; break; }

	enc = drmModeGetEncoder(g_drm_fd, conn->encoder_id ? conn->encoder_id : conn->encoders[0]);
	if (enc) {
		if (enc->crtc_id) {
			g_crtc_id = enc->crtc_id;
		} else {
			for (i = 0; i < res->count_crtcs; i++)
				if (enc->possible_crtcs & (1u << i)) { g_crtc_id = res->crtcs[i]; break; }
		}
	}
	for (i = 0; i < res->count_crtcs; i++)
		if (res->crtcs[i] == g_crtc_id) g_crtc_pipe = i;

	drmModeFreeEncoder(enc);
	drmModeFreeConnector(conn);
	drmModeFreeResources(res);
	return g_crtc_id != 0;
}

bool diatom_port_init(diatom_port_caps *out)
{
	g_input_debug   = getenv("DIATOM_INPUT_DEBUG") != NULL;
	g_present_debug = getenv("DIATOM_PRESENT_DEBUG") != NULL;

	g_drm_fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
	if (g_drm_fd < 0) { perror("open /dev/dri/card0"); return false; }
	/* Opening the device while nobody holds master makes us master, and a
	 * resident Diatom must not hold the display while the launcher draws.
	 * Taken back at the first present. */
	drmDropMaster(g_drm_fd);

	if (!kms_find()) {
		diatom_port_log(DIATOM_LOG_ERROR, "rk3566: no connected panel");
		return false;
	}
	g_panel_w = g_mode.hdisplay;
	g_panel_h = g_mode.vdisplay;
	/* A landscape surface, whichever way the panel is. */
	g_turned    = g_panel_h > g_panel_w;
	g_surface_w = g_turned ? g_panel_h : g_panel_w;
	g_surface_h = g_turned ? g_panel_w : g_panel_h;

	g_gbm = gbm_create_device(g_drm_fd);
	if (!g_gbm) { diatom_port_log(DIATOM_LOG_ERROR, "rk3566: no GBM device"); return false; }

	if (pthread_create(&g_thread, NULL, present_thread, NULL) != 0) {
		diatom_port_log(DIATOM_LOG_ERROR, "rk3566: no presenting thread");
		return false;
	}
	pthread_mutex_lock(&g_mx);
	while (g_thread_ready == 0) pthread_cond_wait(&g_idle, &g_mx);
	pthread_mutex_unlock(&g_mx);
	if (g_thread_ready < 0) {
		pthread_join(g_thread, NULL);
		return false;
	}
	g_thread_running = true;

	g_mixer_fd = open("/dev/snd/controlC0", O_RDWR | O_CLOEXEC);
	jack_open();
	input_open();

	/* No audio here: it opens once the launcher has drawn, or at the first
	 * game; see diatom_port_audio_start. */

	port_logf(DIATOM_LOG_INFO,
	          "rk3566: panel %dx%d%s, surface %dx%d, crtc %u, audio %d Hz, pad %s",
	          g_panel_w, g_panel_h, g_turned ? " (turned)" : "",
	          g_surface_w, g_surface_h, g_crtc_id, AUDIO_RATE,
	          g_pad_fd >= 0 ? "yes" : "none");

	out->surface_w           = g_surface_w;
	out->surface_h           = g_surface_h;
	out->audio_rate          = AUDIO_RATE;
	out->audio_buffer_frames = AUDIO_BUFFER_FRAMES;   /* open or not yet */
	out->present_blocks      = false;
	return true;
}

/* ---- clocks ---- */

/* The lowest clock each may pick, raised to the highest: the governors stay as
 * the system set them, ondemand's own settings with them, which it would lose
 * on being changed away from. The thermal limit works on the highest and still
 * holds. */
static const struct { const char *lowest, *slow, *fast; } clocks[] = {
	{ "/sys/devices/system/cpu/cpufreq/policy0/scaling_min_freq",
	  "/sys/devices/system/cpu/cpufreq/policy0/cpuinfo_min_freq",
	  "/sys/devices/system/cpu/cpufreq/policy0/cpuinfo_max_freq" },
	{ "/sys/class/devfreq/fde60000.gpu/min_freq", NULL,
	  "/sys/class/devfreq/fde60000.gpu/max_freq" },
};
static volatile sig_atomic_t g_full_speed;

/* open, read and write only: diatom_port_crashed calls this too */
static void clock_copy(const char *from, const char *to)
{
	char v[32] = "0\n";     /* the GPU's lowest: none asked for */
	ssize_t n = 2;
	int fd;

	if (from) {
		if ((fd = open(from, O_RDONLY | O_CLOEXEC)) < 0) return;
		n = read(fd, v, sizeof v);
		close(fd);
	}
	if (n <= 0 || (fd = open(to, O_WRONLY | O_CLOEXEC)) < 0) return;
	if (write(fd, v, (size_t)n) < 0) { /* it stays as it is */ }
	close(fd);
}

void diatom_port_full_speed(bool on)
{
	size_t i;

	if (!on && !g_full_speed) return;
	for (i = 0; i < sizeof clocks / sizeof clocks[0]; i++)
		clock_copy(on ? clocks[i].fast : clocks[i].slow, clocks[i].lowest);
	g_full_speed = on;
}

void diatom_port_crashed(void)
{
	if (g_have_master) drmDropMaster(g_drm_fd);
	diatom_port_full_speed(false);
}

void diatom_port_shutdown(void)
{
	int i;

	if (g_thread_running) {
		drain();
		pthread_mutex_lock(&g_mx);
		g_thread_stop = true;
		pthread_cond_signal(&g_cv);
		pthread_mutex_unlock(&g_mx);
		pthread_join(g_thread, NULL);
		g_thread_running = false;
	}
	give_display();
	for (i = 0; i < MAILBOX_FRAMES; i++) free(g_frames[i].pixels);
	/* The level and the brightness are user settings and stay where they are,
	 * as on the Brick. */
	if (g_mixer_fd >= 0) { close(g_mixer_fd); g_mixer_fd = -1; }
	if (g_pad_fd >= 0)   close(g_pad_fd);
	if (g_home_fd >= 0)  close(g_home_fd);
	if (g_stick_fd >= 0) close(g_stick_fd);
	if (g_keys_fd >= 0)  close(g_keys_fd);
	if (g_jack_fd >= 0)  close(g_jack_fd);
	if (g_touch_fd >= 0) close(g_touch_fd);
	if (g_audio)         SDL_CloseAudioDevice(g_audio);
	SDL_Quit();
	/* The GBM surface and device go with the process: the buffer on glass
	 * stays allocated until then. */
	if (g_drm_fd >= 0)   close(g_drm_fd);
}

bool diatom_port_should_quit(void) { return false; }

bool diatom_port_capture(const char *path)
{
	bool ok;

	if (!g_thread_running || !path) return false;
	drain();
	pthread_mutex_lock(&g_mx);
	g_capture_path = path;
	pthread_cond_signal(&g_cv);
	while (g_capture_path) pthread_cond_wait(&g_idle, &g_mx);
	ok = g_capture_ok;
	pthread_mutex_unlock(&g_mx);
	return ok;
}

uint64_t diatom_port_now_us(void)
{
	return diatom_ticks_to_us(SDL_GetPerformanceCounter(),
	                          SDL_GetPerformanceFrequency());
}

void diatom_port_log(diatom_log_level lvl, const char *msg)
{
	static const char *tag[] = { "debug", "info", "warn", "error" };
	fprintf(stderr, "[%s] %s\n", tag[lvl], msg);
}
