// Fuzz mako's config file parser through its real entry point: the input is
// written to a temp file and loaded exactly as `mako -c <file>` does it
// (reload_config -> parse_config_arguments -> load_config_file ->
// apply_style_option/apply_config_option/parse_criteria, then
// apply_superset_style).
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "config.h"

static char path[4096];

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
	if (path[0] == '\0') {
		const char *tmp = getenv("TMPDIR");
		snprintf(path, sizeof(path), "%s/mako-fuzz-config-%d",
			tmp && *tmp ? tmp : "/tmp", (int)getpid());
	}
	FILE *f = fopen(path, "wb");
	if (!f) {
		return 0;
	}
	fwrite(data, 1, size, f);
	fclose(f);

	struct mako_config config = {0};
	init_default_config(&config);
	char *argv[] = {"mako", "-c", path, NULL};
	reload_config(&config, 3, argv);
	finish_config(&config);
	unlink(path);
	return 0;
}
