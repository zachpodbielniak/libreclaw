/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-config.c - Unit tests for LcConfig YAML loader
 */

#include "libreclaw.h"
#include <string.h>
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

/* Config that includes lifecycle hooks */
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
    "\n"
    "hooks:\n"
    "  enabled: true\n"
    "  session_start:\n"
    "    - \"echo bootstrap-data\"\n"
    "    - \"/bin/true\"\n"
    "    - \"echo extra-context\"\n"
    "  pre_prompt:\n"
    "    - \"echo inject-context\"\n";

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
 * test_config_hooks_present:
 *
 * Loads a config with lifecycle hooks and verifies that
 * lc_config_get_hooks() returns a valid LcHooks with the correct
 * commands for each configured hook point.
 */
static void
test_config_hooks_present(void)
{
    g_autoptr(LcConfig) config = NULL;
    g_autoptr(GError)   error  = NULL;
    g_autofree gchar   *path   = NULL;
    gboolean            ret;
    LcHooks            *hooks;
    GStrv               cmds;

    ret = write_temp_config_str(TEST_CONFIG_WITH_HOOKS, &path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    config = lc_config_new();
    ret = lc_config_load_from_path(config, path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    hooks = lc_config_get_hooks(config);
    g_assert_nonnull(hooks);

    /* session_start has three commands */
    g_assert_true(lc_hooks_has_commands(hooks, LC_HOOK_SESSION_START));
    cmds = lc_hooks_get_commands(hooks, LC_HOOK_SESSION_START);
    g_assert_nonnull(cmds);
    g_assert_cmpstr(cmds[0], ==, "echo bootstrap-data");
    g_assert_cmpstr(cmds[1], ==, "/bin/true");
    g_assert_cmpstr(cmds[2], ==, "echo extra-context");
    g_assert_null(cmds[3]);

    /* pre_prompt has one command */
    g_assert_true(lc_hooks_has_commands(hooks, LC_HOOK_PRE_PROMPT));
    cmds = lc_hooks_get_commands(hooks, LC_HOOK_PRE_PROMPT);
    g_assert_nonnull(cmds);
    g_assert_cmpstr(cmds[0], ==, "echo inject-context");
    g_assert_null(cmds[1]);

    /* Other hook points should be empty */
    g_assert_false(lc_hooks_has_commands(hooks, LC_HOOK_PRE_RECEIVE));
    g_assert_false(lc_hooks_has_commands(hooks, LC_HOOK_POST_RECEIVE));
    g_assert_false(lc_hooks_has_commands(hooks, LC_HOOK_POST_PROMPT));

    /* Calling again returns the same cached pointer */
    g_assert_true(hooks == lc_config_get_hooks(config));

    g_unlink(path);
}

/**
 * test_config_hooks_channels:
 *
 * Since 0.21.0 — verifies that the hooks.channels subsection parses
 * per-channel overrides, including the bridge prefix-match.
 */
static void
test_config_hooks_channels(void)
{
    static const char TEST_CONFIG_HOOKS_CHANNELS[] =
        "agent:\n"
        "  name: bot\n"
        "ai:\n"
        "  provider: claude\n"
        "channels:\n"
        "  local: { enabled: true }\n"
        "hooks:\n"
        "  enabled: true\n"
        "  pre_receive:\n"
        "    - \"echo global-pre-receive\"\n"
        "  channels:\n"
        "    matrix:\n"
        "      pre_receive:\n"
        "        - \"echo matrix-only-pre-receive\"\n"
        "    bridge:\n"
        "      session_start:\n"
        "        - \"echo bridge-session-start\"\n"
        "      post_prompt:\n"
        "        - \"echo bridge-after-ai\"\n";

    g_autoptr(LcConfig) config = NULL;
    g_autoptr(GError)   error  = NULL;
    g_autofree gchar   *path   = NULL;
    gboolean            ret;
    LcHooks            *hooks;
    GStrv               cmds;

    ret = write_temp_config_str(TEST_CONFIG_HOOKS_CHANNELS,
                                 &path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    config = lc_config_new();
    ret = lc_config_load_from_path(config, path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    hooks = lc_config_get_hooks(config);
    g_assert_nonnull(hooks);

    /* Global pre_receive is unchanged. */
    cmds = lc_hooks_get_commands(hooks, LC_HOOK_PRE_RECEIVE);
    g_assert_nonnull(cmds);
    g_assert_cmpstr(cmds[0], ==, "echo global-pre-receive");

    /* Matrix override is stored. */
    cmds = lc_hooks_get_channel_commands(hooks, "matrix",
                                          LC_HOOK_PRE_RECEIVE);
    g_assert_nonnull(cmds);
    g_assert_cmpstr(cmds[0], ==, "echo matrix-only-pre-receive");

    /* Resolution picks the matrix override for matrix channel. */
    cmds = lc_hooks_resolve_commands(hooks, "matrix",
                                      LC_HOOK_PRE_RECEIVE);
    g_assert_cmpstr(cmds[0], ==, "echo matrix-only-pre-receive");

    /* Resolution falls back to global for unconfigured channels. */
    cmds = lc_hooks_resolve_commands(hooks, "email",
                                      LC_HOOK_PRE_RECEIVE);
    g_assert_cmpstr(cmds[0], ==, "echo global-pre-receive");

    /* Bridge type entry matches a per-connection bridge id. */
    cmds = lc_hooks_resolve_commands(hooks, "bridge:cmacs-zach:1",
                                      LC_HOOK_SESSION_START);
    g_assert_nonnull(cmds);
    g_assert_cmpstr(cmds[0], ==, "echo bridge-session-start");

    cmds = lc_hooks_resolve_commands(hooks, "bridge:cmacs-zach:1",
                                      LC_HOOK_POST_PROMPT);
    g_assert_nonnull(cmds);
    g_assert_cmpstr(cmds[0], ==, "echo bridge-after-ai");

    /* Other points without a channel override AND no global => NULL. */
    g_assert_null(lc_hooks_resolve_commands(hooks, "matrix",
                                             LC_HOOK_POST_PROMPT));

    g_unlink(path);
}

/**
 * test_config_hooks_absent:
 *
 * Loads the default test config (no hooks section) and verifies
 * that lc_config_get_hooks() returns %NULL.
 */
static void
test_config_hooks_absent(void)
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

    /* No hooks section -> NULL */
    g_assert_null(lc_config_get_hooks(config));

    g_unlink(path);
}

/* Config that includes heartbeat with all fields */
static const gchar *TEST_CONFIG_WITH_HEARTBEAT =
    "agent:\n"
    "  name: hb-agent\n"
    "  workspace: /tmp/test-workspace\n"
    "\n"
    "ai:\n"
    "  model: sonnet\n"
    "\n"
    "session:\n"
    "  max_sessions: 5\n"
    "  timeout_minutes: 15\n"
    "\n"
    "heartbeat:\n"
    "  enabled: true\n"
    "  interval_seconds: 900\n"
    "  file: \"STATUS.md\"\n"
    "  prompt: \"Check the status file\"\n"
    "  output:\n"
    "    channel: \"matrix\"\n"
    "    room: \"!hb-room:example.com\"\n";

/**
 * test_config_heartbeat_present:
 *
 * Loads a config with a heartbeat section and verifies all getters
 * return the configured values.
 */
static void
test_config_heartbeat_present(void)
{
    g_autoptr(LcConfig) config = NULL;
    g_autoptr(GError)   error  = NULL;
    g_autofree gchar   *path   = NULL;
    gboolean            ret;

    ret = write_temp_config_str(TEST_CONFIG_WITH_HEARTBEAT, &path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    config = lc_config_new();
    ret = lc_config_load_from_path(config, path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    g_assert_true(lc_config_get_heartbeat_enabled(config));
    g_assert_cmpuint(lc_config_get_heartbeat_interval_seconds(config),
                     ==, 900);
    g_assert_cmpstr(lc_config_get_heartbeat_file(config), ==, "STATUS.md");
    g_assert_cmpstr(lc_config_get_heartbeat_prompt(config), ==,
                    "Check the status file");
    g_assert_cmpstr(lc_config_get_heartbeat_output_channel(config), ==,
                    "matrix");
    g_assert_cmpstr(lc_config_get_heartbeat_output_room(config), ==,
                    "!hb-room:example.com");
    g_assert_null(lc_config_get_heartbeat_output_thread(config));

    g_unlink(path);
}

/**
 * test_config_heartbeat_absent:
 *
 * Loads the default test config (no heartbeat section) and verifies
 * that heartbeat is disabled and getters return defaults.
 */
static void
test_config_heartbeat_absent(void)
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

    g_assert_false(lc_config_get_heartbeat_enabled(config));
    g_assert_cmpuint(lc_config_get_heartbeat_interval_seconds(config),
                     ==, 1800);
    g_assert_cmpstr(lc_config_get_heartbeat_file(config), ==,
                    "HEARTBEAT.md");
    g_assert_null(lc_config_get_heartbeat_output_channel(config));
    g_assert_null(lc_config_get_heartbeat_output_room(config));
    g_assert_null(lc_config_get_heartbeat_output_thread(config));

    g_unlink(path);
}

/* Config with heartbeat suppress_heartbeat_ok explicitly set to false */
static const gchar *TEST_CONFIG_HEARTBEAT_NO_SUPPRESS =
    "agent:\n"
    "  name: hb-agent\n"
    "  workspace: /tmp/test-workspace\n"
    "\n"
    "ai:\n"
    "  model: sonnet\n"
    "\n"
    "session:\n"
    "  max_sessions: 5\n"
    "  timeout_minutes: 15\n"
    "\n"
    "heartbeat:\n"
    "  enabled: true\n"
    "  interval_seconds: 900\n"
    "  suppress_heartbeat_ok: false\n"
    "  output:\n"
    "    channel: \"matrix\"\n"
    "    room: \"!hb-room:example.com\"\n";

/* Config with cron job that has suppress_heartbeat_ok */
static const gchar *TEST_CONFIG_CRON_SUPPRESS =
    "agent:\n"
    "  name: cron-agent\n"
    "  workspace: /tmp/test-workspace\n"
    "\n"
    "ai:\n"
    "  model: sonnet\n"
    "\n"
    "session:\n"
    "  max_sessions: 5\n"
    "  timeout_minutes: 15\n"
    "\n"
    "cron:\n"
    "  - name: job-with-suppress\n"
    "    interval_seconds: 300\n"
    "    payload_kind: ai_prompt\n"
    "    prompt: \"check status\"\n"
    "    suppress_heartbeat_ok: true\n"
    "    output:\n"
    "      channel: matrix\n"
    "  - name: job-without-suppress\n"
    "    interval_seconds: 600\n"
    "    payload_kind: shell_command\n"
    "    command: echo hello\n";

/**
 * test_config_heartbeat_suppress_default:
 *
 * Verifies that heartbeat suppress_heartbeat_ok defaults to TRUE
 * when not explicitly set in the config (backward compatibility).
 */
static void
test_config_heartbeat_suppress_default(void)
{
    g_autoptr(LcConfig) config = NULL;
    g_autoptr(GError)   error  = NULL;
    g_autofree gchar   *path   = NULL;
    gboolean            ret;

    ret = write_temp_config_str(TEST_CONFIG_WITH_HEARTBEAT, &path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    config = lc_config_new();
    ret = lc_config_load_from_path(config, path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    /* Should default to TRUE when not specified */
    g_assert_true(lc_config_get_heartbeat_suppress_ok(config));

    g_unlink(path);
}

/**
 * test_config_heartbeat_suppress_disabled:
 *
 * Verifies that heartbeat suppress_heartbeat_ok can be explicitly
 * set to false.
 */
static void
test_config_heartbeat_suppress_disabled(void)
{
    g_autoptr(LcConfig) config = NULL;
    g_autoptr(GError)   error  = NULL;
    g_autofree gchar   *path   = NULL;
    gboolean            ret;

    ret = write_temp_config_str(TEST_CONFIG_HEARTBEAT_NO_SUPPRESS,
                                &path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    config = lc_config_new();
    ret = lc_config_load_from_path(config, path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    /* Explicitly set to false */
    g_assert_false(lc_config_get_heartbeat_suppress_ok(config));

    g_unlink(path);
}

/**
 * test_config_cron_suppress_heartbeat_ok:
 *
 * Verifies that per-cron-job suppress_heartbeat_ok is parsed
 * correctly: TRUE when set, FALSE when omitted.
 */
static void
test_config_cron_suppress_heartbeat_ok(void)
{
    g_autoptr(LcConfig) config = NULL;
    g_autoptr(GError)   error  = NULL;
    g_autofree gchar   *path   = NULL;
    gboolean            ret;
    GPtrArray          *jobs;
    LcCronJob          *job;

    ret = write_temp_config_str(TEST_CONFIG_CRON_SUPPRESS, &path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    config = lc_config_new();
    ret = lc_config_load_from_path(config, path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    jobs = lc_config_get_cron_jobs(config);
    g_assert_nonnull(jobs);
    g_assert_cmpuint(jobs->len, ==, 2);

    /* First job has suppress_heartbeat_ok: true */
    job = (LcCronJob *)g_ptr_array_index(jobs, 0);
    g_assert_cmpstr(lc_cron_job_get_name(job), ==, "job-with-suppress");
    g_assert_true(lc_cron_job_get_suppress_heartbeat_ok(job));

    /* Second job has no suppress_heartbeat_ok -> defaults to FALSE */
    job = (LcCronJob *)g_ptr_array_index(jobs, 1);
    g_assert_cmpstr(lc_cron_job_get_name(job), ==, "job-without-suppress");
    g_assert_false(lc_cron_job_get_suppress_heartbeat_ok(job));

    g_unlink(path);
}

/* Config with permission whitelists */
static const gchar *TEST_CONFIG_WITH_PERMISSIONS =
    "agent:\n"
    "  name: perm-agent\n"
    "  workspace: /tmp/test-workspace\n"
    "\n"
    "ai:\n"
    "  model: sonnet\n"
    "\n"
    "session:\n"
    "  max_sessions: 5\n"
    "  timeout_minutes: 15\n"
    "  command_allowed_users:\n"
    "    - \"@admin:example.com\"\n"
    "    - \"@zach:example.com\"\n"
    "\n"
    "messages:\n"
    "  command_allowed_users:\n"
    "    - \"@admin:example.com\"\n";

/**
 * test_config_session_permissions:
 *
 * Verifies that session command_allowed_users are parsed correctly
 * from the session section.
 */
static void
test_config_session_permissions(void)
{
    g_autoptr(LcConfig) config = NULL;
    g_autoptr(GError)   error  = NULL;
    g_autofree gchar   *path   = NULL;
    gboolean            ret;
    GStrv               users;

    ret = write_temp_config_str(TEST_CONFIG_WITH_PERMISSIONS, &path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    config = lc_config_new();
    ret = lc_config_load_from_path(config, path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    users = lc_config_get_session_command_allowed_users(config);
    g_assert_nonnull(users);
    g_assert_cmpstr(users[0], ==, "@admin:example.com");
    g_assert_cmpstr(users[1], ==, "@zach:example.com");
    g_assert_null(users[2]);

    g_unlink(path);
}

/**
 * test_config_message_permissions:
 *
 * Verifies that message command_allowed_users are parsed correctly
 * from the messages section.
 */
static void
test_config_message_permissions(void)
{
    g_autoptr(LcConfig) config = NULL;
    g_autoptr(GError)   error  = NULL;
    g_autofree gchar   *path   = NULL;
    gboolean            ret;
    GStrv               users;

    ret = write_temp_config_str(TEST_CONFIG_WITH_PERMISSIONS, &path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    config = lc_config_new();
    ret = lc_config_load_from_path(config, path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    users = lc_config_get_message_command_allowed_users(config);
    g_assert_nonnull(users);
    g_assert_cmpstr(users[0], ==, "@admin:example.com");
    g_assert_null(users[1]);

    g_unlink(path);
}

/**
 * test_config_permissions_absent:
 *
 * Verifies that when no permission sections are configured, the
 * accessors return NULL (nobody allowed).
 */
static void
test_config_permissions_absent(void)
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

    g_assert_null(lc_config_get_session_command_allowed_users(config));
    g_assert_null(lc_config_get_message_command_allowed_users(config));

    g_unlink(path);
}

/* ========================================================================= */
/* edge case tests                                                           */
/* ========================================================================= */

/* Minimal config: only required sections */
static const gchar *TEST_CONFIG_MINIMAL =
    "agent:\n"
    "  name: minimal\n";

/**
 * test_config_minimal:
 *
 * A minimal config with only agent.name set must load successfully
 * and return sane defaults for everything else.
 */
static void
test_config_minimal(void)
{
    g_autoptr(LcConfig) config = NULL;
    g_autoptr(GError)   error  = NULL;
    g_autofree gchar   *path   = NULL;
    gboolean            ret;

    ret = write_temp_config_str(TEST_CONFIG_MINIMAL, &path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    config = lc_config_new();
    ret = lc_config_load_from_path(config, path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    g_assert_cmpstr(lc_config_get_agent_name(config), ==, "minimal");
    g_assert_null(lc_config_get_agent_workspace(config));
    g_assert_null(lc_config_get_ai_model(config));
    g_assert_null(lc_config_get_identity_files(config));

    /*
     * persist_dir defaults rather than staying unset.  Unset never meant
     * "do not persist" to anything that reads it -- the session manager
     * and message tracker went on attempting saves and failed each one
     * with "No persist_dir configured" -- so an absent key bought a
     * warning per save and no saved sessions.
     */
    {
        const gchar *dir = lc_config_get_session_persist_dir(config);
        g_autofree gchar *want =
            g_build_filename(g_get_user_state_dir(), "libreclaw",
                             "sessions", NULL);
        g_assert_cmpstr(dir, ==, want);
    }

    /* session defaults */
    g_assert_cmpint(lc_config_get_max_sessions(config), ==, 10);
    g_assert_cmpint(lc_config_get_session_timeout_minutes(config), ==, 30);
    g_assert_cmpuint(lc_config_get_session_max_wait_queue_depth(config),
                     ==, 32);
    g_assert_cmpuint(lc_config_get_session_max_queue_wait_seconds(config),
                     ==, 300);
    g_assert_cmpuint(lc_config_get_session_max_parked(config), ==, 0);
    g_assert_cmpint(lc_config_get_routing_mode(config), ==,
                    LC_ROUTING_MODE_SENDER_ROOM);

    /* channel lookups on missing channels section */
    g_assert_false(lc_config_get_channel_enabled(config, "matrix"));
    g_assert_null(lc_config_get_channel_string(config, "matrix", "homeserver"));

    /* hooks, cron, commands, permissions all absent */
    g_assert_null(lc_config_get_hooks(config));
    g_assert_null(lc_config_get_cron_jobs(config));
    g_assert_null(lc_config_get_commands(config));
    g_assert_null(lc_config_get_bang_passthrough_rooms(config));
    g_assert_null(lc_config_get_session_command_allowed_users(config));
    g_assert_null(lc_config_get_message_command_allowed_users(config));

    /* heartbeat defaults */
    g_assert_false(lc_config_get_heartbeat_enabled(config));
    g_assert_cmpuint(lc_config_get_heartbeat_interval_seconds(config),
                     ==, 1800);

    g_unlink(path);
}

/* Config with timeout_minutes: -1 */
static const gchar *TEST_CONFIG_TIMEOUT_NEVER =
    "agent:\n"
    "  name: timeout-test\n"
    "\n"
    "session:\n"
    "  timeout_minutes: -1\n";

/**
 * test_config_timeout_never_expire:
 *
 * timeout_minutes: -1 must pass through as -1 (never expire).
 */
static void
test_config_timeout_never_expire(void)
{
    g_autoptr(LcConfig) config = NULL;
    g_autoptr(GError)   error  = NULL;
    g_autofree gchar   *path   = NULL;
    gboolean            ret;

    ret = write_temp_config_str(TEST_CONFIG_TIMEOUT_NEVER, &path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    config = lc_config_new();
    ret = lc_config_load_from_path(config, path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    g_assert_cmpint(lc_config_get_session_timeout_minutes(config), ==, -1);

    g_unlink(path);
}

/* Config with timeout_minutes: 0 (should clamp to default 30) */
static const gchar *TEST_CONFIG_TIMEOUT_ZERO =
    "agent:\n"
    "  name: timeout-zero\n"
    "\n"
    "session:\n"
    "  timeout_minutes: 0\n";

/**
 * test_config_timeout_zero_defaults:
 *
 * timeout_minutes: 0 must default to 30, not 0.
 */
static void
test_config_timeout_zero_defaults(void)
{
    g_autoptr(LcConfig) config = NULL;
    g_autoptr(GError)   error  = NULL;
    g_autofree gchar   *path   = NULL;
    gboolean            ret;

    ret = write_temp_config_str(TEST_CONFIG_TIMEOUT_ZERO, &path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    config = lc_config_new();
    ret = lc_config_load_from_path(config, path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    g_assert_cmpint(lc_config_get_session_timeout_minutes(config), ==, 30);

    g_unlink(path);
}

/* Config with routing_mode: room */
static const gchar *TEST_CONFIG_ROOM_MODE =
    "agent:\n"
    "  name: room-mode\n"
    "\n"
    "session:\n"
    "  routing_mode: room\n";

/**
 * test_config_routing_mode_room:
 *
 * routing_mode: room must parse to LC_ROUTING_MODE_ROOM.
 */
static void
test_config_routing_mode_room(void)
{
    g_autoptr(LcConfig) config = NULL;
    g_autoptr(GError)   error  = NULL;
    g_autofree gchar   *path   = NULL;
    gboolean            ret;

    ret = write_temp_config_str(TEST_CONFIG_ROOM_MODE, &path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    config = lc_config_new();
    ret = lc_config_load_from_path(config, path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    g_assert_cmpint(lc_config_get_routing_mode(config), ==,
                    LC_ROUTING_MODE_ROOM);

    g_unlink(path);
}

/*
 * Both spellings of the default, and the new mode.
 *
 * "sender_room" is what this key documented first; "sender-room" is
 * the enum's own nickname, which is what a downstream generator
 * walking lc_routing_mode_get_type() writes.  A parser accepting only
 * one turns the other into a warning that silently reverts the mode --
 * the config *says* agent-shaped routing and the fleet quietly runs
 * partitioned.
 */
static void
test_config_routing_mode_spellings(void)
{
    static const struct {
        const gchar  *raw;
        LcRoutingMode want;
    } cases[] = {
        { "sender_room", LC_ROUTING_MODE_SENDER_ROOM },
        { "sender-room", LC_ROUTING_MODE_SENDER_ROOM },
        { "room",        LC_ROUTING_MODE_ROOM },
        { "agent",       LC_ROUTING_MODE_AGENT },
    };
    gsize i;

    for (i = 0; i < G_N_ELEMENTS(cases); i++) {
        g_autoptr(LcConfig) config = NULL;
        g_autoptr(GError)   error  = NULL;
        g_autofree gchar   *path   = NULL;
        g_autofree gchar   *yaml   = NULL;
        gboolean            ret;

        yaml = g_strdup_printf("agent:\n"
                               "  name: spellings\n"
                               "\n"
                               "session:\n"
                               "  routing_mode: %s\n", cases[i].raw);

        ret = write_temp_config_str(yaml, &path, &error);
        g_assert_no_error(error);
        g_assert_true(ret);

        config = lc_config_new();
        ret = lc_config_load_from_path(config, path, &error);
        g_assert_no_error(error);
        g_assert_true(ret);

        g_assert_cmpint(lc_config_get_routing_mode(config), ==,
                        cases[i].want);

        g_unlink(path);
    }
}

/*
 * Every nickname the enum can produce must parse back to its own
 * value.  The generator emits whatever lc_routing_mode_get_type()
 * says, so a value added to the enum and forgotten here is a mode a
 * config can name and never get.
 */
static void
test_config_routing_mode_covers_the_enum(void)
{
    GEnumClass *cls;
    guint       i;

    cls = g_type_class_ref(LC_TYPE_ROUTING_MODE);

    for (i = 0; i < cls->n_values; i++) {
        const GEnumValue   *value = &cls->values[i];
        g_autoptr(LcConfig) config = NULL;
        g_autoptr(GError)   error  = NULL;
        g_autofree gchar   *path   = NULL;
        g_autofree gchar   *yaml   = NULL;
        gboolean            ret;

        yaml = g_strdup_printf("agent:\n"
                               "  name: enum-walk\n"
                               "\n"
                               "session:\n"
                               "  routing_mode: %s\n", value->value_nick);

        ret = write_temp_config_str(yaml, &path, &error);
        g_assert_no_error(error);
        g_assert_true(ret);

        config = lc_config_new();
        ret = lc_config_load_from_path(config, path, &error);
        g_assert_no_error(error);
        g_assert_true(ret);

        g_assert_cmpint(lc_config_get_routing_mode(config), ==,
                        value->value);

        g_unlink(path);
    }

    g_type_class_unref(cls);
}

/* Config with workspace containing tilde */
static const gchar *TEST_CONFIG_TILDE =
    "agent:\n"
    "  name: tilde-test\n"
    "  workspace: ~/my-workspace\n"
    "\n"
    "session:\n"
    "  persist_dir: ~/my-sessions\n";

/**
 * test_config_tilde_expansion:
 *
 * Paths with ~ should be expanded to the home directory.
 */
static void
test_config_tilde_expansion(void)
{
    g_autoptr(LcConfig) config = NULL;
    g_autoptr(GError)   error  = NULL;
    g_autofree gchar   *path   = NULL;
    g_autofree gchar   *expected_ws  = NULL;
    g_autofree gchar   *expected_dir = NULL;
    gboolean            ret;

    ret = write_temp_config_str(TEST_CONFIG_TILDE, &path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    config = lc_config_new();
    ret = lc_config_load_from_path(config, path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    expected_ws = g_build_filename(g_get_home_dir(), "my-workspace", NULL);
    expected_dir = g_build_filename(g_get_home_dir(), "my-sessions", NULL);

    g_assert_cmpstr(lc_config_get_agent_workspace(config), ==, expected_ws);
    g_assert_cmpstr(lc_config_get_session_persist_dir(config), ==, expected_dir);

    g_unlink(path);
}

/*
 * An empty persist_dir turns persistence off, for anyone who genuinely
 * wants no session state on disk.  Without this there would be no way to
 * say so once the key started defaulting.  Both spellings: a quoted ""
 * is the empty string and a bare key is null, and each has to mean off.
 */
static void
test_config_persist_dir_explicit_off(void)
{
    static const gchar *yamls[] = {
        "agent:\n"
        "  name: nopersist\n"
        "session:\n"
        "  persist_dir: \"\"\n",
        "agent:\n"
        "  name: nopersist\n"
        "session:\n"
        "  persist_dir: ''\n",
        "agent:\n"
        "  name: nopersist\n"
        "session:\n"
        "  persist_dir:\n",
    };
    guint i;

    for (i = 0; i < G_N_ELEMENTS(yamls); i++)
    {
        g_autofree gchar   *path  = NULL;
        g_autoptr(LcConfig) config = lc_config_new();
        g_autoptr(GError)   error = NULL;

        g_assert_true(write_temp_config_str(yamls[i], &path, &error));
        g_assert_no_error(error);
        g_assert_true(lc_config_load_from_path(config, path, &error));
        g_assert_no_error(error);
        g_assert_null(lc_config_get_session_persist_dir(config));
        g_unlink(path);
    }
}

/*
 * An embedder with its own idea of where state belongs can override the
 * config file, which is the only way to configure this without one.
 */
static void
test_config_persist_dir_setter(void)
{
    g_autoptr(LcConfig) config = lc_config_new();

    lc_config_set_session_persist_dir(config, "/tmp/lc-set-persist");
    g_assert_cmpstr(lc_config_get_session_persist_dir(config), ==,
                    "/tmp/lc-set-persist");

    lc_config_set_session_persist_dir(config, NULL);
    g_assert_null(lc_config_get_session_persist_dir(config));
}

/**
 * test_config_unloaded_returns_defaults:
 *
 * An LcConfig that was never loaded must return safe defaults,
 * not crash.
 */
static void
test_config_unloaded_returns_defaults(void)
{
    g_autoptr(LcConfig) config = NULL;

    config = lc_config_new();

    g_assert_null(lc_config_get_agent_name(config));
    g_assert_null(lc_config_get_agent_workspace(config));
    g_assert_null(lc_config_get_ai_model(config));
    g_assert_cmpint(lc_config_get_max_sessions(config), ==, 10);
    g_assert_cmpint(lc_config_get_session_timeout_minutes(config), ==, 30);
    g_assert_false(lc_config_get_channel_enabled(config, "matrix"));
    g_assert_null(lc_config_get_hooks(config));
    g_assert_false(lc_config_get_heartbeat_enabled(config));
}

/* ========================================================================= */
/* Model fallback chain                                                      */
/* ========================================================================= */

/* Config with ai.model as a single string (backward compat) */
static const gchar *TEST_CONFIG_SINGLE_MODEL =
    "agent:\n"
    "  name: single-model\n"
    "\n"
    "ai:\n"
    "  model: opus\n";

/**
 * test_config_ai_models_single:
 *
 * When ai.model is a scalar string, lc_config_get_ai_models() should
 * return a 1-element array. lc_config_get_ai_model() still works.
 */
static void
test_config_ai_models_single(void)
{
    g_autoptr(LcConfig) config = NULL;
    g_autoptr(GError)   error  = NULL;
    g_autofree gchar   *path   = NULL;
    gboolean            ret;
    GStrv               models;

    ret = write_temp_config_str(TEST_CONFIG_SINGLE_MODEL, &path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    config = lc_config_new();
    ret = lc_config_load_from_path(config, path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    /* Single scalar still works via get_ai_model */
    g_assert_cmpstr(lc_config_get_ai_model(config), ==, "opus");

    /* get_ai_models wraps it in a 1-element array */
    models = lc_config_get_ai_models(config);
    g_assert_nonnull(models);
    g_assert_cmpstr(models[0], ==, "opus");
    g_assert_null(models[1]);

    g_unlink(path);
}

/* Config with ai.model as a sequence (fallback chain) */
static const gchar *TEST_CONFIG_MODEL_CHAIN =
    "agent:\n"
    "  name: chain-model\n"
    "\n"
    "ai:\n"
    "  model:\n"
    "    - opus\n"
    "    - sonnet\n"
    "    - haiku\n";

/**
 * test_config_ai_models_chain:
 *
 * When ai.model is a YAML sequence, lc_config_get_ai_models() returns
 * all models in order. lc_config_get_ai_model() still returns the
 * first entry (primary model) for backward compatibility.
 */
static void
test_config_ai_models_chain(void)
{
    g_autoptr(LcConfig) config = NULL;
    g_autoptr(GError)   error  = NULL;
    g_autofree gchar   *path   = NULL;
    gboolean            ret;
    GStrv               models;

    ret = write_temp_config_str(TEST_CONFIG_MODEL_CHAIN, &path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    config = lc_config_new();
    ret = lc_config_load_from_path(config, path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    /* get_ai_model returns the first (primary) model */
    g_assert_cmpstr(lc_config_get_ai_model(config), ==, "opus");

    /* get_ai_models returns all three */
    models = lc_config_get_ai_models(config);
    g_assert_nonnull(models);
    g_assert_cmpstr(models[0], ==, "opus");
    g_assert_cmpstr(models[1], ==, "sonnet");
    g_assert_cmpstr(models[2], ==, "haiku");
    g_assert_null(models[3]);

    g_unlink(path);
}

/*
 * Chain entries that match ai.providers names must be resolved to the
 * provider's `model:` field (same resolution the singular getter does)
 * so the fallback chain reaches the AI client with real model
 * identifiers, not bare aliases that claude maps to wrong window sizes.
 *
 * Unmatched entries must pass through verbatim so literal model strings
 * still work alongside named-provider entries.
 */
static const gchar *TEST_CONFIG_MODEL_CHAIN_RESOLVES =
    "agent:\n"
    "  name: chain-resolve\n"
    "\n"
    "ai:\n"
    "  providers:\n"
    "    - name: opus\n"
    "      provider: claude-code\n"
    "      model: \"claude-opus-4-7[1m]\"\n"
    "    - name: sonnet\n"
    "      provider: claude-code\n"
    "      model: \"claude-sonnet-4-6\"\n"
    "    - name: noname\n"
    "      provider: claude-code\n"
    "  default: opus\n"
    "  model:\n"
    "    - opus\n"
    "    - sonnet\n"
    "    - haiku\n"
    "    - noname\n"
    "    - claude-opus-4-7[1m]\n";

static void
test_config_ai_models_chain_resolves(void)
{
    g_autoptr(LcConfig) config = NULL;
    g_autoptr(GError)   error  = NULL;
    g_autofree gchar   *path   = NULL;
    gboolean            ret;
    GStrv               models;

    ret = write_temp_config_str(TEST_CONFIG_MODEL_CHAIN_RESOLVES,
                                 &path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    config = lc_config_new();
    ret = lc_config_load_from_path(config, path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    /* Singular getter resolves to the default provider's model */
    g_assert_cmpstr(lc_config_get_ai_model(config), ==,
                    "claude-opus-4-7[1m]");

    /* Chain getter must resolve names through ai.providers, identical
     * to the singular getter — this is the regression Fai caught. */
    models = lc_config_get_ai_models(config);
    g_assert_nonnull(models);

    /* "opus" → matched provider → model string */
    g_assert_cmpstr(models[0], ==, "claude-opus-4-7[1m]");

    /* "sonnet" → matched provider → model string */
    g_assert_cmpstr(models[1], ==, "claude-sonnet-4-6");

    /* "haiku" → no matching provider → verbatim pass-through */
    g_assert_cmpstr(models[2], ==, "haiku");

    /* "noname" → matches a provider that has no model: field → falls
     * back to the bare name (nothing to resolve to) */
    g_assert_cmpstr(models[3], ==, "noname");

    /* "claude-opus-4-7[1m]" → no matching provider name → verbatim */
    g_assert_cmpstr(models[4], ==, "claude-opus-4-7[1m]");

    g_assert_null(models[5]);

    g_unlink(path);
}

/* ========================================================================= */
/* Config hot-reload                                                         */
/* ========================================================================= */

/**
 * test_config_get_path:
 *
 * After loading from a path, lc_config_get_path() must return
 * that same path.
 */
static void
test_config_get_path(void)
{
    g_autoptr(LcConfig) config = NULL;
    g_autoptr(GError)   error  = NULL;
    g_autofree gchar   *path   = NULL;
    gboolean            ret;

    ret = write_temp_config(&path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    config = lc_config_new();
    g_assert_null(lc_config_get_path(config));

    ret = lc_config_load_from_path(config, path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    g_assert_cmpstr(lc_config_get_path(config), ==, path);

    g_unlink(path);
}

/**
 * test_config_reload_updates_values:
 *
 * Loads config, modifies the file on disk, calls lc_config_reload(),
 * and verifies that getters return the updated values.
 */
static void
test_config_reload_updates_values(void)
{
    g_autoptr(LcConfig) config = NULL;
    g_autoptr(GError)   error  = NULL;
    g_autofree gchar   *path   = NULL;
    gboolean            ret;

    static const gchar *UPDATED_CONFIG =
        "agent:\n"
        "  name: updated-agent\n"
        "  workspace: /tmp/updated-workspace\n"
        "\n"
        "ai:\n"
        "  model:\n"
        "    - opus\n"
        "    - haiku\n"
        "\n"
        "session:\n"
        "  max_sessions: 20\n"
        "  timeout_minutes: 60\n";

    /* Load initial config */
    ret = write_temp_config(&path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    config = lc_config_new();
    ret = lc_config_load_from_path(config, path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    /* Verify initial values */
    g_assert_cmpstr(lc_config_get_agent_name(config), ==, "test-agent");
    g_assert_cmpint(lc_config_get_max_sessions(config), ==, 5);
    g_assert_cmpint(lc_config_get_session_timeout_minutes(config), ==, 15);
    g_assert_cmpstr(lc_config_get_ai_model(config), ==, "sonnet");

    /* Overwrite the file with new values */
    ret = g_file_set_contents(path, UPDATED_CONFIG, -1, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    /* Reload */
    ret = lc_config_reload(config, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    /* Verify updated values */
    g_assert_cmpstr(lc_config_get_agent_name(config), ==, "updated-agent");
    g_assert_cmpstr(lc_config_get_agent_workspace(config), ==,
                    "/tmp/updated-workspace");
    g_assert_cmpint(lc_config_get_max_sessions(config), ==, 20);
    g_assert_cmpint(lc_config_get_session_timeout_minutes(config), ==, 60);

    /* Model chain updated */
    {
        GStrv models;

        models = lc_config_get_ai_models(config);
        g_assert_nonnull(models);
        g_assert_cmpstr(models[0], ==, "opus");
        g_assert_cmpstr(models[1], ==, "haiku");
        g_assert_null(models[2]);
    }

    /* Path is preserved after reload */
    g_assert_cmpstr(lc_config_get_path(config), ==, path);

    g_unlink(path);
}

/* Counter for signal emission test */
static gint reload_signal_count = 0;

static void
on_config_reloaded_count(LcConfig *config, gpointer user_data)
{
    (void)config;
    (void)user_data;
    reload_signal_count++;
}

/**
 * test_config_reload_emits_signal:
 *
 * Verifies that lc_config_reload() emits "config-reloaded" on
 * success.
 */
static void
test_config_reload_emits_signal(void)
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

    reload_signal_count = 0;
    g_signal_connect(config, "config-reloaded",
                     G_CALLBACK(on_config_reloaded_count), NULL);

    /* Reload successfully -> signal emitted */
    ret = lc_config_reload(config, &error);
    g_assert_no_error(error);
    g_assert_true(ret);
    g_assert_cmpint(reload_signal_count, ==, 1);

    /* Reload again -> signal emitted again */
    ret = lc_config_reload(config, &error);
    g_assert_no_error(error);
    g_assert_true(ret);
    g_assert_cmpint(reload_signal_count, ==, 2);

    g_unlink(path);
}

/**
 * test_config_reload_bad_yaml:
 *
 * If the file is overwritten with invalid YAML, lc_config_reload()
 * should return FALSE and set an error, and the configuration in force
 * should stay as it was: a file caught half-saved used to leave a daemon
 * with no configuration at all until the next good one.
 */
static void
test_config_reload_bad_yaml(void)
{
    g_autoptr(LcConfig) config = NULL;
    g_autoptr(GError)   error  = NULL;
    g_autofree gchar   *path   = NULL;
    g_autofree gchar   *model  = NULL;
    g_autofree gchar   *name   = NULL;
    gboolean            ret;

    ret = write_temp_config(&path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    config = lc_config_new();
    ret = lc_config_load_from_path(config, path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    model = g_strdup(lc_config_get_ai_model(config));
    name  = g_strdup(lc_config_get_agent_name(config));
    g_assert_nonnull(model);
    g_assert_nonnull(name);

    reload_signal_count = 0;
    g_signal_connect(config, "config-reloaded",
                     G_CALLBACK(on_config_reloaded_count), NULL);

    /* Overwrite with invalid YAML */
    ret = g_file_set_contents(path, "{{{{not yaml!!", -1, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    /* Reload should fail */
    ret = lc_config_reload(config, &error);
    g_assert_false(ret);
    g_assert_nonnull(error);

    /* Signal should NOT have been emitted */
    g_assert_cmpint(reload_signal_count, ==, 0);

    /* Everything is still there, a lazily read section included. */
    g_assert_cmpstr(lc_config_get_ai_model(config), ==, model);
    g_assert_cmpstr(lc_config_get_agent_name(config), ==, name);
    g_assert_cmpstr(lc_config_get_path(config), ==, path);

    /* A document that is not a mapping is refused the same way. */
    g_clear_error(&error);
    g_assert_true(g_file_set_contents(path, "- one\n- two\n", -1, NULL));
    g_assert_false(lc_config_reload(config, &error));
    g_assert_nonnull(error);
    g_assert_cmpstr(lc_config_get_ai_model(config), ==, model);

    g_unlink(path);
}

/**
 * test_config_reload_rereads_every_section:
 *
 * Nothing a getter worked out from the old file outlives it.  These
 * sections are read once and kept, and a reload used to miss them: a user
 * taken off an allowlist stayed on it for the life of the process.
 */
static void
test_config_reload_rereads_every_section(void)
{
    static const gchar *before =
        "agent:\n"
        "  skills_dir: /one/skills\n"
        "ai:\n"
        "  subagent:\n"
        "    command_allowed_users: [\"@old:example.org\"]\n"
        "skills:\n"
        "  command_allowed_users: [\"@old:example.org\"]\n"
        "pricing:\n"
        "  models:\n"
        "    - model: some-model\n"
        "      input_per_mtok: 1\n"
        "      output_per_mtok: 2\n"
        "cost_budget:\n"
        "  matrix:\n"
        "    daily_limit_tokens: 5\n"
        "heartbeat:\n"
        "  enabled: true\n"
        "  schedule: \"0 0 * * * *\"\n";
    g_autoptr(LcConfig) config = lc_config_new();
    g_autoptr(GError)   error  = NULL;
    g_autofree gchar   *path   = NULL;

    g_assert_true(write_temp_config_str(before, &path, &error));
    g_assert_true(lc_config_load_from_path(config, path, &error));
    g_assert_no_error(error);

    g_assert_nonnull(lc_config_get_subagent_command_allowed_users(config));
    g_assert_nonnull(lc_config_get_skills_command_allowed_users(config));
    g_assert_nonnull(lc_config_get_model_prices(config));
    g_assert_nonnull(lc_config_get_budget_limits(config));
    g_assert_cmpstr(lc_config_get_agent_skills_dir(config), ==,
                    "/one/skills");
    g_assert_cmpstr(lc_config_get_heartbeat_schedule(config), ==,
                    "0 0 * * * *");

    g_assert_true(g_file_set_contents(path,
        "agent:\n  skills_dir: /two/skills\n", -1, NULL));
    g_assert_true(lc_config_reload(config, &error));
    g_assert_no_error(error);

    g_assert_null(lc_config_get_subagent_command_allowed_users(config));
    g_assert_null(lc_config_get_skills_command_allowed_users(config));
    g_assert_null(lc_config_get_model_prices(config));
    g_assert_null(lc_config_get_budget_limits(config));
    g_assert_cmpstr(lc_config_get_agent_skills_dir(config), ==,
                    "/two/skills");
    g_assert_null(lc_config_get_heartbeat_schedule(config));

    g_unlink(path);
}

/**
 * test_config_cron_max_concurrent:
 *
 * One run of a job at a time unless it says otherwise, and a number that
 * means nothing is the default rather than a very large one.
 */
static void
test_config_cron_max_concurrent(void)
{
    static const gchar *yaml =
        "cron:\n"
        "  - name: unset\n"
        "    interval_seconds: 60\n"
        "    command: \"true\"\n"
        "  - name: three\n"
        "    interval_seconds: 60\n"
        "    command: \"true\"\n"
        "    max_concurrent: 3\n"
        "  - name: unlimited\n"
        "    interval_seconds: 60\n"
        "    command: \"true\"\n"
        "    max_concurrent: 0\n"
        "  - name: negative\n"
        "    interval_seconds: 60\n"
        "    command: \"true\"\n"
        "    max_concurrent: -2\n";
    static const guint expected[] = { 1, 3, 0, 1 };
    g_autoptr(LcConfig) config = lc_config_new();
    g_autoptr(GError)   error  = NULL;
    g_autofree gchar   *path   = NULL;
    GLogLevelFlags      fatal;
    GPtrArray          *jobs;
    guint               i;

    g_assert_true(write_temp_config_str(yaml, &path, &error));
    g_assert_true(lc_config_load_from_path(config, path, &error));
    g_assert_no_error(error);

    fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK);
    jobs = lc_config_get_cron_jobs(config);
    g_log_set_always_fatal(fatal);
    g_assert_nonnull(jobs);
    g_assert_cmpuint(jobs->len, ==, G_N_ELEMENTS(expected));
    for (i = 0; i < jobs->len; i++)
        g_assert_cmpuint(lc_cron_job_get_max_concurrent(
            g_ptr_array_index(jobs, i)), ==, expected[i]);

    g_unlink(path);
}

/**
 * test_config_reload_no_path:
 *
 * Calling lc_config_reload() on a config that was never loaded
 * should fail gracefully.
 */
static void
test_config_reload_no_path(void)
{
    g_autoptr(LcConfig) config = NULL;
    g_autoptr(GError)   error  = NULL;
    gboolean            ret;

    config = lc_config_new();

    ret = lc_config_reload(config, &error);
    g_assert_false(ret);
    g_assert_nonnull(error);
}

/**
 * test_session_manager_set_limits:
 *
 * Verifies that the new set_max_sessions() and set_timeout_minutes()
 * setters work correctly on the session manager.
 */
static void
test_session_manager_set_limits(void)
{
    g_autoptr(LcSessionManager) mgr = NULL;

    mgr = lc_session_manager_new(5, 15, "sonnet",
                                  "You are a test bot.", "/tmp");

    /* Initial values: create sessions up to limit */
    g_assert_nonnull(lc_session_manager_get_or_create(mgr, "s1"));
    g_assert_nonnull(lc_session_manager_get_or_create(mgr, "s2"));
    g_assert_nonnull(lc_session_manager_get_or_create(mgr, "s3"));
    g_assert_nonnull(lc_session_manager_get_or_create(mgr, "s4"));
    g_assert_nonnull(lc_session_manager_get_or_create(mgr, "s5"));
    g_assert_cmpuint(lc_session_manager_get_count(mgr), ==, 5);

    /* At max=5, a 6th parks the least recently used idle one */
    g_assert_nonnull(lc_session_manager_get_or_create(mgr, "s6"));
    g_assert_cmpuint(lc_session_manager_get_count(mgr), ==, 5);
    g_assert_null(lc_session_manager_get(mgr, "s1"));

    /* Raise the limit: room without parking anything */
    lc_session_manager_set_max_sessions(mgr, 10);
    g_assert_nonnull(lc_session_manager_get_or_create(mgr, "s7"));
    g_assert_cmpuint(lc_session_manager_get_count(mgr), ==, 6);
    g_assert_nonnull(lc_session_manager_get(mgr, "s2"));

    /* Lower the limit: existing sessions are kept until a new one needs
     * room, which then parks as many as it takes to fit */
    lc_session_manager_set_max_sessions(mgr, 3);
    g_assert_cmpuint(lc_session_manager_get_count(mgr), ==, 6);
    g_assert_nonnull(lc_session_manager_get_or_create(mgr, "s8"));
    g_assert_cmpuint(lc_session_manager_get_count(mgr), ==, 3);
    g_assert_nonnull(lc_session_manager_get(mgr, "s6"));
    g_assert_nonnull(lc_session_manager_get(mgr, "s7"));
    g_assert_nonnull(lc_session_manager_get(mgr, "s8"));
    g_assert_null(lc_session_manager_get(mgr, "s2"));

    /* Timeout setter doesn't crash (functional test requires reap) */
    lc_session_manager_set_timeout_minutes(mgr, 60);
    lc_session_manager_set_timeout_minutes(mgr, -1);
}

/* ---- Cron & heartbeat model override tests ---- */

static const gchar *TEST_CONFIG_CRON_MODEL =
    "agent:\n"
    "  name: test-agent\n"
    "  workspace: /tmp/test-workspace\n"
    "\n"
    "ai:\n"
    "  model: opus\n"
    "\n"
    "session:\n"
    "  max_sessions: 5\n"
    "  timeout_minutes: 15\n"
    "\n"
    "cron:\n"
    "  - name: cheap-check\n"
    "    interval_seconds: 300\n"
    "    payload_kind: ai_prompt\n"
    "    prompt: Quick check\n"
    "    model: haiku\n"
    "    enabled: true\n"
    "  - name: expensive-task\n"
    "    interval_seconds: 3600\n"
    "    payload_kind: ai_prompt\n"
    "    prompt: Deep analysis\n"
    "    enabled: true\n";

/**
 * test_config_cron_model_override:
 *
 * Loads a config with two cron jobs: one with a model override and
 * one without. Verifies that the override is parsed correctly and
 * the default returns NULL.
 */
static void
test_config_cron_model_override(void)
{
    g_autoptr(LcConfig) config = NULL;
    g_autoptr(GError)   error  = NULL;
    g_autofree gchar   *path   = NULL;
    gboolean            ret;
    GPtrArray          *jobs;
    LcCronJob          *job0;
    LcCronJob          *job1;

    ret = write_temp_config_str(TEST_CONFIG_CRON_MODEL, &path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    config = lc_config_new();
    ret = lc_config_load_from_path(config, path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    jobs = lc_config_get_cron_jobs(config);
    g_assert_nonnull(jobs);
    g_assert_cmpuint(jobs->len, ==, 2);

    job0 = (LcCronJob *)g_ptr_array_index(jobs, 0);
    job1 = (LcCronJob *)g_ptr_array_index(jobs, 1);

    /* First job has model override */
    g_assert_cmpstr(lc_cron_job_get_name(job0), ==, "cheap-check");
    g_assert_cmpstr(lc_cron_job_get_model(job0), ==, "haiku");

    /* Second job has no model override -- uses global */
    g_assert_cmpstr(lc_cron_job_get_name(job1), ==, "expensive-task");
    g_assert_null(lc_cron_job_get_model(job1));

    g_unlink(path);
}

static const gchar *TEST_CONFIG_HEARTBEAT_MODEL =
    "agent:\n"
    "  name: test-agent\n"
    "  workspace: /tmp/test-workspace\n"
    "\n"
    "ai:\n"
    "  model: opus\n"
    "\n"
    "session:\n"
    "  max_sessions: 5\n"
    "  timeout_minutes: 15\n"
    "\n"
    "heartbeat:\n"
    "  enabled: true\n"
    "  interval_seconds: 900\n"
    "  file: HEARTBEAT.md\n"
    "  model: sonnet\n";

/**
 * test_config_heartbeat_model:
 *
 * Loads a config with a heartbeat model override and verifies
 * the getter returns the correct value.
 */
static void
test_config_heartbeat_model(void)
{
    g_autoptr(LcConfig) config = NULL;
    g_autoptr(GError)   error  = NULL;
    g_autofree gchar   *path   = NULL;
    gboolean            ret;

    ret = write_temp_config_str(TEST_CONFIG_HEARTBEAT_MODEL, &path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    config = lc_config_new();
    ret = lc_config_load_from_path(config, path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    g_assert_cmpstr(lc_config_get_heartbeat_model(config), ==, "sonnet");

    g_unlink(path);
}

/**
 * test_config_heartbeat_model_absent:
 *
 * Loads a config with heartbeat but no model field. Verifies the
 * getter returns NULL (uses global model).
 */
static void
test_config_heartbeat_model_absent(void)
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

    /* No heartbeat section => model is NULL */
    g_assert_null(lc_config_get_heartbeat_model(config));

    g_unlink(path);
}

/* ---- Per-room configuration tests ---- */

static const gchar *TEST_CONFIG_ROOM_CONFIGS =
    "agent:\n"
    "  name: test-agent\n"
    "  workspace: /tmp/test-workspace\n"
    "\n"
    "ai:\n"
    "  model: opus\n"
    "\n"
    "channels:\n"
    "  matrix:\n"
    "    enabled: true\n"
    "    homeserver: https://matrix.example.com\n"
    "    user_id: \"@bot:example.com\"\n"
    "    rooms:\n"
    "      - room_id: \"!room1:example.com\"\n"
    "        model: \"sonnet\"\n"
    "      - room_id: \"!room2:example.com\"\n"
    "      - room_id: \"!room3:example.com\"\n"
    "        model: \"haiku\"\n"
    "\n"
    "session:\n"
    "  max_sessions: 5\n"
    "  timeout_minutes: 15\n";

/**
 * test_config_room_configs:
 *
 * Loads a config with three room entries (two with model overrides,
 * one without) and verifies parsing.
 */
static void
test_config_room_configs(void)
{
    g_autoptr(LcConfig) config = NULL;
    g_autoptr(GError)   error  = NULL;
    g_autofree gchar   *path   = NULL;
    gboolean            ret;
    GPtrArray          *rooms;
    LcRoomConfig       *rc0;
    LcRoomConfig       *rc1;
    LcRoomConfig       *rc2;

    ret = write_temp_config_str(TEST_CONFIG_ROOM_CONFIGS, &path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    config = lc_config_new();
    ret = lc_config_load_from_path(config, path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    rooms = lc_config_get_matrix_room_configs(config);
    g_assert_nonnull(rooms);
    g_assert_cmpuint(rooms->len, ==, 3);

    rc0 = (LcRoomConfig *)g_ptr_array_index(rooms, 0);
    g_assert_cmpstr(lc_room_config_get_room_id(rc0), ==,
                    "!room1:example.com");
    g_assert_cmpstr(lc_room_config_get_model(rc0), ==, "sonnet");

    rc1 = (LcRoomConfig *)g_ptr_array_index(rooms, 1);
    g_assert_cmpstr(lc_room_config_get_room_id(rc1), ==,
                    "!room2:example.com");
    g_assert_null(lc_room_config_get_model(rc1));

    rc2 = (LcRoomConfig *)g_ptr_array_index(rooms, 2);
    g_assert_cmpstr(lc_room_config_get_room_id(rc2), ==,
                    "!room3:example.com");
    g_assert_cmpstr(lc_room_config_get_model(rc2), ==, "haiku");

    g_unlink(path);
}

/**
 * test_config_room_configs_absent:
 *
 * Loads a minimal config without a rooms section and verifies
 * the getter returns NULL.
 */
static void
test_config_room_configs_absent(void)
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

    /* No matrix rooms section => NULL */
    g_assert_null(lc_config_get_matrix_room_configs(config));

    g_unlink(path);
}

/* ========================================================================= */
/* Audio configuration parsing                                               */
/* ========================================================================= */

/* Config with a global audio section */
static const gchar *TEST_CONFIG_AUDIO_GLOBAL =
    "agent:\n"
    "  name: audio-agent\n"
    "  workspace: /tmp/test-workspace\n"
    "\n"
    "ai:\n"
    "  model: sonnet\n"
    "\n"
    "session:\n"
    "  max_sessions: 5\n"
    "  timeout_minutes: 15\n"
    "\n"
    "audio:\n"
    "  stt:\n"
    "    enabled: true\n"
    "    provider: whisper\n"
    "    options:\n"
    "      model: whisper-1\n"
    "      api_key_env: OPENAI_API_KEY\n"
    "  tts:\n"
    "    enabled: false\n"
    "    provider: elevenlabs\n"
    "    voice: rachel\n"
    "    options:\n"
    "      api_key_env: ELEVENLABS_API_KEY\n";

/**
 * test_config_audio_global:
 *
 * Loads a config with a global audio section and verifies all fields
 * are parsed correctly.
 */
static void
test_config_audio_global(void)
{
    g_autoptr(LcConfig) config = NULL;
    g_autoptr(GError)   error  = NULL;
    g_autofree gchar   *path   = NULL;
    gboolean            ret;
    const LcAudioConfig *ac;
    GHashTable          *opts;

    ret = write_temp_config_str(TEST_CONFIG_AUDIO_GLOBAL, &path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    config = lc_config_new();
    ret = lc_config_load_from_path(config, path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    ac = lc_config_get_audio_config(config);
    g_assert_nonnull(ac);

    g_assert_cmpint(lc_audio_config_get_stt_enabled(ac), ==, 1);
    g_assert_cmpstr(lc_audio_config_get_stt_provider_name(ac), ==, "whisper");

    opts = lc_audio_config_get_stt_options(ac);
    g_assert_nonnull(opts);
    g_assert_cmpstr(g_hash_table_lookup(opts, "model"), ==, "whisper-1");
    g_assert_cmpstr(g_hash_table_lookup(opts, "api_key_env"), ==,
                    "OPENAI_API_KEY");

    g_assert_cmpint(lc_audio_config_get_tts_enabled(ac), ==, 0);
    g_assert_cmpstr(lc_audio_config_get_tts_provider_name(ac), ==, "elevenlabs");
    g_assert_cmpstr(lc_audio_config_get_tts_voice(ac), ==, "rachel");

    opts = lc_audio_config_get_tts_options(ac);
    g_assert_nonnull(opts);
    g_assert_cmpstr(g_hash_table_lookup(opts, "api_key_env"), ==,
                    "ELEVENLABS_API_KEY");

    /* Calling again returns the same cached pointer */
    g_assert_true(ac == lc_config_get_audio_config(config));

    g_unlink(path);
}

/**
 * test_config_audio_absent:
 *
 * Loads a config without an audio section and verifies the getter
 * returns NULL.
 */
static void
test_config_audio_absent(void)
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

    g_assert_null(lc_config_get_audio_config(config));

    g_unlink(path);
}

/* Config with per-channel audio override and per-room audio override */
static const gchar *TEST_CONFIG_AUDIO_CHANNEL =
    "agent:\n"
    "  name: audio-channel-agent\n"
    "  workspace: /tmp/test-workspace\n"
    "\n"
    "ai:\n"
    "  model: sonnet\n"
    "\n"
    "session:\n"
    "  max_sessions: 5\n"
    "  timeout_minutes: 15\n"
    "\n"
    "audio:\n"
    "  stt:\n"
    "    enabled: true\n"
    "    provider: whisper\n"
    "  tts:\n"
    "    enabled: true\n"
    "    provider: elevenlabs\n"
    "    voice: adam\n"
    "\n"
    "channels:\n"
    "  matrix:\n"
    "    enabled: true\n"
    "    homeserver: https://matrix.example.com\n"
    "    user_id: \"@bot:example.com\"\n"
    "    audio:\n"
    "      stt:\n"
    "        provider: whisper-cpp\n"
    "      tts:\n"
    "        voice: rachel\n"
    "    rooms:\n"
    "      - room_id: \"!quiet:example.com\"\n"
    "        audio:\n"
    "          stt:\n"
    "            enabled: false\n"
    "          tts:\n"
    "            enabled: false\n"
    "      - room_id: \"!loud:example.com\"\n"
    "        model: haiku\n"
    "      - room_id: \"!bella:example.com\"\n"
    "        audio:\n"
    "          tts:\n"
    "            voice: bella\n";

/**
 * test_config_audio_channel_override:
 *
 * Loads a config with channel-level audio override and verifies that
 * lc_config_get_channel_audio_config() returns the channel settings.
 */
static void
test_config_audio_channel_override(void)
{
    g_autoptr(LcConfig) config = NULL;
    g_autoptr(GError)   error  = NULL;
    g_autofree gchar   *path   = NULL;
    gboolean            ret;
    const LcAudioConfig *ac;

    ret = write_temp_config_str(TEST_CONFIG_AUDIO_CHANNEL, &path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    config = lc_config_new();
    ret = lc_config_load_from_path(config, path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    /* Channel-level override: provider changed to whisper-cpp, voice to rachel */
    ac = lc_config_get_channel_audio_config(config, "matrix");
    g_assert_nonnull(ac);
    g_assert_cmpstr(lc_audio_config_get_stt_provider_name(ac), ==, "whisper-cpp");
    g_assert_cmpstr(lc_audio_config_get_tts_voice(ac), ==, "rachel");

    /* No override for unknown channel */
    g_assert_null(lc_config_get_channel_audio_config(config, "local"));

    g_unlink(path);
}

/**
 * test_config_audio_resolve:
 *
 * Verifies that lc_config_resolve_audio_config() applies the
 * three-level merge: global <- channel <- room.
 */
static void
test_config_audio_resolve(void)
{
    g_autoptr(LcConfig)      config = NULL;
    g_autoptr(GError)        error  = NULL;
    g_autofree gchar        *path   = NULL;
    g_autoptr(LcAudioConfig) ac     = NULL;
    gboolean                 ret;

    ret = write_temp_config_str(TEST_CONFIG_AUDIO_CHANNEL, &path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    config = lc_config_new();
    ret = lc_config_load_from_path(config, path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    /* Resolve for the quiet room: STT and TTS should both be disabled */
    ac = lc_config_resolve_audio_config(config, "matrix", "!quiet:example.com");
    g_assert_nonnull(ac);
    g_assert_cmpint(lc_audio_config_get_stt_enabled(ac), ==, 0);
    g_assert_cmpint(lc_audio_config_get_tts_enabled(ac), ==, 0);
    /* Provider from channel override should still flow through */
    g_assert_cmpstr(lc_audio_config_get_stt_provider_name(ac), ==, "whisper-cpp");

    g_unlink(path);
}

/**
 * test_config_audio_resolve_no_room_override:
 *
 * Verifies that resolve for a room with no audio override returns the
 * channel-level config (merged with global).
 */
static void
test_config_audio_resolve_no_room_override(void)
{
    g_autoptr(LcConfig)      config = NULL;
    g_autoptr(GError)        error  = NULL;
    g_autofree gchar        *path   = NULL;
    g_autoptr(LcAudioConfig) ac     = NULL;
    gboolean                 ret;

    ret = write_temp_config_str(TEST_CONFIG_AUDIO_CHANNEL, &path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    config = lc_config_new();
    ret = lc_config_load_from_path(config, path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    /* Resolve for the loud room: no audio override, so channel settings apply */
    ac = lc_config_resolve_audio_config(config, "matrix", "!loud:example.com");
    g_assert_nonnull(ac);
    /* Channel override: whisper-cpp for STT */
    g_assert_cmpstr(lc_audio_config_get_stt_provider_name(ac), ==, "whisper-cpp");
    /* Global: STT enabled=true */
    g_assert_cmpint(lc_audio_config_get_stt_enabled(ac), ==, 1);

    g_unlink(path);
}

/**
 * test_config_audio_resolve_room_voice:
 *
 * Verifies the TTS voice follows the same three-level merge as everything
 * else: a room that names a voice wins over the channel, a room that does
 * not falls back to the channel, and a channel that does not falls back to
 * the global.
 *
 * This is the value the outbound TTS path feeds to the synthesiser as the
 * per-room voice; before 0.25.16 it was resolved here and then dropped, so
 * every room spoke in the global voice.
 */
static void
test_config_audio_resolve_room_voice(void)
{
    g_autoptr(LcConfig)      config = NULL;
    g_autoptr(GError)        error  = NULL;
    g_autofree gchar        *path   = NULL;
    g_autoptr(LcAudioConfig) room   = NULL;
    g_autoptr(LcAudioConfig) chan   = NULL;
    g_autoptr(LcAudioConfig) global = NULL;
    gboolean                 ret;

    ret = write_temp_config_str(TEST_CONFIG_AUDIO_CHANNEL, &path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    config = lc_config_new();
    ret = lc_config_load_from_path(config, path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    /* Room override wins. */
    room = lc_config_resolve_audio_config(config, "matrix",
                                          "!bella:example.com");
    g_assert_nonnull(room);
    g_assert_cmpstr(lc_audio_config_get_tts_voice(room), ==, "bella");

    /* Room with no voice of its own inherits the channel's. */
    chan = lc_config_resolve_audio_config(config, "matrix",
                                          "!loud:example.com");
    g_assert_nonnull(chan);
    g_assert_cmpstr(lc_audio_config_get_tts_voice(chan), ==, "rachel");

    /* No channel override at all leaves the global voice standing. */
    global = lc_config_resolve_audio_config(config, "local", NULL);
    g_assert_nonnull(global);
    g_assert_cmpstr(lc_audio_config_get_tts_voice(global), ==, "adam");

    g_unlink(path);
}

/**
 * test_config_audio_reload_clears_cache:
 *
 * Verifies that after lc_config_reload(), the audio config is re-parsed
 * from the new file contents.
 */
static void
test_config_audio_reload_clears_cache(void)
{
    g_autoptr(LcConfig)   config  = NULL;
    g_autoptr(GError)     error   = NULL;
    g_autofree gchar     *path    = NULL;
    gboolean              ret;
    const LcAudioConfig  *ac_before;
    const LcAudioConfig  *ac_after;

    static const gchar *UPDATED =
        "agent:\n"
        "  name: updated\n"
        "\n"
        "audio:\n"
        "  stt:\n"
        "    enabled: false\n"
        "    provider: whisper-cli\n";

    ret = write_temp_config_str(TEST_CONFIG_AUDIO_GLOBAL, &path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    config = lc_config_new();
    ret = lc_config_load_from_path(config, path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    ac_before = lc_config_get_audio_config(config);
    g_assert_nonnull(ac_before);
    g_assert_cmpint(lc_audio_config_get_stt_enabled(ac_before), ==, 1);

    /* Overwrite file and reload */
    ret = g_file_set_contents(path, UPDATED, -1, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    ret = lc_config_reload(config, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    ac_after = lc_config_get_audio_config(config);
    g_assert_nonnull(ac_after);
    g_assert_cmpint(lc_audio_config_get_stt_enabled(ac_after), ==, 0);
    g_assert_cmpstr(lc_audio_config_get_stt_provider_name(ac_after), ==,
                    "whisper-cli");

    g_unlink(path);
}

/* ========================================================================= */
/* Startup notify configuration parsing                                      */
/* ========================================================================= */

/* Config with two startup notify entries */
static const gchar *TEST_CONFIG_STARTUP_NOTIFY =
    "agent:\n"
    "  name: startup-agent\n"
    "  workspace: /tmp/test-workspace\n"
    "\n"
    "ai:\n"
    "  model: sonnet\n"
    "\n"
    "session:\n"
    "  max_sessions: 5\n"
    "  timeout_minutes: 15\n"
    "\n"
    "startup:\n"
    "  notify:\n"
    "    - channel: matrix\n"
    "      room: \"!dm:example.com\"\n"
    "      message: \"LibreClaw is back online!\"\n"
    "    - channel: matrix\n"
    "      room: \"!status:example.com\"\n"
    "      thread: \"$thread-id:example.com\"\n"
    "      message: \"Restart complete.\"\n";

/**
 * test_config_startup_notify_present:
 *
 * Loads a config with a startup.notify section and verifies that
 * lc_config_get_startup_notify() returns the correct entries.
 */
static void
test_config_startup_notify_present(void)
{
    g_autoptr(LcConfig) config = NULL;
    g_autoptr(GError)   error  = NULL;
    g_autofree gchar   *path   = NULL;
    gboolean            ret;
    GPtrArray          *notify;
    LcStartupNotify    *sn;

    ret = write_temp_config_str(TEST_CONFIG_STARTUP_NOTIFY, &path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    config = lc_config_new();
    ret = lc_config_load_from_path(config, path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    notify = lc_config_get_startup_notify(config);
    g_assert_nonnull(notify);
    g_assert_cmpuint(notify->len, ==, 2);

    /* First entry: no thread */
    sn = (LcStartupNotify *)g_ptr_array_index(notify, 0);
    g_assert_nonnull(sn);
    g_assert_cmpstr(sn->channel, ==, "matrix");
    g_assert_cmpstr(sn->room, ==, "!dm:example.com");
    g_assert_null(sn->thread);
    g_assert_cmpstr(sn->message, ==, "LibreClaw is back online!");

    /* Second entry: with thread */
    sn = (LcStartupNotify *)g_ptr_array_index(notify, 1);
    g_assert_nonnull(sn);
    g_assert_cmpstr(sn->channel, ==, "matrix");
    g_assert_cmpstr(sn->room, ==, "!status:example.com");
    g_assert_cmpstr(sn->thread, ==, "$thread-id:example.com");
    g_assert_cmpstr(sn->message, ==, "Restart complete.");

    /* Calling again returns the same cached array */
    g_assert_true(notify == lc_config_get_startup_notify(config));

    g_unlink(path);
}

/**
 * test_config_startup_notify_absent:
 *
 * Loads a config without a startup section and verifies the getter
 * returns NULL.
 */
static void
test_config_startup_notify_absent(void)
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

    g_assert_null(lc_config_get_startup_notify(config));

    g_unlink(path);
}

/* Config with startup section but no notify entries */
static const gchar *TEST_CONFIG_STARTUP_EMPTY_NOTIFY =
    "agent:\n"
    "  name: startup-empty\n"
    "\n"
    "startup:\n"
    "  notify: []\n";

/**
 * test_config_startup_notify_empty_list:
 *
 * Loads a config with an empty startup.notify list and verifies
 * the getter returns NULL (no entries to dispatch).
 */
static void
test_config_startup_notify_empty_list(void)
{
    g_autoptr(LcConfig) config = NULL;
    g_autoptr(GError)   error  = NULL;
    g_autofree gchar   *path   = NULL;
    gboolean            ret;
    GPtrArray          *notify;

    ret = write_temp_config_str(TEST_CONFIG_STARTUP_EMPTY_NOTIFY,
                                &path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    config = lc_config_new();
    ret = lc_config_load_from_path(config, path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    notify = lc_config_get_startup_notify(config);
    /* Empty list: either NULL or zero-length array */
    if (notify != NULL)
        g_assert_cmpuint(notify->len, ==, 0);

    g_unlink(path);
}

/**
 * test_config_startup_notify_reload_clears_cache:
 *
 * Verifies that after lc_config_reload(), the startup notify list
 * is re-parsed from the updated file.
 */
static void
test_config_startup_notify_reload_clears_cache(void)
{
    g_autoptr(LcConfig) config = NULL;
    g_autoptr(GError)   error  = NULL;
    g_autofree gchar   *path   = NULL;
    gboolean            ret;
    GPtrArray          *notify;
    LcStartupNotify    *sn;

    static const gchar *UPDATED =
        "agent:\n"
        "  name: updated\n"
        "\n"
        "startup:\n"
        "  notify:\n"
        "    - channel: local\n"
        "      message: \"Restarted with new config.\"\n";

    ret = write_temp_config_str(TEST_CONFIG_STARTUP_NOTIFY, &path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    config = lc_config_new();
    ret = lc_config_load_from_path(config, path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    /* Initial: 2 entries */
    notify = lc_config_get_startup_notify(config);
    g_assert_nonnull(notify);
    g_assert_cmpuint(notify->len, ==, 2);

    /* Overwrite file and reload */
    ret = g_file_set_contents(path, UPDATED, -1, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    ret = lc_config_reload(config, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    /* After reload: 1 entry with updated content */
    notify = lc_config_get_startup_notify(config);
    g_assert_nonnull(notify);
    g_assert_cmpuint(notify->len, ==, 1);

    sn = (LcStartupNotify *)g_ptr_array_index(notify, 0);
    g_assert_cmpstr(sn->channel, ==, "local");
    g_assert_null(sn->room);
    g_assert_cmpstr(sn->message, ==, "Restarted with new config.");

    g_unlink(path);
}

/* ========================================================================= */
/* Audit configuration parsing                                               */
/* ========================================================================= */

static const gchar *TEST_CONFIG_AUDIT_BOTH =
    "agent:\n"
    "  name: audit-agent\n"
    "  workspace: /tmp/test-workspace\n"
    "\n"
    "ai:\n"
    "  model: sonnet\n"
    "\n"
    "audit:\n"
    "  log_messages: true\n"
    "  log_responses: true\n";

static const gchar *TEST_CONFIG_AUDIT_LOG_MESSAGES_ONLY =
    "agent:\n"
    "  name: audit-agent\n"
    "  workspace: /tmp/test-workspace\n"
    "\n"
    "ai:\n"
    "  model: sonnet\n"
    "\n"
    "audit:\n"
    "  log_messages: true\n"
    "  log_responses: false\n";

static const gchar *TEST_CONFIG_AUDIT_LOG_RESPONSES_ONLY =
    "agent:\n"
    "  name: audit-agent\n"
    "  workspace: /tmp/test-workspace\n"
    "\n"
    "ai:\n"
    "  model: sonnet\n"
    "\n"
    "audit:\n"
    "  log_messages: false\n"
    "  log_responses: true\n";

/**
 * test_config_audit_defaults:
 *
 * No audit section => both getters return FALSE.
 */
static void
test_config_audit_defaults(void)
{
    g_autoptr(LcConfig) config = NULL;
    g_autoptr(GError)   error  = NULL;
    g_autofree gchar   *path   = NULL;
    gboolean            ret;

    static const gchar *YAML =
        "agent:\n"
        "  name: no-audit\n"
        "  workspace: /tmp/test\n"
        "\n"
        "ai:\n"
        "  model: sonnet\n";

    ret = write_temp_config_str(YAML, &path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    config = lc_config_new();
    ret = lc_config_load_from_path(config, path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    g_assert_false(lc_config_get_audit_log_messages(config));
    g_assert_false(lc_config_get_audit_log_responses(config));

    g_unlink(path);
}

/**
 * test_config_audit_log_messages_true:
 *
 * audit.log_messages: true => lc_config_get_audit_log_messages() == TRUE.
 * audit.log_responses: false => lc_config_get_audit_log_responses() == FALSE.
 */
static void
test_config_audit_log_messages_true(void)
{
    g_autoptr(LcConfig) config = NULL;
    g_autoptr(GError)   error  = NULL;
    g_autofree gchar   *path   = NULL;
    gboolean            ret;

    ret = write_temp_config_str(TEST_CONFIG_AUDIT_LOG_MESSAGES_ONLY,
                                &path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    config = lc_config_new();
    ret = lc_config_load_from_path(config, path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    g_assert_true(lc_config_get_audit_log_messages(config));
    g_assert_false(lc_config_get_audit_log_responses(config));

    g_unlink(path);
}

/**
 * test_config_audit_log_responses_true:
 *
 * audit.log_responses: true => lc_config_get_audit_log_responses() == TRUE.
 * audit.log_messages: false => lc_config_get_audit_log_messages() == FALSE.
 */
static void
test_config_audit_log_responses_true(void)
{
    g_autoptr(LcConfig) config = NULL;
    g_autoptr(GError)   error  = NULL;
    g_autofree gchar   *path   = NULL;
    gboolean            ret;

    ret = write_temp_config_str(TEST_CONFIG_AUDIT_LOG_RESPONSES_ONLY,
                                &path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    config = lc_config_new();
    ret = lc_config_load_from_path(config, path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    g_assert_false(lc_config_get_audit_log_messages(config));
    g_assert_true(lc_config_get_audit_log_responses(config));

    g_unlink(path);
}

/**
 * test_config_audit_both_enabled:
 *
 * Both audit options true => both getters return TRUE.
 */
static void
test_config_audit_both_enabled(void)
{
    g_autoptr(LcConfig) config = NULL;
    g_autoptr(GError)   error  = NULL;
    g_autofree gchar   *path   = NULL;
    gboolean            ret;

    ret = write_temp_config_str(TEST_CONFIG_AUDIT_BOTH, &path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    config = lc_config_new();
    ret = lc_config_load_from_path(config, path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    g_assert_true(lc_config_get_audit_log_messages(config));
    g_assert_true(lc_config_get_audit_log_responses(config));

    g_unlink(path);
}

/**
 * test_config_audit_reload:
 *
 * After reload with a config that lacks the audit section,
 * both getters revert to FALSE.
 */
static void
test_config_audit_reload(void)
{
    g_autoptr(LcConfig) config = NULL;
    g_autoptr(GError)   error  = NULL;
    g_autofree gchar   *path   = NULL;
    gboolean            ret;

    static const gchar *MINIMAL =
        "agent:\n"
        "  name: reloaded\n"
        "  workspace: /tmp/test\n"
        "\n"
        "ai:\n"
        "  model: sonnet\n";

    ret = write_temp_config_str(TEST_CONFIG_AUDIT_BOTH, &path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    config = lc_config_new();
    ret = lc_config_load_from_path(config, path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    g_assert_true(lc_config_get_audit_log_messages(config));
    g_assert_true(lc_config_get_audit_log_responses(config));

    /* Overwrite file with a config lacking audit section */
    ret = g_file_set_contents(path, MINIMAL, -1, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    ret = lc_config_reload(config, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    g_assert_false(lc_config_get_audit_log_messages(config));
    g_assert_false(lc_config_get_audit_log_responses(config));

    g_unlink(path);
}

/* ========================================================================= */
/* Progress configuration                                                    */
/* ========================================================================= */

/* YAML with channel-level progress config */
static const gchar *TEST_CONFIG_PROGRESS_CHANNEL =
    "agent:\n"
    "  name: test-agent\n"
    "  workspace: /tmp/test-workspace\n"
    "\n"
    "ai:\n"
    "  model: sonnet\n"
    "\n"
    "channels:\n"
    "  matrix:\n"
    "    enabled: true\n"
    "    homeserver: https://matrix.example.com\n"
    "    user_id: \"@bot:example.com\"\n"
    "    progress_enabled: false\n"
    "    progress_interval: 600\n"
    "  email:\n"
    "    enabled: true\n"
    "    progress_enabled: true\n"
    "    progress_interval: 120\n"
    "\n"
    "session:\n"
    "  max_sessions: 5\n"
    "  timeout_minutes: 15\n";

/* YAML with per-room progress overrides */
static const gchar *TEST_CONFIG_PROGRESS_ROOM =
    "agent:\n"
    "  name: test-agent\n"
    "  workspace: /tmp/test-workspace\n"
    "\n"
    "ai:\n"
    "  model: sonnet\n"
    "\n"
    "channels:\n"
    "  matrix:\n"
    "    enabled: true\n"
    "    homeserver: https://matrix.example.com\n"
    "    user_id: \"@bot:example.com\"\n"
    "    progress_enabled: true\n"
    "    progress_interval: 300\n"
    "    rooms:\n"
    "      - room_id: \"!quiet:example.com\"\n"
    "        progress_enabled: false\n"
    "      - room_id: \"!fast:example.com\"\n"
    "        progress_interval: 60\n"
    "      - room_id: \"!default:example.com\"\n"
    "\n"
    "session:\n"
    "  max_sessions: 5\n"
    "  timeout_minutes: 15\n";

/**
 * test_config_progress_channel_level:
 *
 * Verifies channel-level progress_enabled and progress_interval
 * are readable through the channel config accessors.
 */
static void
test_config_progress_channel_level(void)
{
    g_autoptr(LcConfig) config = NULL;
    g_autoptr(GError)   error  = NULL;
    g_autofree gchar   *path   = NULL;
    gboolean            ret;

    ret = write_temp_config_str(TEST_CONFIG_PROGRESS_CHANNEL, &path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    config = lc_config_new();
    ret = lc_config_load_from_path(config, path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    /* matrix: explicitly disabled, 600 s */
    g_assert_false(lc_config_get_channel_boolean(
        config, "matrix", "progress_enabled", TRUE));
    g_assert_cmpint(lc_config_get_channel_int(
        config, "matrix", "progress_interval", 300), ==, 600);

    /* email: explicitly enabled, 120 s */
    g_assert_true(lc_config_get_channel_boolean(
        config, "email", "progress_enabled", FALSE));
    g_assert_cmpint(lc_config_get_channel_int(
        config, "email", "progress_interval", 300), ==, 120);

    /* nonexistent channel: falls through to defaults */
    g_assert_true(lc_config_get_channel_boolean(
        config, "discord", "progress_enabled", TRUE));
    g_assert_cmpint(lc_config_get_channel_int(
        config, "discord", "progress_interval", 300), ==, 300);

    g_unlink(path);
}

/**
 * test_config_progress_room_override:
 *
 * Verifies per-room progress settings parsed from rooms[].
 */
static void
test_config_progress_room_override(void)
{
    g_autoptr(LcConfig) config = NULL;
    g_autoptr(GError)   error  = NULL;
    g_autofree gchar   *path   = NULL;
    gboolean            ret;
    GPtrArray          *rooms;
    LcRoomConfig       *quiet;
    LcRoomConfig       *fast;
    LcRoomConfig       *dflt;

    ret = write_temp_config_str(TEST_CONFIG_PROGRESS_ROOM, &path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    config = lc_config_new();
    ret = lc_config_load_from_path(config, path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    rooms = lc_config_get_matrix_room_configs(config);
    g_assert_nonnull(rooms);
    g_assert_cmpuint(rooms->len, ==, 3);

    /* !quiet: explicitly disabled */
    quiet = (LcRoomConfig *)g_ptr_array_index(rooms, 0);
    g_assert_cmpstr(lc_room_config_get_room_id(quiet), ==,
                    "!quiet:example.com");
    g_assert_false(lc_room_config_get_progress_enabled(quiet));

    /* !fast: enabled (default), custom 60 s interval */
    fast = (LcRoomConfig *)g_ptr_array_index(rooms, 1);
    g_assert_cmpstr(lc_room_config_get_room_id(fast), ==,
                    "!fast:example.com");
    g_assert_true(lc_room_config_get_progress_enabled(fast));
    g_assert_cmpuint(lc_room_config_get_progress_interval(fast), ==, 60);

    /* !default: inherits defaults (enabled, 300 s) */
    dflt = (LcRoomConfig *)g_ptr_array_index(rooms, 2);
    g_assert_cmpstr(lc_room_config_get_room_id(dflt), ==,
                    "!default:example.com");
    g_assert_true(lc_room_config_get_progress_enabled(dflt));
    g_assert_cmpuint(lc_room_config_get_progress_interval(dflt), ==, 300);

    g_unlink(path);
}

/**
 * test_config_progress_room_inherits_channel:
 *
 * A listed room with no progress keys of its own takes the channel's,
 * each key by itself, and its own keys still win.
 */
static void
test_config_progress_room_inherits_channel(void)
{
    static const gchar *yaml =
        "agent:\n"
        "  name: test-agent\n"
        "  workspace: /tmp/test-workspace\n"
        "channels:\n"
        "  matrix:\n"
        "    enabled: true\n"
        "    progress_enabled: false\n"
        "    progress_interval: 60\n"
        "    rooms:\n"
        "      - room_id: \"!plain:example.com\"\n"
        "      - room_id: \"!on:example.com\"\n"
        "        progress_enabled: true\n"
        "      - room_id: \"!slow:example.com\"\n"
        "        progress_interval: 900\n"
        "      - room_id: \"!odd:example.com\"\n"
        "        progress_interval: -5\n";
    g_autoptr(LcConfig) config = NULL;
    g_autoptr(GError)   error  = NULL;
    g_autofree gchar   *path   = NULL;
    GPtrArray          *rooms;
    LcRoomConfig       *rc;

    g_assert_true(write_temp_config_str(yaml, &path, &error));
    g_assert_no_error(error);
    config = lc_config_new();
    g_assert_true(lc_config_load_from_path(config, path, &error));
    g_assert_no_error(error);

    rooms = lc_config_get_matrix_room_configs(config);
    g_assert_nonnull(rooms);
    g_assert_cmpuint(rooms->len, ==, 4);

    rc = g_ptr_array_index(rooms, 0);
    g_assert_false(lc_room_config_get_progress_enabled(rc));
    g_assert_cmpuint(lc_room_config_get_progress_interval(rc), ==, 60);

    rc = g_ptr_array_index(rooms, 1);
    g_assert_true(lc_room_config_get_progress_enabled(rc));
    g_assert_cmpuint(lc_room_config_get_progress_interval(rc), ==, 60);

    rc = g_ptr_array_index(rooms, 2);
    g_assert_false(lc_room_config_get_progress_enabled(rc));
    g_assert_cmpuint(lc_room_config_get_progress_interval(rc), ==, 900);

    /* Never four thousand million seconds. */
    rc = g_ptr_array_index(rooms, 3);
    g_assert_cmpuint(lc_room_config_get_progress_interval(rc), ==, 300);

    g_unlink(path);
}

/**
 * test_config_progress_defaults_no_key:
 *
 * When no progress_enabled / progress_interval keys exist at any
 * level the accessors should return the caller-supplied defaults.
 */
static void
test_config_progress_defaults_no_key(void)
{
    g_autoptr(LcConfig) config = NULL;
    g_autoptr(GError)   error  = NULL;
    g_autofree gchar   *path   = NULL;
    gboolean            ret;

    /* Load the base test config (no progress keys at all) */
    ret = write_temp_config(&path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    config = lc_config_new();
    ret = lc_config_load_from_path(config, path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    /* Should fall through to defaults */
    g_assert_true(lc_config_get_channel_boolean(
        config, "matrix", "progress_enabled", TRUE));
    g_assert_cmpint(lc_config_get_channel_int(
        config, "matrix", "progress_interval", 300), ==, 300);

    g_unlink(path);
}

/**
 * test_config_progress_existing_rooms_get_defaults:
 *
 * Room entries that don't set progress fields should receive the
 * defaults (enabled=TRUE, interval=300).
 */
static void
test_config_progress_existing_rooms_get_defaults(void)
{
    g_autoptr(LcConfig) config = NULL;
    g_autoptr(GError)   error  = NULL;
    g_autofree gchar   *path   = NULL;
    gboolean            ret;
    GPtrArray          *rooms;
    LcRoomConfig       *rc;

    ret = write_temp_config_str(TEST_CONFIG_ROOM_CONFIGS, &path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    config = lc_config_new();
    ret = lc_config_load_from_path(config, path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    rooms = lc_config_get_matrix_room_configs(config);
    g_assert_nonnull(rooms);
    g_assert_cmpuint(rooms->len, ==, 3);

    /* All three rooms have no progress keys -- they get defaults */
    rc = (LcRoomConfig *)g_ptr_array_index(rooms, 0);
    g_assert_true(lc_room_config_get_progress_enabled(rc));
    g_assert_cmpuint(lc_room_config_get_progress_interval(rc), ==, 300);

    rc = (LcRoomConfig *)g_ptr_array_index(rooms, 1);
    g_assert_true(lc_room_config_get_progress_enabled(rc));
    g_assert_cmpuint(lc_room_config_get_progress_interval(rc), ==, 300);

    rc = (LcRoomConfig *)g_ptr_array_index(rooms, 2);
    g_assert_true(lc_room_config_get_progress_enabled(rc));
    g_assert_cmpuint(lc_room_config_get_progress_interval(rc), ==, 300);

    g_unlink(path);
}

/* ========================================================================= */
/* /config/attachments                                                       */
/*                                                                           */
/* Tests for the attachments YAML section parser.  End-to-end: write a      */
/* YAML file, load it via lc_config_load_from_path(), then assert the      */
/* LcAttachmentsConfig fields via the public getters.                       */
/* ========================================================================= */

static const gchar *TEST_CONFIG_NO_ATTACHMENTS =
    "agent:\n"
    "  name: a\n"
    "  workspace: /tmp/w\n"
    "ai:\n"
    "  model: sonnet\n";

static const gchar *TEST_CONFIG_ATTACHMENTS_DEFAULTS =
    "agent:\n"
    "  name: a\n"
    "  workspace: /tmp/w\n"
    "ai:\n"
    "  model: sonnet\n"
    "attachments: {}\n";     /* empty section -> enabled=TRUE + defaults */

static const gchar *TEST_CONFIG_ATTACHMENTS_FULL =
    "agent:\n"
    "  name: a\n"
    "  workspace: /tmp/w\n"
    "ai:\n"
    "  model: sonnet\n"
    "attachments:\n"
    "  enabled: true\n"
    "  tmpdir: /var/tmp/att-unit\n"
    "  max_size_mb: 25\n"
    "  cleanup_after_seconds: 120\n";

static const gchar *TEST_CONFIG_ATTACHMENTS_DISABLED =
    "agent:\n"
    "  name: a\n"
    "  workspace: /tmp/w\n"
    "ai:\n"
    "  model: sonnet\n"
    "attachments:\n"
    "  enabled: false\n"
    "  tmpdir: /var/tmp/att-unit\n";

static const gchar *TEST_CONFIG_ATTACHMENTS_NEGATIVE =
    "agent:\n"
    "  name: a\n"
    "  workspace: /tmp/w\n"
    "ai:\n"
    "  model: sonnet\n"
    "attachments:\n"
    "  enabled: yes\n"
    "  max_size_mb: -5\n"
    "  cleanup_after_seconds: -10\n";

static LcConfig *
load_yaml_string(const gchar *yaml)
{
    LcConfig *cfg;
    GError   *err  = NULL;
    gchar    *path = NULL;
    gboolean  ok;

    ok = write_temp_config_str(yaml, &path, &err);
    if (!ok)
        g_error("failed to write temp config: %s",
                err ? err->message : "unknown");

    cfg = lc_config_new();
    g_assert_true(lc_config_load_from_path(cfg, path, &err));
    g_assert_no_error(err);

    g_unlink(path);
    g_free(path);

    return cfg;
}

static void
test_config_attachments_absent(void)
{
    g_autoptr(LcConfig)            cfg = NULL;
    const LcAttachmentsConfig     *ac;

    cfg = load_yaml_string(TEST_CONFIG_NO_ATTACHMENTS);

    ac = lc_config_get_attachments_config(cfg);
    g_assert_null(ac);
}

static void
test_config_attachments_defaults(void)
{
    g_autoptr(LcConfig)            cfg = NULL;
    const LcAttachmentsConfig     *ac;

    cfg = load_yaml_string(TEST_CONFIG_ATTACHMENTS_DEFAULTS);

    ac = lc_config_get_attachments_config(cfg);
    g_assert_nonnull(ac);

    /*
     * Presence-with-no-fields means the operator intended to turn
     * attachments on and accept defaults for everything.
     */
    g_assert_true(lc_attachments_config_get_enabled(ac));
    g_assert_cmpstr(lc_attachments_config_get_tmpdir(ac), ==,
                    LC_ATTACHMENTS_CONFIG_DEFAULT_TMPDIR);
    g_assert_cmpuint(
        lc_attachments_config_get_max_size_mb(ac), ==,
        LC_ATTACHMENTS_CONFIG_DEFAULT_MAX_SIZE_MB);
    g_assert_cmpuint(
        lc_attachments_config_get_cleanup_after_seconds(ac), ==,
        LC_ATTACHMENTS_CONFIG_DEFAULT_TTL_SECS);
}

static void
test_config_attachments_explicit(void)
{
    g_autoptr(LcConfig)            cfg = NULL;
    const LcAttachmentsConfig     *ac;

    cfg = load_yaml_string(TEST_CONFIG_ATTACHMENTS_FULL);

    ac = lc_config_get_attachments_config(cfg);
    g_assert_nonnull(ac);

    g_assert_true(lc_attachments_config_get_enabled(ac));
    g_assert_cmpstr(lc_attachments_config_get_tmpdir(ac), ==,
                    "/var/tmp/att-unit");
    g_assert_cmpuint(lc_attachments_config_get_max_size_mb(ac), ==, 25);
    g_assert_cmpuint(
        lc_attachments_config_get_cleanup_after_seconds(ac), ==, 120);
}

static void
test_config_attachments_disabled(void)
{
    g_autoptr(LcConfig)            cfg = NULL;
    const LcAttachmentsConfig     *ac;

    cfg = load_yaml_string(TEST_CONFIG_ATTACHMENTS_DISABLED);

    ac = lc_config_get_attachments_config(cfg);
    g_assert_nonnull(ac);

    g_assert_false(lc_attachments_config_get_enabled(ac));
    /* tmpdir still honoured so it can be used for purge later */
    g_assert_cmpstr(lc_attachments_config_get_tmpdir(ac), ==,
                    "/var/tmp/att-unit");
}

static void
test_config_attachments_negative_values_clamped(void)
{
    g_autoptr(LcConfig)            cfg = NULL;
    const LcAttachmentsConfig     *ac;

    /*
     * Negative numbers in YAML must clamp to 0, which in turn trips the
     * "use default" branch in the constructor.  User error -> sane
     * defaults, not a broken config.
     */
    cfg = load_yaml_string(TEST_CONFIG_ATTACHMENTS_NEGATIVE);

    ac = lc_config_get_attachments_config(cfg);
    g_assert_nonnull(ac);

    g_assert_true(lc_attachments_config_get_enabled(ac));
    g_assert_cmpuint(
        lc_attachments_config_get_max_size_mb(ac), ==,
        LC_ATTACHMENTS_CONFIG_DEFAULT_MAX_SIZE_MB);
    g_assert_cmpuint(
        lc_attachments_config_get_cleanup_after_seconds(ac), ==,
        LC_ATTACHMENTS_CONFIG_DEFAULT_TTL_SECS);
}

/* ========================================================================= */
/* channels.bridge.model (Since 0.21.0)                                       */
/* ========================================================================= */

static const gchar *TEST_CONFIG_BRIDGE_MODEL =
    "agent:\n"
    "  name: bridge-model\n"
    "  workspace: /tmp/test-bridge-model\n"
    "\n"
    "ai:\n"
    "  model: sonnet\n"
    "\n"
    "channels:\n"
    "  bridge:\n"
    "    model: \"opus\"\n";

static const gchar *TEST_CONFIG_BRIDGE_NO_MODEL =
    "agent:\n"
    "  name: bridge-no-model\n"
    "  workspace: /tmp/test-bridge-no-model\n"
    "\n"
    "channels:\n"
    "  bridge:\n"
    "    enabled: true\n";

static void
test_config_bridge_channel_model_set(void)
{
    g_autoptr(LcConfig) cfg = load_yaml_string(TEST_CONFIG_BRIDGE_MODEL);
    const gchar *model;

    g_assert_nonnull(cfg);
    model = lc_config_get_channel_string(cfg, "bridge", "model");
    g_assert_cmpstr(model, ==, "opus");
}

static void
test_config_bridge_channel_model_absent(void)
{
    g_autoptr(LcConfig) cfg = load_yaml_string(TEST_CONFIG_BRIDGE_NO_MODEL);
    const gchar *model;

    g_assert_nonnull(cfg);
    model = lc_config_get_channel_string(cfg, "bridge", "model");
    g_assert_null(model);
}

/* ========================================================================= */
/* ai.tmux.* — claude-code-tmux submit-retry knobs                           */
/* ========================================================================= */

static const gchar *TEST_CONFIG_AI_TMUX_SET =
    "agent:\n"
    "  name: tmux-knob-agent\n"
    "ai:\n"
    "  model: opus\n"
    "  tmux:\n"
    "    prompt_resend_interval_ms: 3500\n"
    "    max_prompt_send_attempts: 8\n"
    "    prompt_send_exponential_backoff: false\n";

static const gchar *TEST_CONFIG_AI_TMUX_SOCKET_SET =
    "agent:\n"
    "  name: tmux-knob-agent\n"
    "ai:\n"
    "  tmux:\n"
    "    socket: my-own-socket\n";

static const gchar *TEST_CONFIG_AI_TMUX_SOCKET_EMPTY =
    "agent:\n"
    "  name: tmux-knob-agent\n"
    "ai:\n"
    "  tmux:\n"
    "    socket: \"\"\n";

static const gchar *TEST_CONFIG_AI_TMUX_BACKOFF_TRUE =
    "agent:\n"
    "  name: tmux-knob-agent\n"
    "ai:\n"
    "  tmux:\n"
    "    prompt_send_exponential_backoff: yes\n";

static const gchar *TEST_CONFIG_AI_TMUX_BACKOFF_BAD =
    "agent:\n"
    "  name: tmux-knob-agent\n"
    "ai:\n"
    "  tmux:\n"
    "    prompt_send_exponential_backoff: maybe\n";

static const gchar *TEST_CONFIG_AI_TMUX_ABSENT =
    "agent:\n"
    "  name: tmux-knob-agent\n"
    "ai:\n"
    "  model: opus\n";

static const gchar *TEST_CONFIG_AI_TMUX_INVALID =
    "agent:\n"
    "  name: tmux-knob-agent\n"
    "ai:\n"
    "  model: opus\n"
    "  tmux:\n"
    "    prompt_resend_interval_ms: not-a-number\n"
    "    max_prompt_send_attempts: -3\n";

static const gchar *TEST_CONFIG_TIMEOUT_KNOBS_SET =
    "agent:\n"
    "  name: timeout-knob-agent\n"
    "ai:\n"
    "  model: opus\n"
    "  process_timeout_ms: 900000\n"
    "  tmux:\n"
    "    command_timeout_ms: 10000\n"
    "session:\n"
    "  watchdog_timeout_seconds: 600\n"
    "channels:\n"
    "  matrix:\n"
    "    enabled: true\n"
    "    http_timeout_seconds: 90\n"
    "    upload_deadline_seconds: 45\n";

static const gchar *TEST_CONFIG_TIMEOUT_KNOBS_ZERO =
    "agent:\n"
    "  name: timeout-knob-agent\n"
    "ai:\n"
    "  process_timeout_ms: 0\n"
    "  tmux:\n"
    "    command_timeout_ms: 0\n"
    "session:\n"
    "  watchdog_timeout_seconds: 0\n"
    "channels:\n"
    "  matrix:\n"
    "    http_timeout_seconds: 0\n"
    "    upload_deadline_seconds: 0\n";

static const gchar *TEST_CONFIG_TIMEOUT_KNOBS_ABSENT =
    "agent:\n"
    "  name: timeout-knob-agent\n"
    "ai:\n"
    "  model: opus\n";

static void
test_config_timeout_knobs_set(void)
{
    g_autoptr(LcConfig) cfg = load_yaml_string(TEST_CONFIG_TIMEOUT_KNOBS_SET);

    g_assert_nonnull(cfg);
    g_assert_cmpint(lc_config_get_ai_tmux_command_timeout_ms(cfg),
                    ==, 10000);
    g_assert_cmpint(lc_config_get_ai_process_timeout_ms(cfg),
                    ==, 900000);
    g_assert_cmpint(lc_config_get_session_watchdog_timeout_seconds(cfg),
                    ==, 600);
    g_assert_cmpint(lc_config_get_matrix_http_timeout_seconds(cfg),
                    ==, 90);
    g_assert_cmpint(lc_config_get_matrix_upload_deadline_seconds(cfg),
                    ==, 45);
}

static void
test_config_timeout_knobs_zero(void)
{
    /*
     * Unlike the submit-retry knobs, an explicit 0 is a VALID value
     * here — it means "disable this bound" — so it must NOT collapse
     * into the -1 absent sentinel.
     */
    g_autoptr(LcConfig) cfg = load_yaml_string(TEST_CONFIG_TIMEOUT_KNOBS_ZERO);

    g_assert_nonnull(cfg);
    g_assert_cmpint(lc_config_get_ai_tmux_command_timeout_ms(cfg), ==, 0);
    g_assert_cmpint(lc_config_get_ai_process_timeout_ms(cfg), ==, 0);
    g_assert_cmpint(lc_config_get_session_watchdog_timeout_seconds(cfg),
                    ==, 0);
    g_assert_cmpint(lc_config_get_matrix_http_timeout_seconds(cfg), ==, 0);
    g_assert_cmpint(lc_config_get_matrix_upload_deadline_seconds(cfg), ==, 0);
}

static void
test_config_timeout_knobs_absent(void)
{
    /*
     * Overall execution limits are opt-in. Short operation deadlines
     * still inherit their defaults when absent.
     */
    g_autoptr(LcConfig) cfg =
        load_yaml_string(TEST_CONFIG_TIMEOUT_KNOBS_ABSENT);

    g_assert_nonnull(cfg);
    g_assert_cmpint(lc_config_get_ai_tmux_command_timeout_ms(cfg), ==, -1);
    g_assert_cmpint(lc_config_get_ai_process_timeout_ms(cfg), ==, 0);
    g_assert_cmpint(lc_config_get_session_watchdog_timeout_seconds(cfg),
                    ==, 0);
    g_assert_cmpint(lc_config_get_matrix_http_timeout_seconds(cfg), ==, -1);
    g_assert_cmpint(lc_config_get_matrix_upload_deadline_seconds(cfg),
                    ==, -1);
}

static void
test_config_ai_tmux_set(void)
{
    g_autoptr(LcConfig) cfg = load_yaml_string(TEST_CONFIG_AI_TMUX_SET);

    g_assert_nonnull(cfg);
    g_assert_cmpint(
        lc_config_get_ai_tmux_prompt_resend_interval_ms(cfg), ==, 3500);
    g_assert_cmpint(
        lc_config_get_ai_tmux_max_prompt_send_attempts(cfg), ==, 8);
    g_assert_cmpint(
        lc_config_get_ai_tmux_prompt_send_exponential_backoff(cfg),
        ==, 0);
}

/*
 * ai.tmux.socket controls which tmux server LibreClaw's sessions live on.
 * The invariant that matters is that every path yields a real, non-empty
 * socket name: an empty one would drop us back onto tmux's shared
 * "default" socket, where a LibreClaw session teardown can take the
 * user's own hand-started tmux sessions with it.
 */
static void
test_config_ai_tmux_socket(void)
{
    g_autoptr(LcConfig) set = load_yaml_string(TEST_CONFIG_AI_TMUX_SOCKET_SET);
    g_autoptr(LcConfig) absent =
        load_yaml_string(TEST_CONFIG_AI_TMUX_ABSENT);
    g_autoptr(LcConfig) empty =
        load_yaml_string(TEST_CONFIG_AI_TMUX_SOCKET_EMPTY);
    g_autofree gchar *set_val = NULL;
    g_autofree gchar *absent_val = NULL;
    g_autofree gchar *empty_val = NULL;

    g_assert_nonnull(set);
    g_assert_nonnull(absent);
    g_assert_nonnull(empty);

    /* Explicit value wins. */
    set_val = lc_config_get_ai_tmux_socket(set);
    g_assert_cmpstr(set_val, ==, "my-own-socket");

    /* Absent key falls back to the branded default, never to "default". */
    absent_val = lc_config_get_ai_tmux_socket(absent);
    g_assert_cmpstr(absent_val, ==, LC_DEFAULT_AI_TMUX_SOCKET);
    g_assert_cmpstr(absent_val, !=, "default");

    /* An empty string must NOT disable the socket — same fallback. */
    empty_val = lc_config_get_ai_tmux_socket(empty);
    g_assert_cmpstr(empty_val, ==, LC_DEFAULT_AI_TMUX_SOCKET);
    g_assert_cmpstr(empty_val, !=, "");
}

static void
test_config_ai_tmux_absent(void)
{
    /*
     * Absent section returns -1 so the caller leaves the ai-glib
     * property at its built-in default rather than clobbering it
     * with 0.
     */
    g_autoptr(LcConfig) cfg = load_yaml_string(TEST_CONFIG_AI_TMUX_ABSENT);

    g_assert_nonnull(cfg);
    g_assert_cmpint(
        lc_config_get_ai_tmux_prompt_resend_interval_ms(cfg), ==, -1);
    g_assert_cmpint(
        lc_config_get_ai_tmux_max_prompt_send_attempts(cfg), ==, -1);
    g_assert_cmpint(
        lc_config_get_ai_tmux_prompt_send_exponential_backoff(cfg),
        ==, -1);
}

static void
test_config_ai_tmux_invalid(void)
{
    /*
     * Garbage values (non-numeric, zero, negative) must also surface
     * as -1 so they don't poison the client with a 0 ms / 0 attempts
     * configuration that would deadlock submission.
     */
    g_autoptr(LcConfig) cfg = load_yaml_string(TEST_CONFIG_AI_TMUX_INVALID);

    g_assert_nonnull(cfg);
    g_assert_cmpint(
        lc_config_get_ai_tmux_prompt_resend_interval_ms(cfg), ==, -1);
    g_assert_cmpint(
        lc_config_get_ai_tmux_max_prompt_send_attempts(cfg), ==, -1);
}

static void
test_config_ai_tmux_backoff_true(void)
{
    /*
     * "yes" must parse the same as "true"/"1" → returns 1, the
     * tri-state encoding of "explicitly enabled".
     */
    g_autoptr(LcConfig) cfg =
        load_yaml_string(TEST_CONFIG_AI_TMUX_BACKOFF_TRUE);

    g_assert_nonnull(cfg);
    g_assert_cmpint(
        lc_config_get_ai_tmux_prompt_send_exponential_backoff(cfg),
        ==, 1);
}

static void
test_config_ai_tmux_backoff_invalid(void)
{
    /*
     * An unparseable value (not true/false/yes/no/1/0) is treated as
     * absent — returns -1 so the ai-glib default (backoff ON) stays
     * in force, instead of silently disabling it.
     */
    g_autoptr(LcConfig) cfg =
        load_yaml_string(TEST_CONFIG_AI_TMUX_BACKOFF_BAD);

    g_assert_nonnull(cfg);
    g_assert_cmpint(
        lc_config_get_ai_tmux_prompt_send_exponential_backoff(cfg),
        ==, -1);
}

/*
 * 0 is a real setting on the waiter cap and the age limit.  A negative
 * is not: it is rejected and the default stands.  session.max_queue_depth
 * is the other queue and is left alone.
 */
static void
test_config_session_wait_bounds(void)
{
    g_autoptr(LcConfig) present = NULL;
    g_autoptr(LcConfig) negative = NULL;

    present = load_yaml_string(
        "agent:\n"
        "  name: a\n"
        "session:\n"
        "  max_wait_queue_depth: 0\n"
        "  max_queue_wait_seconds: 0\n"
        "  max_parked: 4\n"
        "  max_queue_depth: 7\n");
    g_assert_cmpuint(lc_config_get_session_max_wait_queue_depth(present),
                     ==, 0);
    g_assert_cmpuint(lc_config_get_session_max_queue_wait_seconds(present),
                     ==, 0);
    g_assert_cmpuint(lc_config_get_session_max_parked(present), ==, 4);
    g_assert_cmpuint(lc_config_get_session_max_queue_depth(present), ==, 7);

    negative = load_yaml_string(
        "agent:\n"
        "  name: a\n"
        "session:\n"
        "  max_wait_queue_depth: -1\n"
        "  max_queue_wait_seconds: -5\n"
        "  max_parked: -2\n");
    g_assert_cmpuint(lc_config_get_session_max_wait_queue_depth(negative),
                     ==, 32);
    g_assert_cmpuint(
        lc_config_get_session_max_queue_wait_seconds(negative), ==, 300);
    g_assert_cmpuint(lc_config_get_session_max_parked(negative), ==, 0);
}

/* ========================================================================= */
/* main                                                                      */
/* ========================================================================= */

/*
 * VENTURE #909 item 5: a channel integer that is not a whole number in
 * range used to read as 0 -- "2MB", "1048576.0" -- or wrap negative
 * through a (gint) cast -- 3000000000 -- and for webhook.max_body_bytes
 * 0 is "no cap", so a typo switched a pre-auth limit off.  Each must
 * now give the default, with a warning naming the key.
 */
static guint channel_int_warnings;

/* Counts the warning about the key; any other warning fails the test. */
static void
count_channel_int_warning(
    const gchar    *log_domain,
    GLogLevelFlags  log_level,
    const gchar    *message,
    gpointer        user_data
){
    (void)user_data;

    if (strstr(message, "max_body_bytes") != NULL) {
        channel_int_warnings++;
        return;
    }
    g_log_default_handler(log_domain, log_level, message, NULL);
    g_test_fail();
}

static void
test_config_channel_int_invalid_is_default(void)
{
    static const gchar * const bad[] = {
        "2MB", "1048576.0", "3000000000", "\"\"", NULL
    };
    guint i;

    for (i = 0; bad[i] != NULL; i++) {
        g_autofree gchar *yaml = g_strdup_printf(
            "channels:\n  webhook:\n    max_body_bytes: %s\n", bad[i]);
        g_autoptr(LcConfig) cfg = load_yaml_string(yaml);

        GLogLevelFlags old_fatal;
        guint handler;

        /* a handler of our own, and warnings not fatal while it runs */
        channel_int_warnings = 0;
        old_fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK |
                                           G_LOG_LEVEL_CRITICAL);
        handler = g_log_set_handler("LibreClaw", G_LOG_LEVEL_WARNING,
                                    count_channel_int_warning, NULL);
        g_assert_cmpint(lc_config_get_channel_int(cfg, "webhook",
                                                  "max_body_bytes", 4096),
                        ==, 4096);
        g_log_remove_handler("LibreClaw", handler);
        g_log_set_always_fatal(old_fatal);
        g_assert_cmpuint(channel_int_warnings, ==, 1);
    }

    /* a good value, a negative one and zero are still read as written */
    {
        g_autoptr(LcConfig) cfg = load_yaml_string(
            "channels:\n  webhook:\n    max_body_bytes: 2097152\n"
            "    a: -3\n    b: 0\n");

        g_assert_cmpint(lc_config_get_channel_int(cfg, "webhook",
                                                  "max_body_bytes", 4096),
                        ==, 2097152);
        g_assert_cmpint(lc_config_get_channel_int(cfg, "webhook", "a", 7),
                        ==, -3);
        g_assert_cmpint(lc_config_get_channel_int(cfg, "webhook", "b", 7),
                        ==, 0);
    }
}

/* A path that goes to a CLI or a child is not read by a shell: "~" is the
 * home directory already here. */
static void
test_paths_expanded(void)
{
    static const gchar text[] =
        "ai:\n  provider: acp\n  mcp_config: \"~/m.json\"\n"
        "  command: \"~/bin/agent --at ~/x\"\n"
        "  claude:\n    settings_path: \"~/s.json\"\n"
        "attachments:\n  tmpdir: \"~/tmp\"\n"
        "mcp:\n  session_provisioning:\n    command: \"~/bin/mcp\"\n";
    g_autoptr(LcConfig) config = lc_config_new();
    g_autoptr(GError) error = NULL;
    g_autofree gchar *path = NULL;
    g_autofree gchar *mcp = g_build_filename(g_get_home_dir(), "m.json", NULL);
    g_autofree gchar *settings = g_build_filename(g_get_home_dir(), "s.json",
                                                  NULL);
    g_autofree gchar *tmp = g_build_filename(g_get_home_dir(), "tmp", NULL);
    g_autofree gchar *agent = g_build_filename(g_get_home_dir(), "bin/agent",
                                               NULL);
    g_autofree gchar *server = g_build_filename(g_get_home_dir(), "bin/mcp",
                                                NULL);
    g_autofree gchar *command = NULL;
    g_auto(GStrv) argv = NULL;

    g_assert_true(write_temp_config_str(text, &path, &error));
    g_assert_true(lc_config_load_from_path(config, path, &error));
    g_assert_no_error(error);
    g_unlink(path);

    g_assert_cmpstr(lc_config_get_mcp_config(config), ==, mcp);
    g_assert_cmpstr(lc_config_get_ai_claude_settings(config), ==, settings);
    g_assert_cmpstr(lc_attachments_config_get_tmpdir(
                        lc_config_get_attachments_config(config)), ==, tmp);
    command = lc_config_get_mcp_provisioning_command(config);
    g_assert_cmpstr(command, ==, server);
    g_assert_true(g_shell_parse_argv(lc_config_get_ai_command_for(config, "acp"),
                                     NULL, &argv, &error));
    g_assert_no_error(error);
    g_assert_cmpstr(argv[0], ==, agent);
    g_assert_cmpstr(argv[1], ==, "--at");
}

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/config/load-valid", test_config_load_valid);
    g_test_add_func("/config/load-missing", test_config_load_missing);
    g_test_add_func("/config/channel-settings", test_config_channel_settings);
    g_test_add_func("/config/cron-jobs", test_config_cron_jobs);
    g_test_add_func("/config/hooks-channels",
                    test_config_hooks_channels);
    g_test_add_func("/config/hooks-present",
                    test_config_hooks_present);
    g_test_add_func("/config/hooks-absent",
                    test_config_hooks_absent);
    g_test_add_func("/config/heartbeat-present",
                    test_config_heartbeat_present);
    g_test_add_func("/config/heartbeat-absent",
                    test_config_heartbeat_absent);
    g_test_add_func("/config/heartbeat-suppress-default",
                    test_config_heartbeat_suppress_default);
    g_test_add_func("/config/heartbeat-suppress-disabled",
                    test_config_heartbeat_suppress_disabled);
    g_test_add_func("/config/cron-suppress-heartbeat-ok",
                    test_config_cron_suppress_heartbeat_ok);
    g_test_add_func("/config/session-permissions",
                    test_config_session_permissions);
    g_test_add_func("/config/message-permissions",
                    test_config_message_permissions);
    g_test_add_func("/config/permissions-absent",
                    test_config_permissions_absent);

    /* edge cases */
    g_test_add_func("/config/minimal",
                    test_config_minimal);
    g_test_add_func("/config/session-wait-bounds",
                    test_config_session_wait_bounds);
    g_test_add_func("/config/timeout-never-expire",
                    test_config_timeout_never_expire);
    g_test_add_func("/config/timeout-zero-defaults",
                    test_config_timeout_zero_defaults);
    g_test_add_func("/config/routing-mode-room",
                    test_config_routing_mode_room);
    g_test_add_func("/config/routing-mode-spellings",
                    test_config_routing_mode_spellings);
    g_test_add_func("/config/routing-mode-covers-the-enum",
                    test_config_routing_mode_covers_the_enum);
    g_test_add_func("/config/tilde-expansion",
                    test_config_tilde_expansion);
    g_test_add_func("/config/persist-dir-explicit-off",
                    test_config_persist_dir_explicit_off);
    g_test_add_func("/config/persist-dir-setter",
                    test_config_persist_dir_setter);
    g_test_add_func("/config/unloaded-returns-defaults",
                    test_config_unloaded_returns_defaults);

    /* model fallback chain */
    g_test_add_func("/config/ai-models-single",
                    test_config_ai_models_single);
    g_test_add_func("/config/ai-models-chain",
                    test_config_ai_models_chain);
    g_test_add_func("/config/ai-models-chain-resolves",
                    test_config_ai_models_chain_resolves);

    /* hot-reload */
    g_test_add_func("/config/get-path",
                    test_config_get_path);
    g_test_add_func("/config/reload-updates-values",
                    test_config_reload_updates_values);
    g_test_add_func("/config/reload-emits-signal",
                    test_config_reload_emits_signal);
    g_test_add_func("/config/reload-bad-yaml",
                    test_config_reload_bad_yaml);
    g_test_add_func("/config/reload-rereads-every-section",
                    test_config_reload_rereads_every_section);
    g_test_add_func("/config/cron-max-concurrent",
                    test_config_cron_max_concurrent);
    g_test_add_func("/config/reload-no-path",
                    test_config_reload_no_path);
    g_test_add_func("/config/session-manager-set-limits",
                    test_session_manager_set_limits);

    /* per-job model override */
    g_test_add_func("/config/cron-model-override",
                    test_config_cron_model_override);
    g_test_add_func("/config/heartbeat-model",
                    test_config_heartbeat_model);
    g_test_add_func("/config/heartbeat-model-absent",
                    test_config_heartbeat_model_absent);

    /* per-room configuration */
    g_test_add_func("/config/room-configs",
                    test_config_room_configs);
    g_test_add_func("/config/room-configs-absent",
                    test_config_room_configs_absent);

    /* audio configuration */
    g_test_add_func("/config/audio-global",
                    test_config_audio_global);
    g_test_add_func("/config/audio-absent",
                    test_config_audio_absent);
    g_test_add_func("/config/audio-channel-override",
                    test_config_audio_channel_override);
    g_test_add_func("/config/audio-resolve",
                    test_config_audio_resolve);
    g_test_add_func("/config/audio-resolve-no-room-override",
                    test_config_audio_resolve_no_room_override);
    g_test_add_func("/config/audio-resolve-room-voice",
                    test_config_audio_resolve_room_voice);
    g_test_add_func("/config/audio-reload-clears-cache",
                    test_config_audio_reload_clears_cache);

    /* startup notify */
    g_test_add_func("/config/startup-notify-present",
                    test_config_startup_notify_present);
    g_test_add_func("/config/startup-notify-absent",
                    test_config_startup_notify_absent);
    g_test_add_func("/config/startup-notify-empty-list",
                    test_config_startup_notify_empty_list);
    g_test_add_func("/config/startup-notify-reload-clears-cache",
                    test_config_startup_notify_reload_clears_cache);

    /* audit configuration */
    g_test_add_func("/config/audit-defaults",
                    test_config_audit_defaults);
    g_test_add_func("/config/audit-log-messages-true",
                    test_config_audit_log_messages_true);
    g_test_add_func("/config/audit-log-responses-true",
                    test_config_audit_log_responses_true);
    g_test_add_func("/config/audit-both-enabled",
                    test_config_audit_both_enabled);
    g_test_add_func("/config/audit-reload",
                    test_config_audit_reload);

    /* progress configuration */
    g_test_add_func("/config/progress-channel-level",
                    test_config_progress_channel_level);
    g_test_add_func("/config/progress-room-override",
                    test_config_progress_room_override);
    g_test_add_func("/config/progress-room-inherits-channel",
                    test_config_progress_room_inherits_channel);
    g_test_add_func("/config/progress-defaults-no-key",
                    test_config_progress_defaults_no_key);
    g_test_add_func("/config/progress-existing-rooms-get-defaults",
                    test_config_progress_existing_rooms_get_defaults);

    g_test_add_func("/config/attachments/absent-returns-null",
                    test_config_attachments_absent);
    g_test_add_func("/config/attachments/default-values",
                    test_config_attachments_defaults);
    g_test_add_func("/config/attachments/explicit-values",
                    test_config_attachments_explicit);
    g_test_add_func("/config/attachments/disabled",
                    test_config_attachments_disabled);
    g_test_add_func("/config/attachments/negative-values-clamped",
                    test_config_attachments_negative_values_clamped);

    g_test_add_func("/config/bridge-channel-model/set",
                    test_config_bridge_channel_model_set);
    g_test_add_func("/config/bridge-channel-model/absent",
                    test_config_bridge_channel_model_absent);

    g_test_add_func("/config/ai-tmux/set",
                    test_config_ai_tmux_set);
    g_test_add_func("/config/ai-tmux/socket",
                    test_config_ai_tmux_socket);
    g_test_add_func("/config/ai-tmux/absent",
                    test_config_ai_tmux_absent);
    g_test_add_func("/config/ai-tmux/invalid",
                    test_config_ai_tmux_invalid);
    g_test_add_func("/config/ai-tmux/backoff-true",
                    test_config_ai_tmux_backoff_true);
    g_test_add_func("/config/ai-tmux/backoff-invalid",
                    test_config_ai_tmux_backoff_invalid);

    g_test_add_func("/config/timeout-knobs/set",
                    test_config_timeout_knobs_set);
    g_test_add_func("/config/timeout-knobs/zero",
                    test_config_timeout_knobs_zero);
    g_test_add_func("/config/timeout-knobs/absent",
                    test_config_timeout_knobs_absent);

    g_test_add_func("/config/channel-int/invalid-is-default",
                    test_config_channel_int_invalid_is_default);

    g_test_add_func("/config/paths-expanded", test_paths_expanded);

    return g_test_run();
}
