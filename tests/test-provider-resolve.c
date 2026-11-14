/*
 * test-provider-resolve.c - ai.providers alias resolution
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * Resolution used to live inside LcApp, so only the daemon could do it,
 * and prompt subagent jobs -- which run in their own process -- simply
 * skipped it.  An alias like "sonnet" reached `claude --model sonnet`
 * verbatim and happened to work; an alias naming an opencode provider
 * did not.  These tests pin the shared resolver both callers now use.
 */

#include "libreclaw.h"
#include <string.h>

#include <glib/gstdio.h>

typedef struct {
    gchar *dir;
    gchar *config_path;
} Fixture;

static void
fixture_setup(Fixture       *f,
              gconstpointer  user_data)
{
    g_autofree gchar *tmpl = NULL;

    (void)user_data;

    tmpl = g_build_filename(g_get_tmp_dir(),
                            "lc-provider-resolve-XXXXXX", NULL);
    f->dir = g_mkdtemp(g_strdup(tmpl));
    g_assert_nonnull(f->dir);
    f->config_path = g_build_filename(f->dir, "config.yaml", NULL);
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
    g_free(f->config_path);
    g_free(f->dir);
    f->dir = NULL;
    f->config_path = NULL;
}

/* Writes @yaml and returns it loaded.  Every case here is a different
 * ai: section, so building the file is the fixture. */
static LcConfig *
load_yaml(Fixture *f, const gchar *yaml)
{
    LcConfig *config = lc_config_new();
    g_autoptr(GError) error = NULL;

    g_assert_true(g_file_set_contents(f->config_path, yaml, -1, NULL));
    g_assert_true(lc_config_load_from_path(config, f->config_path,
                                           &error));
    g_assert_no_error(error);
    return config;
}

#define BASE_AGENT \
    "agent:\n" \
    "  name: \"testbot\"\n" \
    "  workspace: \"/tmp\"\n"

/* ---- lc_provider_type_normalize ---- */

static void
test_normalize_claude_code_spellings(void)
{
    /* The config key and the internal name diverged early and both are
     * documented, so every spelling has to keep working. */
    g_assert_cmpstr(lc_provider_type_normalize("claude-code", "p"), ==,
                    "claude-code");
    g_assert_cmpstr(lc_provider_type_normalize("claude_code", "p"), ==,
                    "claude-code");
    g_assert_cmpstr(lc_provider_type_normalize("claude", "p"), ==,
                    "claude-code");
    /* Absent provider type means the default backend, not an error. */
    g_assert_cmpstr(lc_provider_type_normalize(NULL, "p"), ==,
                    "claude-code");
}

static void
test_normalize_tmux_spellings(void)
{
    g_assert_cmpstr(lc_provider_type_normalize("claude-tmux", "p"), ==,
                    "claude-tmux");
    g_assert_cmpstr(lc_provider_type_normalize("claude_tmux", "p"), ==,
                    "claude-tmux");
    g_assert_cmpstr(lc_provider_type_normalize("claude-code-tmux", "p"),
                    ==, "claude-tmux");
    g_assert_cmpstr(lc_provider_type_normalize("claude_code_tmux", "p"),
                    ==, "claude-tmux");
}

static void
test_normalize_opencode(void)
{
    g_assert_cmpstr(lc_provider_type_normalize("opencode", "p"), ==,
                    "opencode");
}

static void
test_normalize_grok_build_spellings(void)
{
    g_assert_cmpstr(lc_provider_type_normalize("grok-build", "p"), ==,
                    "grok-build");
    g_assert_cmpstr(lc_provider_type_normalize("grok_build", "p"), ==,
                    "grok-build");
    /*
     * Bare "grok" reaches the CLI backend, not ai-glib's xAI HTTP
     * provider -- LibreClaw drives no HTTP providers, so the only
     * thing "grok" could usefully mean is the agentic CLI.  Asserted
     * rather than assumed because ai-glib has BOTH an AI_PROVIDER_GROK
     * and an AI_PROVIDER_GROK_BUILD, and picking the wrong one here
     * would fail at spawn time with a confusing error.
     */
    g_assert_cmpstr(lc_provider_type_normalize("grok", "p"), ==,
                    "grok-build");
}

static void
test_normalize_antigravity_spellings(void)
{
    g_assert_cmpstr(lc_provider_type_normalize("antigravity", "p"), ==,
                    "antigravity");

    /*
     * `agy` is what the binary is actually called, and it is what
     * somebody with it on PATH writes first.  An alias that fell
     * through to the warning would run their agent on claude-code
     * while reporting a typo they had not made.
     */
    g_assert_cmpstr(lc_provider_type_normalize("agy", "p"), ==,
                    "antigravity");
}

/*
 * Codex, in the spellings ai-glib itself accepts plus the underscore
 * form every other backend here has.
 */
static void
test_normalize_codex_spellings(void)
{
    g_assert_cmpstr(lc_provider_type_normalize("codex-cli", "p"), ==,
                    "codex-cli");
    g_assert_cmpstr(lc_provider_type_normalize("codex_cli", "p"), ==,
                    "codex-cli");
    g_assert_cmpstr(lc_provider_type_normalize("codex", "p"), ==,
                    "codex-cli");
}

static void
test_normalize_cursor_spellings(void)
{
    g_assert_cmpstr(lc_provider_type_normalize("cursor", "p"), ==,
                    "cursor");
    g_assert_cmpstr(lc_provider_type_normalize("cursor-agent", "p"), ==,
                    "cursor");
    g_assert_cmpstr(lc_provider_type_normalize("cursor_agent", "p"), ==,
                    "cursor");
}

/*
 * The two new names do not shadow the ones already here.
 *
 * Both were added above the claude fall-through, which is the ordering
 * hazard this file already documents for "grok": a prefix test or a
 * misplaced branch silently reroutes a provider somebody configured
 * years ago, and the agent runs on the wrong backend without any error.
 */
static void
test_normalize_new_names_shadow_nothing(void)
{
    g_assert_cmpstr(lc_provider_type_normalize("claude-code", "p"), ==,
                    "claude-code");
    g_assert_cmpstr(lc_provider_type_normalize("claude-tmux", "p"), ==,
                    "claude-tmux");
    g_assert_cmpstr(lc_provider_type_normalize("opencode", "p"), ==,
                    "opencode");
    g_assert_cmpstr(lc_provider_type_normalize("grok", "p"), ==,
                    "grok-build");
    g_assert_cmpstr(lc_provider_type_normalize(NULL, "p"), ==,
                    "claude-code");
}

static void
test_normalize_unknown_warns_and_defaults(void)
{
    /*
     * An unknown type is a configuration error (since 0.30.0): it used to
     * fall back to claude-code, which ran a typo'd or newer provider on a
     * backend nobody chose.  The warning names the valid set.
     */
    g_test_expect_message("LibreClaw", G_LOG_LEVEL_WARNING,
                          "*unknown provider_type 'gpt-5-turbo'*Valid: *acp*");
    g_assert_null(lc_provider_type_normalize("gpt-5-turbo", "mine"));
    g_test_assert_expected_messages();
}

static void
test_normalize_empty_string_warns(void)
{
    /* "" is not the same as absent: someone wrote `provider: ""`. */
    g_test_expect_message("LibreClaw", G_LOG_LEVEL_WARNING,
                          "*unknown provider_type*");
    g_assert_null(lc_provider_type_normalize("", "p"));
    g_test_assert_expected_messages();
}

/* A generic ACP agent, under ai-glib's three spellings, shadowing nothing. */
static void
test_normalize_acp_spellings(void)
{
    g_assert_cmpstr(lc_provider_type_normalize("acp", "p"), ==, "acp");
    g_assert_cmpstr(lc_provider_type_normalize("acp-agent", "p"), ==, "acp");
    g_assert_cmpstr(lc_provider_type_normalize("acp_agent", "p"), ==, "acp");
    g_assert_cmpstr(lc_provider_type_normalize("claude", "p"), ==,
                    "claude-code");
    g_assert_nonnull(strstr(lc_provider_type_valid_list(), "acp"));
}

/* An alias whose type is unknown resolves to nothing, not to claude-code. */
static void
test_resolve_unknown_type_refused(Fixture       *f,
                                  gconstpointer  user_data)
{
    g_autoptr(LcConfig) config = NULL;
    g_autofree gchar *cli_type = NULL;
    g_autofree gchar *model = NULL;

    (void)user_data;

    config = load_yaml(f, BASE_AGENT
        "ai:\n"
        "  default: \"x\"\n"
        "  providers:\n"
        "    - name: \"x\"\n"
        "      provider: \"openai\"\n"
        "      model: \"gpt-4o\"\n"
        "    - name: \"gemini\"\n"
        "      provider: \"acp\"\n"
        "      command: \"gemini --experimental-acp\"\n");

    g_test_expect_message("LibreClaw", G_LOG_LEVEL_WARNING,
                          "*unknown provider_type 'openai'*");
    g_assert_false(lc_provider_resolve(config, "x", &cli_type, &model));
    g_test_assert_expected_messages();
    g_assert_null(cli_type);
    g_clear_pointer(&model, g_free);

    g_assert_true(lc_provider_resolve(config, "gemini", &cli_type, &model));
    g_assert_cmpstr(cli_type, ==, "acp");
    g_assert_cmpstr(lc_config_get_ai_command_for(config, "acp"), ==,
                    "gemini --experimental-acp");
    g_assert_null(lc_config_get_ai_command_for(config, "claude-code"));
}

/* The flat keys carry a command too. */
static void
test_flat_command(Fixture       *f,
                  gconstpointer  user_data)
{
    g_autoptr(LcConfig) config = NULL;

    (void)user_data;

    config = load_yaml(f, BASE_AGENT
        "ai:\n"
        "  provider: \"acp\"\n"
        "  command: \"my-agent --acp\"\n");
    g_assert_cmpstr(lc_config_get_ai_command_for(config, "acp"), ==,
                    "my-agent --acp");
}

/* ---- lc_provider_resolve ---- */

static void
test_resolve_alias_to_model_and_backend(Fixture       *f,
                                        gconstpointer  user_data)
{
    g_autoptr(LcConfig) config = NULL;
    g_autofree gchar *cli_type = NULL;
    g_autofree gchar *model = NULL;

    (void)user_data;

    config = load_yaml(f, BASE_AGENT
        "ai:\n"
        "  default: \"sonnet\"\n"
        "  providers:\n"
        "    - name: \"sonnet\"\n"
        "      provider: \"claude-code\"\n"
        "      model: \"claude-sonnet-5\"\n");

    g_assert_true(lc_provider_resolve(config, "sonnet", &cli_type,
                                      &model));
    g_assert_cmpstr(cli_type, ==, "claude-code");
    g_assert_cmpstr(model, ==, "claude-sonnet-5");
}

static void
test_resolve_opencode_alias(Fixture       *f,
                            gconstpointer  user_data)
{
    g_autoptr(LcConfig) config = NULL;
    g_autofree gchar *cli_type = NULL;
    g_autofree gchar *model = NULL;

    (void)user_data;

    /*
     * The case the old code could not express at all: prompt jobs always
     * ran `claude -p`, so an alias naming an opencode provider resolved
     * to a model claude cannot run.
     */
    config = load_yaml(f, BASE_AGENT
        "ai:\n"
        "  default: \"sonnet\"\n"
        "  providers:\n"
        "    - name: \"sonnet\"\n"
        "      provider: \"claude-code\"\n"
        "      model: \"claude-sonnet-5\"\n"
        "    - name: \"grok\"\n"
        "      provider: \"opencode\"\n"
        "      model: \"xai/grok-code-fast-1\"\n");

    g_assert_true(lc_provider_resolve(config, "grok", &cli_type, &model));
    g_assert_cmpstr(cli_type, ==, "opencode");
    g_assert_cmpstr(model, ==, "xai/grok-code-fast-1");
}

static void
test_resolve_tmux_alias(Fixture       *f,
                        gconstpointer  user_data)
{
    g_autoptr(LcConfig) config = NULL;
    g_autofree gchar *cli_type = NULL;
    g_autofree gchar *model = NULL;

    (void)user_data;

    config = load_yaml(f, BASE_AGENT
        "ai:\n"
        "  default: \"opus\"\n"
        "  providers:\n"
        "    - name: \"opus\"\n"
        "      provider: \"claude-code-tmux\"\n"
        "      model: \"claude-opus-5\"\n");

    g_assert_true(lc_provider_resolve(config, "opus", &cli_type, &model));
    g_assert_cmpstr(cli_type, ==, "claude-tmux");
    g_assert_cmpstr(model, ==, "claude-opus-5");
}

static void
test_resolve_null_alias_uses_default(Fixture       *f,
                                     gconstpointer  user_data)
{
    g_autoptr(LcConfig) config = NULL;
    g_autofree gchar *cli_type = NULL;
    g_autofree gchar *model = NULL;
    g_autofree gchar *cli2 = NULL;
    g_autofree gchar *model2 = NULL;

    (void)user_data;

    config = load_yaml(f, BASE_AGENT
        "ai:\n"
        "  default: \"grok\"\n"
        "  providers:\n"
        "    - name: \"sonnet\"\n"
        "      provider: \"claude-code\"\n"
        "      model: \"claude-sonnet-5\"\n"
        "    - name: \"grok\"\n"
        "      provider: \"opencode\"\n"
        "      model: \"xai/grok-code-fast-1\"\n");

    /* No --model given: the job runs on whatever the agent runs on. */
    g_assert_true(lc_provider_resolve(config, NULL, &cli_type, &model));
    g_assert_cmpstr(cli_type, ==, "opencode");
    g_assert_cmpstr(model, ==, "xai/grok-code-fast-1");

    /* An empty string is the same as absent -- it arrives that way from
     * an option parser that saw `--model ""`. */
    g_assert_true(lc_provider_resolve(config, "", &cli2, &model2));
    g_assert_cmpstr(cli2, ==, "opencode");
    g_assert_cmpstr(model2, ==, "xai/grok-code-fast-1");
}

static void
test_resolve_literal_model_id(Fixture       *f,
                              gconstpointer  user_data)
{
    g_autoptr(LcConfig) config = NULL;
    g_autofree gchar *cli_type = NULL;
    g_autofree gchar *model = NULL;

    (void)user_data;

    config = load_yaml(f, BASE_AGENT
        "ai:\n"
        "  default: \"sonnet\"\n"
        "  providers:\n"
        "    - name: \"sonnet\"\n"
        "      provider: \"claude-code\"\n"
        "      model: \"claude-sonnet-5\"\n");

    /*
     * Not an alias, so it is a literal model id on the default backend.
     * Substituting the default model instead would be worse than an
     * error: the job's cost lands either way, and a typo would quietly
     * bill a model nobody asked for.  Passing it through means the CLI
     * rejects it loudly.
     */
    g_assert_true(lc_provider_resolve(config, "claude-opus-4-8[1m]",
                                      &cli_type, &model));
    g_assert_cmpstr(cli_type, ==, "claude-code");
    g_assert_cmpstr(model, ==, "claude-opus-4-8[1m]");
}

static void
test_resolve_literal_keeps_default_backend(Fixture       *f,
                                           gconstpointer  user_data)
{
    g_autoptr(LcConfig) config = NULL;
    g_autofree gchar *cli_type = NULL;
    g_autofree gchar *model = NULL;

    (void)user_data;

    /* A literal id runs on the agent's own backend, not on a hardcoded
     * claude-code -- otherwise an opencode-only deployment could not use
     * a literal model at all. */
    config = load_yaml(f, BASE_AGENT
        "ai:\n"
        "  default: \"grok\"\n"
        "  providers:\n"
        "    - name: \"grok\"\n"
        "      provider: \"opencode\"\n"
        "      model: \"xai/grok-code-fast-1\"\n");

    g_assert_true(lc_provider_resolve(config, "openai/gpt-5",
                                      &cli_type, &model));
    g_assert_cmpstr(cli_type, ==, "opencode");
    g_assert_cmpstr(model, ==, "openai/gpt-5");
}

static void
test_resolve_no_providers_and_no_alias_fails(Fixture       *f,
                                             gconstpointer  user_data)
{
    g_autoptr(LcConfig) config = NULL;
    g_autofree gchar *cli_type = NULL;
    g_autofree gchar *model = NULL;

    (void)user_data;

    /* Nothing to run: no alias asked for, no default to fall back on.
     * The caller must be able to say so rather than guess. */
    config = load_yaml(f, BASE_AGENT "ai:\n  default: \"nope\"\n");

    g_assert_false(lc_provider_resolve(config, NULL, &cli_type, &model));
    g_assert_null(cli_type);
    g_assert_null(model);
}

static void
test_resolve_default_names_missing_alias(Fixture       *f,
                                         gconstpointer  user_data)
{
    g_autoptr(LcConfig) config = NULL;
    g_autofree gchar *cli_type = NULL;
    g_autofree gchar *model = NULL;

    (void)user_data;

    /* ai.default points at an alias that is not in ai.providers -- a
     * config typo.  With no alias requested there is nothing to run. */
    config = load_yaml(f, BASE_AGENT
        "ai:\n"
        "  default: \"missing\"\n"
        "  providers:\n"
        "    - name: \"sonnet\"\n"
        "      provider: \"claude-code\"\n"
        "      model: \"claude-sonnet-5\"\n");

    g_assert_false(lc_provider_resolve(config, NULL, &cli_type, &model));

    /* But an explicit literal still runs, on the default backend. */
    g_assert_true(lc_provider_resolve(config, "some-model", &cli_type,
                                      &model));
    g_assert_cmpstr(cli_type, ==, "claude-code");
    g_assert_cmpstr(model, ==, "some-model");
}

static void
test_resolve_null_config(void)
{
    g_autofree gchar *cli_type = NULL;
    g_autofree gchar *model = NULL;

    /* A worker handed no config at all must not crash, and must not
     * silently invent a provider when nothing was asked for. */
    g_assert_false(lc_provider_resolve(NULL, NULL, &cli_type, &model));

    g_assert_true(lc_provider_resolve(NULL, "claude-sonnet-5", &cli_type,
                                      &model));
    g_assert_cmpstr(cli_type, ==, "claude-code");
    g_assert_cmpstr(model, ==, "claude-sonnet-5");
}

static void
test_resolve_alias_with_no_model(Fixture       *f,
                                 gconstpointer  user_data)
{
    g_autoptr(LcConfig) config = NULL;
    g_autofree gchar *cli_type = NULL;
    g_autofree gchar *model = NULL;

    (void)user_data;

    /* A provider entry may omit model to mean "the CLI's default".
     * That must resolve to a NULL model, not to the alias name. */
    config = load_yaml(f, BASE_AGENT
        "ai:\n"
        "  default: \"bare\"\n"
        "  providers:\n"
        "    - name: \"bare\"\n"
        "      provider: \"claude-code\"\n");

    g_assert_true(lc_provider_resolve(config, "bare", &cli_type, &model));
    g_assert_cmpstr(cli_type, ==, "claude-code");
    g_assert_null(model);
}

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/lc/provider-resolve/normalize/claude-code",
                    test_normalize_claude_code_spellings);
    g_test_add_func("/lc/provider-resolve/normalize/tmux",
                    test_normalize_tmux_spellings);
    g_test_add_func("/lc/provider-resolve/normalize/opencode",
                    test_normalize_opencode);
    g_test_add_func("/lc/provider-resolve/normalize/grok-build",
                    test_normalize_grok_build_spellings);
    g_test_add_func("/lc/provider-resolve/normalize/unknown-warns",
                    test_normalize_unknown_warns_and_defaults);
    g_test_add_func("/lc/provider-resolve/normalize/acp",
                    test_normalize_acp_spellings);
    g_test_add("/lc/provider-resolve/resolve/unknown-type-refused", Fixture,
               NULL, fixture_setup, test_resolve_unknown_type_refused,
               fixture_teardown);
    g_test_add("/lc/provider-resolve/resolve/flat-command", Fixture,
               NULL, fixture_setup, test_flat_command, fixture_teardown);
    g_test_add_func("/lc/provider-resolve/normalize/antigravity",
                    test_normalize_antigravity_spellings);
    g_test_add_func("/lc/provider-resolve/normalize/codex",
                    test_normalize_codex_spellings);
    g_test_add_func("/lc/provider-resolve/normalize/cursor",
                    test_normalize_cursor_spellings);
    g_test_add_func("/lc/provider-resolve/normalize/no-shadowing",
                    test_normalize_new_names_shadow_nothing);
    g_test_add_func("/lc/provider-resolve/normalize/empty-warns",
                    test_normalize_empty_string_warns);
    g_test_add_func("/lc/provider-resolve/null-config",
                    test_resolve_null_config);

    g_test_add("/lc/provider-resolve/alias", Fixture, NULL,
               fixture_setup, test_resolve_alias_to_model_and_backend,
               fixture_teardown);
    g_test_add("/lc/provider-resolve/opencode-alias", Fixture, NULL,
               fixture_setup, test_resolve_opencode_alias,
               fixture_teardown);
    g_test_add("/lc/provider-resolve/tmux-alias", Fixture, NULL,
               fixture_setup, test_resolve_tmux_alias, fixture_teardown);
    g_test_add("/lc/provider-resolve/null-alias-uses-default", Fixture,
               NULL, fixture_setup, test_resolve_null_alias_uses_default,
               fixture_teardown);
    g_test_add("/lc/provider-resolve/literal-model", Fixture, NULL,
               fixture_setup, test_resolve_literal_model_id,
               fixture_teardown);
    g_test_add("/lc/provider-resolve/literal-keeps-backend", Fixture,
               NULL, fixture_setup,
               test_resolve_literal_keeps_default_backend,
               fixture_teardown);
    g_test_add("/lc/provider-resolve/nothing-to-run", Fixture, NULL,
               fixture_setup, test_resolve_no_providers_and_no_alias_fails,
               fixture_teardown);
    g_test_add("/lc/provider-resolve/default-missing", Fixture, NULL,
               fixture_setup, test_resolve_default_names_missing_alias,
               fixture_teardown);
    g_test_add("/lc/provider-resolve/alias-without-model", Fixture, NULL,
               fixture_setup, test_resolve_alias_with_no_model,
               fixture_teardown);

    return g_test_run();
}
