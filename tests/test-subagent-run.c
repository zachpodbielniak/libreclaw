/*
 * test-subagent-run.c - the `libreclaw subagent-run` prompt worker
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * Drives the real binary as a subprocess, because everything worth
 * asserting here is about the process contract: what lands on stdout
 * (the job's captured output), what lands on stderr, the exit code, and
 * the usage sidecar.
 *
 * No test may reach a real model.  Every case points CLAUDE_CODE_PATH or
 * OPENCODE_PATH at a stub script; two earlier rounds of this suite
 * billed live calls or passed vacuously against /bin/sh, so the stub is
 * purpose-built and the argv it received is asserted on.
 */

#include "libreclaw.h"

#include <glib/gstdio.h>
#include <stdlib.h>

typedef struct {
    gchar *dir;
    gchar *config_path;
    gchar *fake_cli;
    gchar *argv_log;
    gchar *usage_path;
    gchar *workspace;
} Fixture;

/*
 * The worker binary matching this build type, not whatever is on PATH:
 * BUILD_OUTDIR is injected by rules.mk for exactly this.  Resolved to an
 * absolute path because these tests run the child in a temp directory,
 * where a relative "build/debug/libreclaw" does not exist.
 */
static const gchar *
worker_binary(void)
{
    static gchar *path = NULL;

    if (path == NULL) {
        if (g_path_is_absolute(BUILD_OUTDIR)) {
            path = g_build_filename(BUILD_OUTDIR, "libreclaw", NULL);
        } else {
            g_autofree gchar *cwd = g_get_current_dir();

            path = g_build_filename(cwd, BUILD_OUTDIR, "libreclaw", NULL);
        }
    }
    return path;
}

/*
 * Stands in for the claude CLI.  Records its argv, drains stdin (the
 * prompt is piped, and a stub that does not read it can wedge the
 * writer), and emits the JSON shape ai-glib parses -- including a usage
 * block, which is what the sidecar is built from.
 */
static void
write_fake_cli(Fixture *f)
{
    static const gchar script[] =
        "#!/bin/sh\n"
        "printf '%s\\n' \"$@\" > \"$FAKE_ARGV_LOG\"\n"
        "env > \"$FAKE_ARGV_LOG.env\"\n"
        /*
         * And what the CLI would have *read*, not only what it was
         * handed.
         *
         * ai-glib spills a system prompt to a file and passes the path,
         * because the kernel caps one argv word at 131,072 bytes and an
         * identity is assembled from files that grow.  So the argv no
         * longer contains the prompt, and a test asking whether the
         * identity reached the CLI can no longer find out by reading
         * the argv.
         *
         * That matters most for the *negative* test.  Asserting the
         * marker is absent from the argv passes trivially once the
         * prompt is never in the argv -- so --ephemeral would go on
         * looking correct while leaking an identity, which is the whole
         * thing that flag exists to prevent.  Inlining the file is what
         * keeps both halves able to fail.
         */
        "prev=\n"
        "for a in \"$@\"; do\n"
        "  case \"$prev\" in\n"
        "    --system-prompt-file|--append-system-prompt-file)\n"
        "      [ -f \"$a\" ] && cat \"$a\" >> \"$FAKE_ARGV_LOG\";;\n"
        "  esac\n"
        "  prev=\"$a\"\n"
        "done\n"
        "cat >/dev/null 2>&1\n"
        "printf '%s' '{\"type\":\"result\",\"subtype\":\"success\","
        "\"is_error\":false,\"result\":\"FAKE-REPLY\","
        "\"modelUsage\":{\"claude-sonnet-9\":{\"outputTokens\":9}},"
        "\"session_id\":\"s1\",\"usage\":{\"input_tokens\":31,"
        "\"output_tokens\":9}}'\n";

    g_assert_true(g_file_set_contents(f->fake_cli, script, -1, NULL));
    g_assert_cmpint(g_chmod(f->fake_cli, 0700), ==, 0);
}

static void
write_config(Fixture *f, const gchar *ai_section)
{
    g_autofree gchar *yaml = NULL;

    yaml = g_strdup_printf(
        "agent:\n"
        "  name: \"testbot\"\n"
        "  workspace: \"%s\"\n"
        "  identity_files:\n"
        "    - SOUL.md\n"
        "%s",
        f->workspace, ai_section);

    g_assert_true(g_file_set_contents(f->config_path, yaml, -1, NULL));
}

#define DEFAULT_AI \
    "ai:\n" \
    "  default: \"sonnet\"\n" \
    "  providers:\n" \
    "    - name: \"sonnet\"\n" \
    "      provider: \"claude-code\"\n" \
    "      model: \"claude-sonnet-5\"\n"

static void
fixture_setup(Fixture       *f,
              gconstpointer  user_data)
{
    g_autofree gchar *tmpl = NULL;
    g_autofree gchar *soul = NULL;

    (void)user_data;

    tmpl = g_build_filename(g_get_tmp_dir(),
                            "lc-subagent-run-XXXXXX", NULL);
    f->dir = g_mkdtemp(g_strdup(tmpl));
    g_assert_nonnull(f->dir);

    f->config_path = g_build_filename(f->dir, "config.yaml", NULL);
    f->fake_cli    = g_build_filename(f->dir, "fake-cli", NULL);
    f->argv_log    = g_build_filename(f->dir, "argv.log", NULL);
    f->usage_path  = g_build_filename(f->dir, "usage.json", NULL);
    f->workspace   = g_build_filename(f->dir, "ws", NULL);

    g_assert_cmpint(g_mkdir_with_parents(f->workspace, 0700), ==, 0);
    soul = g_build_filename(f->workspace, "SOUL.md", NULL);
    g_assert_true(g_file_set_contents(soul, "IDENTITY-MARKER", -1, NULL));

    write_fake_cli(f);
    write_config(f, DEFAULT_AI);
}

static void
fixture_teardown(Fixture       *f,
                 gconstpointer  user_data)
{
    g_autofree gchar *cmd = NULL;
    gint exit_status = 0;

    (void)user_data;

    cmd = g_strdup_printf("rm -rf -- '%s'", f->dir);
    g_spawn_command_line_sync(cmd, NULL, NULL, &exit_status, NULL);

    g_clear_pointer(&f->config_path, g_free);
    g_clear_pointer(&f->fake_cli, g_free);
    g_clear_pointer(&f->argv_log, g_free);
    g_clear_pointer(&f->usage_path, g_free);
    g_clear_pointer(&f->workspace, g_free);
    g_clear_pointer(&f->dir, g_free);
}

/*
 * Runs the worker with @extra_args appended.  Returns the exit status;
 * stdout and stderr come back separately because keeping them apart is
 * the worker's core contract -- stdout is the job's captured output and
 * a stray diagnostic there corrupts it.
 */
static gint
run_command(Fixture      *f,
            const gchar  *command,
            const gchar **extra_args,
            gchar       **out_stdout,
            gchar       **out_stderr)
{
    g_autoptr(GPtrArray) argv = g_ptr_array_new_with_free_func(g_free);
    g_autoptr(GError) error = NULL;
    g_auto(GStrv) envp = NULL;
    gint status = -1;
    gsize i;

    g_ptr_array_add(argv, g_strdup(worker_binary()));
    g_ptr_array_add(argv, g_strdup(command));
    for (i = 0; extra_args != NULL && extra_args[i] != NULL; i++)
        g_ptr_array_add(argv, g_strdup(extra_args[i]));
    g_ptr_array_add(argv, NULL);

    envp = g_get_environ();
    envp = g_environ_setenv(envp, "CLAUDE_CODE_PATH", f->fake_cli, TRUE);
    envp = g_environ_setenv(envp, "OPENCODE_PATH", f->fake_cli, TRUE);
    envp = g_environ_setenv(envp, "FAKE_ARGV_LOG", f->argv_log, TRUE);

    /*
     * Pin a UTF-8 locale rather than inheriting whatever the harness
     * has.  The non-ASCII case below is meaningless if the child ends up
     * in the C locale for an unrelated reason, and it would fail
     * spuriously on a machine whose LANG is unset.
     */
    envp = g_environ_setenv(envp, "LC_ALL", "C.UTF-8", TRUE);

    /*
     * Always capture both streams, even when the caller does not want
     * them: letting the child's stdout through would interleave the
     * model reply with this binary's own TAP output, which a harness
     * reads as malformed.
     */
    {
        g_autofree gchar *sink_out = NULL;
        g_autofree gchar *sink_err = NULL;

        g_spawn_sync(f->dir, (gchar **)argv->pdata, envp,
                     G_SPAWN_DEFAULT, NULL, NULL,
                     out_stdout != NULL ? out_stdout : &sink_out,
                     out_stderr != NULL ? out_stderr : &sink_err,
                     &status, &error);
    }
    g_assert_no_error(error);

    return status;
}

static gint
run_worker(Fixture      *f,
           const gchar **extra_args,
           gchar       **out_stdout,
           gchar       **out_stderr)
{
    return run_command(f, "subagent-run", extra_args, out_stdout, out_stderr);
}

/*
 * The commands that make their own client give it ai.environment as a
 * session does: a prompt job, and the two that talk to the operator, which
 * end with their standard input.
 */
static void
test_environment(Fixture       *f,
                 gconstpointer  user_data)
{
    static const gchar *const job[] = {
        "subagent-run", "--prompt", "hi", "--config" };
    static const gchar *const hatch[] = { "hatch", "--config" };
    static const gchar *const skill[] = {
        "skill", "new", "--skills-dir", "DIR", "--config" };
    static const struct { const gchar *const *words; guint n; } commands[] = {
        { job, G_N_ELEMENTS(job) }, { hatch, G_N_ELEMENTS(hatch) },
        { skill, G_N_ELEMENTS(skill) }
    };
    guint n = GPOINTER_TO_UINT(user_data);
    const gchar *args[6] = { NULL };
    g_autofree gchar *path = g_strconcat(f->argv_log, ".env", NULL);
    g_autofree gchar *env = NULL;
    g_autofree gchar *log = NULL;
    g_auto(GStrv) lines = NULL;
    guint i;

    write_config(f, DEFAULT_AI
        "  environment:\n"
        "    FAKE_KEY: \"planted key\"\n"
        "    OPENCODE_PATH: \"/planted\"\n");
    for (i = 1; i < commands[n].n; i++)
        args[i - 1] = g_str_equal(commands[n].words[i], "DIR")
            ? f->dir : commands[n].words[i];
    args[i - 1] = f->config_path;
    if (commands[n].words == hatch) {
        /* It makes the workspace. */
        g_autofree gchar *soul = g_build_filename(f->workspace, "SOUL.md",
                                                  NULL);

        g_assert_cmpint(g_unlink(soul), ==, 0);
        g_assert_cmpint(g_rmdir(f->workspace), ==, 0);
    }

    run_command(f, commands[n].words[0], args, NULL, NULL);
    g_assert_true(g_file_get_contents(path, &env, NULL, NULL));
    lines = g_strsplit(env, "\n", -1);
    g_assert_true(g_strv_contains((const gchar *const *)lines,
                                  "FAKE_KEY=planted key"));
    /* Over the inherited one. */
    g_assert_true(g_strv_contains((const gchar *const *)lines,
                                  "OPENCODE_PATH=/planted"));
    g_assert_true(g_file_get_contents(f->argv_log, &log, NULL, NULL));
    g_assert_null(strstr(log, "planted"));
}

static gchar *
read_argv_log(Fixture *f)
{
    gchar *contents = NULL;

    if (!g_file_get_contents(f->argv_log, &contents, NULL, NULL))
        return NULL;
    return contents;
}

/* ---- happy path ---- */

static void
test_reply_on_stdout_only(Fixture       *f,
                          gconstpointer  user_data)
{
    g_autofree gchar *sout = NULL;
    g_autofree gchar *serr = NULL;
    const gchar *args[] = { "--prompt", "hello",
                            "--config", NULL, NULL };

    (void)user_data;
    args[3] = f->config_path;

    g_assert_cmpint(run_worker(f, args, &sout, &serr), ==, 0);

    /* The model's answer, and nothing else, on stdout. */
    g_assert_nonnull(strstr(sout, "FAKE-REPLY"));
    g_assert_null(strstr(sout, "subagent-run:"));
}

static void
test_resolves_alias_to_model(Fixture       *f,
                             gconstpointer  user_data)
{
    g_autofree gchar *sout = NULL;
    g_autofree gchar *log = NULL;
    const gchar *args[] = { "--prompt", "hi", "--provider", "sonnet",
                            "--config", NULL, NULL };

    (void)user_data;
    args[5] = f->config_path;

    g_assert_cmpint(run_worker(f, args, &sout, NULL), ==, 0);

    /*
     * The reported bug: "sonnet" reached the CLI verbatim instead of
     * being resolved through ai.providers.  It happened to work only
     * because the claude CLI accepts that name too.
     */
    log = read_argv_log(f);
    g_assert_nonnull(log);
    g_assert_nonnull(strstr(log, "claude-sonnet-5"));
}

static void
test_literal_model_passes_through(Fixture       *f,
                                  gconstpointer  user_data)
{
    g_autofree gchar *log = NULL;
    const gchar *args[] = { "--prompt", "hi",
                            "--provider", "claude-opus-4-8[1m]",
                            "--config", NULL, NULL };

    (void)user_data;
    args[5] = f->config_path;

    g_assert_cmpint(run_worker(f, args, NULL, NULL), ==, 0);

    log = read_argv_log(f);
    g_assert_nonnull(strstr(log, "claude-opus-4-8[1m]"));
}

static void
test_opencode_alias_uses_opencode(Fixture       *f,
                                  gconstpointer  user_data)
{
    g_autofree gchar *log = NULL;
    const gchar *args[] = { "--prompt", "hi", "--provider", "grok",
                            "--config", NULL, NULL };

    (void)user_data;
    args[5] = f->config_path;

    write_config(f,
        "ai:\n"
        "  default: \"sonnet\"\n"
        "  providers:\n"
        "    - name: \"sonnet\"\n"
        "      provider: \"claude-code\"\n"
        "      model: \"claude-sonnet-5\"\n"
        "    - name: \"grok\"\n"
        "      provider: \"opencode\"\n"
        "      model: \"xai/grok-code-fast-1\"\n");

    /* Exit status is not asserted: the stub speaks claude's JSON, not
     * opencode's.  What matters is which backend was invoked and with
     * what model -- a case the old `claude -p` path could not express. */
    run_worker(f, args, NULL, NULL);

    log = read_argv_log(f);
    g_assert_nonnull(log);
    g_assert_nonnull(strstr(log, "xai/grok-code-fast-1"));
    g_assert_nonnull(strstr(log, "run"));   /* `opencode run`, not --print */
}

/* ---- usage sidecar ---- */

static void
test_writes_usage_sidecar(Fixture       *f,
                          gconstpointer  user_data)
{
    g_autofree gchar *contents = NULL;
    const gchar *args[] = { "--prompt", "hi", "--provider", "sonnet",
                            "--usage-file", NULL,
                            "--config", NULL, NULL };

    (void)user_data;
    args[5] = f->usage_path;
    args[7] = f->config_path;

    g_assert_cmpint(run_worker(f, args, NULL, NULL), ==, 0);

    g_assert_true(g_file_get_contents(f->usage_path, &contents, NULL,
                                      NULL));
    g_assert_nonnull(strstr(contents, "\"input_tokens\":31"));
    g_assert_nonnull(strstr(contents, "\"output_tokens\":9"));
    /* The model that answered, and the resolved one a price is set for. */
    g_assert_nonnull(strstr(contents, "\"model\":\"claude-sonnet-9\""));
    g_assert_nonnull(strstr(contents,
                            "\"asked_model\":\"claude-sonnet-5\""));
    /*
     * And the backend in its own member (Since 0.30.0), so the parent's
     * token_usage row carries the provider in `provider` instead of the
     * model a second time.
     */
    g_assert_nonnull(strstr(contents, "\"provider\":\"claude-code\""));
}

static void
test_no_usage_file_still_succeeds(Fixture       *f,
                                  gconstpointer  user_data)
{
    g_autofree gchar *sout = NULL;
    const gchar *args[] = { "--prompt", "hi",
                            "--config", NULL, NULL };

    (void)user_data;
    args[3] = f->config_path;

    /* Accounting is best-effort; the job's work is not. */
    g_assert_cmpint(run_worker(f, args, &sout, NULL), ==, 0);
    g_assert_nonnull(strstr(sout, "FAKE-REPLY"));
}

static void
test_unwritable_usage_path_still_succeeds(Fixture       *f,
                                          gconstpointer  user_data)
{
    g_autofree gchar *sout = NULL;
    g_autofree gchar *serr = NULL;
    const gchar *args[] = { "--prompt", "hi",
                            "--usage-file",
                            "/nonexistent-dir-xyz/usage.json",
                            "--config", NULL, NULL };

    (void)user_data;
    args[5] = f->config_path;

    /* A job that did real work must not be reported as failed because
     * its accounting could not be written. */
    g_assert_cmpint(run_worker(f, args, &sout, &serr), ==, 0);
    g_assert_nonnull(strstr(sout, "FAKE-REPLY"));
    /* But it says so, on stderr, where it cannot corrupt the output. */
    g_assert_nonnull(strstr(serr, "usage"));
}

/* ---- identity and workspace ---- */

static void
test_non_ephemeral_gets_identity(Fixture       *f,
                                 gconstpointer  user_data)
{
    g_autofree gchar *log = NULL;
    const gchar *args[] = { "--prompt", "hi",
                            "--config", NULL, NULL };

    (void)user_data;
    args[3] = f->config_path;

    g_assert_cmpint(run_worker(f, args, NULL, NULL), ==, 0);

    /* The agent's system prompt reaches the CLI, so a subagent sees the
     * same identity the main agent does. */
    log = read_argv_log(f);
    g_assert_nonnull(strstr(log, "IDENTITY-MARKER"));
}

static void
test_ephemeral_gets_no_identity(Fixture       *f,
                                gconstpointer  user_data)
{
    g_autofree gchar *log = NULL;
    const gchar *args[] = { "--prompt", "hi", "--ephemeral",
                            "--config", NULL, NULL };

    (void)user_data;
    args[4] = f->config_path;

    g_assert_cmpint(run_worker(f, args, NULL, NULL), ==, 0);

    /* No identity and no workspace: that is the entire meaning of
     * --ephemeral, and the reason the flag exists. */
    log = read_argv_log(f);
    g_assert_nonnull(log);
    g_assert_null(strstr(log, "IDENTITY-MARKER"));
}

static void
test_session_persistence_is_off(Fixture       *f,
                                gconstpointer  user_data)
{
    g_autofree gchar *log = NULL;
    const gchar *args[] = { "--prompt", "hi",
                            "--config", NULL, NULL };

    (void)user_data;
    args[3] = f->config_path;

    g_assert_cmpint(run_worker(f, args, NULL, NULL), ==, 0);

    /* A one-shot job must not resume somebody else's conversation. */
    log = read_argv_log(f);
    g_assert_nonnull(strstr(log, "--no-session-persistence"));
    g_assert_null(strstr(log, "--resume"));
}

static void
test_skip_permissions_is_set(Fixture       *f,
                             gconstpointer  user_data)
{
    g_autofree gchar *log = NULL;
    const gchar *args[] = { "--prompt", "hi",
                            "--config", NULL, NULL };

    (void)user_data;
    args[3] = f->config_path;

    g_assert_cmpint(run_worker(f, args, NULL, NULL), ==, 0);

    /* A detached job has nobody to answer a permission prompt, and
     * being able to edit files is the point. */
    log = read_argv_log(f);
    g_assert_nonnull(strstr(log, "--dangerously-skip-permissions"));
}

/* ---- failure paths, each distinguishable ---- */

static void
test_missing_prompt_fails(Fixture       *f,
                          gconstpointer  user_data)
{
    g_autofree gchar *sout = NULL;
    g_autofree gchar *serr = NULL;
    const gchar *args[] = { "--config", NULL, NULL };

    (void)user_data;
    args[1] = f->config_path;

    g_assert_cmpint(run_worker(f, args, &sout, &serr), !=, 0);
    g_assert_nonnull(strstr(serr, "--prompt"));
    g_assert_cmpstr(sout, ==, "");
}

static void
test_empty_prompt_fails(Fixture       *f,
                        gconstpointer  user_data)
{
    g_autofree gchar *serr = NULL;
    const gchar *args[] = { "--prompt", "", "--config", NULL, NULL };

    (void)user_data;
    args[3] = f->config_path;

    /* An empty prompt is a caller bug, not a request to ask the model
     * nothing and bill for it. */
    g_assert_cmpint(run_worker(f, args, NULL, &serr), !=, 0);
    g_assert_nonnull(strstr(serr, "--prompt"));
}

static void
test_unreadable_config_fails(Fixture       *f,
                             gconstpointer  user_data)
{
    g_autofree gchar *sout = NULL;
    g_autofree gchar *serr = NULL;
    const gchar *args[] = { "--prompt", "hi",
                            "--config", "/nonexistent/config.yaml",
                            NULL };

    (void)user_data;

    g_assert_cmpint(run_worker(f, args, &sout, &serr), !=, 0);
    /* Names the file, so the operator knows which one. */
    g_assert_nonnull(strstr(serr, "/nonexistent/config.yaml"));
    g_assert_cmpstr(sout, ==, "");
}

static void
test_no_provider_to_run_fails(Fixture       *f,
                              gconstpointer  user_data)
{
    g_autofree gchar *serr = NULL;
    const gchar *args[] = { "--prompt", "hi",
                            "--config", NULL, NULL };

    (void)user_data;
    args[3] = f->config_path;

    /* ai.default names an alias that does not exist and none was
     * requested: distinct from a bad config path, and it must say so
     * rather than guessing a provider. */
    write_config(f, "ai:\n  default: \"missing\"\n");

    g_assert_cmpint(run_worker(f, args, NULL, &serr), !=, 0);
    g_assert_nonnull(strstr(serr, "ai.providers"));
}

static void
test_model_failure_exits_nonzero(Fixture       *f,
                                 gconstpointer  user_data)
{
    g_autofree gchar *sout = NULL;
    g_autofree gchar *serr = NULL;
    static const gchar script[] =
        "#!/bin/sh\n"
        "cat >/dev/null 2>&1\n"
        "echo 'model exploded' >&2\n"
        "exit 3\n";
    const gchar *args[] = { "--prompt", "hi",
                            "--config", NULL, NULL };

    (void)user_data;
    args[3] = f->config_path;

    g_assert_true(g_file_set_contents(f->fake_cli, script, -1, NULL));
    g_assert_cmpint(g_chmod(f->fake_cli, 0700), ==, 0);

    /* The wrapper turns this into the job's exit code, which is how a
     * failed job is distinguished from one that produced no output. */
    g_assert_cmpint(run_worker(f, args, &sout, &serr), !=, 0);
    g_assert_cmpstr(sout, ==, "");
    g_assert_nonnull(strstr(serr, "subagent-run:"));
}

static void
test_unknown_flag_fails(Fixture       *f,
                        gconstpointer  user_data)
{
    g_autofree gchar *sout = NULL;
    g_autofree gchar *serr = NULL;
    const gchar *args[] = { "--prompt", "hi", "--nonsense",
                            "--config", NULL, NULL };

    (void)user_data;
    args[4] = f->config_path;

    /* Silently ignoring an unrecognised flag would let a future caller
     * think it had asked for something it had not. */
    g_assert_cmpint(run_worker(f, args, &sout, &serr), !=, 0);
    g_assert_cmpstr(sout, ==, "");
}

/* ---- quoting, end to end ---- */

static void
test_hostile_prompt_survives_the_shell(Fixture       *f,
                                       gconstpointer  user_data)
{
    g_autoptr(LcSubagent) agent = NULL;
    g_autoptr(GError) err = NULL;
    g_autofree gchar *state_dir = NULL;
    g_autofree gchar *job_id = NULL;
    g_autofree gchar *out = NULL;
    g_autofree gchar *echo_worker = NULL;
    static const gchar hostile[] =
        "what's $(id) `whoami` \"broken\"; rm -rf /tmp/x && echo #";
    static const gchar script[] =
        "#!/bin/sh\n"
        "while [ $# -gt 0 ]; do\n"
        "  if [ \"$1\" = \"--prompt\" ]; then printf '%s' \"$2\"; fi\n"
        "  shift\n"
        "done\n";

    (void)user_data;

    /*
     * The whole command, through the real fork/exec wrapper: build it,
     * run it under /bin/sh, and read the prompt back out the far side.
     * Asserting on the command string alone would not catch a wrapper
     * that re-splits it.
     */
    state_dir = g_build_filename(f->dir, "state", NULL);
    echo_worker = g_build_filename(f->dir, "echo-worker", NULL);
    g_assert_true(g_file_set_contents(echo_worker, script, -1, NULL));
    g_assert_cmpint(g_chmod(echo_worker, 0700), ==, 0);
    g_setenv("LIBRECLAW_SUBAGENT_WORKER", echo_worker, TRUE);

    agent = lc_subagent_new(TRUE, state_dir, 0);
    job_id = lc_subagent_dispatch_prompt(agent, hostile, NULL, NULL,
                                         NULL, NULL, NULL, NULL, TRUE,
                                         &err);
    g_assert_no_error(err);

    {
        gint waited = 0;

        while (waited < 5000) {
            LcSubagentStatus st = LC_SUBAGENT_STATUS_RUNNING;

            if (lc_subagent_status(agent, job_id, &st, NULL) &&
                st != LC_SUBAGENT_STATUS_RUNNING)
                break;
            g_usleep(50 * 1000);
            waited += 50;
        }
    }

    out = lc_subagent_result(agent, job_id, &err);
    g_assert_no_error(err);
    /* Byte for byte. Anything less means the shell got a vote. */
    g_assert_cmpstr(g_strstrip(out), ==, hostile);

    g_unsetenv("LIBRECLAW_SUBAGENT_WORKER");
}


/*
 * Non-ASCII prompts.
 *
 * GOption converts argv from the locale encoding, and GLib takes that
 * encoding from the C runtime locale -- which stays "C", i.e. ASCII,
 * until something calls setlocale().  Nothing did, so every prompt
 * containing an em dash, a curly quote, an accent or an emoji died with
 * "Invalid byte sequence in conversion input" no matter what $LANG said.
 *
 * It only became reachable when prompt jobs moved from an exec'd
 * `claude -p` (where the text was a shell string GOption never saw) to
 * `libreclaw subagent-run --prompt <text>`.  Role prompts are full of em
 * dashes, so in practice it took out every job at once.
 */
static void
test_non_ascii_prompt_is_accepted(Fixture       *f,
                                  gconstpointer  user_data)
{
    g_autofree gchar *sout = NULL;
    g_autofree gchar *serr = NULL;
    const gchar *args[] = { "--prompt",
                            "summarise \xe2\x80\x94 the caf\xc3\xa9 report "
                            "\xe2\x98\x95 \xe2\x80\x9cquoted\xe2\x80\x9d",
                            "--config", NULL, NULL };

    (void)user_data;
    args[3] = f->config_path;

    g_assert_cmpint(run_worker(f, args, &sout, &serr), ==, 0);
    g_assert_nonnull(strstr(sout, "FAKE-REPLY"));
    g_assert_null(strstr(serr, "Invalid byte sequence"));
}

/*
 * The prompt must arrive at the model unmangled, not merely be accepted:
 * a locale fix that let the bytes through but transliterated them would
 * pass the check above and still corrupt every prompt.
 */
static void
test_non_ascii_prompt_reaches_the_cli_intact(Fixture       *f,
                                             gconstpointer  user_data)
{
    g_autofree gchar *captured = NULL;
    g_autofree gchar *stdin_path = NULL;
    g_autofree gchar *script = NULL;
    const gchar *prompt =
        "em \xe2\x80\x94 dash, caf\xc3\xa9, \xe2\x98\x95";
    const gchar *args[] = { "--prompt", NULL, "--config", NULL, NULL };

    (void)user_data;
    args[1] = prompt;
    args[3] = f->config_path;

    /* Capture what actually lands on the CLI's stdin. */
    stdin_path = g_build_filename(f->dir, "captured-stdin.txt", NULL);
    script = g_strdup_printf(
        "#!/bin/sh\n"
        "cat > '%s'\n"
        "printf '%%s' '{\"type\":\"result\",\"subtype\":\"success\","
        "\"is_error\":false,\"result\":\"ok\","
        "\"session_id\":\"s1\"}'\n",
        stdin_path);
    g_assert_true(g_file_set_contents(f->fake_cli, script, -1, NULL));
    g_assert_cmpint(g_chmod(f->fake_cli, 0700), ==, 0);

    g_assert_cmpint(run_worker(f, args, NULL, NULL), ==, 0);

    g_assert_true(g_file_get_contents(stdin_path, &captured, NULL, NULL));
    g_assert_nonnull(strstr(captured, prompt));
}

/* An emoji-only prompt is still a prompt, and is the case most likely to
 * be dropped by a "strip anything non-ASCII" style fix. */
static void
test_emoji_only_prompt(Fixture       *f,
                       gconstpointer  user_data)
{
    g_autofree gchar *sout = NULL;
    const gchar *args[] = { "--prompt", "\xf0\x9f\xa6\x80\xf0\x9f\x94\xa5",
                            "--config", NULL, NULL };

    (void)user_data;
    args[3] = f->config_path;

    g_assert_cmpint(run_worker(f, args, &sout, NULL), ==, 0);
    g_assert_nonnull(strstr(sout, "FAKE-REPLY"));
}


/*
 * The worker must APPLY the config, not merely load it.
 *
 * The tmux knobs are invisible from out here -- they never reach argv --
 * so this leans on ai.process_timeout_ms, which every backend honours:
 * set it to 1 ms against a CLI that sleeps, and a worker that applied
 * the config kills the call almost immediately while one that ignored it
 * waits indefinitely with the default disabled deadline.
 *
 * Without this, removing the apply_config() call from the worker broke
 * nothing any test could see -- which is precisely how the setting went
 * missing for prompt jobs in the first place.
 */
static void
test_worker_applies_process_timeout(Fixture       *f,
                                    gconstpointer  user_data)
{
    static const gchar slow[] = "#!/bin/sh\ncat >/dev/null 2>&1\nsleep 60\n";
    const gchar *args[] = { "--prompt", "hi", "--config", NULL, NULL };
    gint64 start;
    gint64 elapsed_ms;
    gint status;

    (void)user_data;
    args[3] = f->config_path;

    write_config(f,
        "ai:\n"
        "  default: \"sonnet\"\n"
        "  process_timeout_ms: 1\n"
        "  providers:\n"
        "    - name: \"sonnet\"\n"
        "      provider: \"claude-code\"\n"
        "      model: \"claude-sonnet-5\"\n");

    g_assert_true(g_file_set_contents(f->fake_cli, slow, -1, NULL));
    g_assert_cmpint(g_chmod(f->fake_cli, 0700), ==, 0);

    start  = g_get_monotonic_time();
    status = run_worker(f, args, NULL, NULL);
    elapsed_ms = (g_get_monotonic_time() - start) / 1000;

    /* The turn was cut short rather than running the sleep out. */
    g_assert_cmpint(status, !=, 0);
    g_assert_cmpint(elapsed_ms, <, 30000);
}

/*
 * g_test_skip() from a fixture setup does not stop the test body on
 * this GLib: the body still runs and dies in g_spawn_sync.  Skip from
 * a test function, and do not register the cases that exec the CLI
 * when it is not there.
 */
/*
 * A prompt job is started the way the daemon starts it: the built
 * binary, --config, a recording CLI.  --settings and CLAUDE_CONFIG_DIR
 * are the session's, and of two directories the first one is.
 */
static void
test_job_gets_settings_and_first_account(Fixture       *f,
                                        gconstpointer  user_data)
{
    g_autofree gchar *settings = g_build_filename(f->dir, "settings.json",
                                                  NULL);
    g_autofree gchar *account = g_build_filename(f->dir, "account", NULL);
    g_autofree gchar *other = g_build_filename(f->dir, "other", NULL);
    g_autofree gchar *section = NULL;
    g_autofree gchar *log = NULL;
    g_autofree gchar *env = NULL;
    g_autofree gchar *env_path = g_strconcat(f->argv_log, ".env", NULL);
    g_autofree gchar *want = NULL;
    g_autofree gchar *later = NULL;
    const gchar *args[] = { "--prompt", "hi", "--config", NULL, NULL };

    (void)user_data;
    g_assert_true(g_file_set_contents(settings, "{}\n", -1, NULL));
    g_assert_cmpint(g_mkdir_with_parents(account, 0700), ==, 0);
    g_assert_cmpint(g_mkdir_with_parents(other, 0700), ==, 0);
    section = g_strdup_printf(
        "ai:\n"
        "  default: \"first\"\n"
        "  claude:\n"
        "    settings_path: \"%s\"\n"
        "  providers:\n"
        "    - name: \"first\"\n"
        "      provider: \"claude-code\"\n"
        "      model: \"claude-sonnet-5\"\n"
        "      config_dir: \"%s\"\n"
        "    - name: \"second\"\n"
        "      provider: \"claude-code\"\n"
        "      model: \"claude-sonnet-5\"\n"
        "      config_dir: \"%s\"\n",
        settings, account, other);
    write_config(f, section);
    args[3] = f->config_path;

    g_assert_cmpint(run_worker(f, args, NULL, NULL), ==, 0);
    g_assert_true(g_file_get_contents(f->argv_log, &log, NULL, NULL));
    g_assert_true(g_file_get_contents(env_path, &env, NULL, NULL));
    g_assert_nonnull(strstr(log, "--settings"));
    g_assert_nonnull(strstr(log, settings));
    want = g_strdup_printf("CLAUDE_CONFIG_DIR=%s\n", account);
    later = g_strdup_printf("CLAUDE_CONFIG_DIR=%s\n", other);
    g_assert_nonnull(strstr(env, want));
    g_assert_null(strstr(env, later));
}

/* claude-tmux, at the client's property: the binary would need a tmux. */
static void
test_claude_tmux_gets_settings(Fixture       *f,
                               gconstpointer  user_data)
{
    g_autoptr(LcConfig) config = NULL;
    g_autoptr(AiCliClient) client = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *settings = g_build_filename(f->dir, "settings.json",
                                                  NULL);
    g_autofree gchar *account = g_build_filename(f->dir, "account", NULL);
    g_autofree gchar *section = NULL;
    g_autofree gchar *got = NULL;

    (void)user_data;
    g_assert_true(g_file_set_contents(settings, "{}\n", -1, NULL));
    g_assert_cmpint(g_mkdir_with_parents(account, 0700), ==, 0);
    section = g_strdup_printf(
        "ai:\n"
        "  default: \"main\"\n"
        "  claude:\n"
        "    settings_path: \"%s\"\n"
        "  providers:\n"
        "    - name: \"main\"\n"
        "      provider: \"claude-tmux\"\n"
        "      model: \"opus\"\n"
        "      config_dir: \"%s\"\n",
        settings, account);
    write_config(f, section);
    config = lc_config_new();
    g_assert_true(lc_config_load_from_path(config, f->config_path, &error));
    g_assert_no_error(error);
    client = lc_client_factory_new("claude-tmux", "opus", NULL,
                                   f->workspace, FALSE);
    g_assert_nonnull(client);
    g_assert_true(lc_client_factory_apply_accounts(
        client, config, f->workspace, &error));
    g_assert_no_error(error);
    g_object_get(client, "settings", &got, NULL);
    g_assert_cmpstr(got, ==, settings);
    g_assert_cmpstr(ai_cli_client_get_config_dir(client), ==, account);
}

/*
 * A directory the check refuses, and a CLI that has no account
 * directory: the job fails and the CLI is not started.
 */
static void
test_job_refuses_unusable_config_dir(Fixture       *f,
                                     gconstpointer  user_data)
{
    g_autofree gchar *inside = g_build_filename(f->workspace, "login", NULL);
    g_autofree gchar *account = g_build_filename(f->dir, "account", NULL);
    g_autofree gchar *section = NULL;
    g_autofree gchar *serr = NULL;
    const gchar *args[] = { "--prompt", "hi", "--config", NULL, NULL };
    gboolean cursor = GPOINTER_TO_INT(user_data) != 0;

    if (cursor)
        g_setenv("CURSOR_AGENT_PATH", f->fake_cli, TRUE);
    g_assert_cmpint(g_mkdir_with_parents(cursor ? account : inside, 0700),
                    ==, 0);
    section = g_strdup_printf(
        "ai:\n"
        "  default: \"main\"\n"
        "  confine_tools: true\n"
        "  providers:\n"
        "    - name: \"main\"\n"
        "      provider: \"%s\"\n"
        "      model: \"m\"\n"
        "      config_dir: \"%s\"\n",
        cursor ? "cursor" : "claude-code",
        cursor ? account : inside);
    write_config(f, section);
    args[3] = f->config_path;

    g_assert_cmpint(run_worker(f, args, NULL, &serr), !=, 0);
    g_assert_nonnull(serr);
    g_assert_nonnull(strstr(serr, cursor ? "account" : "workspace"));
    g_assert_false(g_file_test(f->argv_log, G_FILE_TEST_EXISTS));
}

static void
test_cli_absent(Fixture       *f,
                gconstpointer  user_data)
{
    (void)f;
    (void)user_data;
    g_test_skip("needs build/release/libreclaw; run make all");
}

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    if (!g_file_test(worker_binary(), G_FILE_TEST_IS_EXECUTABLE)) {
        g_test_add("/lc/subagent-run/needs-cli", Fixture, NULL,
                   fixture_setup, test_cli_absent, fixture_teardown);
        return g_test_run();
    }

    g_test_add("/lc/subagent-run/reply-on-stdout", Fixture, NULL,
               fixture_setup, test_reply_on_stdout_only,
               fixture_teardown);
    g_test_add("/lc/subagent-run/resolves-alias", Fixture, NULL,
               fixture_setup, test_resolves_alias_to_model,
               fixture_teardown);
    g_test_add("/lc/subagent-run/literal-model", Fixture, NULL,
               fixture_setup, test_literal_model_passes_through,
               fixture_teardown);
    g_test_add("/lc/subagent-run/opencode-alias", Fixture, NULL,
               fixture_setup, test_opencode_alias_uses_opencode,
               fixture_teardown);

    g_test_add("/lc/subagent-run/environment/job", Fixture,
               GUINT_TO_POINTER(0), fixture_setup, test_environment,
               fixture_teardown);
    g_test_add("/lc/subagent-run/environment/hatch", Fixture,
               GUINT_TO_POINTER(1), fixture_setup, test_environment,
               fixture_teardown);
    g_test_add("/lc/subagent-run/environment/skill-new", Fixture,
               GUINT_TO_POINTER(2), fixture_setup, test_environment,
               fixture_teardown);

    g_test_add("/lc/subagent-run/usage/written", Fixture, NULL,
               fixture_setup, test_writes_usage_sidecar,
               fixture_teardown);
    g_test_add("/lc/subagent-run/usage/absent-ok", Fixture, NULL,
               fixture_setup, test_no_usage_file_still_succeeds,
               fixture_teardown);
    g_test_add("/lc/subagent-run/usage/unwritable-ok", Fixture, NULL,
               fixture_setup, test_unwritable_usage_path_still_succeeds,
               fixture_teardown);

    g_test_add("/lc/subagent-run/identity/present", Fixture, NULL,
               fixture_setup, test_non_ephemeral_gets_identity,
               fixture_teardown);
    g_test_add("/lc/subagent-run/identity/ephemeral-none", Fixture, NULL,
               fixture_setup, test_ephemeral_gets_no_identity,
               fixture_teardown);
    g_test_add("/lc/subagent-run/no-session-persistence", Fixture, NULL,
               fixture_setup, test_session_persistence_is_off,
               fixture_teardown);
    g_test_add("/lc/subagent-run/skip-permissions", Fixture, NULL,
               fixture_setup, test_skip_permissions_is_set,
               fixture_teardown);

    g_test_add("/lc/subagent-run/fail/missing-prompt", Fixture, NULL,
               fixture_setup, test_missing_prompt_fails,
               fixture_teardown);
    g_test_add("/lc/subagent-run/fail/empty-prompt", Fixture, NULL,
               fixture_setup, test_empty_prompt_fails, fixture_teardown);
    g_test_add("/lc/subagent-run/fail/unreadable-config", Fixture, NULL,
               fixture_setup, test_unreadable_config_fails,
               fixture_teardown);
    g_test_add("/lc/subagent-run/fail/no-provider", Fixture, NULL,
               fixture_setup, test_no_provider_to_run_fails,
               fixture_teardown);
    g_test_add("/lc/subagent-run/fail/model-error", Fixture, NULL,
               fixture_setup, test_model_failure_exits_nonzero,
               fixture_teardown);
    g_test_add("/lc/subagent-run/fail/unknown-flag", Fixture, NULL,
               fixture_setup, test_unknown_flag_fails, fixture_teardown);

    g_test_add("/lc/subagent-run/locale/non-ascii-accepted", Fixture, NULL,
               fixture_setup, test_non_ascii_prompt_is_accepted,
               fixture_teardown);
    g_test_add("/lc/subagent-run/locale/non-ascii-intact", Fixture, NULL,
               fixture_setup, test_non_ascii_prompt_reaches_the_cli_intact,
               fixture_teardown);
    g_test_add("/lc/subagent-run/locale/emoji-only", Fixture, NULL,
               fixture_setup, test_emoji_only_prompt, fixture_teardown);

    g_test_add("/lc/subagent-run/config/process-timeout-applied", Fixture,
               NULL, fixture_setup, test_worker_applies_process_timeout,
               fixture_teardown);

    g_test_add("/lc/subagent-run/quoting/hostile-prompt", Fixture, NULL,
               fixture_setup, test_hostile_prompt_survives_the_shell,
               fixture_teardown);

    g_test_add("/lc/subagent-run/account/settings-and-first-dir", Fixture,
               NULL, fixture_setup, test_job_gets_settings_and_first_account,
               fixture_teardown);
    g_test_add("/lc/subagent-run/account/claude-tmux-property", Fixture,
               NULL, fixture_setup, test_claude_tmux_gets_settings,
               fixture_teardown);
    g_test_add("/lc/subagent-run/account/refuses-workspace-dir", Fixture,
               GINT_TO_POINTER(0), fixture_setup,
               test_job_refuses_unusable_config_dir, fixture_teardown);
    g_test_add("/lc/subagent-run/account/refuses-cursor-dir", Fixture,
               GINT_TO_POINTER(1), fixture_setup,
               test_job_refuses_unusable_config_dir, fixture_teardown);

    return g_test_run();
}
