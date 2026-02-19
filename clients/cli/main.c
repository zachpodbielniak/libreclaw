/*
 * main.c - LibreClaw CLI entry point
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"
#include <stdlib.h>

static gchar *config_path = NULL;
static gboolean show_version = FALSE;

static GOptionEntry entries[] = {
    {
        "config", 'c', 0, G_OPTION_ARG_FILENAME, &config_path,
        "Path to configuration YAML file", "FILE"
    },
    {
        "version", 'V', 0, G_OPTION_ARG_NONE, &show_version,
        "Show version information", NULL
    },
    { NULL }
};

int
main(
    int   argc,
    char *argv[]
){
    g_autoptr(GOptionContext) context = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(LcApp) app = NULL;
    gint ret;

    context = g_option_context_new("- LibreClaw AI agent gateway");
    g_option_context_add_main_entries(context, entries, NULL);
    g_option_context_set_description(context,
        "Examples:\n"
        "  libreclaw -c config.yaml           Start with config file\n"
        "  libreclaw -c config.yaml --version  Show version\n"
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
        g_print("libreclaw %d.%d.%d\n",
                LC_VERSION_MAJOR, LC_VERSION_MINOR, LC_VERSION_MICRO);
        return EXIT_SUCCESS;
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
            return EXIT_FAILURE;
        }
    }

    g_print("LibreClaw v%d.%d.%d starting...\n",
            LC_VERSION_MAJOR, LC_VERSION_MINOR, LC_VERSION_MICRO);
    g_print("Config: %s\n", config_path);

    app = lc_app_new(config_path);
    ret = lc_app_run(app);

    g_free(config_path);

    return ret;
}
