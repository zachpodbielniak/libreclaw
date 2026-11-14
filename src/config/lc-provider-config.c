/*
 * lc-provider-config.c - Boxed type for AI provider configuration
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"

/**
 * _LcProviderConfig:
 *
 * A plain struct holding the configuration for one named AI provider.
 * Registered as a GBoxed type for GValue / GObject Introspection.
 */
struct _LcProviderConfig {
    gchar *name;           /* user alias, e.g. "opus"            */
    gchar *provider_type;  /* "claude-code", "claude", "openai"… */
    gchar *model;          /* model identifier (nullable)         */
    gchar *api_key_env;    /* env var name for API key (nullable) */
    gchar *base_url;       /* base URL override (nullable)        */
    gchar *config_dir;     /* account directory (nullable)        */
    gchar *command;        /* how an "acp" agent starts (nullable) */
};

G_DEFINE_BOXED_TYPE(LcProviderConfig, lc_provider_config,
                    lc_provider_config_copy,
                    lc_provider_config_free)

/*
 * lc_provider_config_new:
 */
LcProviderConfig *
lc_provider_config_new(
    const gchar *name,
    const gchar *provider_type,
    const gchar *model,
    const gchar *api_key_env,
    const gchar *base_url
){
    LcProviderConfig *pc;

    g_return_val_if_fail(name != NULL, NULL);

    pc = g_slice_new0(LcProviderConfig);
    pc->name          = g_strdup(name);
    pc->provider_type = g_strdup(provider_type != NULL
                                    ? provider_type : "claude-code");
    pc->model         = g_strdup(model);
    pc->api_key_env   = g_strdup(api_key_env);
    pc->base_url      = g_strdup(base_url);

    return pc;
}

/*
 * lc_provider_config_copy:
 */
LcProviderConfig *
lc_provider_config_copy(const LcProviderConfig *pc)
{
    g_return_val_if_fail(pc != NULL, NULL);

    {
        LcProviderConfig *copy = lc_provider_config_new(
            pc->name,
            pc->provider_type,
            pc->model,
            pc->api_key_env,
            pc->base_url
        );

        lc_provider_config_set_config_dir(copy, pc->config_dir);
        lc_provider_config_set_command(copy, pc->command);
        return copy;
    }
}

/**
 * lc_provider_config_set_config_dir:
 * @pc: an #LcProviderConfig
 * @config_dir: (nullable): the account directory for this provider's CLI
 *
 * Sets the directory the provider's CLI keeps its login in, so two
 * entries of one CLI type can be two accounts.  See
 * ai_cli_client_set_config_dir().
 *
 * Since: 0.27.0
 */
void
lc_provider_config_set_config_dir(LcProviderConfig *pc,
                                  const gchar      *config_dir)
{
    g_return_if_fail(pc != NULL);

    g_free(pc->config_dir);
    pc->config_dir = (config_dir != NULL && *config_dir != '\0')
        ? g_strdup(config_dir) : NULL;
}

/**
 * lc_provider_config_get_config_dir:
 * @pc: an #LcProviderConfig
 *
 * Returns: (nullable): the account directory, or %NULL for the CLI's
 *   default account
 *
 * Since: 0.27.0
 */
const gchar *
lc_provider_config_get_config_dir(const LcProviderConfig *pc)
{
    g_return_val_if_fail(pc != NULL, NULL);

    return pc->config_dir;
}

/**
 * lc_provider_config_set_command:
 * @pc: an #LcProviderConfig
 * @command: (nullable): the command line an "acp" provider is started
 *   from, split shell-style by ai-glib with no shell
 *
 * Since: 0.30.0
 */
void
lc_provider_config_set_command(LcProviderConfig *pc,
                               const gchar      *command)
{
    g_return_if_fail(pc != NULL);

    g_free(pc->command);
    pc->command = (command != NULL && *command != '\0')
        ? g_strdup(command) : NULL;
}

/**
 * lc_provider_config_get_command:
 * @pc: an #LcProviderConfig
 *
 * Returns: (nullable): the command line, or %NULL
 *
 * Since: 0.30.0
 */
const gchar *
lc_provider_config_get_command(const LcProviderConfig *pc)
{
    g_return_val_if_fail(pc != NULL, NULL);

    return pc->command;
}

/*
 * lc_provider_config_free:
 */
void
lc_provider_config_free(LcProviderConfig *pc)
{
    if (pc == NULL)
        return;

    g_free(pc->config_dir);
    g_free(pc->command);

    g_free(pc->name);
    g_free(pc->provider_type);
    g_free(pc->model);
    g_free(pc->api_key_env);
    g_free(pc->base_url);
    g_slice_free(LcProviderConfig, pc);
}

const gchar *
lc_provider_config_get_name(const LcProviderConfig *pc)
{
    g_return_val_if_fail(pc != NULL, NULL);
    return pc->name;
}

const gchar *
lc_provider_config_get_provider_type(const LcProviderConfig *pc)
{
    g_return_val_if_fail(pc != NULL, "claude-code");
    return pc->provider_type;
}

const gchar *
lc_provider_config_get_model(const LcProviderConfig *pc)
{
    g_return_val_if_fail(pc != NULL, NULL);
    return pc->model;
}

const gchar *
lc_provider_config_get_api_key_env(const LcProviderConfig *pc)
{
    g_return_val_if_fail(pc != NULL, NULL);
    return pc->api_key_env;
}

const gchar *
lc_provider_config_get_resolved_api_key(const LcProviderConfig *pc)
{
    g_return_val_if_fail(pc != NULL, NULL);

    if (pc->api_key_env == NULL)
        return NULL;

    return g_getenv(pc->api_key_env);
}

const gchar *
lc_provider_config_get_base_url(const LcProviderConfig *pc)
{
    g_return_val_if_fail(pc != NULL, NULL);
    return pc->base_url;
}
