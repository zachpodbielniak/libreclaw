/*
 * lc-provider-resolve.h - ai.providers alias resolution
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * Turning a provider alias into the (cli_type, model) pair needed to
 * build an AiCliClient used to live inside LcApp, which meant only the
 * daemon could do it.  Prompt subagent jobs run in a separate process
 * and need exactly the same answer, so it lives here instead.
 *
 * Since: 0.25.9
 */

#pragma once

#if !defined(LC_INSIDE) && !defined(LC_COMPILATION)
#error "Only <libreclaw.h> can be included directly."
#endif

#include <glib-object.h>

/* LcConfig and LcProviderConfig come from the umbrella header, which
 * includes this file after both.  config/lc-config.h is not standalone
 * -- it references LcRoutingMode, LcHooks and friends declared earlier
 * in libreclaw.h -- so including it here directly does not compile. */

G_BEGIN_DECLS

/**
 * lc_provider_type_normalize:
 * @provider_type: (nullable): the raw "provider" value from ai.providers
 * @provider_name: (nullable): the alias, used only in the warning
 *
 * Maps a configured provider type onto one of the CLI backends libreclaw
 * can drive.  Several spellings reach the same backend
 * (`claude-code-tmux`, `claude_code_tmux`, `claude-tmux`, `claude_tmux`;
 * `grok-build`, `grok_build`, `grok`; `acp`, `acp-agent`, `acp_agent`)
 * because the config key and the internal name diverged early and both
 * are documented.  %NULL (no type configured) is "claude-code".
 *
 * An unrecognised type is a configuration error (since 0.30.0): it warns
 * with the valid list (lc_provider_type_valid_list()) and returns %NULL,
 * and the caller refuses the entry.  It used to fall back to
 * "claude-code", which ran a typo'd provider on a backend nobody chose.
 *
 * Returns: (transfer none) (nullable): "claude-code", "claude-tmux",
 *   "opencode", "grok-build", "antigravity", "cursor", "codex-cli" or
 *   "acp"; %NULL for an unknown type
 *
 * Since: 0.25.9
 */
const gchar *
lc_provider_type_normalize(
    const gchar *provider_type,
    const gchar *provider_name
);

/**
 * lc_provider_type_valid_list:
 *
 * The provider types lc_provider_type_normalize() accepts, comma
 * separated, for an error message.
 *
 * Returns: (transfer none): the list
 *
 * Since: 0.30.0
 */
const gchar *
lc_provider_type_valid_list(void);

/**
 * lc_provider_resolve:
 * @config: (nullable): the loaded #LcConfig
 * @alias: (nullable): a name from ai.providers, a literal model id, or
 *   %NULL/empty to use ai.default
 * @out_cli_type: (out) (transfer full): the CLI backend to build
 * @out_model: (out) (transfer full) (nullable): the model string
 *
 * Resolves @alias the way a session does.
 *
 * A name present in ai.providers yields that entry's model and backend.
 * A name that is *absent* is passed through as a literal model id on the
 * default provider's backend -- deliberately, so an operator who knows
 * the exact model string is not forced to add a config entry, and so a
 * typo'd alias reaches the CLI and is rejected there rather than
 * silently running the default.  A job's cost lands either way, so a
 * loud failure beats a quiet substitution.
 *
 * Returns: %TRUE on success; %FALSE only when there is nothing to run
 *   at all (no alias, no ai.default, no providers)
 *
 * Since: 0.25.9
 */
gboolean
lc_provider_resolve(
    LcConfig     *config,
    const gchar  *alias,
    gchar       **out_cli_type,
    gchar       **out_model
);

G_END_DECLS
