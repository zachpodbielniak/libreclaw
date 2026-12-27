/*
 * main.c - LibreClaw CLI entry point
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"
#include "lc-hatch.h"
#include "lc-audit.h"
#include "lc-migrate.h"
#include "lc-usage.h"
#include "lc-skill-cli.h"
#include "lc-subagent-cli.h"
#include "lc-subagent-run.h"
#include "lc-matrix-verify.h"

/* The matrix-glib channel exists only in this executable (VENTURE #472). */
#ifdef LC_HAVE_MATRIX_GLIB
#include "matrix/lc-matrix-glib-channel.h"
#include "matrix/lc-matrix-crypto-state.h"
#endif

#include <json-glib/json-glib.h>
#include <libpq-fe.h>
#include <locale.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <yaml-glib.h>

/* ── CLI option variables ─────────────────────────────────── */

static gchar *config_path = NULL;
static gboolean show_version = FALSE;
static gboolean show_features = FALSE;
static gboolean opt_generate_config = FALSE;
static gboolean opt_generate_systemd = FALSE;
static gchar   *opt_generate_credential_yaml = NULL;
static gboolean opt_messages = FALSE;
static gboolean opt_sessions = FALSE;
static gchar   *opt_command = NULL;

static GOptionEntry entries[] = {
    {
        "config", 'c', 0, G_OPTION_ARG_FILENAME, &config_path,
        "Path to configuration YAML file", "FILE"
    },
    {
        "version", 'V', 0, G_OPTION_ARG_NONE, &show_version,
        "Show version information", NULL
    },
    {
        "features", 0, 0, G_OPTION_ARG_NONE, &show_features,
        "Print what this build knows that not every one does, a line each",
        NULL
    },
    {
        "generate-config", 0, 0, G_OPTION_ARG_NONE, &opt_generate_config,
        "Print a starter config YAML to stdout and exit", NULL
    },
    {
        "generate-systemd-service", 0, 0, G_OPTION_ARG_NONE, &opt_generate_systemd,
        "Print a systemd user service unit to stdout and exit", NULL
    },
    {
        "generate-credential-yaml", 0, 0, G_OPTION_ARG_STRING,
        &opt_generate_credential_yaml,
        "Print a starter credentials YAML template to stdout and exit. "
        "TYPE must be one of: matrix, imap, smtp, postgres", "TYPE"
    },
    {
        "messages", 0, 0, G_OPTION_ARG_NONE, &opt_messages,
        "List in-flight messages from the state file and exit", NULL
    },
    {
        "sessions", 0, 0, G_OPTION_ARG_NONE, &opt_sessions,
        "List active and archived sessions from the state file and exit", NULL
    },
    {
        "command", 0, 0, G_OPTION_ARG_STRING, &opt_command,
        "Run a named command from the config and exit", "NAME"
    },
    { NULL }
};

/* ── Default config (generated from data/default-config.yaml at build time) ── */
#include "lc-default-config.h"

/* ── Postgres credential helpers ─────────────────────────── */

static gchar *
escape_pg_value(const gchar *val)
{
    GString *out;

    if (val == NULL)
        return g_strdup("''");

    out = g_string_new("'");
    while (*val) {
        if (*val == '\'' || *val == '\\')
            g_string_append_c(out, '\\');
        g_string_append_c(out, *val);
        val++;
    }
    g_string_append_c(out, '\'');
    return g_string_free(out, FALSE);
}

static void
pg_connstr_field(GString *cs, const gchar *key, const gchar *val)
{
    if (val != NULL) {
        g_autofree gchar *ev = escape_pg_value(val);
        g_string_append_printf(cs, "%s=%s ", key, ev);
    }
}

static gchar *
read_pg_connstr_from_file(const gchar *path, GError **err)
{
    GString     *connstr;
    const gchar *fields[] = {
        "host", "port", "dbname", "user", "password", "sslmode"
    };

    if (path == NULL) {
        g_set_error_literal(err, LC_ERROR, LC_ERROR_CONFIG_IO,
                            "PostgreSQL credentials file path is NULL");
        return NULL;
    }

    if (g_str_has_suffix(path, ".yaml") || g_str_has_suffix(path, ".yml")) {
        g_autoptr(YamlParser)   parser   = NULL;
        g_autoptr(YamlDocument) document = NULL;
        YamlNode    *root_node;
        YamlMapping *mapping;
        guint        i;

        parser = yaml_parser_new();
        if (!yaml_parser_load_from_file(parser, path, err))
            return NULL;

        document = yaml_parser_dup_document(parser, 0);
        if (document == NULL) {
            g_set_error(err, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                        "PostgreSQL credentials YAML is empty");
            return NULL;
        }

        root_node = yaml_document_get_root(document);
        if (root_node == NULL ||
            yaml_node_get_node_type(root_node) != YAML_NODE_MAPPING)
        {
            g_set_error(err, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                        "PostgreSQL credentials must be a YAML mapping");
            return NULL;
        }

        mapping = yaml_node_get_mapping(root_node);
        connstr = g_string_new("");
        for (i = 0; i < G_N_ELEMENTS(fields); i++)
            pg_connstr_field(connstr, fields[i],
                yaml_mapping_get_string_member(mapping, fields[i]));

        return g_string_free(connstr, FALSE);
    }

    /* JSON branch */
    {
        g_autoptr(GFile)      file     = NULL;
        g_autofree gchar     *contents = NULL;
        g_autoptr(JsonParser) parser   = NULL;
        JsonNode   *root;
        JsonObject *obj;
        guint       i;

        file = g_file_new_for_path(path);
        if (!g_file_load_contents(file, NULL, &contents, NULL, NULL, err))
            return NULL;

        parser = json_parser_new();
        if (!json_parser_load_from_data(parser, contents, -1, err))
            return NULL;

        root = json_parser_get_root(parser);
        if (root == NULL || !JSON_NODE_HOLDS_OBJECT(root)) {
            g_set_error(err, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                        "PostgreSQL credentials is not a JSON object");
            return NULL;
        }

        obj = json_node_get_object(root);
        connstr = g_string_new("");
        for (i = 0; i < G_N_ELEMENTS(fields); i++) {
            if (json_object_has_member(obj, fields[i]))
                pg_connstr_field(connstr, fields[i],
                    json_object_get_string_member(obj, fields[i]));
        }

        return g_string_free(connstr, FALSE);
    }
}

/**
 * generate_systemd_service:
 *
 * Builds a systemd user service unit string with the ExecStart path
 * resolved from /proc/self/exe so the unit points to wherever the
 * binary actually lives.  Falls back to argv[0] if the readlink fails.
 *
 * Returns: (transfer full): a newly allocated string.  Free with g_free().
 */
static gchar *
generate_systemd_service(void)
{
    g_autofree gchar *exe_path = NULL;
    g_autofree gchar *cwd = NULL;
    const gchar *current_path = NULL;

    /* Resolve the absolute path of the running binary */
    exe_path = g_file_read_link("/proc/self/exe", NULL);
    if (exe_path == NULL)
        exe_path = g_strdup("libreclaw");

    /*
     * Capture the current working directory so the systemd unit
     * can set WorkingDirectory for the build step (ExecStartPre)
     * and the main process. This is the project root when running
     * from a build directory like ./build/debug/libreclaw.
     */
    cwd = g_get_current_dir();

    /*
     * Capture the current $PATH so the systemd unit can find
     * binaries like `claude` that live in non-standard locations
     * (distrobox exports, ~/.local/bin, homebrew, etc.).
     * Systemd user services get a minimal PATH by default.
     */
    current_path = g_getenv("PATH");
    if (current_path == NULL)
        current_path = "/usr/local/bin:/usr/bin:/bin";

    return g_strdup_printf(
        "# LibreClaw systemd user service\n"
        "#\n"
        "# Generated by: libreclaw --generate-systemd-service\n"
        "#\n"
        "# Install:\n"
        "#   mkdir -p ~/.config/systemd/user\n"
        "#   libreclaw --generate-systemd-service > ~/.config/systemd/user/libreclaw.service\n"
        "#   systemctl --user daemon-reload\n"
        "#   systemctl --user enable --now libreclaw\n"
        "#\n"
        "# Logs:\n"
        "#   journalctl --user -u libreclaw -f\n"
        "#\n"
        "# %%h expands to $HOME in systemd user units.\n"
        "# PATH is captured at generation time so child processes\n"
        "# (claude, ai-glib providers) can be found.\n"
        "# WorkingDirectory is the CWD at generation time (project root).\n"
        "# ExecStartPre recompiles if recompile_on_restart: true in config.\n"
        "# ExecStart sources ~/.bashrc to pick up environment variables\n"
        "# (API keys, secrets) before launching the daemon.\n"
        "#\n"
        "# TimeoutStartSec=infinity — the ExecStartPre step performs a\n"
        "# full 'make -j clean all' when recompile_on_restart is enabled,\n"
        "# which can take several minutes with a cold cache (all bundled\n"
        "# deps: ai-glib, yaml-glib, podomation). systemd's default 90s\n"
        "# timeout would SIGKILL the build partway through, leaving the\n"
        "# service in a broken 'failed' state. 'infinity' lets the build\n"
        "# complete; Type=simple means once the main process is up the\n"
        "# readiness clock stops regardless.\n"
        "\n"
        "[Unit]\n"
        "Description=LibreClaw AI Agent Gateway\n"
        "After=network-online.target\n"
        "Wants=network-online.target\n"
        "\n"
        "[Service]\n"
        "Type=simple\n"
        "WorkingDirectory=%s\n"
#ifdef NDEBUG
        "ExecStartPre=/bin/sh -c 'if yq -e \".recompile_on_restart == true\" %%h/.libreclaw/config.yaml 2>/dev/null; then make -j clean all; fi'\n"
#else
        /*
         * DEBUG=1 but NOT ASAN=1.
         *
         * This used to emit ASAN=1, which made every restart of a
         * debug-built daemon a sanitizer build: slower, several times the
         * memory, and -- once GIR became the default -- broken outright,
         * because g-ir-scanner runs a dump binary linked against the
         * instrumented library and it aborts.  A service unit that
         * rebuilds on restart has to produce the binary you actually
         * want to run; a sanitizer is something you opt into for a
         * session, not something a daemon carries permanently.
         */
        "ExecStartPre=/bin/sh -c 'if yq -e \".recompile_on_restart == true\" %%h/.libreclaw/config.yaml 2>/dev/null; then make -j DEBUG=1 clean all; fi'\n"
#endif
        "ExecStart=/usr/bin/bash -c 'source %%h/.bashrc && exec %s -c %%h/.libreclaw/config.yaml'\n"
        "Restart=on-failure\n"
        "RestartSec=10\n"
        "TimeoutStartSec=infinity\n"
        "Environment=PATH=%s\n"
        "Environment=LC_PLUGIN_PATH=%%h/.config/libreclaw/plugins\n"
        "\n"
        "[Install]\n"
        "WantedBy=default.target\n",
        cwd, exe_path, current_path);
}

#ifdef LC_HAVE_MATRIX_GLIB
/* ── matrix-forget (MATRIX_GLIB=1 only) ───────────────────── */

static gchar    *forget_path = NULL;
static gboolean  forget_yes = FALSE;
static gboolean  forget_license = FALSE;

static GOptionEntry forget_entries[] = {
    {
        "config", 'c', 0, G_OPTION_ARG_FILENAME, &forget_path,
        "The agent's configuration YAML file", "FILE"
    },
    {
        "yes", 0, 0, G_OPTION_ARG_NONE, &forget_yes,
        "Really delete it (otherwise only say what would go)", NULL
    },
    {
        "license", 0, 0, G_OPTION_ARG_NONE, &forget_license,
        "Print the license and exit", NULL
    },
    { NULL }
};

/* Where a removal stands while the loop runs. */
typedef struct {
    GMainLoop *loop;
    GError    *error;
    gboolean   removed;
} MatrixForget;

static void
on_matrix_state_removed(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    MatrixForget *forget = user_data;

    (void)source;
    forget->removed = lc_matrix_crypto_state_remove_finish(result,
                                                           &forget->error);
    g_main_loop_quit(forget->loop);
}

/*
 * matrix_forget_run:
 *
 * `libreclaw matrix-forget -c config.yaml --yes`: deletes the agent's
 * end-to-end encryption state, <state_dir>/agents/<agent>/matrix (its
 * SQLCipher store, sealed secrets and root key; the key is zeroed
 * first).  This is what deleting an agent must run: libreclaw has no
 * agent deletion of its own, and a host that embeds liblc (clawtilla)
 * cannot link the crypto state, so it runs this executable.  The agent
 * must be stopped.  Without --yes it only says what it would remove.
 *
 * The removal runs on a worker (lc_matrix_crypto_state_remove_async());
 * this thread only waits in its main loop.
 */
static gint
matrix_forget_run(
    gint    argc,
    gchar **argv
){
    g_autoptr(GOptionContext) context = NULL;
    g_autoptr(LcConfig) cfg = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *path = NULL;
    g_autofree gchar *state_dir = NULL;
    g_autofree gchar *agent_id = NULL;
    g_autofree gchar *target = NULL;
    MatrixForget forget = { NULL, NULL, FALSE };

    context = g_option_context_new("- delete an agent's Matrix encryption state");
    g_option_context_add_main_entries(context, forget_entries, NULL);
    g_option_context_set_description(context,
        "Deletes <state_dir>/agents/<agent>/matrix: the agent's Matrix\n"
        "device keys, room keys, store and secrets.  The agent becomes a new\n"
        "device the next time it starts, which people must verify again.\n"
        "Stop the agent first.\n"
        "\n"
        "Examples:\n"
        "  libreclaw matrix-forget -c ~/.libreclaw/config.yaml\n"
        "  libreclaw matrix-forget -c ~/.libreclaw/config.yaml --yes\n"
        "\n"
        "License: AGPL-3.0-or-later\n");
    if (!g_option_context_parse(context, &argc, &argv, &error)) {
        g_printerr("Error: %s\n", error->message);
        return EXIT_FAILURE;
    }
    if (forget_license) {
        g_print("AGPL-3.0-or-later\n");
        return EXIT_SUCCESS;
    }

    path = g_steal_pointer(&forget_path);
    if (path == NULL)
        path = g_build_filename(g_get_home_dir(), ".libreclaw", "config.yaml",
                                NULL);

    /* The configuration is read before any loop runs, as every other
     * one-shot command here does. */
    cfg = lc_config_new();
    if (!lc_config_load_from_path(cfg, path, &error)) {
        g_printerr("Error loading config %s: %s\n", path, error->message);
        return EXIT_FAILURE;
    }
    if (!lc_matrix_glib_crypto_state_location(cfg, path, &state_dir,
                                              &agent_id, &error)) {
        g_printerr("Error: %s\n", error->message);
        return EXIT_FAILURE;
    }

    target = g_build_filename(state_dir, "agents", agent_id, "matrix", NULL);
    if (!forget_yes) {
        g_print("Would delete %s (pass --yes to delete it)\n", target);
        return EXIT_FAILURE;
    }

    forget.loop = g_main_loop_new(NULL, FALSE);
    lc_matrix_crypto_state_remove_async(state_dir, agent_id, NULL,
                                        on_matrix_state_removed, &forget);
    g_main_loop_run(forget.loop);
    g_main_loop_unref(forget.loop);

    if (!forget.removed) {
        g_printerr("Error deleting %s: %s\n", target,
                   forget.error != NULL ? forget.error->message : "unknown");
        g_clear_error(&forget.error);
        return EXIT_FAILURE;
    }
    g_print("Deleted %s\n", target);
    return EXIT_SUCCESS;
}
#endif

/* ── Entry point ──────────────────────────────────────────── */

int
main(
    int   argc,
    char *argv[]
){
    g_autoptr(GOptionContext) context = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(LcApp) app = NULL;
    gint ret;

    /*
     * GOption converts argv from the locale encoding, and GLib reads
     * that encoding from the C runtime locale -- which stays "C", i.e.
     * ASCII, until somebody calls setlocale().  Nobody did, so any
     * argument containing an em dash, a curly quote, an accent or an
     * emoji was rejected outright with "Invalid byte sequence in
     * conversion input", no matter how correct $LANG was.
     *
     * LC_NUMERIC is deliberately pinned back to "C".  A locale that
     * writes decimals with a comma would otherwise reach every "%f" we
     * format, which is not a trade worth making to fix argv parsing.
     */
    setlocale(LC_ALL, "");
    setlocale(LC_NUMERIC, "C");

    /*
     * Subcommand dispatch -- check for a subcommand as the first
     * positional argument BEFORE GOptionContext parsing.  Each
     * subcommand maintains its own independent GOptionContext.
     */
    if (argc >= 2 && g_str_equal(argv[1], "hatch"))
        return lc_hatch_run(argc - 1, argv + 1);
    if (argc >= 2 && g_str_equal(argv[1], "audit"))
        return lc_audit_run(argc - 1, argv + 1);
    if (argc >= 2 && g_str_equal(argv[1], "migrate"))
        return lc_migrate_run(argc - 1, argv + 1);
    if (argc >= 2 && g_str_equal(argv[1], "subagent"))
        return lc_subagent_cli_run(argc - 1, argv + 1);

    /* Machine-invoked: the worker a prompt subagent job execs.  Kept
     * out of the `subagent` verb group because it is not an operator
     * command -- its stdout is a job's captured output. */
    if (argc >= 2 && g_str_equal(argv[1], "subagent-run"))
        return lc_subagent_run_run(argc - 1, argv + 1);

    if (argc >= 2 && g_str_equal(argv[1], "usage"))
        return lc_usage_run(argc - 1, argv + 1);

    if (argc >= 2 && g_str_equal(argv[1], "skill"))
        return lc_skill_cli_run(argc - 1, argv + 1);

#ifdef LC_HAVE_MATRIX_GLIB
    if (argc >= 2 && g_str_equal(argv[1], "matrix-forget"))
        return matrix_forget_run(argc - 1, argv + 1);
    if (argc >= 2 && g_str_equal(argv[1], "matrix-verify")) {
        /* The same channel LcApp would build, and nothing else. */
        lc_matrix_glib_register();
        return lc_matrix_verify_run(argc - 1, argv + 1);
    }
#endif

    context = g_option_context_new("- LibreClaw AI agent gateway");
    g_option_context_add_main_entries(context, entries, NULL);
    g_option_context_set_description(context,
        "Subcommands:\n"
        "  libreclaw hatch [-c config.yaml]    Scaffold a new agent workspace\n"
        "  libreclaw hatch --help              Show hatch-specific options\n"
        "  libreclaw audit [-c config.yaml]    Query the audit log\n"
        "  libreclaw audit --help              Show audit-specific options\n"
        "  libreclaw migrate --from sqlite --to postgres\n"
        "                                      Migrate data between backends\n"
        "  libreclaw migrate --help            Show migrate-specific options\n"
#ifdef LC_HAVE_MATRIX_GLIB
        "  libreclaw matrix-forget -c config.yaml --yes\n"
        "                                      Delete the agent's Matrix encryption state\n"
        "  libreclaw matrix-verify -c config.yaml [--user U [--device D]] [--bootstrap]\n"
        "                                      Verify the agent's Matrix device (emoji)\n"
#endif
        "\n"
        "Examples:\n"
        "  libreclaw -c config.yaml           Start with config file\n"
        "  libreclaw -c config.yaml --version  Show version\n"
        "  libreclaw --features                What this build knows\n"
        "\n"
        "  libreclaw --generate-config > ~/.libreclaw/config.yaml\n"
        "  libreclaw --generate-systemd-service > ~/.config/systemd/user/libreclaw.service\n"
        "  libreclaw --generate-credential-yaml matrix   > ~/.libreclaw/matrix-credentials.yaml\n"
        "  libreclaw --generate-credential-yaml imap     > ~/.libreclaw/imap-credentials.yaml\n"
        "  libreclaw --generate-credential-yaml smtp     > ~/.libreclaw/smtp-credentials.yaml\n"
        "  libreclaw --generate-credential-yaml postgres > ~/.libreclaw/postgres-credentials.yaml\n"
        "\n"
        "LibreClaw connects AI agent sessions to messaging channels\n"
        "(Matrix, local CLI) using claude -p via ai-glib.\n"
        "\n"
        "Configuration file search order:\n"
        "  1. Path given via -c / --config\n"
        "  2. ~/.libreclaw/config.yaml\n"
        "\n"
        "Plugin search order (first match wins):\n"
        "  1. $LC_PLUGIN_PATH  (colon-separated list of directories)\n"
        "  2. Directories listed in config YAML under plugins.dirs\n"
        "  3. $XDG_CONFIG_HOME/libreclaw/plugins/  (~/.config/...)\n"
#ifdef LC_PLUGIN_DIR
        "  4. " LC_PLUGIN_DIR "\n"
#endif
        "  5. <exe_dir>/plugins/  (relative to the libreclaw binary)\n"
        "\n"
        "Environment variables:\n"
        "  LC_PLUGIN_PATH    Colon-separated list of plugin directories\n"
        "                    to search before all other paths.\n"
        "\n"
        "License: AGPL-3.0-or-later\n"
    );

    if (!g_option_context_parse(context, &argc, &argv, &error)) {
        g_printerr("Error: %s\n", error->message);
        return EXIT_FAILURE;
    }

    if (show_version) {
        g_print("libreclaw %d.%d.%d (git: %s, built " __DATE__ " " __TIME__ ")\n",
                LC_VERSION_MAJOR, LC_VERSION_MINOR, LC_VERSION_MICRO, LC_GIT_SHA);
        return EXIT_SUCCESS;
    }

    /*
     * For a supervisor that may run this program and not read it: a file
     * nobody can read keeps its processes' /proc closed to the user's
     * others, and clawtilla otherwise looks for these in its bytes
     * (VENTURE #1064).  Configuration keys and commands, by name.
     */
    if (show_features) {
        g_print("ai.mcp_config\n");
#ifdef LC_HAVE_MATRIX_GLIB
        g_print("matrix-forget\n");
#endif
        return EXIT_SUCCESS;
    }

    if (opt_generate_config) {
        g_print("%s", default_config_yaml);
        return EXIT_SUCCESS;
    }

    if (opt_generate_systemd) {
        g_autofree gchar *unit = generate_systemd_service();
        g_print("%s", unit);
        return EXIT_SUCCESS;
    }

    if (opt_generate_credential_yaml != NULL) {
        if (g_str_equal(opt_generate_credential_yaml, "matrix")) {
            g_print(
                "# Matrix credentials file\n"
                "# Generated by: libreclaw --generate-credential-yaml matrix\n"
                "#\n"
                "# How to obtain an access token:\n"
                "#   Element Web: Settings -> Help & About -> Access Token\n"
                "#   Or via API:\n"
                "#     curl -XPOST 'https://HOMESERVER/_matrix/client/v3/login' \\\n"
                "#          -H 'Content-Type: application/json' \\\n"
                "#          -d '{\"type\":\"m.login.password\",\"user\":\"@bot:server\",\"password\":\"pass\"}'\n"
                "#\n"
                "# Reference this file from config.yaml:\n"
                "#   channels:\n"
                "#     - type: matrix\n"
                "#       credentials_file: ~/.libreclaw/matrix-credentials.yaml\n"
                "#\n"
                "access_token: syt_your_access_token_here\n"
            );
        } else if (g_str_equal(opt_generate_credential_yaml, "imap") ||
                   g_str_equal(opt_generate_credential_yaml, "smtp")) {
            const gchar *type = opt_generate_credential_yaml;
            g_print(
                "# %s credentials file\n"
                "# Generated by: libreclaw --generate-credential-yaml %s\n"
                "#\n"
                "# For Gmail, use an App Password (not your account password):\n"
                "#   Google Account -> Security -> 2-Step Verification -> App passwords\n"
                "#\n"
                "# Reference this file from config.yaml:\n"
                "#   channels:\n"
                "#     - type: email\n"
                "#       %s_credentials_file: ~/.libreclaw/%s-credentials.yaml\n"
                "#\n"
                "username: your_email@example.com\n"
                "password: your_app_password_here\n",
                type, type, type, type
            );
        } else if (g_str_equal(opt_generate_credential_yaml, "postgres")) {
            g_print(
                "# PostgreSQL credentials file\n"
                "# Generated by: libreclaw --generate-credential-yaml postgres\n"
                "#\n"
                "# Reference this file from config.yaml:\n"
                "#   database:\n"
                "#     provider: postgres\n"
                "#     credentials_file: ~/.libreclaw/credentials/postgres-credentials.yaml\n"
                "#\n"
                "host: localhost\n"
                "port: 5432\n"
                "dbname: libreclaw\n"
                "user: libreclaw\n"
                "password: your_password_here\n"
                "# sslmode: prefer\n"
            );
        } else if (g_str_equal(opt_generate_credential_yaml, "webhook")) {
            g_print(
                "# Webhook credentials file\n"
                "# Generated by: libreclaw --generate-credential-yaml webhook\n"
                "#\n"
                "# Tokens authenticate incoming HTTP POST webhook requests.\n"
                "# Auth via: Authorization: Bearer <token> header or ?token=<value> query param\n"
                "#\n"
                "# Reference this file from config.yaml:\n"
                "#   channels:\n"
                "#     webhook:\n"
                "#       credentials_file: ~/.libreclaw/webhook-credentials.yaml\n"
                "#\n"
                "tokens:\n"
                "  - name: \"my-service\"\n"
                "    value: \"CHANGE_ME_generate_a_random_token\"\n"
            );
        } else {
            g_printerr("Error: unknown credential type '%s'.\n"
                       "Must be one of: matrix, imap, smtp, postgres, webhook\n",
                       opt_generate_credential_yaml);
            g_free(opt_generate_credential_yaml);
            return EXIT_FAILURE;
        }
        g_free(opt_generate_credential_yaml);
        return EXIT_SUCCESS;
    }

    /* --messages and --sessions: load config to find persist_dir, then print */
    if (opt_messages || opt_sessions) {
        g_autoptr(LcConfig) cfg = NULL;
        const gchar        *persist_dir;

        /* Need config to find persist_dir */
        if (config_path == NULL) {
            g_autofree gchar *dp = g_build_filename(
                g_get_home_dir(), ".libreclaw", "config.yaml", NULL);
            if (g_file_test(dp, G_FILE_TEST_EXISTS))
                config_path = g_strdup(dp);
            else {
                g_printerr("Error: no config file specified.\n");
                return EXIT_FAILURE;
            }
        }

        cfg = lc_config_new();
        if (!lc_config_load_from_path(cfg, config_path, &error)) {
            g_printerr("Error loading config: %s\n", error->message);
            return EXIT_FAILURE;
        }

        persist_dir = lc_config_get_session_persist_dir(cfg);
        if (persist_dir == NULL) {
            g_printerr("Error: no session.persist_dir configured.\n");
            return EXIT_FAILURE;
        }

        /* Open database (provider-aware) */
        {
            GObject    *db_obj = NULL;
            LcDatabase *db = NULL;
            const gchar *provider;

            provider = lc_config_get_database_provider(cfg);
            if (g_strcmp0(provider, "postgres") == 0) {
                const gchar *creds_file;
                g_autofree gchar *connstr = NULL;
                GError *db_error = NULL;

                creds_file = lc_config_get_database_credentials_file(cfg);
                if (creds_file != NULL) {
                    connstr = read_pg_connstr_from_file(creds_file,
                                                        &db_error);
                }
                if (connstr != NULL) {
                    db_obj = G_OBJECT(lc_postgres_database_new());
                    if (lc_database_open(LC_DATABASE(db_obj),
                                         connstr, &db_error))
                    {
                        db = LC_DATABASE(db_obj);
                    } else {
                        g_printerr("Warning: could not connect to "
                                   "postgres: %s\n",
                                   db_error->message);
                        g_error_free(db_error);
                        g_object_unref(db_obj);
                        db_obj = NULL;
                    }
                } else if (db_error != NULL) {
                    g_printerr("Warning: could not read postgres "
                               "credentials: %s\n",
                               db_error->message);
                    g_error_free(db_error);
                }
            } else {
                /* SQLite (default) — try file, fall back to YAML */
                g_autofree gchar *db_path = NULL;
                GError *db_error = NULL;

                db_path = g_build_filename(persist_dir,
                                           "libreclaw.db", NULL);
                if (g_file_test(db_path, G_FILE_TEST_EXISTS)) {
                    db_obj = G_OBJECT(lc_sqlite_database_new());
                    if (lc_database_open(LC_DATABASE(db_obj),
                                         db_path, &db_error))
                    {
                        db = LC_DATABASE(db_obj);
                    } else {
                        g_printerr("Warning: could not open %s: %s "
                                   "(falling back to YAML)\n",
                                   db_path, db_error->message);
                        g_error_free(db_error);
                        g_object_unref(db_obj);
                        db_obj = NULL;
                    }
                }
            }

            if (opt_messages) {
                g_autoptr(LcMessageTracker) tracker = NULL;

                tracker = lc_message_tracker_new(persist_dir);
                if (db != NULL)
                    lc_message_tracker_set_database(tracker, db);
                if (!lc_message_tracker_load(tracker, &error)) {
                    g_printerr("Error loading messages: %s\n",
                               error->message);
                    if (db_obj != NULL)
                        g_object_unref(db_obj);
                    return EXIT_FAILURE;
                }

                {
                    g_autofree gchar *output = NULL;
                    output = lc_message_tracker_format(tracker);
                    g_print("%s", output);
                }
            }

            if (opt_sessions) {
                g_autoptr(LcSessionManager) mgr = NULL;

                mgr = lc_session_manager_new(10, 30, "sonnet", "", "");
                lc_session_manager_set_persist_dir(mgr, persist_dir);
                if (db != NULL)
                    lc_session_manager_set_database(mgr, db);
                if (!lc_session_manager_load_sessions(mgr, &error)) {
                    g_printerr("Error loading sessions: %s\n",
                               error->message);
                    if (db_obj != NULL)
                        g_object_unref(db_obj);
                    return EXIT_FAILURE;
                }

                {
                    g_autofree gchar *output = NULL;
                    output = lc_session_manager_format_sessions(mgr);
                    g_print("%s", output);
                }
            }

            if (db_obj != NULL)
                g_object_unref(db_obj);
        }

        g_free(config_path);
        return EXIT_SUCCESS;
    }

    /* --command: run a named command and exit */
    if (opt_command != NULL) {
        g_autoptr(LcConfig) cfg = NULL;
        GPtrArray          *commands;
        guint               ci;

        if (config_path == NULL) {
            g_autofree gchar *dp = g_build_filename(
                g_get_home_dir(), ".libreclaw", "config.yaml", NULL);
            if (g_file_test(dp, G_FILE_TEST_EXISTS))
                config_path = g_strdup(dp);
            else {
                g_printerr("Error: no config file specified.\n");
                return EXIT_FAILURE;
            }
        }

        cfg = lc_config_new();
        if (!lc_config_load_from_path(cfg, config_path, &error)) {
            g_printerr("Error loading config: %s\n", error->message);
            return EXIT_FAILURE;
        }

        commands = lc_config_get_commands(cfg);
        if (commands == NULL || commands->len == 0) {
            g_printerr("No commands configured.\n");
            return EXIT_FAILURE;
        }

        for (ci = 0; ci < commands->len; ci++) {
            LcCommand *cmd;

            cmd = (LcCommand *)g_ptr_array_index(commands, ci);
            if (g_strcmp0(lc_command_get_name(cmd), opt_command) == 0) {
                if (lc_command_get_payload_kind(cmd) ==
                    LC_CRON_PAYLOAD_SHELL_COMMAND)
                {
                    gchar *stdout_buf = NULL;
                    gchar *stderr_buf = NULL;
                    gint   exit_status = 0;
                    gchar *sh_argv[] = {
                        "/bin/sh", "-c",
                        (gchar *)lc_command_get_payload(cmd), NULL
                    };

                    if (!g_spawn_sync(NULL, sh_argv, NULL,
                                      G_SPAWN_DEFAULT,
                                      NULL, NULL,
                                      &stdout_buf, &stderr_buf,
                                      &exit_status, &error))
                    {
                        g_printerr("Error: %s\n", error->message);
                        return EXIT_FAILURE;
                    }

                    if (stdout_buf != NULL && stdout_buf[0] != '\0')
                        g_print("%s", stdout_buf);
                    g_free(stdout_buf);
                    g_free(stderr_buf);
                    g_free(config_path);
                    g_free(opt_command);

                    if (WIFEXITED(exit_status))
                        return WEXITSTATUS(exit_status);
                    return EXIT_FAILURE;
                } else {
                    g_printerr("AI prompt commands require the "
                               "full app. Run libreclaw normally "
                               "instead.\n");
                    g_free(config_path);
                    g_free(opt_command);
                    return EXIT_FAILURE;
                }
            }
        }

        g_printerr("Unknown command: %s\n", opt_command);
        g_free(config_path);
        g_free(opt_command);
        return EXIT_FAILURE;
    }

    if (config_path == NULL) {
        /* Try default locations */
        g_autofree gchar *default_path = NULL;

        default_path = g_build_filename(
            g_get_home_dir(), ".libreclaw", "config.yaml", NULL
        );

        if (g_file_test(default_path, G_FILE_TEST_EXISTS)) {
            config_path = g_strdup(default_path);
        } else {
            g_printerr("Error: no config file specified and %s not found.\n",
                        default_path);
            g_printerr("Use: libreclaw -c <config.yaml>\n");
            g_printerr("  or: libreclaw --generate-config > %s\n",
                        default_path);
            return EXIT_FAILURE;
        }
    }

    g_print("LibreClaw v%d.%d.%d (git: %s, built " __DATE__ " " __TIME__ ") starting...\n",
            LC_VERSION_MAJOR, LC_VERSION_MINOR, LC_VERSION_MICRO, LC_GIT_SHA);
    g_print("Config: %s\n", config_path);

#ifdef LC_HAVE_MATRIX_GLIB
    /*
     * The only place the matrix-glib channel is offered: LcApp asks for
     * "a Matrix channel" and, with encryption or backend: matrix-glib in
     * the configuration, gets this one.  liblc never installs it, so a
     * host that embeds libreclaw refuses such a configuration instead.
     */
    lc_matrix_glib_register();
#endif

    app = lc_app_new(config_path);
    ret = lc_app_run(app);

    g_free(config_path);

    return ret;
}
