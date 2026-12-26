/* The HDMI output of the RG353VS and RG ARC-D, beside their panel: whether a
 * screen is plugged in, the mode it gets, and frames on it.
 *
 * TortOS's src/device/hdmi_out.h is this file, the same to the letter: the
 * launcher and Diatom pass the screen between them as they pass the panel, by
 * DRM master, so both have to choose the same mode for it. Change one, copy it
 * over the other.
 *
 * The HDMI connector has a display controller of its own (the RK3566's video
 * port 0, the panel is on port 1), so the panel's side is left alone: its last
 * picture stays there behind a backlight that is off. The caller owns the
 * drawing: it makes `egl` current, draws, swaps, and calls hdmi_out_show. */
#ifndef HDMI_OUT_H
#define HDMI_OUT_H

#include <EGL/egl.h>
#include <gbm.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

struct hdmi_out {
	bool               up;        /* open, and what the player looks at */
	bool               lit;       /* and its last frame is ours: a flip will do */
	int                fd;
	uint32_t           connector, crtc;
	int                pipe;
	drmModeModeInfo    mode;
	EGLDisplay         dpy;
	EGLSurface         egl;
	struct gbm_surface *surface;
	struct gbm_bo      *shown, *before;
	int                x, y, w, h; /* the 4:3 picture in the middle of the screen */
};

/* A file of the HDMI connector's in sysfs, by whichever card number it got */
static int hdmi_sysfs(const char *name)
{
	char pattern[96];
	glob_t g;
	int fd = -1;

	snprintf(pattern, sizeof pattern, "/sys/class/drm/card*-HDMI-A-1/%s", name);
	if (glob(pattern, 0, NULL, &g) == 0) {
		fd = open(g.gl_pathv[0], O_RDONLY | O_CLOEXEC);
		globfree(&g);
	}
	return fd;
}

/* Is a screen plugged in? The kernel keeps the answer up to date from the
 * plug's own interrupt, so this only reads it, at most twice a second. `now`
 * reads it whatever the time. */
static bool hdmi_plugged(bool now)
{
	static bool plugged, asked;
	static struct timespec last;
	struct timespec t;
	char s[16] = "";
	int fd;

	clock_gettime(CLOCK_MONOTONIC, &t);
	if (!now && asked && (t.tv_sec - last.tv_sec) * 1000L +
	    (t.tv_nsec - last.tv_nsec) / 1000000L < 500)
		return plugged;
	last = t;
	asked = true;
	plugged = false;
	if ((fd = hdmi_sysfs("status")) >= 0) {
		if (read(fd, s, sizeof s - 1) > 0) plugged = !strncmp(s, "connected", 9);
		close(fd);
	}
	return plugged;
}

/* 1920x1080 at 60 Hz, which every television takes, then 1280x720, then what
 * the screen prefers, then its first. Not simply what it prefers: a 4K one
 * would have the GPU fill nine times the pixels for the same 640x480 picture,
 * and at 30 Hz on some. */
static const drmModeModeInfo *hdmi_mode(const drmModeConnector *c)
{
	static const int want[2][2] = { { 1920, 1080 }, { 1280, 720 } };
	int i, k;

	for (k = 0; k < 2; k++)
		for (i = 0; i < c->count_modes; i++) {
			const drmModeModeInfo *m = &c->modes[i];

			if (m->hdisplay == want[k][0] && m->vdisplay == want[k][1] &&
			    m->vrefresh >= 59 && m->vrefresh <= 60 &&
			    !(m->flags & DRM_MODE_FLAG_INTERLACE))
				return m;
		}
	for (i = 0; i < c->count_modes; i++)
		if (c->modes[i].type & DRM_MODE_TYPE_PREFERRED) return &c->modes[i];
	return c->count_modes ? &c->modes[0] : NULL;
}

/* The HDMI connector, connected and with modes, or NULL. `probe` asks the
 * screen (its EDID, tens of milliseconds, and only DRM master may); without
 * it, what the kernel last heard. */
static drmModeConnector *hdmi_connector(int fd, bool probe)
{
	drmModeRes *res = drmModeGetResources(fd);
	drmModeConnector *c = NULL;
	int i;

	for (i = 0; res && i < res->count_connectors; i++) {
		c = drmModeGetConnectorCurrent(fd, res->connectors[i]);
		if (c && c->connector_type == DRM_MODE_CONNECTOR_HDMIA) break;
		drmModeFreeConnector(c);
		c = NULL;
	}
	drmModeFreeResources(res);
	if (c && probe) {
		uint32_t id = c->connector_id;

		drmModeFreeConnector(c);
		c = drmModeGetConnector(fd, id);
	}
	if (c && (c->connection != DRM_MODE_CONNECTED || !hdmi_mode(c))) {
		drmModeFreeConnector(c);
		c = NULL;
	}
	return c;
}

/* Still the screen it was opened for? Another one, plugged in while the other
 * program had the display, may have other modes. */
static bool hdmi_out_same(const struct hdmi_out *o)
{
	drmModeConnector *c = hdmi_connector(o->fd, false);
	bool same = c && !memcmp(hdmi_mode(c), &o->mode, sizeof o->mode);

	drmModeFreeConnector(c);
	return same;
}

static void hdmi_bo_destroyed(struct gbm_bo *bo, void *data)
{
	uint32_t fb = (uint32_t)(uintptr_t)data;

	if (fb) drmModeRmFB(gbm_device_get_fd(gbm_bo_get_device(bo)), fb);
}

/* Off, and everything let go. `egl` must not be current. */
static void hdmi_out_close(struct hdmi_out *o)
{
	if (o->lit) drmModeSetCrtc(o->fd, o->crtc, 0, 0, 0, NULL, 0, NULL);
	if (o->egl != EGL_NO_SURFACE) eglDestroySurface(o->dpy, o->egl);
	if (o->shown)   gbm_surface_release_buffer(o->surface, o->shown);
	if (o->before)  gbm_surface_release_buffer(o->surface, o->before);
	if (o->surface) gbm_surface_destroy(o->surface);
	/* Unplugged, the kernel keeps the screen's EDID until it is asked again,
	 * and the next screen's sound would be judged by it */
	if (o->connector) drmModeFreeConnector(drmModeGetConnector(o->fd, o->connector));
	memset(o, 0, sizeof *o);
	o->egl = EGL_NO_SURFACE;
}

/* Needs DRM master. `config`'s own format is the framebuffers'. The picture
 * is pw by ph, scaled to the screen's height or width. Says why it failed. */
static bool hdmi_out_open(struct hdmi_out *o, int fd, struct gbm_device *gbm,
                          EGLDisplay dpy, EGLConfig config, int pw, int ph,
                          const char **why)
{
	drmModeConnector *c = hdmi_connector(fd, true);
	drmModeRes *res;
	EGLint format = 0;
	int i, k;

	memset(o, 0, sizeof *o);
	o->egl = EGL_NO_SURFACE;
	o->fd = fd;
	o->dpy = dpy;
	*why = "no mode";
	if (!c) return false;
	o->connector = c->connector_id;
	o->mode = *hdmi_mode(c);
	res = drmModeGetResources(fd);
	for (i = 0; res && i < c->count_encoders && !o->crtc; i++) {
		drmModeEncoder *e = drmModeGetEncoder(fd, c->encoders[i]);

		for (k = 0; e && k < res->count_crtcs && !o->crtc; k++)
			if (e->possible_crtcs & (1u << k)) { o->crtc = res->crtcs[k]; o->pipe = k; }
		drmModeFreeEncoder(e);
	}
	drmModeFreeResources(res);
	drmModeFreeConnector(c);
	*why = "no display controller";
	if (!o->crtc) return false;

	*why = "no surface";
	eglGetConfigAttrib(dpy, config, EGL_NATIVE_VISUAL_ID, &format);
	o->surface = gbm_surface_create(gbm, o->mode.hdisplay, o->mode.vdisplay, (uint32_t)format,
	                                GBM_BO_USE_SCANOUT | GBM_BO_USE_RENDERING);
	if (o->surface)
		o->egl = eglCreateWindowSurface(dpy, config, (EGLNativeWindowType)o->surface, NULL);
	if (o->egl == EGL_NO_SURFACE) { hdmi_out_close(o); return false; }

	o->w = o->mode.hdisplay;
	o->h = o->w * ph / pw;
	if (o->h > o->mode.vdisplay) {
		o->h = o->mode.vdisplay;
		o->w = o->h * pw / ph;
	}
	o->x = (o->mode.hdisplay - o->w) / 2;
	o->y = (o->mode.vdisplay - o->h) / 2;
	o->up = true;
	return true;
}

static void hdmi_vblank(const struct hdmi_out *o)
{
	drmVBlank v;

	memset(&v, 0, sizeof v);
	v.request.type = DRM_VBLANK_RELATIVE;
	if (o->pipe == 1)     v.request.type |= DRM_VBLANK_SECONDARY;
	else if (o->pipe > 1) v.request.type |= (o->pipe << DRM_VBLANK_HIGH_CRTC_SHIFT) &
	                                        DRM_VBLANK_HIGH_CRTC_MASK;
	v.request.sequence = 1;
	drmWaitVBlank(o->fd, &v);
}

/* What was just swapped, on the screen. No event is asked for, because the
 * launcher's DRM events are SDL's to read: a flip is refused as busy until the
 * one before it is on the screen, and that is the answer. So the frame before
 * the last is free once a flip is taken, and waiting for the refusals to end
 * is what paces a game. A mode-set for the first frame after the display
 * changed hands: with the mode already right it is a flip that waits, and it
 * takes a framebuffer of any format. */
static bool hdmi_out_show(struct hdmi_out *o)
{
	struct gbm_bo *bo = gbm_surface_lock_front_buffer(o->surface);
	uint32_t fb, handles[4] = { 0 }, pitches[4] = { 0 }, offsets[4] = { 0 };
	int ret = -1, tries = 0;

	if (!bo) return false;
	fb = (uint32_t)(uintptr_t)gbm_bo_get_user_data(bo);
	if (!fb) {
		handles[0] = gbm_bo_get_handle(bo).u32;
		pitches[0] = gbm_bo_get_stride(bo);
		if (drmModeAddFB2(o->fd, gbm_bo_get_width(bo), gbm_bo_get_height(bo),
		                  gbm_bo_get_format(bo), handles, pitches, offsets, &fb, 0)) {
			gbm_surface_release_buffer(o->surface, bo);
			return false;
		}
		gbm_bo_set_user_data(bo, (void *)(uintptr_t)fb, hdmi_bo_destroyed);
	}
	if (o->lit)
		while ((ret = drmModePageFlip(o->fd, o->crtc, fb, 0, NULL)) != 0 &&
		       errno == EBUSY && tries++ < 5)
			hdmi_vblank(o);
	if (ret != 0) {
		ret = drmModeSetCrtc(o->fd, o->crtc, fb, 0, 0, &o->connector, 1, &o->mode);
		if (ret != 0) {
			o->lit = false;
			gbm_surface_release_buffer(o->surface, bo);
			return false;
		}
		o->lit = true;
	}
	if (o->before) gbm_surface_release_buffer(o->surface, o->before);
	o->before = o->shown;
	o->shown = bo;
	return true;
}

#endif
