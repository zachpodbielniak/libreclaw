/*
 * lc-agent-context.h - Agent identity and system prompt builder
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

#define LC_TYPE_AGENT_CONTEXT (lc_agent_context_get_type())

G_DECLARE_FINAL_TYPE(LcAgentContext, lc_agent_context, LC, AGENT_CONTEXT, GObject)

/**
 * lc_agent_context_new:
 * @name: the agent's display name
 * @workspace: filesystem path to the agent's workspace directory
 *
 * Creates a new agent context with the given name and workspace.
 * Identity files must be loaded separately via
 * lc_agent_context_load_identity().
 *
 * Returns: (transfer full): a new #LcAgentContext
 */
LcAgentContext *
lc_agent_context_new(
    const gchar *name,
    const gchar *workspace
);

/**
 * lc_agent_context_load_identity:
 * @self: an #LcAgentContext
 * @files: (array zero-terminated=1): %NULL-terminated array of file
 *   paths to identity documents (e.g. SOUL.md, USER.md)
 * @error: (nullable): return location for a #GError, or %NULL
 *
 * Reads each file in @files and concatenates their contents to build
 * the agent's system prompt. Previously loaded identity data is
 * replaced.
 *
 * Returns: %TRUE on success, %FALSE if any file could not be read
 */
gboolean
lc_agent_context_load_identity(
    LcAgentContext     *self,
    const gchar *const *files,
    GError            **error
);

/**
 * lc_agent_context_get_system_prompt:
 * @self: an #LcAgentContext
 *
 * Returns the assembled system prompt built from the loaded identity
 * files. Returns %NULL if lc_agent_context_load_identity() has not
 * been called.
 *
 * Returns: (transfer none) (nullable): the system prompt string
 */
const gchar *
lc_agent_context_get_system_prompt(LcAgentContext *self);

/**
 * lc_agent_context_get_name:
 * @self: an #LcAgentContext
 *
 * Returns the agent's display name.
 *
 * Returns: (transfer none): the agent name
 */
const gchar *
lc_agent_context_get_name(LcAgentContext *self);

/**
 * lc_agent_context_get_workspace:
 * @self: an #LcAgentContext
 *
 * Returns the filesystem path to the agent's workspace directory.
 *
 * Returns: (transfer none): the workspace path
 */
const gchar *
lc_agent_context_get_workspace(LcAgentContext *self);

G_END_DECLS
