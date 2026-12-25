// SPDX-License-Identifier: MIT
// pdglwin: a turning GLES2 triangle in an ordinary Wayland window, with the driver's name and the frame rate on stdout
// pdglwin [width height [seconds [interval]]]: 640 480, no end, and swap interval 1. Interval 0 measures without the display

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <wayland-client.h>
#include <wayland-egl.h>
#include "xdg-decoration-v1-client-protocol.h"
#include "xdg-shell-client-protocol.h"

static struct {
	struct wl_compositor *compositor;
	struct xdg_wm_base *shell;
	struct zxdg_decoration_manager_v1 *decorations;
	struct wl_egl_window *egl;
	int width, height, configured, closed;
} win = { .width = 640, .height = 480 };

static const char vertex[] =
	"attribute vec2 pos; attribute vec3 col; uniform vec2 turn; varying vec3 v;\n"
	"void main() { v = col; gl_Position = vec4(pos.x * turn.x - pos.y * turn.y, pos.x * turn.y + pos.y * turn.x, 0.0, 1.0); }\n";
static const char fragment[] =
	"precision mediump float; varying vec3 v;\n"
	"void main() { gl_FragColor = vec4(v, 1.0); }\n";

static void ping(void *data, struct xdg_wm_base *shell, uint32_t serial) { xdg_wm_base_pong(shell, serial); }
static const struct xdg_wm_base_listener shell_listener = { ping };

static void global(void *data, struct wl_registry *r, uint32_t name, const char *interface, uint32_t version)
{
	if (!strcmp(interface, wl_compositor_interface.name))
		win.compositor = wl_registry_bind(r, name, &wl_compositor_interface, 4);
	else if (!strcmp(interface, xdg_wm_base_interface.name)) {
		win.shell = wl_registry_bind(r, name, &xdg_wm_base_interface, 1);
		xdg_wm_base_add_listener(win.shell, &shell_listener, NULL);
	} else if (!strcmp(interface, zxdg_decoration_manager_v1_interface.name))
		win.decorations = wl_registry_bind(r, name, &zxdg_decoration_manager_v1_interface, 1);
}
static void global_remove(void *data, struct wl_registry *r, uint32_t name) { }
static const struct wl_registry_listener registry_listener = { global, global_remove };

static void surface_configure(void *data, struct xdg_surface *s, uint32_t serial)
{
	xdg_surface_ack_configure(s, serial);
	win.configured = 1;
}
static const struct xdg_surface_listener surface_listener = { surface_configure };

static void toplevel_configure(void *data, struct xdg_toplevel *t, int32_t w, int32_t h, struct wl_array *states)
{
	if (w > 0 && h > 0 && (w != win.width || h != win.height)) {
		win.width = w;
		win.height = h;
		if (win.egl)
			wl_egl_window_resize(win.egl, w, h, 0, 0);
	}
}
static void toplevel_close(void *data, struct xdg_toplevel *t) { win.closed = 1; }
static const struct xdg_toplevel_listener toplevel_listener = { toplevel_configure, toplevel_close };

static GLuint shader(GLenum type, const char *source)
{
	GLuint s = glCreateShader(type);
	GLint ok = 0;
	char log[512];

	glShaderSource(s, 1, &source, NULL);
	glCompileShader(s);
	glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
	if (!ok) {
		glGetShaderInfoLog(s, sizeof(log), NULL, log);
		printf("pdglwin: %s\n", log);
		exit(1);
	}
	return s;
}

static double now(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

int main(int argc, char **argv)
{
	static const EGLint config_attribs[] = { EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
		EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_NONE };
	static const EGLint context_attribs[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
	// x, y, red, green, blue: the red corner starts bottom left, the yellow one on top
	static const GLfloat corners[] = { -0.6f, -0.5f, 1, 0, 0, 0.6f, -0.5f, 0, 1, 0, 0, 0.7f, 1, 1, 0 };
	double seconds = argc > 3 ? atof(argv[3]) : 0, began, since;
	int interval = argc > 4 ? atoi(argv[4]) : 1;
	unsigned frames = 0, total = 0;
	EGLConfig config;
	EGLint n = 0;

	setvbuf(stdout, NULL, _IOLBF, 0);
	if (argc > 2) {
		win.width = atoi(argv[1]);
		win.height = atoi(argv[2]);
	}
	struct wl_display *display = wl_display_connect(NULL);
	if (!display) {
		printf("pdglwin: no Wayland display\n");
		return 1;
	}
	wl_registry_add_listener(wl_display_get_registry(display), &registry_listener, NULL);
	wl_display_roundtrip(display);
	if (!win.compositor || !win.shell) {
		printf("pdglwin: no window shell\n");
		return 1;
	}

	EGLDisplay egl = eglGetPlatformDisplay(EGL_PLATFORM_WAYLAND_KHR, display, NULL);
	if (egl == EGL_NO_DISPLAY || !eglInitialize(egl, NULL, NULL) || !eglBindAPI(EGL_OPENGL_ES_API) ||
	    !eglChooseConfig(egl, config_attribs, &config, 1, &n) || n < 1) {
		printf("pdglwin: no EGL display for the window, 0x%x\n", eglGetError());
		return 1;
	}
	struct wl_surface *surface = wl_compositor_create_surface(win.compositor);
	struct xdg_surface *xdg = xdg_wm_base_get_xdg_surface(win.shell, surface);
	struct xdg_toplevel *toplevel = xdg_surface_get_toplevel(xdg);
	xdg_surface_add_listener(xdg, &surface_listener, NULL);
	xdg_toplevel_add_listener(toplevel, &toplevel_listener, NULL);
	xdg_toplevel_set_title(toplevel, "pdglwin");
	if (win.decorations)
		zxdg_toplevel_decoration_v1_set_mode(
		    zxdg_decoration_manager_v1_get_toplevel_decoration(win.decorations, toplevel),
		    ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
	wl_surface_commit(surface);
	while (!win.configured && wl_display_dispatch(display) >= 0)
		;
	win.egl = wl_egl_window_create(surface, win.width, win.height);
	EGLSurface target = eglCreateWindowSurface(egl, config, (EGLNativeWindowType)win.egl, NULL);
	EGLContext context = eglCreateContext(egl, config, EGL_NO_CONTEXT, context_attribs);
	if (target == EGL_NO_SURFACE || context == EGL_NO_CONTEXT || !eglMakeCurrent(egl, target, target, context)) {
		printf("pdglwin: no context for the window, 0x%x\n", eglGetError());
		return 1;
	}
	eglSwapInterval(egl, interval);
	printf("pdglwin: GL_RENDERER %s\npdglwin: GL_VERSION %s\n", glGetString(GL_RENDERER), glGetString(GL_VERSION));

	GLuint program = glCreateProgram();
	glAttachShader(program, shader(GL_VERTEX_SHADER, vertex));
	glAttachShader(program, shader(GL_FRAGMENT_SHADER, fragment));
	glBindAttribLocation(program, 0, "pos");
	glBindAttribLocation(program, 1, "col");
	glLinkProgram(program);
	glUseProgram(program);
	GLint turn = glGetUniformLocation(program, "turn");
	glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 5 * sizeof(GLfloat), corners);
	glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 5 * sizeof(GLfloat), corners + 2);
	glEnableVertexAttribArray(0);
	glEnableVertexAttribArray(1);

	began = since = now();
	while (!win.closed && (seconds <= 0 || now() - began < seconds)) {
		float angle = (float)(now() - began);

		glViewport(0, 0, win.width, win.height);
		glClearColor(0.05f, 0.1f, 0.35f, 1);
		glClear(GL_COLOR_BUFFER_BIT);
		glUniform2f(turn, cosf(angle), sinf(angle));
		glDrawArrays(GL_TRIANGLES, 0, 3);
		if (!eglSwapBuffers(egl, target)) {
			printf("pdglwin: no frame shown, 0x%x\n", eglGetError());
			return 1;
		}
		wl_display_dispatch_pending(display);
		frames++;
		total++;
		if (now() - since >= 5) {
			printf("pdglwin: %dx%d, %.1f frames a second\n", win.width, win.height, frames / (now() - since));
			since = now();
			frames = 0;
		}
	}
	printf("pdglwin: %u frames in %.1f s, glGetError 0x%x\n", total, now() - began, glGetError());
	return 0;
}
