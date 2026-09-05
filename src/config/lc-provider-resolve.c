/*
 * lc-provider-resolve.c - ai.providers alias resolution
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"

const gchar *
lc_provider_type_normalize(
    const gchar *provider_type,
    const gchar *provider_name
){
    if (g_strcmp0(provider_type, "opencode") == 0)
        return "opencode";

    /*
     * Checked before the plain "grok" spelling below so that neither
     * can shadow the other: "grok-build" is the agentic `grok` CLI,
     * while ai-glib's AI_PROVIDER_GROK is the xAI HTTP API, which
     * libreclaw does not drive.  Same ordering rule ai-glib's own
     * ai_provider_type_from_string() follows.
     */
    if (g_strcmp0(provider_type, "grok-build") == 0 ||
        g_strcmp0(provider_type, "grok_build") == 0 ||
        g_strcmp0(provider_type, "grok") == 0)
        return "grok-build";

    /*
     * Antigravity and Cursor, before the claude fall-through below.
     *
     * Both are agentic CLIs ai-glib drives the same way it drives the
     * others, and both carry an alias that is what the binary is
     * actually called -- somebody who has `agy` or `cursor-agent` on
     * PATH will write that name before they write the product's.
     */
    if (g_strcmp0(provider_type, "antigravity") == 0 ||
        g_strcmp0(provider_type, "agy") == 0)
        return "antigravity";

    if (g_strcmp0(provider_type, "cursor") == 0 ||
        g_strcmp0(provider_type, "cursor-agent") == 0 ||
        g_strcmp0(provider_type, "cursor_agent") == 0)
        return "cursor";

    /*
     * Codex, before the claude fall-through.  ai-glib accepts both
     * spellings in ai_provider_type_from_string(); the underscore form
     * is here for the same reason every other backend has one -- a YAML
     * key somebody typed by hand.
     */
    if (g_strcmp0(provider_type, "codex-cli") == 0 ||
        g_strcmp0(provider_type, "codex_cli") == 0 ||
        g_strcmp0(provider_type, "codex") == 0)
        return "codex-cli";

    if (g_strcmp0(provider_type, "claude-tmux") == 0 ||
        g_strcmp0(provider_type, "claude_tmux") == 0 ||
        g_strcmp0(provider_type, "claude-code-tmux") == 0 ||
        g_strcmp0(provider_type, "claude_code_tmux") == 0)
        return "claude-tmux";

    if (provider_type == NULL ||
        g_strcmp0(provider_type, "claude-code") == 0 ||
        g_strcmp0(provider_type, "claude_code") == 0 ||
        g_strcmp0(provider_type, "claude") == 0)
        return "claude-code";

    g_warning("Provider '%s': unknown provider_type '%s', "
              "defaulting to claude-code. Valid: claude-code, "
              "claude-code-tmux, opencode, grok-build, antigravity, "
              "cursor, codex-cli.",
              provider_name != NULL ? provider_name : "(unnamed)",
              provider_type);
    return "claude-code";
}

/*
 * Find one entry of ai.providers by alias.
 */
static LcProviderConfig *
lookup_provider(LcConfig *config, const gchar *alias)
{
    GPtrArray *providers;
    guint      i;

    if (config == NULL || alias == NULL || alias[0] == '\0')
        return NULL;

    providers = lc_config_get_ai_providers(config);
    if (providers == NULL)
        return NULL;

    for (i = 0; i < providers->len; i++) {
        LcProviderConfig *pc = g_ptr_array_index(providers, i);

        if (g_strcmp0(lc_provider_config_get_name(pc), alias) == 0)
            return pc;
    }

    return NULL;
}

gboolean
lc_provider_resolve(
    LcConfig     *config,
    const gchar  *alias,
    gchar       **out_cli_type,
    gchar       **out_model
){
    LcProviderConfig *pc;
    const gchar      *def_name;

    g_return_val_if_fail(out_cli_type != NULL, FALSE);
    g_return_val_if_fail(out_model != NULL, FALSE);

    *out_cli_type = NULL;
    *out_model    = NULL;

    def_name = (config != NULL)
        ? lc_config_get_ai_default_provider_name(config)
        : NULL;

    /* No alias given: the default provider is the whole answer. */
    if (alias == NULL || alias[0] == '\0') {
        pc = lookup_provider(config, def_name);
        if (pc == NULL)
            return FALSE;

        *out_cli_type = g_strdup(
            lc_provider_type_normalize(
                lc_provider_config_get_provider_type(pc),
                lc_provider_config_get_name(pc)));
        *out_model = g_strdup(lc_provider_config_get_model(pc));
        return TRUE;
    }

    pc = lookup_provider(config, alias);
    if (pc != NULL) {
        *out_cli_type = g_strdup(
            lc_provider_type_normalize(
                lc_provider_config_get_provider_type(pc),
                lc_provider_config_get_name(pc)));
        *out_model = g_strdup(lc_provider_config_get_model(pc));
        return TRUE;
    }

    /*
     * Not an alias.  Treat it as a literal model id and run it on
     * whichever backend the agent normally uses, so that a caller who
     * knows the exact model string does not need a config entry, and a
     * typo is rejected by the CLI instead of quietly becoming the
     * default model.
     */
    pc = lookup_provider(config, def_name);
    *out_cli_type = g_strdup(
        pc != NULL
            ? lc_provider_type_normalize(
                  lc_provider_config_get_provider_type(pc),
                  lc_provider_config_get_name(pc))
            : "claude-code");
    *out_model = g_strdup(alias);
    return TRUE;
}
