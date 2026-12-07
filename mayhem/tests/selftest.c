// Known-answer tests for mako's parsers (types.c, config.c, criteria.c) and
// text formatting (notification.c). Built by mayhem/build.sh with normal
// flags; run by mayhem/test.sh. Prints one "PASS <name>" / "FAIL <name>" line
// per check.
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "config.h"
#include "criteria.h"
#include "mako.h"
#include "notification.h"
#include "types.h"

static int failed;

static void check(const char *name, int ok) {
	printf("%s %s\n", ok ? "PASS" : "FAIL", name);
	if (!ok) {
		failed++;
	}
}

static int load(struct mako_config *config, const char *dir, const char *file) {
	char path[4096];
	snprintf(path, sizeof(path), "%s/%s", dir, file);
	init_default_config(config);
	char *argv[] = {"mako", "-c", path, NULL};
	return reload_config(config, 3, argv);
}

int main(int argc, char **argv) {
	const char *dir = argc > 1 ? argv[1] : "mayhem/tests";
	uint32_t c = 0;
	check("parse_color_rgb", parse_color("#ff0000", &c) && c == 0xff0000ff);
	check("parse_color_rgba", parse_color("#11223344", &c) && c == 0x11223344);
	check("parse_color_rejects", !parse_color("ff0000", &c) && !parse_color("#12345", &c));

	struct mako_directional d = {0};
	check("parse_directional_4", parse_directional("1,2,3,4", &d) &&
		d.top == 1 && d.right == 2 && d.bottom == 3 && d.left == 4);
	check("parse_directional_2", parse_directional("5,7", &d) &&
		d.top == 5 && d.right == 7 && d.bottom == 5 && d.left == 7);
	check("parse_directional_rejects", !parse_directional("1,x", &d));

	int i = 0;
	check("parse_int", parse_int("42", &i) && i == 42 && !parse_int("4x", &i));
	bool b = false;
	check("parse_boolean", parse_boolean("true", &b) && b &&
		parse_boolean("0", &b) && !b && !parse_boolean("maybe", &b));
	enum mako_notification_urgency u;
	check("parse_urgency", parse_urgency("critical", &u) && u == MAKO_NOTIFICATION_URGENCY_CRITICAL);
	uint32_t anchor = 0;
	check("parse_anchor", parse_anchor("top-right", &anchor) &&
		anchor == (ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT));
	char *fmt = NULL;
	check("parse_format", parse_format("<b>%s</b>\\n%b", &fmt) &&
		strcmp(fmt, "<b>%s</b>\n%b") == 0);
	free(fmt);

	struct mako_config config = {0};
	int ret = load(&config, dir, "good.ini");
	check("config_good_loads", ret == 0);
	if (ret == 0) {
		struct mako_criteria *root = global_criteria(&config);
		check("config_root_width", root->style.width == 333);
		check("config_root_bg", root->style.colors.background == 0x112233ff);
		check("config_root_margin", root->style.margin.top == 1 &&
			root->style.margin.left == 4);
		check("config_max_history", config.max_history == 7);
		check("config_root_format", strcmp(root->style.format, "%a: %s") == 0);
		int n = wl_list_length(&config.criteria);
		check("config_criteria_count", n == 6); // 4 built-in + 2 from good.ini
		struct mako_criteria *last =
			wl_container_of(config.criteria.prev, last, link);
		check("config_criteria_app_name", last->spec.app_name &&
			strcmp(last->app_name, "foo") == 0 && last->style.spec.width &&
			last->style.width == 100);
		// superstyle takes the max width over all criteria
		check("config_superstyle_width", config.superstyle.width == 333);
		finish_config(&config);
	}

	struct mako_config bad = {0};
	check("config_bad_key_rejected", load(&bad, dir, "bad-key.ini") < 0);
	struct mako_config bad2 = {0};
	check("config_bad_criteria_rejected", load(&bad2, dir, "bad-criteria.ini") < 0);

	struct mako_state state = {0};
	struct mako_notification *notif = create_notification(&state);
	free(notif->app_name);
	free(notif->summary);
	free(notif->body);
	notif->app_name = strdup("app");
	notif->summary = strdup("  hi <b> & ");
	notif->body = strdup("body");
	notif->style.markup = false;
	char buf[256];
	size_t len = format_text("[%a] %s|%b %% %i", buf, format_notif_text, notif);
	check("format_text_escape", strcmp(buf, "[app]   hi &lt;b&gt; &amp; |body % 1") == 0 &&
		len == strlen("[app]   hi &lt;b&gt; &amp; |body % 1"));
	destroy_notification(notif);

	return failed ? 1 : 0;
}
