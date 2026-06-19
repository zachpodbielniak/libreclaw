/*
 * lc-subagent-cli.c - subagent subcommand implementation.
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * Verb table
 * ==========
 *   libreclaw subagent dispatch -- <CMD ...>
 *   libreclaw subagent status   <JOB_ID>
 *   libreclaw subagent result   <JOB_ID>
 *   libreclaw subagent exit     <JOB_ID>
 *   libreclaw subagent list
 *   libreclaw subagent reap     [--ttl-seconds=N]
 *
 * The verb reads ai.subagent.* from the config.yaml (default search
 * order: -c override, $HOME/.libreclaw/config.yaml).  When
 * ai.subagent.enabled is false the verb prints a clear error and
 * exits 1 with no filesystem side effects.
 */

#include "libreclaw.h"
#include "lc-subagent-cli.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DEFAULT_MAX_JOBS 4u
#define DEFAULT_TTL_SECS 3600u

/* ── CLI option storage ───────────────────────────────────── */

static gchar   *opt_config_path = NULL;
static gint64   opt_ttl_seconds = -1;

static GOptionEntry common_entries[] = {
    {
        "config", 'c', 0, G_OPTION_ARG_FILENAME, &opt_config_path,
        "Path to configuration YAML file", "FILE"
    },
    { NULL }
};

static GOptionEntry reap_entries[] = {
    {
        "config", 'c', 0, G_OPTION_ARG_FILENAME, &opt_config_path,
        "Path to configuration YAML file", "FILE"
    },
    {
        "ttl-seconds", 0, 0, G_OPTION_ARG_INT64, &opt_ttl_seconds,
        "Override ai.subagent.job_ttl_seconds", "SECS"
    },
    { NULL }
};

/* ── Helpers ──────────────────────────────────────────────── */

static gchar *
resolve_config_path(const gchar *override)
{
    g_autofree gchar *default_path = NULL;

    if (override != NULL)
        return g_strdup(override);

    default_path = g_build_filename(g_get_home_dir(),
                                    ".libreclaw",
                                    "config.yaml",
                                    NULL);
    if (g_file_test(default_path, G_FILE_TEST_EXISTS))
        return g_steal_pointer(&default_path);
    return NULL;
}

static gchar *
default_state_dir(void)
{
    const gchar *xdg = g_getenv("XDG_STATE_HOME");
    if (xdg != NULL && xdg[0] != '\0')
        return g_build_filename(xdg, "libreclaw", "subagent", NULL);
    return g_build_filename(g_get_home_dir(),
                            ".local", "state",
                            "libreclaw", "subagent",
                            NULL);
}

static LcSubagent *
build_agent_from_config(gboolean *out_enabled, GError **error)
{
    g_autofree gchar *cfg_path = NULL;
    g_autoptr(LcConfig) cfg = NULL;
    g_autofree gchar *state_dir = NULL;
    guint max_jobs = DEFAULT_MAX_JOBS;
    gboolean enabled = FALSE;
    gint val;

    cfg_path = resolve_config_path(opt_config_path);
    if (cfg_path != NULL) {
        cfg = lc_config_new();
        if (!lc_config_load_from_path(cfg, cfg_path, error))
            return NULL;
        enabled = lc_config_get_ai_subagent_enabled(cfg);
        state_dir = lc_config_get_ai_subagent_state_dir(cfg);
        val = lc_config_get_ai_subagent_max_concurrent_jobs(cfg);
        if (val >= 0)
            max_jobs = (guint)val;
    }

    if (state_dir == NULL)
        state_dir = default_state_dir();

    *out_enabled = enabled;
    return lc_subagent_new(enabled, state_dir, max_jobs);
}

static guint64
resolve_ttl_seconds(void)
{
    g_autofree gchar *cfg_path = NULL;
    g_autoptr(LcConfig) cfg = NULL;
    g_autoptr(GError) err = NULL;
    gint v;

    if (opt_ttl_seconds >= 0)
        return (guint64)opt_ttl_seconds;

    cfg_path = resolve_config_path(opt_config_path);
    if (cfg_path == NULL)
        return DEFAULT_TTL_SECS;
    cfg = lc_config_new();
    if (!lc_config_load_from_path(cfg, cfg_path, &err))
        return DEFAULT_TTL_SECS;
    v = lc_config_get_ai_subagent_job_ttl_seconds(cfg);
    if (v < 0)
        return DEFAULT_TTL_SECS;
    return (guint64)v;
}

static void
print_error(const GError *error, const gchar *verb)
{
    if (error == NULL) {
        g_printerr("libreclaw subagent %s: unknown error\n", verb);
        return;
    }
    g_printerr("libreclaw subagent %s: %s\n", verb, error->message);
}

/* ── Verbs ────────────────────────────────────────────────── */

static gint
verb_dispatch(gint argc, gchar **argv)
{
    g_autoptr(LcSubagent) agent = NULL;
    g_autoptr(GError) err = NULL;
    g_autoptr(GOptionContext) ctx = NULL;
    g_autofree gchar *cmd = NULL;
    g_autofree gchar *job_id = NULL;
    gboolean enabled = FALSE;
    GString *joined;
    gint i;

    ctx = g_option_context_new(
        "-- COMMAND [ARGS...] - dispatch a worker");
    g_option_context_add_main_entries(ctx, common_entries, NULL);
    if (!g_option_context_parse(ctx, &argc, &argv, &err)) {
        print_error(err, "dispatch");
        return EXIT_FAILURE;
    }
    if (argc < 2) {
        g_printerr("libreclaw subagent dispatch: missing command "
                   "after `--`\n");
        return EXIT_FAILURE;
    }
    joined = g_string_new(NULL);
    {
        gint start = 1;
        gboolean first = TRUE;
        if (argc > 1 && g_str_equal(argv[1], "--"))
            start = 2;
        for (i = start; i < argc; i++) {
            g_autofree gchar *quoted = g_shell_quote(argv[i]);
            if (!first)
                g_string_append_c(joined, ' ');
            g_string_append(joined, quoted);
            first = FALSE;
        }
    }
    cmd = g_string_free(joined, FALSE);
    if (cmd == NULL || cmd[0] == '\0') {
        g_printerr("libreclaw subagent dispatch: empty command after "
                   "`--`\n");
        return EXIT_FAILURE;
    }

    agent = build_agent_from_config(&enabled, &err);
    if (agent == NULL) {
        print_error(err, "dispatch");
        return EXIT_FAILURE;
    }

    job_id = lc_subagent_dispatch(agent, cmd, &err);
    if (job_id == NULL) {
        print_error(err, "dispatch");
        return EXIT_FAILURE;
    }
    g_print("%s\n", job_id);
    return EXIT_SUCCESS;
}

static gint
verb_status(gint argc, gchar **argv)
{
    g_autoptr(LcSubagent) agent = NULL;
    g_autoptr(GError) err = NULL;
    g_autoptr(GOptionContext) ctx = NULL;
    LcSubagentStatus status = LC_SUBAGENT_STATUS_RUNNING;
    gboolean enabled = FALSE;

    ctx = g_option_context_new("<JOB_ID> - print the status of a job");
    g_option_context_add_main_entries(ctx, common_entries, NULL);
    if (!g_option_context_parse(ctx, &argc, &argv, &err)) {
        print_error(err, "status");
        return EXIT_FAILURE;
    }
    if (argc < 2) {
        g_printerr("libreclaw subagent status: missing JOB_ID\n");
        return EXIT_FAILURE;
    }
    agent = build_agent_from_config(&enabled, &err);
    if (agent == NULL) {
        print_error(err, "status");
        return EXIT_FAILURE;
    }
    if (!lc_subagent_status(agent, argv[1], &status, &err)) {
        print_error(err, "status");
        return EXIT_FAILURE;
    }
    g_print("%s\n", lc_subagent_status_to_string(status));
    return EXIT_SUCCESS;
}

static gint
verb_result(gint argc, gchar **argv)
{
    g_autoptr(LcSubagent) agent = NULL;
    g_autoptr(GError) err = NULL;
    g_autoptr(GOptionContext) ctx = NULL;
    g_autofree gchar *out = NULL;
    gboolean enabled = FALSE;

    ctx = g_option_context_new(
        "<JOB_ID> - print captured stdout+stderr of a job");
    g_option_context_add_main_entries(ctx, common_entries, NULL);
    if (!g_option_context_parse(ctx, &argc, &argv, &err)) {
        print_error(err, "result");
        return EXIT_FAILURE;
    }
    if (argc < 2) {
        g_printerr("libreclaw subagent result: missing JOB_ID\n");
        return EXIT_FAILURE;
    }
    agent = build_agent_from_config(&enabled, &err);
    if (agent == NULL) {
        print_error(err, "result");
        return EXIT_FAILURE;
    }
    out = lc_subagent_result(agent, argv[1], &err);
    if (out == NULL) {
        print_error(err, "result");
        return EXIT_FAILURE;
    }
    fputs(out, stdout);
    return EXIT_SUCCESS;
}

static gint
verb_exit_code(gint argc, gchar **argv)
{
    g_autoptr(LcSubagent) agent = NULL;
    g_autoptr(GError) err = NULL;
    g_autoptr(GOptionContext) ctx = NULL;
    gboolean enabled = FALSE;
    gint code = -1;

    ctx = g_option_context_new("<JOB_ID> - print the exit code");
    g_option_context_add_main_entries(ctx, common_entries, NULL);
    if (!g_option_context_parse(ctx, &argc, &argv, &err)) {
        print_error(err, "exit");
        return EXIT_FAILURE;
    }
    if (argc < 2) {
        g_printerr("libreclaw subagent exit: missing JOB_ID\n");
        return EXIT_FAILURE;
    }
    agent = build_agent_from_config(&enabled, &err);
    if (agent == NULL) {
        print_error(err, "exit");
        return EXIT_FAILURE;
    }
    if (!lc_subagent_exit_code(agent, argv[1], &code, &err)) {
        print_error(err, "exit");
        return EXIT_FAILURE;
    }
    g_print("%d\n", code);
    return EXIT_SUCCESS;
}

static gint
verb_list(gint argc, gchar **argv)
{
    g_autoptr(LcSubagent) agent = NULL;
    g_autoptr(GError) err = NULL;
    g_autoptr(GOptionContext) ctx = NULL;
    g_autoptr(GPtrArray) ids = NULL;
    gboolean enabled = FALSE;
    guint i;

    ctx = g_option_context_new("- list every known job");
    g_option_context_add_main_entries(ctx, common_entries, NULL);
    if (!g_option_context_parse(ctx, &argc, &argv, &err)) {
        print_error(err, "list");
        return EXIT_FAILURE;
    }
    agent = build_agent_from_config(&enabled, &err);
    if (agent == NULL) {
        print_error(err, "list");
        return EXIT_FAILURE;
    }
    ids = lc_subagent_list(agent, &err);
    if (ids == NULL) {
        print_error(err, "list");
        return EXIT_FAILURE;
    }
    for (i = 0; i < ids->len; i++)
        g_print("%s\n", (const gchar *)g_ptr_array_index(ids, i));
    return EXIT_SUCCESS;
}

static gint
verb_reap(gint argc, gchar **argv)
{
    g_autoptr(LcSubagent) agent = NULL;
    g_autoptr(GError) err = NULL;
    g_autoptr(GOptionContext) ctx = NULL;
    gboolean enabled = FALSE;
    guint count = 0;
    guint64 ttl;

    ctx = g_option_context_new("- reap terminal jobs older than TTL");
    g_option_context_add_main_entries(ctx, reap_entries, NULL);
    if (!g_option_context_parse(ctx, &argc, &argv, &err)) {
        print_error(err, "reap");
        return EXIT_FAILURE;
    }
    agent = build_agent_from_config(&enabled, &err);
    if (agent == NULL) {
        print_error(err, "reap");
        return EXIT_FAILURE;
    }
    ttl = resolve_ttl_seconds();
    if (!lc_subagent_reap(agent, ttl, &count, &err)) {
        print_error(err, "reap");
        return EXIT_FAILURE;
    }
    g_print("%u\n", count);
    return EXIT_SUCCESS;
}

/* ── Dispatcher ───────────────────────────────────────────── */

static void
print_usage(void)
{
    g_printerr(
        "usage: libreclaw subagent <verb> [options]\n"
        "\n"
        "verbs:\n"
        "  dispatch -- CMD [ARGS...]   Spawn a detached worker\n"
        "  status   JOB_ID              Print running|done|dead\n"
        "  result   JOB_ID              Print captured stdout+stderr\n"
        "  exit     JOB_ID              Print exit code (DONE only)\n"
        "  list                         Print every known job id\n"
        "  reap     [--ttl-seconds=N]   Reap terminal jobs older than TTL\n"
        "\n"
        "ai.subagent.enabled must be true in config.yaml.\n");
}

gint
lc_subagent_cli_run(gint    argc,
                    gchar **argv)
{
    const gchar *verb;

    if (argc < 2) {
        print_usage();
        return EXIT_FAILURE;
    }
    verb = argv[1];
    /* Shift so argv[0] is the verb itself for the verb handler's
     * g_option_context_parse. */
    if (g_str_equal(verb, "dispatch"))
        return verb_dispatch(argc - 1, argv + 1);
    if (g_str_equal(verb, "status"))
        return verb_status(argc - 1, argv + 1);
    if (g_str_equal(verb, "result"))
        return verb_result(argc - 1, argv + 1);
    if (g_str_equal(verb, "exit"))
        return verb_exit_code(argc - 1, argv + 1);
    if (g_str_equal(verb, "list"))
        return verb_list(argc - 1, argv + 1);
    if (g_str_equal(verb, "reap"))
        return verb_reap(argc - 1, argv + 1);
    if (g_str_equal(verb, "--help") || g_str_equal(verb, "-h") ||
        g_str_equal(verb, "help")) {
        print_usage();
        return EXIT_SUCCESS;
    }
    g_printerr("libreclaw subagent: unknown verb `%s`\n\n", verb);
    print_usage();
    return EXIT_FAILURE;
}
