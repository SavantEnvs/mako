// Fuzz mako's D-Bus server: the org.freedesktop.Notifications and
// fr.emersion.Mako interfaces, as any session-bus client can call them.
//
// Each input is decoded into a sequence of method calls (Notify with
// fuzzer-chosen strings, actions and hints incl. raw image-data,
// CloseNotification, DismissNotifications, InvokeAction, RestoreNotification,
// List*, SetMode(s), ...). They are sent by a real sd-bus client over a
// socketpair to a peer-to-peer sd-bus server on which mako's own vtables are
// registered with init_dbus_xdg()/init_dbus_mako(), i.e. the same handlers
// init_dbus() installs on the user bus. After the calls, every notification
// surface is rendered with render() into an in-memory cairo surface (the
// format/markup text path the compositor would show).
//
// No Wayland compositor is needed: with no outputs, set_dirty() returns
// before touching Wayland (wayland.c send_frame). The event loop's timer fd
// is left at -1 so timers are only listed, never armed.
//
// State: everything (config, bus pair, notifications, history, modes) is
// created and destroyed per input. The config is one of a few fixed configs
// selected by the first input byte; it contains no exec bindings.
// Kept across inputs on purpose: the fixed config files (read-only) and
// pango's default font map, which LLVMFuzzerInitialize creates once. Pango
// starts a "[pango] fontconfig" thread the first time the font map is used;
// doing that in LLVMFuzzerInitialize means no input starts a thread or pays
// the fontconfig load, so every input runs single-threaded the same way.
// The fonts come from the fixed configs, never from the input.
// The harness never sends image-path hints or a non-empty app_icon, so the
// daemon is not pointed at arbitrary files on the host; image-data (pixels
// in the message) is sent.
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cairo.h>
#include <pango/pangocairo.h>

#include "config.h"
#include "dbus.h"
#include "event-loop.h"
#include "mako.h"
#include "mode.h"
#include "notification.h"
#include "render.h"
#include "surface.h"

static const char *configs[] = {
	"",
	"max-visible=2\n"
	"history=1\n"
	"max-history=3\n"
	"group-by=app-name\n"
	"markup=1\n"
	"actions=1\n"
	"format=<b>%s</b> %a\\n%b %g %h %t %i\n"
	"[urgency=critical]\n"
	"border-color=#ff0000\n"
	"format=%s (%i)\n"
	"[grouped]\n"
	"format=(%g) <b>%s</b>\\n%b\n"
	"[mode=dnd]\n"
	"invisible=1\n"
	"[app-name=foo summary~=\"^x.*\"]\n"
	"default-timeout=5000\n"
	"anchor=bottom-left\n"
	"[hidden]\n"
	"format=(%h/%t)\n",
	"group-by=summary,app-name\n"
	"sort=+priority\n"
	"markup=0\n"
	"icons=1\n"
	"max-icon-size=16\n"
	"history=1\n"
	"[actionable=true]\n"
	"on-button-left=dismiss-group\n"
	"progress-color=over #00ff00\n"
	"[body~=\"b+\" urgency=low]\n"
	"border-size=3\n"
	"text-color=#123456\n"
	"[anchor=top-right]\n"
	"max-visible=1\n"
	"[category=net]\n"
	"output=eDP-1\n"
	"layer=overlay\n",
};
#define NCONFIGS (sizeof(configs) / sizeof(configs[0]))
static char config_paths[NCONFIGS][4096];

struct reader {
	const uint8_t *p;
	size_t n;
};

static uint8_t rd_u8(struct reader *r) {
	if (r->n == 0) {
		return 0;
	}
	r->n--;
	return *r->p++;
}

static uint32_t rd_u32(struct reader *r) {
	uint32_t v = 0;
	for (int i = 0; i < 4; i++) {
		v = (v << 8) | rd_u8(r);
	}
	return v;
}

// A length-prefixed string; sd-bus rejects invalid UTF-8 / embedded NUL, in
// which case the call is simply not sent.
static char *rd_str(struct reader *r, size_t max) {
	size_t len = rd_u8(r) % (max + 1);
	if (len > r->n) {
		len = r->n;
	}
	char *s = malloc(len + 1);
	memcpy(s, r->p, len);
	s[len] = '\0';
	r->p += len;
	r->n -= len;
	return s;
}

static void pump(sd_bus *srv, sd_bus *cli) {
	for (int i = 0; i < 256; i++) {
		int a = sd_bus_process(srv, NULL);
		int b = sd_bus_process(cli, NULL);
		if (a <= 0 && b <= 0) {
			sd_bus_flush(cli);
			a = sd_bus_process(srv, NULL);
			if (a <= 0) {
				break;
			}
		}
	}
}

static int append_notify(sd_bus_message *m, struct reader *r) {
	char *app_name = rd_str(r, 16);
	uint32_t replaces = rd_u8(r) % 8;
	char *summary = rd_str(r, 48);
	char *body = rd_str(r, 160);
	int ret = sd_bus_message_append(m, "susss", app_name, replaces, "",
		summary, body);
	free(app_name);
	free(summary);
	free(body);
	if (ret < 0) {
		return ret;
	}

	if ((ret = sd_bus_message_open_container(m, 'a', "s")) < 0) {
		return ret;
	}
	int nactions = rd_u8(r) % 4;
	static const char *keys[] = {"default", "a", "b"};
	for (int i = 0; i < nactions; i++) {
		uint8_t k = rd_u8(r);
		char *key = k < 3 ? strdup(keys[k]) : rd_str(r, 8);
		char *title = rd_str(r, 16);
		ret = sd_bus_message_append(m, "ss", key, title);
		free(key);
		free(title);
		if (ret < 0) {
			return ret;
		}
	}
	if ((ret = sd_bus_message_close_container(m)) < 0) {
		return ret;
	}

	if ((ret = sd_bus_message_open_container(m, 'a', "{sv}")) < 0) {
		return ret;
	}
	int nhints = rd_u8(r) % 6;
	for (int i = 0; i < nhints && ret >= 0; i++) {
		uint8_t h = rd_u8(r) % 11;
		char *s = NULL;
		switch (h) {
		case 0:
			ret = sd_bus_message_append(m, "{sv}", "urgency", "y", rd_u8(r));
			break;
		case 1:
			ret = sd_bus_message_append(m, "{sv}", "urgency", "u", rd_u32(r));
			break;
		case 2:
			ret = sd_bus_message_append(m, "{sv}", "urgency", "i", (int32_t)rd_u32(r));
			break;
		case 3:
			s = rd_str(r, 16);
			ret = sd_bus_message_append(m, "{sv}", "category", "s", s);
			break;
		case 4:
			s = rd_str(r, 16);
			ret = sd_bus_message_append(m, "{sv}", "desktop-entry", "s", s);
			break;
		case 5:
			ret = sd_bus_message_append(m, "{sv}", "value", "i", (int32_t)rd_u32(r));
			break;
		case 6:
			s = rd_str(r, 8);
			ret = sd_bus_message_append(m, "{sv}", "x-dunst-stack-tag", "s", s);
			break;
		case 7:
			s = rd_str(r, 8);
			ret = sd_bus_message_append(m, "{sv}",
				"x-canonical-private-synchronous", "s", s);
			break;
		case 8:
		case 9:
		case 10: {
			static const char *names[] = {"image-data", "image_data", "icon_data"};
			int32_t w = (int8_t)rd_u8(r), hgt = (int8_t)rd_u8(r);
			int32_t stride = (int16_t)(rd_u8(r) << 8 | rd_u8(r));
			int alpha = rd_u8(r) & 1;
			int32_t bps = (int8_t)rd_u8(r), ch = (int8_t)rd_u8(r);
			size_t len = (size_t)rd_u8(r) * 16;
			if (len > r->n) {
				len = r->n;
			}
			ret = sd_bus_message_open_container(m, 'e', "sv");
			if (ret >= 0) ret = sd_bus_message_append(m, "s", names[h - 8]);
			if (ret >= 0) ret = sd_bus_message_open_container(m, 'v', "(iiibiiay)");
			if (ret >= 0) ret = sd_bus_message_open_container(m, 'r', "iiibiiay");
			if (ret >= 0) ret = sd_bus_message_append(m, "iiibii", w, hgt, stride,
				alpha, bps, ch);
			if (ret >= 0) ret = sd_bus_message_append_array(m, 'y', r->p, len);
			r->p += len;
			r->n -= len;
			if (ret >= 0) ret = sd_bus_message_close_container(m);
			if (ret >= 0) ret = sd_bus_message_close_container(m);
			if (ret >= 0) ret = sd_bus_message_close_container(m);
			break;
		}
		}
		free(s);
	}
	if (ret < 0) {
		return ret;
	}
	if ((ret = sd_bus_message_close_container(m)) < 0) {
		return ret;
	}
	uint8_t t = rd_u8(r);
	int32_t timeout = t < 128 ? -1 : t < 192 ? 0 : (t - 191) * 1000;
	return sd_bus_message_append(m, "i", timeout);
}

static const char xdg_path[] = "/org/freedesktop/Notifications";
static const char xdg_iface[] = "org.freedesktop.Notifications";
static const char mako_path[] = "/fr/emersion/Mako";
static const char mako_iface[] = "fr.emersion.Mako";

static void send_one(sd_bus *srv, sd_bus *cli, struct reader *r) {
	uint8_t op = rd_u8(r) % 14;
	sd_bus_message *m = NULL;
	int ret;
	static const char *modes[] = {"default", "dnd", "x"};

#define CALL(path, iface, member) \
	ret = sd_bus_message_new_method_call(cli, &m, NULL, path, iface, member); \
	if (ret < 0) return;

	switch (op) {
	case 0: case 1: case 2: case 3:
		CALL(xdg_path, xdg_iface, "Notify");
		ret = append_notify(m, r);
		break;
	case 4:
		CALL(xdg_path, xdg_iface, "CloseNotification");
		ret = sd_bus_message_append(m, "u", (uint32_t)(rd_u8(r) % 8));
		break;
	case 5: {
		CALL(mako_path, mako_iface, "DismissNotifications");
		uint8_t f = rd_u8(r);
		ret = sd_bus_message_open_container(m, 'a', "{sv}");
		if (ret >= 0 && (f & 1)) ret = sd_bus_message_append(m, "{sv}", "id", "u", (uint32_t)(rd_u8(r) % 8));
		if (ret >= 0 && (f & 2)) ret = sd_bus_message_append(m, "{sv}", "group", "b", (f >> 4) & 1);
		if (ret >= 0 && (f & 4)) ret = sd_bus_message_append(m, "{sv}", "history", "b", (f >> 5) & 1);
		if (ret >= 0 && (f & 8)) ret = sd_bus_message_append(m, "{sv}", "all", "b", (f >> 6) & 1);
		if (ret >= 0) ret = sd_bus_message_close_container(m);
		break;
	}
	case 6: {
		CALL(mako_path, mako_iface, "InvokeAction");
		static const char *keys[] = {"default", "a", "b", "c"};
		uint8_t b = rd_u8(r);
		ret = sd_bus_message_append(m, "us", (uint32_t)(b % 8), keys[(b >> 3) & 3]);
		break;
	}
	case 7:
		CALL(mako_path, mako_iface, "RestoreNotification");
		break;
	case 8:
		CALL(mako_path, mako_iface, "ListNotifications");
		break;
	case 9:
		CALL(mako_path, mako_iface, "ListHistory");
		break;
	case 10: {
		CALL(mako_path, mako_iface, "SetMode");
		uint8_t b = rd_u8(r) % 4;
		char *s = b < 3 ? strdup(modes[b]) : rd_str(r, 8);
		ret = sd_bus_message_append(m, "s", s);
		free(s);
		break;
	}
	case 11: {
		CALL(mako_path, mako_iface, "SetModes");
		uint8_t b = rd_u8(r);
		ret = sd_bus_message_open_container(m, 'a', "s");
		for (int i = 0; i < 3 && ret >= 0; i++) {
			if (b & (1 << i)) ret = sd_bus_message_append(m, "s", modes[i]);
		}
		if (ret >= 0) ret = sd_bus_message_close_container(m);
		break;
	}
	case 12:
		CALL(mako_path, mako_iface, "ListModes");
		break;
	default:
		if (rd_u8(r) & 1) {
			CALL(xdg_path, xdg_iface, "GetCapabilities");
		} else {
			CALL(xdg_path, xdg_iface, "GetServerInformation");
		}
		break;
	}
#undef CALL

	if (ret >= 0) {
		sd_bus_send(cli, m, NULL);
	}
	sd_bus_message_unref(m);
	pump(srv, cli);
}

int LLVMFuzzerInitialize(int *argc, char ***argv) {
	const char *tmp = getenv("TMPDIR");
	for (size_t i = 0; i < NCONFIGS; i++) {
		snprintf(config_paths[i], sizeof(config_paths[i]),
			"%s/mako-fuzz-dbus-%d-%zu.ini", tmp && *tmp ? tmp : "/tmp",
			(int)getpid(), i);
		FILE *f = fopen(config_paths[i], "w");
		if (!f) {
			abort();
		}
		fputs(configs[i], f);
		fclose(f);
	}

	// Load pango's default font map and fontconfig now, the way render()
	// does (pango_cairo_create_layout), and lay out text so the font load
	// finishes before the first input.
	cairo_surface_t *cs = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 16, 16);
	cairo_t *cr = cairo_create(cs);
	PangoLayout *layout = pango_cairo_create_layout(cr);
	PangoFontDescription *desc = pango_font_description_from_string("monospace 10");
	pango_layout_set_font_description(layout, desc);
	pango_layout_set_markup(layout, "<b>x</b> y", -1);
	int w, h;
	pango_layout_get_pixel_size(layout, &w, &h);
	pango_font_description_free(desc);
	g_object_unref(layout);
	cairo_destroy(cr);
	cairo_surface_destroy(cs);
	return 0;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
	struct reader r = {data, size};
	struct mako_state state = {0};

	wl_list_init(&state.surfaces);
	wl_list_init(&state.outputs);
	wl_list_init(&state.seats);
	wl_list_init(&state.notifications);
	wl_list_init(&state.history);
	wl_list_init(&state.event_loop.timers);
	state.event_loop.fds[MAKO_EVENT_TIMER].fd = -1;

	init_default_config(&state.config);
	char *argv[] = {"mako", "-c", config_paths[rd_u8(&r) % NCONFIGS], NULL};
	if (reload_config(&state.config, 3, argv) != 0) {
		abort(); // the fixed configs are valid
	}

	wl_array_init(&state.current_modes);
	const char *mode = "default";
	set_modes(&state, &mode, 1);

	int sv[2];
	sd_bus *srv = NULL, *cli = NULL;
	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, sv) < 0) {
		abort();
	}
	sd_id128_t id = {{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16}};
	if (sd_bus_new(&srv) < 0 || sd_bus_set_fd(srv, sv[0], sv[0]) < 0 ||
			sd_bus_set_server(srv, 1, id) < 0 ||
			sd_bus_set_anonymous(srv, 1) < 0 || sd_bus_start(srv) < 0) {
		abort();
	}
	if (sd_bus_new(&cli) < 0 || sd_bus_set_fd(cli, sv[1], sv[1]) < 0 ||
			sd_bus_set_anonymous(cli, 1) < 0 || sd_bus_start(cli) < 0) {
		abort();
	}
	state.bus = srv;
	if (init_dbus_xdg(&state) < 0 || init_dbus_mako(&state) < 0) {
		abort();
	}
	pump(srv, cli);

	for (int i = 0; i < 32 && r.n > 0; i++) {
		send_one(srv, cli, &r);
	}

	// Render what is on screen, as the compositor frame callback would.
	struct mako_surface *surface;
	wl_list_for_each(surface, &state.surfaces, link) {
		cairo_surface_t *cs =
			cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 512, 1024);
		struct pool_buffer buf = {0};
		buf.surface = cs;
		buf.cairo = cairo_create(cs);
		buf.width = 512;
		buf.height = 1024;
		int w = 0, h = 0;
		render(surface, &buf, 1, &w, &h);
		cairo_destroy(buf.cairo);
		cairo_surface_destroy(cs);
	}

	// Tear down like main.c finish().
	char **mode_ptr;
	wl_array_for_each(mode_ptr, &state.current_modes) {
		free(*mode_ptr);
	}
	wl_array_release(&state.current_modes);
	struct mako_notification *notif, *tmp;
	wl_list_for_each_safe(notif, tmp, &state.notifications, link) {
		destroy_notification(notif);
	}
	wl_list_for_each_safe(notif, tmp, &state.history, link) {
		destroy_notification(notif);
	}
	struct mako_surface *stmp;
	wl_list_for_each_safe(surface, stmp, &state.surfaces, link) {
		destroy_surface(surface);
	}
	finish_event_loop(&state.event_loop);
	sd_bus_slot_unref(state.xdg_slot);
	sd_bus_slot_unref(state.mako_slot);
	sd_bus_close_unref(srv);
	sd_bus_close_unref(cli);
	finish_config(&state.config);
	return 0;
}
