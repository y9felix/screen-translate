#define _GNU_SOURCE

#include <cairo/cairo.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>

#include "virtual-keyboard-unstable-v1-client-protocol.h"
#include "wlr-layer-shell-unstable-v1-client-protocol.h"

#define SHMNAME "screen-translate-shm"

#ifndef VERSION
#define VERSION "1.0.3"
#endif

struct buffer {
	struct wl_buffer *wlbuf;
	void *data;
	size_t size;
	int width;
	int height;
};

struct overlay {
	struct wl_display *display;
	struct wl_registry *registry;
	struct wl_compositor *compositor;
	struct wl_shm *shm;
	struct zwlr_layer_shell_v1 *layer_shell;
	struct zwp_virtual_keyboard_manager_v1 *vk_mgr;
	struct zwp_virtual_keyboard_v1 *vk;
	struct wl_seat *seat;
	struct wl_surface *surface;
	struct zwlr_layer_surface_v1 *layer_surface;
	struct wl_keyboard *keyboard;
	struct wl_pointer *pointer;
	struct xkb_context *xkb_ctx;
	struct xkb_keymap *xkb_map;
	struct xkb_state *xkb_st;
	cairo_surface_t *orig_surf;
	cairo_surface_t *trans_surf;
	struct buffer win_buf;
	int show_trans;
	int failed;
	int running;
	int vk_keymap_set;
};

const struct wl_interface xdg_popup_interface;

static volatile sig_atomic_t terminate_requested;
static volatile sig_atomic_t reload_requested;
static volatile sig_atomic_t failed_requested;

static void
usage(void)
{
	fprintf(stderr, "usage: %s [-hv] orig.png [trans.png]\n", program_invocation_short_name);
	exit(1);
}

static void
sig_handler(int sig)
{
	if (sig == SIGUSR1)
		reload_requested = 1;
	else if (sig == SIGUSR2)
		failed_requested = 1;
	else
		terminate_requested = 1;
}

static int64_t
now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void
destroy_shm_buffer(struct buffer *buf)
{
	if (buf->wlbuf) {
		wl_buffer_destroy(buf->wlbuf);
		buf->wlbuf = NULL;
	}
	if (buf->data) {
		munmap(buf->data, buf->size);
		buf->data = NULL;
	}
	buf->size = 0;
	buf->width = 0;
	buf->height = 0;
}

static int
create_shm_buffer(struct wl_shm *shm, int width, int height, struct buffer *buf)
{
	struct wl_shm_pool *pool;
	struct wl_buffer *wlbuf;
	void *data;
	size_t sz;
	int fd;

	if (width <= 0 || height <= 0 || width > INT_MAX / 4)
		return -1;
	if ((size_t)height > (size_t)INT32_MAX / ((size_t)width * 4))
		return -1;
	sz = (size_t)width * (size_t)height * 4;
	if ((fd = memfd_create(SHMNAME, MFD_CLOEXEC)) < 0)
		return -1;
	if (ftruncate(fd, (off_t)sz) < 0)
		goto close_fd;
	data = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (data == MAP_FAILED)
		goto close_fd;
	if (!(pool = wl_shm_create_pool(shm, fd, (int32_t)sz)))
		goto unmap_data;
	wlbuf = wl_shm_pool_create_buffer(pool, 0, width, height, width * 4, WL_SHM_FORMAT_ARGB8888);
	wl_shm_pool_destroy(pool);
	close(fd);
	if (!wlbuf) {
		munmap(data, sz);
		return -1;
	}
	buf->data = data;
	buf->wlbuf = wlbuf;
	buf->size = sz;
	buf->width = width;
	buf->height = height;
	return 0;

unmap_data:
	munmap(data, sz);
close_fd:
	close(fd);
	return -1;
}

static void
unmap_surface(struct overlay *ov)
{
	if (!ov->layer_surface && !ov->surface)
		return;
	if (ov->layer_surface) {
		zwlr_layer_surface_v1_destroy(ov->layer_surface);
		ov->layer_surface = NULL;
	}
	if (ov->surface) {
		wl_surface_destroy(ov->surface);
		ov->surface = NULL;
	}
	if (ov->display)
		wl_display_roundtrip(ov->display);
}

static cairo_surface_t *
load_png(const char *path)
{
	cairo_surface_t *s;

	if (!path || !(s = cairo_image_surface_create_from_png(path)))
		return NULL;
	if (cairo_surface_status(s) != CAIRO_STATUS_SUCCESS) {
		cairo_surface_destroy(s);
		return NULL;
	}
	return s;
}

static void
load_trans(struct overlay *ov, const char *path)
{
	cairo_surface_t *s;

	if ((s = load_png(path))) {
		if (ov->trans_surf)
			cairo_surface_destroy(ov->trans_surf);
		ov->trans_surf = s;
		ov->show_trans = 1;
		ov->failed = 0;
	}
}

static void
draw_status(cairo_t *cr, int width, int failed)
{
	cairo_text_extents_t ext;
	const char *msg;
	double box_w, x;

	msg = failed ? "Couldn't translate" : "Translating...";
	cairo_select_font_face(cr, "sans-serif", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
	cairo_set_font_size(cr, 16.0);
	cairo_text_extents(cr, msg, &ext);

	box_w = ext.width + 40.0;
	x = (width - box_w) / 2.0;

	cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 0.75);
	cairo_rectangle(cr, x, 24.0, box_w, 40.0);
	cairo_fill(cr);

	cairo_set_source_rgb(cr, 1.0, 1.0, 1.0);
	cairo_move_to(cr, x + 20.0, 49.0);
	cairo_show_text(cr, msg);
}

static void
render(struct overlay *ov)
{
	cairo_surface_t *src;
	cairo_surface_t *target;
	cairo_t *cr;
	int h, w;

	if (!ov->win_buf.data || !ov->surface)
		return;

	target = cairo_image_surface_create_for_data((unsigned char *)ov->win_buf.data, CAIRO_FORMAT_ARGB32, ov->win_buf.width, ov->win_buf.height, ov->win_buf.width * 4);
	cr = cairo_create(target);

	cairo_set_source_rgb(cr, 0.0, 0.0, 0.0);
	cairo_paint(cr);

	src = (ov->show_trans && ov->trans_surf) ? ov->trans_surf : ov->orig_surf;
	if (src) {
		w = cairo_image_surface_get_width(src);
		h = cairo_image_surface_get_height(src);
		if (w > 0 && h > 0) {
			cairo_save(cr);
			cairo_scale(cr, (double)ov->win_buf.width / (double)w, (double)ov->win_buf.height / (double)h);
			cairo_set_source_surface(cr, src, 0.0, 0.0);
			cairo_paint(cr);
			cairo_restore(cr);
		}
	}

	if (!ov->trans_surf)
		draw_status(cr, ov->win_buf.width, ov->failed);

	cairo_surface_flush(target);
	cairo_destroy(cr);
	cairo_surface_destroy(target);

	wl_surface_attach(ov->surface, ov->win_buf.wlbuf, 0, 0);
	wl_surface_damage(ov->surface, 0, 0, ov->win_buf.width, ov->win_buf.height);
	wl_surface_commit(ov->surface);
}

static void
ls_closed(void *data, struct zwlr_layer_surface_v1 *ls)
{
	struct overlay *ov;

	(void)ls;
	ov = data;
	ov->running = 0;
}

static void
ls_configure(void *data, struct zwlr_layer_surface_v1 *ls, uint32_t serial, uint32_t width, uint32_t height)
{
	struct overlay *ov;

	ov = data;
	zwlr_layer_surface_v1_ack_configure(ls, serial);
	if (!width || !height || width > INT_MAX || height > INT_MAX)
		return;
	if (ov->win_buf.width != (int)width || ov->win_buf.height != (int)height || !ov->win_buf.wlbuf) {
		destroy_shm_buffer(&ov->win_buf);
		if (create_shm_buffer(ov->shm, (int)width, (int)height, &ov->win_buf) < 0)
			errx(1, "create_shm_buffer failed");
	}
	render(ov);
}

static void
ptr_axis(void *data, struct wl_pointer *pt, uint32_t time, uint32_t axis, wl_fixed_t val)
{
	(void)data;
	(void)pt;
	(void)time;
	(void)axis;
	(void)val;
}

static void
ptr_button(void *data, struct wl_pointer *pt, uint32_t serial, uint32_t time, uint32_t button, uint32_t state)
{
	struct overlay *ov;

	(void)pt;
	(void)serial;
	(void)time;
	(void)button;
	ov = data;
	if (state == WL_POINTER_BUTTON_STATE_PRESSED) {
		unmap_surface(ov);
		ov->running = 0;
	}
}

static void
ptr_enter(void *data, struct wl_pointer *pt, uint32_t serial, struct wl_surface *surf, wl_fixed_t sx, wl_fixed_t sy)
{
	(void)data;
	(void)pt;
	(void)serial;
	(void)surf;
	(void)sx;
	(void)sy;
}

static void
ptr_leave(void *data, struct wl_pointer *pt, uint32_t serial, struct wl_surface *surf)
{
	(void)data;
	(void)pt;
	(void)serial;
	(void)surf;
}

static void
ptr_motion(void *data, struct wl_pointer *pt, uint32_t time, wl_fixed_t sx, wl_fixed_t sy)
{
	(void)data;
	(void)pt;
	(void)time;
	(void)sx;
	(void)sy;
}

static void
kb_enter(void *data, struct wl_keyboard *kb, uint32_t serial, struct wl_surface *surf, struct wl_array *keys)
{
	(void)data;
	(void)kb;
	(void)serial;
	(void)surf;
	(void)keys;
}

static void
kb_keymap(void *data, struct wl_keyboard *kb, uint32_t format, int32_t fd, uint32_t size)
{
	struct overlay *ov;
	char *mapstr;

	(void)kb;
	ov = data;
	if (format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1) {
		close(fd);
		return;
	}
	if (ov->vk && !ov->vk_keymap_set) {
		ov->vk_keymap_set = 1;
		zwp_virtual_keyboard_v1_keymap(ov->vk, format, fd, size);
	}
	mapstr = mmap(NULL, size, PROT_READ, MAP_SHARED, fd, 0);
	if (mapstr == MAP_FAILED) {
		close(fd);
		return;
	}
	if (ov->xkb_st) {
		xkb_state_unref(ov->xkb_st);
		ov->xkb_st = NULL;
	}
	if (ov->xkb_map) {
		xkb_keymap_unref(ov->xkb_map);
		ov->xkb_map = NULL;
	}
	ov->xkb_map = xkb_keymap_new_from_string(ov->xkb_ctx, mapstr, XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
	munmap(mapstr, size);
	close(fd);
	if (ov->xkb_map)
		ov->xkb_st = xkb_state_new(ov->xkb_map);
}

static void
kb_leave(void *data, struct wl_keyboard *kb, uint32_t serial, struct wl_surface *surf)
{
	(void)data;
	(void)kb;
	(void)serial;
	(void)surf;
}

static void
kb_modifiers(void *data, struct wl_keyboard *kb, uint32_t serial, uint32_t depressed, uint32_t latched, uint32_t locked, uint32_t group)
{
	struct overlay *ov;

	(void)kb;
	(void)serial;
	ov = data;
	if (ov->xkb_st)
		xkb_state_update_mask(ov->xkb_st, depressed, latched, locked, 0, 0, group);
	if (ov->vk)
		zwp_virtual_keyboard_v1_modifiers(ov->vk, depressed, latched, locked, group);
}

static void
kb_repeat_info(void *data, struct wl_keyboard *kb, int32_t rate, int32_t delay)
{
	(void)data;
	(void)kb;
	(void)rate;
	(void)delay;
}

static void
kb_key(void *data, struct wl_keyboard *kb, uint32_t serial, uint32_t time, uint32_t key, uint32_t state)
{
	struct overlay *ov;
	xkb_keysym_t sym;

	(void)kb;
	(void)serial;
	ov = data;
	if (state != WL_KEYBOARD_KEY_STATE_PRESSED || !ov->xkb_st)
		return;
	sym = xkb_state_key_get_one_sym(ov->xkb_st, key + 8);
	if (!ov->failed && (sym == XKB_KEY_space || sym == XKB_KEY_Tab)) {
		ov->show_trans = !ov->show_trans;
		render(ov);
		return;
	}
	unmap_surface(ov);
	if (sym != XKB_KEY_Escape && sym != XKB_KEY_q && sym != XKB_KEY_Q && ov->vk) {
		zwp_virtual_keyboard_v1_key(ov->vk, time, key, WL_KEYBOARD_KEY_STATE_PRESSED);
		zwp_virtual_keyboard_v1_key(ov->vk, time, key, WL_KEYBOARD_KEY_STATE_RELEASED);
		wl_display_roundtrip(ov->display);
	}
	ov->running = 0;
}

static void
cleanup(struct overlay *ov)
{
	unmap_surface(ov);
	destroy_shm_buffer(&ov->win_buf);
	if (ov->orig_surf)
		cairo_surface_destroy(ov->orig_surf);
	if (ov->trans_surf)
		cairo_surface_destroy(ov->trans_surf);
	if (ov->vk)
		zwp_virtual_keyboard_v1_destroy(ov->vk);
	if (ov->vk_mgr)
		zwp_virtual_keyboard_manager_v1_destroy(ov->vk_mgr);
	if (ov->keyboard)
		wl_keyboard_destroy(ov->keyboard);
	if (ov->pointer)
		wl_pointer_destroy(ov->pointer);
	if (ov->seat)
		wl_seat_destroy(ov->seat);
	if (ov->layer_shell)
		zwlr_layer_shell_v1_destroy(ov->layer_shell);
	if (ov->shm)
		wl_shm_destroy(ov->shm);
	if (ov->compositor)
		wl_compositor_destroy(ov->compositor);
	if (ov->registry)
		wl_registry_destroy(ov->registry);
	if (ov->xkb_st)
		xkb_state_unref(ov->xkb_st);
	if (ov->xkb_map)
		xkb_keymap_unref(ov->xkb_map);
	if (ov->xkb_ctx)
		xkb_context_unref(ov->xkb_ctx);
	if (ov->display)
		wl_display_disconnect(ov->display);
}

static void
seat_name(void *data, struct wl_seat *s, const char *name)
{
	(void)data;
	(void)s;
	(void)name;
}

static void
seat_capabilities(void *data, struct wl_seat *s, uint32_t caps)
{
	static const struct wl_keyboard_listener kb_listener = {
		.keymap = kb_keymap,
		.enter = kb_enter,
		.leave = kb_leave,
		.key = kb_key,
		.modifiers = kb_modifiers,
		.repeat_info = kb_repeat_info,
	};
	static const struct wl_pointer_listener pointer_listener = {
		.enter = ptr_enter,
		.leave = ptr_leave,
		.motion = ptr_motion,
		.button = ptr_button,
		.axis = ptr_axis,
	};
	struct overlay *ov;

	ov = data;
	if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !ov->keyboard) {
		ov->keyboard = wl_seat_get_keyboard(s);
		wl_keyboard_add_listener(ov->keyboard, &kb_listener, ov);
	} else if (!(caps & WL_SEAT_CAPABILITY_KEYBOARD) && ov->keyboard) {
		wl_keyboard_destroy(ov->keyboard);
		ov->keyboard = NULL;
	}

	if ((caps & WL_SEAT_CAPABILITY_POINTER) && !ov->pointer) {
		ov->pointer = wl_seat_get_pointer(s);
		wl_pointer_add_listener(ov->pointer, &pointer_listener, ov);
	} else if (!(caps & WL_SEAT_CAPABILITY_POINTER) && ov->pointer) {
		wl_pointer_destroy(ov->pointer);
		ov->pointer = NULL;
	}
}

static void
reg_global_remove(void *data, struct wl_registry *reg, uint32_t name)
{
	(void)data;
	(void)reg;
	(void)name;
}

static void
reg_global(void *data, struct wl_registry *reg, uint32_t name, const char *iface, uint32_t version)
{
	static const struct wl_seat_listener seat_listener = {
		.capabilities = seat_capabilities,
		.name = seat_name,
	};
	struct overlay *ov;

	(void)version;
	ov = data;
	if (strcmp(iface, wl_compositor_interface.name) == 0 && !ov->compositor) {
		ov->compositor = wl_registry_bind(reg, name, &wl_compositor_interface, 4);
	} else if (strcmp(iface, wl_shm_interface.name) == 0 && !ov->shm) {
		ov->shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
	} else if (strcmp(iface, zwlr_layer_shell_v1_interface.name) == 0 && !ov->layer_shell) {
		ov->layer_shell = wl_registry_bind(reg, name, &zwlr_layer_shell_v1_interface, 1);
	} else if (strcmp(iface, zwp_virtual_keyboard_manager_v1_interface.name) == 0 && !ov->vk_mgr) {
		ov->vk_mgr = wl_registry_bind(reg, name, &zwp_virtual_keyboard_manager_v1_interface, 1);
	} else if (strcmp(iface, wl_seat_interface.name) == 0 && !ov->seat) {
		ov->seat = wl_registry_bind(reg, name, &wl_seat_interface, 1);
		wl_seat_add_listener(ov->seat, &seat_listener, ov);
	}
}

static void
init_wayland(struct overlay *ov)
{
	static const struct zwlr_layer_surface_v1_listener layer_listener = {
		.configure = ls_configure,
		.closed = ls_closed,
	};
	static const struct wl_registry_listener reg_listener = {
		.global = reg_global,
		.global_remove = reg_global_remove,
	};

	if (!(ov->display = wl_display_connect(NULL)))
		errx(1, "wl_display_connect failed");
	if (!(ov->xkb_ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS)))
		errx(1, "xkb_context_new failed");

	ov->registry = wl_display_get_registry(ov->display);
	wl_registry_add_listener(ov->registry, &reg_listener, ov);
	wl_display_roundtrip(ov->display);

	if (!ov->compositor || !ov->shm || !ov->layer_shell)
		errx(1, "missing required wayland globals");

	if (ov->vk_mgr && ov->seat)
		ov->vk = zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(ov->vk_mgr, ov->seat);
	if (!(ov->surface = wl_compositor_create_surface(ov->compositor)))
		errx(1, "wl_compositor_create_surface failed");

	ov->layer_surface = zwlr_layer_shell_v1_get_layer_surface(ov->layer_shell, ov->surface, NULL, ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "screen-translate");
	if (!ov->layer_surface)
		errx(1, "zwlr_layer_shell_v1_get_layer_surface failed");

	zwlr_layer_surface_v1_set_anchor(ov->layer_surface, ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
	zwlr_layer_surface_v1_set_exclusive_zone(ov->layer_surface, -1);
	zwlr_layer_surface_v1_set_keyboard_interactivity(ov->layer_surface, ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE);
	zwlr_layer_surface_v1_add_listener(ov->layer_surface, &layer_listener, ov);
	wl_surface_commit(ov->surface);
}

static int
poll_wayland(struct wl_display *display, const struct timespec *timeout, const sigset_t *sigmask)
{
	struct pollfd pfd;
	int ret;

	while (wl_display_prepare_read(display) < 0) {
		if (wl_display_dispatch_pending(display) < 0)
			return -1;
	}
	if (wl_display_flush(display) < 0 && errno != EAGAIN) {
		wl_display_cancel_read(display);
		return -1;
	}

	pfd.fd = wl_display_get_fd(display);
	pfd.events = POLLIN;
	pfd.revents = 0;
	ret = ppoll(&pfd, 1, timeout, sigmask);
	if (ret > 0) {
		if (wl_display_read_events(display) < 0 || wl_display_dispatch_pending(display) < 0)
			return -1;
		return 0;
	}
	wl_display_cancel_read(display);
	if (ret < 0 && errno != EINTR)
		return -1;
	return 0;
}

static void
run_loop(struct overlay *ov, const char *trans_path)
{
	struct timespec ts;
	struct timespec *tsp;
	sigset_t mask, orig, unblock;
	int64_t deadline, now, rem;

	sigemptyset(&mask);
	sigaddset(&mask, SIGUSR1);
	sigaddset(&mask, SIGUSR2);
	sigaddset(&mask, SIGTERM);
	sigaddset(&mask, SIGINT);
	sigprocmask(SIG_BLOCK, &mask, &orig);
	unblock = orig;
	sigdelset(&unblock, SIGUSR1);
	sigdelset(&unblock, SIGUSR2);
	sigdelset(&unblock, SIGTERM);
	sigdelset(&unblock, SIGINT);

	deadline = ov->trans_surf ? -1 : now_ms() + 5000;
	while (ov->running && !terminate_requested) {
		if (reload_requested) {
			reload_requested = 0;
			load_trans(ov, trans_path);
			deadline = ov->trans_surf ? -1 : deadline;
			render(ov);
		}
		now = now_ms();
		if (!ov->trans_surf && !ov->failed && (failed_requested || now >= deadline)) {
			failed_requested = 0;
			ov->failed = 1;
			deadline = now + 1200;
			render(ov);
		}
		if (ov->failed && now >= deadline) {
			unmap_surface(ov);
			break;
		}
		if (deadline < 0) {
			tsp = NULL;
		} else {
			rem = deadline > now ? deadline - now : 0;
			ts.tv_sec = rem / 1000;
			ts.tv_nsec = (rem % 1000) * 1000000L;
			tsp = &ts;
		}
		if (poll_wayland(ov->display, tsp, &unblock) < 0)
			break;
	}

	sigprocmask(SIG_SETMASK, &orig, NULL);
}

int
main(int argc, char *argv[])
{
	struct overlay ov;
	struct sigaction sa;
	const char *orig_path;
	const char *trans_path;
	int ch;

	while ((ch = getopt(argc, argv, "hv")) >= 0) {
		switch (ch) {
		case 'h':
			usage();
			break;
		case 'v':
			puts("screen-translate-overlay-" VERSION);
			return 0;
		default:
			usage();
		}
	}
	argc -= optind;
	argv += optind;
	if (!argc || argc > 2)
		usage();

	orig_path = argv[0];
	trans_path = (argc > 1) ? argv[1] : NULL;

	memset(&ov, 0, sizeof(ov));
	ov.running = 1;
	if (!(ov.orig_surf = load_png(orig_path)))
		errx(1, "failed to load %s", orig_path);
	if (trans_path)
		load_trans(&ov, trans_path);

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = sig_handler;
	sigemptyset(&sa.sa_mask);
	sigaction(SIGUSR1, &sa, NULL);
	sigaction(SIGUSR2, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGINT, &sa, NULL);

	init_wayland(&ov);
	run_loop(&ov, trans_path);
	cleanup(&ov);
	return 0;
}
