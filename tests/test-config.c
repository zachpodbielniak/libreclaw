/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-config.c - Unit tests for LcConfig YAML loader
 */

#include "libreclaw.h"
#include <glib/gstdio.h>

/* ========================================================================= */
/* Test fixture: a complete YAML configuration used by multiple tests        */
/* ========================================================================= */

static const gchar *TEST_CONFIG =
    "agent:\n"
    "  name: test-agent\n"
    "  workspace: /tmp/test-workspace\n"
    "  identity_files:\n"
    "    - test.md\n"
    "\n"
    "ai:\n"
    "  model: sonnet\n"
    "\n"
    "channels:\n"
    "  matrix:\n"
    "    enabled: true\n"
    "    homeserver: https://matrix.example.com\n"
    "    user_id: \"@bot:example.com\"\n"
    "    require_mention: true\n"
    "  local:\n"
    "    enabled: true\n"
    "\n"
    "session:\n"
    "  max_sessions: 5\n"
    "  timeout_minutes: 15\n"
    "  persist_dir: /tmp/test-sessions\n"
    "\n"
    "cron:\n"
    "  - name: test-job\n"
    "    interval_seconds: 60\n"
    "    payload_kind: shell_command\n"
    "    command: echo hello\n"
    "    enabled: true\n";

/* Config that includes on_new_session hooks */
static const gchar *TEST_CONFIG_WITH_HOOKS =
    "agent:\n"
    "  name: hook-agent\n"
    "  workspace: /tmp/test-workspace\n"
    "\n"
    "ai:\n"
    "  model: sonnet\n"
    "\n"
    "session:\n"
    "  max_sessions: 5\n"
    "  timeout_minutes: 15\n"
    "  on_new_session:\n"
    "    - \"echo bootstrap-data\"\n"
    "    - \"/bin/true\"\n"
    "    - \"echo extra-context\"\n";

/* ========================================================================= */
/* Helper: write TEST_CONFIG to a temp file and load it into an LcConfig     */
/* ========================================================================= */

/**
 * write_temp_config:
 * @out_path: (out) (transfer full): receives the path of the temp file
 * @error: return location for a #GError
 *
 * Writes TEST_CONFIG to a temporary file and returns the file path.
 * The caller is responsible for freeing @out_path and unlinking the
 * file when done.
 *
 * Returns: %TRUE on success
 */
static gboolean
write_temp_config(
    gchar  **out_path,
    GError **error
){
    gint     fd;
    gchar   *path = NULL;
    gboolean ret;

    fd = g_file_open_tmp("lc-test-config-XXXXXX.yaml", &path, error);
    if (fd == -1)
        return FALSE;
    close(fd);

    ret = g_file_set_contents(path, TEST_CONFIG, -1, error);
    if (!ret) {
        g_unlink(path);
        g_free(path);
        return FALSE;
    }

    *out_path = path;
    return TRUE;
}

/**
 * write_temp_config_str:
 * @yaml: the YAML content to write
 * @out_path: (out) (transfer full): receives the path of the temp file
 * @error: return location for a #GError
 *
 * Writes arbitrary YAML to a temp file. The caller is responsible for
 * freeing @out_path and unlinking the file when done.
 *
 * Returns: %TRUE on success
 */
static gboolean
write_temp_config_str(
    const gchar  *yaml,
    gchar       **out_path,
    GError      **error
){
    gint     fd;
    gchar   *path = NULL;
    gboolean ret;

    fd = g_file_open_tmp("lc-test-config-XXXXXX.yaml", &path, error);
    if (fd == -1)
        return FALSE;
    close(fd);

    ret = g_file_set_contents(path, yaml, -1, error);
    if (!ret) {
        g_unlink(path);
        g_free(path);
        return FALSE;
    }

    *out_path = path;
    return TRUE;
}

/* ========================================================================= */
/* Tests                                                                     */
/* ========================================================================= */

/**
 * test_config_load_valid:
 *
 * Writes the test YAML config to a temp file, loads it with
 * lc_config_load_from_path(), and verifies the agent, AI, and
 * session section values.
 */
static void
test_config_load_valid(void)
{
    g_autoptr(LcConfig) config = NULL;
    g_autoptr(GError)   error  = NULL;
    g_autofree gchar   *path   = NULL;
    gboolean            ret;
    GStrv               files;

    ret = write_temp_config(&path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    config = lc_config_new();
    g_assert_nonnull(config);

    ret = lc_config_load_from_path(config, path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    /* agent section */
    g_assert_cmpstr(lc_config_get_agent_name(config), ==, "test-agent");
    g_assert_cmpstr(lc_config_get_agent_workspace(config), ==,
                    "/tmp/test-workspace");

    files = lc_config_get_identity_files(config);
    g_assert_nonnull(files);
    g_assert_cmpstr(files[0], ==, "test.md");
    g_assert_null(files[1]);

    /* AI section */
    g_assert_cmpstr(lc_config_get_ai_model(config), ==, "sonnet");

    /* session section */
    g_assert_cmpint(lc_config_get_max_sessions(config), ==, 5);
    g_assert_cmpint(lc_config_get_session_timeout_minutes(config), ==, 15);
    g_assert_cmpstr(lc_config_get_session_persist_dir(config), ==,
                    "/tmp/test-sessions");

    g_unlink(path);
}

/**
 * test_config_load_missing:
 *
 * Attempts to load a nonexistent file and verifies that the function
 * returns %FALSE with an error set.
 */
static void
test_config_load_missing(void)
{
    g_autoptr(LcConfig) config = NULL;
    g_autoptr(GError)   error  = NULL;
    gboolean            ret;

    config = lc_config_new();
    g_assert_nonnull(config);

    ret = lc_config_load_from_path(
        config,
        "/tmp/nonexistent-lc-config-12345.yaml",
        &error
    );

    g_assert_false(ret);
    g_assert_nonnull(error);
}

/**
 * test_config_channel_settings:
 *
 * Loads the test config and exercises the channel accessor functions:
 * lc_config_get_channel_enabled(), lc_config_get_channel_string(),
 * and lc_config_get_channel_boolean().
 */
static void
test_config_channel_settings(void)
{
    g_autoptr(LcConfig) config = NULL;
    g_autoptr(GError)   error  = NULL;
    g_autofree gchar   *path   = NULL;
    gboolean            ret;

    ret = write_temp_config(&path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    config = lc_config_new();
    ret = lc_config_load_from_path(config, path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    /* matrix channel: enabled */
    g_assert_true(lc_config_get_channel_enabled(config, "matrix"));

    /* local channel: enabled */
    g_assert_true(lc_config_get_channel_enabled(config, "local"));

    /* nonexistent channel: not enabled */
    g_assert_false(lc_config_get_channel_enabled(config, "discord"));

    /* matrix channel string values */
    g_assert_cmpstr(
        lc_config_get_channel_string(config, "matrix", "homeserver"),
        ==, "https://matrix.example.com"
    );
    g_assert_cmpstr(
        lc_config_get_channel_string(config, "matrix", "user_id"),
        ==, "@bot:example.com"
    );

    /* matrix channel boolean value */
    g_assert_true(
        lc_config_get_channel_boolean(config, "matrix", "require_mention", FALSE)
    );

    /* missing key returns default */
    g_assert_false(
        lc_config_get_channel_boolean(config, "matrix", "nonexistent", FALSE)
    );

    g_unlink(path);
}

/**
 * test_config_cron_jobs:
 *
 * Loads the test config and verifies the cron job array returned by
 * lc_config_get_cron_jobs(). The test config contains one job named
 * "test-job" with a 60-second interval.
 */
static void
test_config_cron_jobs(void)
{
    g_autoptr(LcConfig) config = NULL;
    g_autoptr(GError)   error  = NULL;
    g_autofree gchar   *path   = NULL;
    gboolean            ret;
    GPtrArray          *jobs;
    LcCronJob          *job;

    ret = write_temp_config(&path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    config = lc_config_new();
    ret = lc_config_load_from_path(config, path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    jobs = lc_config_get_cron_jobs(config);
    g_assert_nonnull(jobs);
    g_assert_cmpuint(jobs->len, ==, 1);

    job = (LcCronJob *)g_ptr_array_index(jobs, 0);
    g_assert_nonnull(job);

    g_assert_cmpstr(lc_cron_job_get_name(job), ==, "test-job");
    g_assert_cmpuint(lc_cron_job_get_interval_seconds(job), ==, 60);
    g_assert_cmpint(lc_cron_job_get_payload_kind(job), ==,
                    LC_CRON_PAYLOAD_SHELL_COMMAND);
    g_assert_cmpstr(lc_cron_job_get_payload(job), ==, "echo hello");
    g_assert_true(lc_cron_job_get_enabled(job));

    g_unlink(path);
}

/**
 * test_config_on_new_session_present:
 *
 * Loads a config with on_new_session hooks and verifies that
 * lc_config_get_session_on_new_commands() returns the correct
 * %NULL-terminated string array with all three commands.
 */
static void
test_config_on_new_session_present(void)
{
    g_autoptr(LcConfig) config = NULL;
    g_autoptr(GError)   error  = NULL;
    g_autofree gchar   *path   = NULL;
    gboolean            ret;
    GStrv               cmds;

    ret = write_temp_config_str(TEST_CONFIG_WITH_HOOKS, &path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    config = lc_config_new();
    ret = lc_config_load_from_path(config, path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    cmds = lc_config_get_session_on_new_commands(config);
    g_assert_nonnull(cmds);

    /* Three commands in the sequence */
    g_assert_cmpstr(cmds[0], ==, "echo bootstrap-data");
    g_assert_cmpstr(cmds[1], ==, "/bin/true");
    g_assert_cmpstr(cmds[2], ==, "echo extra-context");
    g_assert_null(cmds[3]);

    /* Calling again returns the same cached pointer */
    g_assert_true(cmds == lc_config_get_session_on_new_commands(config));

    g_unlink(path);
}

/**
 * test_config_on_new_session_absent:
 *
 * Loads the default test config (no on_new_session key) and verifies
 * that lc_config_get_session_on_new_commands() returns %NULL.
 */
static void
test_config_on_new_session_absent(void)
{
    g_autoptr(LcConfig) config = NULL;
    g_autoptr(GError)   error  = NULL;
    g_autofree gchar   *path   = NULL;
    gboolean            ret;

    ret = write_temp_config(&path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    config = lc_config_new();
    ret = lc_config_load_from_path(config, path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    /* No on_new_session key -> NULL */
    g_assert_null(lc_config_get_session_on_new_commands(config));

    g_unlink(path);
}

/* ========================================================================= */
/* main                                                                      */
/* ========================================================================= */

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/config/load-valid", test_config_load_valid);
    g_test_add_func("/config/load-missing", test_config_load_missing);
    g_test_add_func("/config/channel-settings", test_config_channel_settings);
    g_test_add_func("/config/cron-jobs", test_config_cron_jobs);
    g_test_add_func("/config/on-new-session-present",
                    test_config_on_new_session_present);
    g_test_add_func("/config/on-new-session-absent",
                    test_config_on_new_session_absent);

    return g_test_run();
}
