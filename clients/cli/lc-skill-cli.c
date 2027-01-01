/*
 * lc-skill-cli.c - skill subcommand: AI-guided skill scaffolding
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * `libreclaw skill new` is the same machinery as `libreclaw hatch`,
 * pointed at one SKILL.md instead of the workspace identity files: the
 * prompt builder and the REPL both live in src/hatch/ and are shared.
 */

#include "libreclaw.h"
#include "lc-skill-cli.h"
#include "lc-audit.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ── CLI option variables ─────────────────────────────────── */

static gchar *skill_config_path = NULL;
static gchar *skill_dir_override = NULL;

static GOptionEntry skill_entries[] = {
    {
        "config", 'c', 0, G_OPTION_ARG_FILENAME, &skill_config_path,
        "Path to configuration YAML file", "FILE"
    },
    {
        "skills-dir", 'd', 0, G_OPTION_ARG_FILENAME, &skill_dir_override,
        "Override agent.skills_dir", "DIR"
    },
    { NULL }
};

/* ── Helpers ──────────────────────────────────────────────── */

static void
print_usage(void)
{
    g_print(
        "Usage: libreclaw skill <verb> [OPTIONS]\n"
        "\n"
        "Verbs:\n"
        "  list              List the skills currently loadable from disk\n"
        "  new [DESCRIPTION] Open an AI session that drafts a new skill\n"
        "\n"
        "Options:\n"
        "  -c, --config FILE      Path to configuration YAML file\n"
        "  -d, --skills-dir DIR   Override agent.skills_dir\n"
        "\n"
        "Examples:\n"
        "  libreclaw skill list\n"
        "  libreclaw skill new \"summarize a PR diff\"\n"
        "\n"
        "A generated skill is picked up by the running daemon's file\n"
        "watcher immediately -- no restart required.\n");
}

/*
 * Resolves the skills directory, which config stores relative to the
 * workspace (matching how LcApp resolves it).
 */
static gchar *
resolve_skills_dir(LcConfig *config)
{
    const gchar *dir;
    const gchar *workspace;

    /* Absolute, since the drafting CLI is started in it: a relative one
     * was looked for again from there. */
    if (skill_dir_override != NULL)
        return g_canonicalize_filename(skill_dir_override, NULL);

    dir = lc_config_get_agent_skills_dir(config);
    if (dir == NULL || dir[0] == '\0')
        return NULL;

    if (g_path_is_absolute(dir))
        return g_strdup(dir);

    workspace = lc_config_get_agent_workspace(config);
    if (workspace == NULL)
        return g_strdup(dir);

    return g_build_filename(workspace, dir, NULL);
}

static LcConfig *
load_config_or_complain(void)
{
    g_autofree gchar *path = NULL;
    g_autoptr(GError) error = NULL;
    LcConfig         *config;

    path = lc_audit_resolve_config_path(skill_config_path);
    if (path == NULL) {
        g_printerr("skill: no config file found.\n");
        g_printerr("  Use: libreclaw skill <verb> -c <config.yaml>\n");
        return NULL;
    }

    config = lc_config_new();
    if (!lc_config_load_from_path(config, path, &error)) {
        g_printerr("skill: failed to load config '%s': %s\n",
                    path, error->message);
        g_object_unref(config);
        return NULL;
    }

    return config;
}

/* ── Verbs ────────────────────────────────────────────────── */

static gint
verb_list(void)
{
    g_autoptr(LcConfig)       config = NULL;
    g_autoptr(LcSkillManager) mgr = NULL;
    g_autofree gchar         *skills_dir = NULL;
    GPtrArray                *skills;
    guint                     i;

    config = load_config_or_complain();
    if (config == NULL)
        return EXIT_FAILURE;

    skills_dir = resolve_skills_dir(config);
    if (skills_dir == NULL) {
        g_printerr("skill: agent.skills_dir is not configured.\n");
        return EXIT_FAILURE;
    }

    mgr    = lc_skill_manager_new(skills_dir);
    skills = lc_skill_manager_get_skills(mgr);

    if (skills == NULL || skills->len == 0) {
        g_print("No skills in %s\n", skills_dir);
        return EXIT_SUCCESS;
    }

    g_print("%-24s %-10s %s\n", "NAME", "PAYLOAD", "TRIGGERS");
    for (i = 0; i < skills->len; i++) {
        const LcSkill    *skill = g_ptr_array_index(skills, i);
        g_autofree gchar *joined = NULL;
        GStrv             triggers;
        const gchar      *kind = "none";

        switch (lc_skill_get_payload_kind(skill)) {
        case LC_SKILL_PAYLOAD_SHELL:     kind = "shell";     break;
        case LC_SKILL_PAYLOAD_AI_PROMPT: kind = "ai_prompt"; break;
        case LC_SKILL_PAYLOAD_NONE:      break;
        }

        triggers = lc_skill_get_triggers(skill);
        joined   = (triggers != NULL) ? g_strjoinv(", ", triggers)
                                      : g_strdup("(none)");

        g_print("%-24s %-10s %s\n",
                lc_skill_get_name(skill), kind, joined);
    }

    return EXIT_SUCCESS;
}

static gint
verb_new(gint argc, gchar **argv)
{
    g_autoptr(LcConfig)     config = NULL;
    g_autoptr(AiCliClient)  client = NULL;
    g_autoptr(GError)       error = NULL;
    g_autofree gchar       *skills_dir = NULL;
    g_autofree gchar       *description = NULL;
    g_autofree gchar       *prompt = NULL;
    const gchar            *model;
    const gchar            *provider_type;

    config = load_config_or_complain();
    if (config == NULL)
        return EXIT_FAILURE;

    skills_dir = resolve_skills_dir(config);
    if (skills_dir == NULL) {
        g_printerr("skill: agent.skills_dir is not configured.\n");
        g_printerr("  Set it in config.yaml or pass --skills-dir.\n");
        return EXIT_FAILURE;
    }

    if (g_mkdir_with_parents(skills_dir, 0755) != 0) {
        g_printerr("skill: cannot create '%s'\n", skills_dir);
        return EXIT_FAILURE;
    }

    /* Everything after the verb is the description. */
    if (argc > 1)
        description = g_strjoinv(" ", argv + 1);

    prompt = lc_hatch_build_skill_prompt(skills_dir, description);

    model         = lc_config_get_ai_model(config);
    provider_type = lc_config_get_ai_provider(config);

    /* Shared factory, for the same reason as `hatch`: the local
     * if/else this replaced only understood opencode, so every other
     * configured backend silently became claude-code. */
    /*
     * An unknown provider type is refused, not rewritten to claude-code:
     * the drafting session would otherwise run on a backend nobody chose.
     */
    if (provider_type != NULL &&
        lc_provider_type_normalize(provider_type, "skill new") == NULL) {
        g_printerr("skill new: ai.provider '%s' is not one libreclaw runs "
                   "(valid: %s)\n", provider_type,
                   lc_provider_type_valid_list());
        return EXIT_FAILURE;
    }

    client = lc_client_factory_new(
        lc_provider_type_normalize(provider_type, "skill new"),
        model,
        NULL,        /* system_prompt: the drafting prompt is the message */
        skills_dir,  /* workspace: draft in the skills directory */
        TRUE         /* session_persistence: the REPL is one conversation */
    );

    lc_client_factory_set_environment(client,
                                      lc_config_get_ai_environment(config));
    if (!lc_client_factory_apply_accounts(
            client, config, lc_config_get_agent_workspace(config), &error)) {
        g_printerr("skill: %s\n", error->message);
        return EXIT_FAILURE;
    }

    g_print("\n[skill] Drafting a new skill in %s\n", skills_dir);
    g_print("[skill] Type 'exit' when you are done.\n\n");

    if (!lc_hatch_run_repl(client, skills_dir, prompt, &error)) {
        g_printerr("skill: session failed: %s\n",
                    error != NULL ? error->message : "unknown error");
        return EXIT_FAILURE;
    }

    g_print("\n[skill] Done. %s\n", skills_dir);
    return EXIT_SUCCESS;
}

/* ── Entry point ──────────────────────────────────────────── */

gint
lc_skill_cli_run(gint argc, gchar **argv)
{
    g_autoptr(GOptionContext) ctx = NULL;
    g_autoptr(GError)         error = NULL;
    const gchar              *verb;
    gint                      ret;

    if (argc < 2 ||
        g_str_equal(argv[1], "-h") ||
        g_str_equal(argv[1], "--help") ||
        g_str_equal(argv[1], "help"))
    {
        print_usage();
        return (argc < 2) ? EXIT_FAILURE : EXIT_SUCCESS;
    }

    verb = argv[1];

    /* Parse options from the remainder so the verb itself is not
     * consumed as a positional. */
    ctx = g_option_context_new("- manage skills");
    g_option_context_add_main_entries(ctx, skill_entries, NULL);
    g_option_context_set_help_enabled(ctx, FALSE);

    {
        gint    sub_argc = argc - 1;
        gchar **sub_argv = argv + 1;

        if (!g_option_context_parse(ctx, &sub_argc, &sub_argv, &error)) {
            g_printerr("skill: %s\n", error->message);
            return EXIT_FAILURE;
        }

        if (g_str_equal(verb, "list")) {
            ret = verb_list();
        } else if (g_str_equal(verb, "new")) {
            ret = verb_new(sub_argc, sub_argv);
        } else {
            g_printerr("skill: unknown verb '%s'\n\n", verb);
            print_usage();
            ret = EXIT_FAILURE;
        }
    }

    g_clear_pointer(&skill_config_path, g_free);
    g_clear_pointer(&skill_dir_override, g_free);
    return ret;
}
