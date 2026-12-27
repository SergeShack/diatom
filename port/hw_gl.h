/* Drawing on the GPU for a program that brings its own GL, shared by the ports
 * that have EGL: a context, one framebuffer for the program to draw into, and
 * a few textures its finished frames are copied to.
 *
 * The framebuffer keeps its name and its texture for as long as it is open: a
 * program may ask for the name once and count on what it drew last still being
 * there. So a finished frame is copied, and turned over on the way, as GL's
 * first row is the bottom one and the port's is the top.
 *
 * Everything here runs on the thread that opened it. The textures and the
 * fences are for the port's own context too, which shares with this one. */
#ifndef HW_GL_H
#define HW_GL_H

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define HW_GL_FRAMES 3

struct hw_gl {
	bool       up;
	EGLDisplay dpy;
	EGLContext ctx;
	int        w, h;                     /* of the framebuffer and of each texture */
	GLuint     fbo, color, depth;
	GLuint     out_fbo[HW_GL_FRAMES], out[HW_GL_FRAMES];
	GLsync     fence[HW_GL_FRAMES];
};

/* A context of `dpy`, sharing with `share`, current on this thread with no
 * surface. */
static bool hw_gl_open(struct hw_gl *g, EGLDisplay dpy, EGLConfig config,
                       EGLContext share, int major, int minor)
{
	const EGLint attribs[] = {
		EGL_CONTEXT_MAJOR_VERSION, major, EGL_CONTEXT_MINOR_VERSION, minor, EGL_NONE
	};

	memset(g, 0, sizeof *g);
	g->dpy = dpy;
	eglBindAPI(EGL_OPENGL_ES_API);       /* per thread */
	g->ctx = eglCreateContext(dpy, config, share, attribs);
	if (g->ctx == EGL_NO_CONTEXT) return false;
	if (!eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, g->ctx)) {
		eglDestroyContext(dpy, g->ctx);
		g->ctx = EGL_NO_CONTEXT;
		return false;
	}
	g->up = true;
	return true;
}

static GLuint hw_gl_texture(int w, int h)
{
	GLuint t;

	glGenTextures(1, &t);
	glBindTexture(GL_TEXTURE_2D, t);
	glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, w, h);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	/* What is left in alpha is the program's business, not the screen's */
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_A, GL_ONE);
	return t;
}

/* The framebuffer, cleared, with depth and stencil */
static bool hw_gl_target(struct hw_gl *g, int w, int h)
{
	bool ok;
	int i;

	if (!g->up || g->fbo || w <= 0 || h <= 0) return false;
	g->w = w;
	g->h = h;
	for (i = 0; i < HW_GL_FRAMES; i++) {
		g->out[i] = hw_gl_texture(w, h);
		glGenFramebuffers(1, &g->out_fbo[i]);
		glBindFramebuffer(GL_FRAMEBUFFER, g->out_fbo[i]);
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
		                       GL_TEXTURE_2D, g->out[i], 0);
	}
	g->color = hw_gl_texture(w, h);
	glGenRenderbuffers(1, &g->depth);
	glBindRenderbuffer(GL_RENDERBUFFER, g->depth);
	glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, w, h);
	glGenFramebuffers(1, &g->fbo);
	glBindFramebuffer(GL_FRAMEBUFFER, g->fbo);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g->color, 0);
	glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT,
	                          GL_RENDERBUFFER, g->depth);
	ok = glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
	glClearColor(0, 0, 0, 1);
	glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
	glBindTexture(GL_TEXTURE_2D, 0);
	glBindRenderbuffer(GL_RENDERBUFFER, 0);
	glBindFramebuffer(GL_FRAMEBUFFER, 0);
	return ok;
}

/* Copy the finished frame, the bottom-left `w` by `h`, to texture `i`, top row
 * first, and leave a fence behind it. The wait is for the copy before the last
 * into the same texture: it is what holds a program back that draws faster
 * than the GPU does. What the program had bound is left as it was. */
static void hw_gl_take(struct hw_gl *g, int i, int w, int h)
{
	GLint rd = 0, dr = 0;
	GLboolean scissor = glIsEnabled(GL_SCISSOR_TEST);

	if (g->fence[i]) {
		glClientWaitSync(g->fence[i], GL_SYNC_FLUSH_COMMANDS_BIT, 1000000000ull);
		glDeleteSync(g->fence[i]);
	}
	glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &rd);
	glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &dr);
	if (scissor) glDisable(GL_SCISSOR_TEST);
	glBindFramebuffer(GL_READ_FRAMEBUFFER, g->fbo);
	glBindFramebuffer(GL_DRAW_FRAMEBUFFER, g->out_fbo[i]);
	glBlitFramebuffer(0, 0, w, h, 0, h, w, 0, GL_COLOR_BUFFER_BIT, GL_NEAREST);
	glBindFramebuffer(GL_READ_FRAMEBUFFER, (GLuint)rd);
	glBindFramebuffer(GL_DRAW_FRAMEBUFFER, (GLuint)dr);
	if (scissor) glEnable(GL_SCISSOR_TEST);
	g->fence[i] = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
	glFlush();                           /* or the other context waits for nothing */
}

/* The last frame as pixels: XRGB8888, top row first, w * 4 bytes a row */
static bool hw_gl_read(struct hw_gl *g, int w, int h, uint32_t *out)
{
	GLint rd = 0, pbo = 0, align = 4, len = 0;
	int x, y;

	if (!g->fbo || w <= 0 || h <= 0 || w > g->w || h > g->h) return false;
	glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &rd);
	glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &pbo);
	glGetIntegerv(GL_PACK_ALIGNMENT, &align);
	glGetIntegerv(GL_PACK_ROW_LENGTH, &len);
	glBindFramebuffer(GL_READ_FRAMEBUFFER, g->fbo);
	glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
	glPixelStorei(GL_PACK_ALIGNMENT, 4);
	glPixelStorei(GL_PACK_ROW_LENGTH, 0);
	glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, out);
	glPixelStorei(GL_PACK_ROW_LENGTH, len);
	glPixelStorei(GL_PACK_ALIGNMENT, align);
	glBindBuffer(GL_PIXEL_PACK_BUFFER, (GLuint)pbo);
	glBindFramebuffer(GL_READ_FRAMEBUFFER, (GLuint)rd);

	for (y = 0; y < (h + 1) / 2; y++) {
		uint32_t *a = out + (size_t)y * (size_t)w;
		uint32_t *b = out + (size_t)(h - 1 - y) * (size_t)w;

		for (x = 0; x < w; x++) {
			uint32_t p = a[x], q = b[x];

			a[x] = (q & 0xff00) | (q & 0xff) << 16 | (q >> 16 & 0xff);
			b[x] = (p & 0xff00) | (p & 0xff) << 16 | (p >> 16 & 0xff);
		}
	}
	return true;
}

/* Nothing may be using the textures any more */
static void hw_gl_close(struct hw_gl *g)
{
	int i;

	if (!g->up) return;
	eglMakeCurrent(g->dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, g->ctx);
	for (i = 0; i < HW_GL_FRAMES; i++)
		if (g->fence[i]) glDeleteSync(g->fence[i]);
	glDeleteFramebuffers(HW_GL_FRAMES, g->out_fbo);
	glDeleteTextures(HW_GL_FRAMES, g->out);
	glDeleteFramebuffers(1, &g->fbo);
	glDeleteTextures(1, &g->color);
	glDeleteRenderbuffers(1, &g->depth);
	eglMakeCurrent(g->dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	eglDestroyContext(g->dpy, g->ctx);
	memset(g, 0, sizeof *g);
}

#endif /* HW_GL_H */
