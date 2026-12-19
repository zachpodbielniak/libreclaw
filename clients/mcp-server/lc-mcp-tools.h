/*
 * lc-mcp-tools.h - Tool registry for libreclaw-mcp-server
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * One static table is the single source of truth for three things that
 * must never disagree: which tools get registered, which the scope
 * flags permit, and what --list-tools prints.  Keeping them in separate
 * places is how a --dont-allow entry silently stops matching the tool
 * it was meant to block.
 *
 * Since: 0.25.0
 */

#pragma once

#include <glib.h>
#include <json-glib/json-glib.h>
#include <mcp.h>

#include "lc-client.h"

G_BEGIN_DECLS

/**
 * LcMcpCategory:
 *
 * Functional grouping, mirroring the REST surface the tool calls into.
 * Both --allow and --dont-allow accept a category name as a shorthand
 * for every tool in it.
 *
 * Since: 0.25.0
 */
typedef enum {
    LC_MCP_CAT_STATUS = 0,
    LC_MCP_CAT_CHANNELS,
    LC_MCP_CAT_SESSIONS,
    LC_MCP_CAT_MESSAGING,
    LC_MCP_CAT_CRON,
    LC_MCP_CAT_ALIASES,
    LC_MCP_CAT_SUBAGENT,
    LC_MCP_CAT_SKILLS,
    LC_MCP_CAT_COSTS,
    LC_MCP_CAT_METRICS,
    LC_MCP_CAT_BRIDGE,
    LC_MCP_CAT_INBOX,
    LC_MCP_CAT_AUDIT,
    LC_MCP_CAT_ADMIN,
    LC_MCP_CAT_ROOMS,
    LC_MCP_N_CATEGORIES
} LcMcpCategory;

/**
 * LcMcpToolDef:
 * @name: MCP tool name, also the --allow/--dont-allow token
 * @category: functional group
 * @description: shown to the model; keep it decision-useful
 * @read_only: does not mutate LibreClaw state
 * @destructive: may cause irreversible or costly side effects
 * @schema: (nullable): builds the JSON input schema, or %NULL for no args
 * @handler: the MCP tool handler, or %NULL when @deferred answers instead.
 *   It blocks on its REST call, so lc_mcp_tool_add() runs it on a worker
 *   thread (Since 0.43.1); it must not touch the #McpServer, which it
 *   is given as %NULL there
 * @deferred: (nullable): a handler that answers when its REST call ends
 *   rather than when it returns (mcp_server_add_deferred_tool()), so the
 *   call never waits on the main loop (Since 0.43.0)
 *
 * @read_only drives the default policy *and* is published to clients via
 * mcp_tool_set_read_only_hint(), so the classification the filter uses
 * is the same one the model sees.
 *
 * @destructive is separate on purpose: a tool can mutate state without
 * being destructive (creating an alias), and the distinction is what
 * makes --allow-all's risk legible.
 *
 * Since: 0.25.0
 */
typedef struct {
    const gchar        *name;
    LcMcpCategory       category;
    const gchar        *description;
    gboolean            read_only;
    gboolean            destructive;
    JsonNode         *(*schema) (void);
    McpToolHandler      handler;
    McpDeferredToolHandler deferred;
} LcMcpToolDef;

/**
 * lc_mcp_category_name:
 * @cat: a category
 *
 * Returns: (transfer none): the lowercase token used on the command line
 *
 * Since: 0.25.0
 */
const gchar *
lc_mcp_category_name (LcMcpCategory cat);

/**
 * lc_mcp_category_from_name:
 * @name: a candidate category token
 * @out_cat: (out): the resolved category
 *
 * Returns: %TRUE if @name names a category
 *
 * Since: 0.25.0
 */
gboolean
lc_mcp_category_from_name (const gchar *name, LcMcpCategory *out_cat);

/**
 * lc_mcp_tools:
 * @out_n: (out): number of entries
 *
 * Returns: (transfer none) (array length=out_n): the tool table
 *
 * Since: 0.25.0
 */
const LcMcpToolDef *
lc_mcp_tools (gsize *out_n);

/**
 * lc_mcp_tool_add:
 * @server: the server
 * @tool: the tool as advertised
 * @def: its table entry
 * @client: the server's client: handed to a @deferred handler as is;
 *   for a synchronous @handler only its URL, key and timeout are read
 *
 * Registers @def on @server, always deferred: a @deferred handler as
 * itself, a synchronous @handler run on a worker thread with a client
 * of its own, so no REST call ever waits on the server's main loop
 * (VENTURE #704).
 *
 * Since: 0.43.1
 */
void
lc_mcp_tool_add (McpServer          *server,
                 McpTool            *tool,
                 const LcMcpToolDef *def,
                 LcClient           *client);

G_END_DECLS
