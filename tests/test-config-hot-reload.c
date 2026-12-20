/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-config-hot-reload.c - Every save of config.yaml is applied, and
 *                            only once it is whole (VENTURE #889)
 *
 * The file monitor's handler reloaded on the first CHANGED event and
 * then ignored every event for two seconds.  So a second save within
 * two seconds of a reload was never applied, and an in-place writer --
 * whose first CHANGED arrives with the file half written -- had its
 * truncated file parsed, with the changes-done that would have fixed it
 * thrown away as a repeat.
 *
 * A real embedded #LcApp watches its config; the test saves it and
 * waits, with a deadline, for the app's #LcConfig to say what was saved.
 */

#include <libreclaw.h>

#include <glib/gstdio.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static gchar *test_dir;

/* The whole config, naming the agent @name and the model @model. */
static gchar *
config_text(
	const gchar *name,
	const gchar *model
){
	return g_strdup_printf(
		"agent:\n"
		"  name: %s\n"
		"  workspace: %s\n"
		"ai:\n"
		"  provider: grok-build\n"
		"  model: %s\n"
		"session:\n"
		"  persist_dir: %s/state\n",
		name, test_dir, model, test_dir);
}

/* Runs the default context until @config's model is @want, or fails. */
static void
wait_for_model(
	LcConfig    *config,
	const gchar *want
){
	gint64 deadline = g_get_monotonic_time() + 15 * G_USEC_PER_SEC;

	while (g_strcmp0(lc_config_get_ai_model(config), want) != 0) {
		if (g_get_monotonic_time() > deadline)
			g_error("the config never said model '%s' (it says '%s')",
			        want, lc_config_get_ai_model(config));
		g_main_context_iteration(NULL, FALSE);
		g_usleep(5 * 1000);
	}
}

/* Runs the default context for @ms. */
static void
pump_ms(guint ms)
{
	gint64 end = g_get_monotonic_time() + (gint64)ms * 1000;

	while (g_get_monotonic_time() < end) {
		g_main_context_iteration(NULL, FALSE);
		g_usleep(5 * 1000);
	}
}

static LcApp *
app_new(const gchar *config_path)
{
	g_autofree gchar *text = config_text("hot", "model-0");
	g_autoptr(GError) error = NULL;
	LcApp *app;

	g_assert_true(g_file_set_contents(config_path, text, -1, NULL));
	app = lc_app_new_embedded(config_path, NULL, NULL);
	g_assert_true(lc_app_start_embedded(app, &error));
	g_assert_no_error(error);
	/* let the monitor settle past the initial write */
	pump_ms(300);
	return app;
}

/* Two atomic saves, the second straight after the first is applied. */
static void
test_a_second_save_is_applied(void)
{
	g_autofree gchar *path = g_build_filename(test_dir, "two.yaml", NULL);
	g_autofree gchar *one = config_text("hot", "model-1");
	g_autofree gchar *two = config_text("hot", "model-2");
	LcApp *app = app_new(path);
	LcConfig *config = lc_app_get_config(app);

	g_assert_true(g_file_set_contents(path, one, -1, NULL));
	wait_for_model(config, "model-1");

	g_assert_true(g_file_set_contents(path, two, -1, NULL));
	wait_for_model(config, "model-2");

	lc_app_stop_embedded(app);
	g_object_unref(app);
	g_unlink(path);
}

/*
 * An in-place write in two parts, the second a third of a second after
 * the first: the model is in the second part, and it must be what the
 * app ends up with -- and the half-written file must never have been
 * applied.
 */
static void
test_an_in_place_write_is_read_whole(void)
{
	g_autofree gchar *path = g_build_filename(test_dir, "inplace.yaml",
	                                          NULL);
	g_autofree gchar *whole = config_text("hot", "model-tail");
	const gchar *cut;
	LcApp *app = app_new(path);
	LcConfig *config = lc_app_get_config(app);
	FILE *f;
	gint64 end;

	/* everything up to the ai: section, then the rest */
	cut = strstr(whole, "ai:\n");
	g_assert_nonnull(cut);

	f = fopen(path, "w");
	g_assert_nonnull(f);
	g_assert_cmpint(fwrite(whole, 1, (gsize)(cut - whole), f), ==,
	                (gsize)(cut - whole));
	g_assert_cmpint(fflush(f), ==, 0);

	/* half written: watch for the head being applied without its tail */
	end = g_get_monotonic_time() + 300 * 1000;
	while (g_get_monotonic_time() < end) {
		g_main_context_iteration(NULL, FALSE);
		g_assert_cmpstr(lc_config_get_ai_model(config), ==, "model-0");
		g_usleep(5 * 1000);
	}

	g_assert_cmpint(fputs(cut, f), >=, 0);
	g_assert_cmpint(fclose(f), ==, 0);
	wait_for_model(config, "model-tail");

	lc_app_stop_embedded(app);
	g_object_unref(app);
	g_unlink(path);
}

int
main(int argc, char *argv[])
{
	gint ret;
	g_autofree gchar *cmd = NULL;

	test_dir = g_dir_make_tmp("lc-hot-reload-XXXXXX", NULL);
	g_assert_nonnull(test_dir);

	/* The app writes state; keep all of it out of $HOME.  Before
	 * g_test_init(), since GLib caches these on first use. */
	g_setenv("HOME", test_dir, TRUE);
	g_setenv("XDG_CONFIG_HOME", test_dir, TRUE);
	g_setenv("XDG_DATA_HOME", test_dir, TRUE);
	g_setenv("XDG_STATE_HOME", test_dir, TRUE);
	g_setenv("XDG_CACHE_HOME", test_dir, TRUE);

	g_test_init(&argc, &argv, NULL);
	/* a reload logs its progress at WARNING */
	g_log_set_always_fatal(G_LOG_FATAL_MASK | G_LOG_LEVEL_CRITICAL);

	g_test_add_func("/config-hot-reload/a-second-save-is-applied",
	                test_a_second_save_is_applied);
	g_test_add_func("/config-hot-reload/an-in-place-write-is-read-whole",
	                test_an_in_place_write_is_read_whole);

	ret = g_test_run();

	cmd = g_strdup_printf("rm -rf '%s'", test_dir);
	if (system(cmd) != 0)
		g_warning("could not remove %s", test_dir);
	g_free(test_dir);
	return ret;
}
