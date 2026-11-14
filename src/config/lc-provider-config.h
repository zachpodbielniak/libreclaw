/*
 * lc-provider-config.h - Boxed type for AI provider configuration
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#pragma once

#if !defined(LC_INSIDE) && !defined(LC_COMPILATION)
#error "Only <libreclaw.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

#define LC_TYPE_PROVIDER_CONFIG (lc_provider_config_get_type())

GType lc_provider_config_get_type(void) G_GNUC_CONST;

/**
 * lc_provider_config_new:
 * @name: user-defined alias (e.g. "opus", "gpt4", "local")
 * @provider_type: backend type ("claude-code", "claude-tmux",
 *   "opencode", "grok-build", "claude", "openai", "gemini", "grok",
 *   or "ollama").
 *   "claude-tmux" drives the claude CLI through an ephemeral tmux
 *   session in interactive mode, which (unlike "claude-code"'s
 *   --print mode) bills against normal subscription usage rather
 *   than the Agent SDK credit pool.  "grok-build" (also spelled
 *   "grok") drives xAI's `grok` CLI in headless mode.  Defaults to
 *   "claude-code" if %NULL.
 * @model: (nullable): model identifier (e.g. "claude-opus-4-6")
 * @api_key_env: (nullable): name of the environment variable that
 *   holds the API key (e.g. "ANTHROPIC_API_KEY"). When %NULL, the
 *   provider's built-in env-var lookup is used.
 * @base_url: (nullable): optional base URL override for the provider
 *   endpoint (useful for Ollama or API proxies).
 *
 * Creates a new AI provider configuration entry. All strings are
 * copied internally.
 *
 * Returns: (transfer full): a new #LcProviderConfig
 */
LcProviderConfig *
lc_provider_config_new(
    const gchar *name,
    const gchar *provider_type,
    const gchar *model,
    const gchar *api_key_env,
    const gchar *base_url
);

/**
 * lc_provider_config_copy:
 * @pc: an #LcProviderConfig
 *
 * Creates a deep copy of @pc.
 *
 * Returns: (transfer full): a copy of @pc
 */
LcProviderConfig *
lc_provider_config_copy(const LcProviderConfig *pc);

/**
 * lc_provider_config_free:
 * @pc: (nullable): an #LcProviderConfig, or %NULL
 *
 * Frees all memory associated with @pc.
 */
void
lc_provider_config_free(LcProviderConfig *pc);

/**
 * lc_provider_config_get_name:
 * @pc: an #LcProviderConfig
 *
 * Returns the user-defined alias for this provider.
 *
 * Returns: (transfer none): the name string
 */
const gchar *
lc_provider_config_get_name(const LcProviderConfig *pc);

/**
 * lc_provider_config_get_provider_type:
 * @pc: an #LcProviderConfig
 *
 * Returns the backend type string (e.g. "claude-code",
 * "claude-tmux", "opencode", "openai").
 *
 * Returns: (transfer none): the provider type string
 */
const gchar *
lc_provider_config_get_provider_type(const LcProviderConfig *pc);

/**
 * lc_provider_config_get_model:
 * @pc: an #LcProviderConfig
 *
 * Returns the model identifier, or %NULL if not specified.
 *
 * Returns: (transfer none) (nullable): the model string
 */
const gchar *
lc_provider_config_get_model(const LcProviderConfig *pc);

/**
 * lc_provider_config_get_api_key_env:
 * @pc: an #LcProviderConfig
 *
 * Returns the environment variable name that holds the API key,
 * or %NULL if the provider's default env-var lookup should be used.
 *
 * Returns: (transfer none) (nullable): the env var name
 */
const gchar *
lc_provider_config_get_api_key_env(const LcProviderConfig *pc);

/**
 * lc_provider_config_get_resolved_api_key:
 * @pc: an #LcProviderConfig
 *
 * If @pc has an api_key_env set, reads that environment variable and
 * returns its value. Otherwise returns %NULL. The returned string is
 * owned by the environment and must not be freed.
 *
 * Returns: (transfer none) (nullable): the API key from the env var
 */
const gchar *
lc_provider_config_get_resolved_api_key(const LcProviderConfig *pc);

/**
 * lc_provider_config_get_base_url:
 * @pc: an #LcProviderConfig
 *
 * Returns the optional base URL override, or %NULL to use the
 * provider's default endpoint.
 *
 * Returns: (transfer none) (nullable): the base URL string
 */
const gchar *
lc_provider_config_get_base_url(const LcProviderConfig *pc);

void
lc_provider_config_set_config_dir(LcProviderConfig *pc,
                                  const gchar      *config_dir);

const gchar *
lc_provider_config_get_config_dir(const LcProviderConfig *pc);

void
lc_provider_config_set_command(LcProviderConfig *pc,
                               const gchar      *command);

const gchar *
lc_provider_config_get_command(const LcProviderConfig *pc);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(LcProviderConfig, lc_provider_config_free)

G_END_DECLS
