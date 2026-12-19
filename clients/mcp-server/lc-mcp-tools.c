/*
 * lc-mcp-tools.c - Tool registry for libreclaw-mcp-server
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * Handlers follow the shape established in clients/client/main.c: the
 * LcClient arrives as @user_data, a tool failure is a McpToolResult with
 * is_error set (never a GError), and the payload is the stringified
 * JsonNode the REST call returned.
 */

#include "lc-mcp-tools.h"

#include <string.h>

/* ------------------------------------------------------------------ */
/* Shared helpers                                                      */
/* ------------------------------------------------------------------ */

static gchar *
node_to_str (JsonNode *node)
{
    g_autoptr(JsonGenerator) gen = json_generator_new ();

    json_generator_set_pretty (gen, TRUE);
    json_generator_set_root (gen, node);
    return json_generator_to_data (gen, NULL);
}

static const gchar *
arg_str (JsonObject *args, const gchar *key)
{
    if (args == NULL || !json_object_has_member (args, key))
        return NULL;
    return json_object_get_string_member_with_default (args, key, NULL);
}

static gint64
arg_int (JsonObject *args, const gchar *key, gint64 fallback)
{
    if (args == NULL || !json_object_has_member (args, key))
        return fallback;
    return json_object_get_int_member_with_default (args, key, fallback);
}

static gboolean
arg_bool (JsonObject *args, const gchar *key, gboolean fallback)
{
    if (args == NULL || !json_object_has_member (args, key))
        return fallback;
    return json_object_get_boolean_member_with_default (args, key, fallback);
}

/* Consumes @node and @error; either may be NULL. */
static McpToolResult *
json_result (JsonNode *node, GError *error)
{
    McpToolResult *result = mcp_tool_result_new (node == NULL);

    if (node != NULL) {
        g_autofree gchar *str = node_to_str (node);
        mcp_tool_result_add_text (result, str);
        json_node_unref (node);
    } else {
        mcp_tool_result_add_text (result,
                                   error ? error->message : "error");
    }
    g_clear_error (&error);

    return result;
}

static McpToolResult *
bool_result (gboolean ok, const gchar *ok_text, GError *error)
{
    McpToolResult *result = mcp_tool_result_new (!ok);

    mcp_tool_result_add_text (result,
                               ok ? ok_text
                                  : (error ? error->message : "error"));
    g_clear_error (&error);

    return result;
}

static McpToolResult *
missing_arg (const gchar *name)
{
    McpToolResult    *result = mcp_tool_result_new (TRUE);
    g_autofree gchar *msg    = g_strdup_printf ("%s is required", name);

    mcp_tool_result_add_text (result, msg);
    return result;
}

/* ------------------------------------------------------------------ */
/* Schema builders                                                     */
/* ------------------------------------------------------------------ */

/*
 * A typed schema builder.  The variadic helper in clients/client/main.c
 * hard-codes "string" for every property, which cannot express the
 * integer and boolean arguments several of these tools take.
 */
typedef struct {
    const gchar *name;
    const gchar *type;        /* "string" | "integer" | "boolean" | "object"
                               * | "array" (of strings) */
    const gchar *description;
    gboolean     required;
} SchemaProp;

static JsonNode *
build_schema (const SchemaProp *props, gsize n)
{
    g_autoptr(JsonBuilder) b = json_builder_new ();
    gsize i;

    json_builder_begin_object (b);

    json_builder_set_member_name (b, "type");
    json_builder_add_string_value (b, "object");

    json_builder_set_member_name (b, "properties");
    json_builder_begin_object (b);
    for (i = 0; i < n; i++) {
        json_builder_set_member_name (b, props[i].name);
        json_builder_begin_object (b);
        json_builder_set_member_name (b, "type");
        json_builder_add_string_value (b, props[i].type);
        json_builder_set_member_name (b, "description");
        json_builder_add_string_value (b, props[i].description);
        /* Every array argument here is a list of strings. */
        if (g_str_equal (props[i].type, "array")) {
            json_builder_set_member_name (b, "items");
            json_builder_begin_object (b);
            json_builder_set_member_name (b, "type");
            json_builder_add_string_value (b, "string");
            json_builder_end_object (b);
        }
        json_builder_end_object (b);
    }
    json_builder_end_object (b);

    json_builder_set_member_name (b, "required");
    json_builder_begin_array (b);
    for (i = 0; i < n; i++) {
        if (props[i].required)
            json_builder_add_string_value (b, props[i].name);
    }
    json_builder_end_array (b);

    json_builder_end_object (b);

    return json_builder_get_root (b);
}

static JsonNode *
schema_empty (void)
{
    return build_schema (NULL, 0);
}

#define SCHEMA_FN(fn_name, ...)                                         \
    static JsonNode *                                                   \
    fn_name (void)                                                      \
    {                                                                   \
        static const SchemaProp props[] = { __VA_ARGS__ };              \
        return build_schema (props, G_N_ELEMENTS (props));              \
    }

SCHEMA_FN (schema_subagent_prompt,
    { "prompt",  "string", "What the background agent should do. Plain "
                           "text -- it is quoted for you, so quotes, "
                           "backticks and $(...) are safe",           TRUE  },
    { "model",   "string", "Model alias from ai.providers (e.g. 'opus'). "
                           "Resolves to that entry's model AND backend, "
                           "so an alias naming an opencode or tmux "
                           "provider runs there. A name that is not an "
                           "alias is used as a literal model id",      FALSE },
    { "label",   "string", "Short description recorded on the job",    FALSE },
    { "channel", "string", "Channel to deliver the result to",         FALSE },
    { "room",    "string", "Room to deliver the result to",            FALSE },
    { "thread",  "string", "Thread to deliver the result to",          FALSE },
    { "ephemeral", "boolean",
                           "Run in a throwaway temp directory with none "
                           "of the workspace bootstrap (identity files, "
                           ".mcp.json, skills). Default false: normally "
                           "the job runs in agent.workspace like any "
                           "other agent",                                FALSE })

SCHEMA_FN (schema_audit,
    { "action",  "string",  "Filter by action name",                   FALSE },
    { "channel", "string",  "Filter by channel",                       FALSE },
    { "sender",  "string",  "Filter by sender",                        FALSE },
    { "since",   "integer", "Unix timestamp in seconds; omit for all", FALSE },
    { "limit",   "integer", "Maximum rows (default 200, max 1000)",    FALSE })

SCHEMA_FN (schema_skill_run,
    { "name",    "string", "Skill name as declared in its frontmatter", TRUE  },
    { "channel", "string", "Channel to route a shell skill's result to", FALSE },
    { "room",    "string", "Room to route a shell skill's result to",    FALSE })

SCHEMA_FN (schema_inbox_list,
    { "state",       "string",  "Filter: new, ack, done, dismissed",       FALSE },
    { "kind",        "string",  "Filter: note, issue, question, artifact, "
                                "decision-needed",                          FALSE },
    { "session_key", "string",  "Filter to one session's items",           FALSE },
    { "since",       "integer", "Unix timestamp in seconds",               FALSE },
    { "limit",       "integer", "Maximum rows (default 200, max 1000)",    FALSE })

SCHEMA_FN (schema_inbox_get,
    { "id", "integer", "Inbox item id", TRUE })

SCHEMA_FN (schema_inbox_create,
    { "title",    "string",  "One-line summary; this is what the operator "
                             "sees first",                                  TRUE  },
    { "kind",     "string",  "note, issue, question, artifact or "
                             "decision-needed (default note)",              FALSE },
    { "body",     "string",  "The detail",                                  FALSE },
    { "priority", "string",  "low, normal, high or urgent (default normal)", FALSE },
    { "due_at",   "integer", "Unix timestamp in seconds, or omit",          FALSE },
    { "links",    "string",  "Related references, free text",               FALSE })

SCHEMA_FN (schema_inbox_update,
    { "id",     "integer", "Inbox item id",                          TRUE  },
    { "state",  "string",  "new, ack, done or dismissed",            FALSE },
    { "answer", "string",  "Answer text, for a question-kind item",  FALSE })

SCHEMA_FN (schema_session_key,
    { "key", "string", "Session key (e.g. 'matrix:!room:server.com:@user')", TRUE })

SCHEMA_FN (schema_alias_name,
    { "name", "string", "Alias name", TRUE })

SCHEMA_FN (schema_cron_name,
    { "name", "string", "Cron job name", TRUE })

SCHEMA_FN (schema_send,
    { "alias",   "string", "Named channel alias (use instead of channel+room)", FALSE },
    { "channel", "string", "Channel ID (e.g. 'matrix')",                        FALSE },
    { "room",    "string", "Room ID (e.g. '!roomid:server.com')",               FALSE },
    { "message", "string", "Message text to send",                              TRUE  },
    { "send_at", "string", "Optional ISO 8601 timestamp to schedule delivery",  FALSE })

SCHEMA_FN (schema_broadcast,
    { "message", "string", "Message text to broadcast",                    TRUE },
    { "aliases", "string", "Comma-separated alias names to broadcast to",  TRUE })

SCHEMA_FN (schema_inject,
    { "alias",       "string", "Named channel alias",                              FALSE },
    { "channel",     "string", "Channel ID",                                       FALSE },
    { "room",        "string", "Room ID",                                          FALSE },
    { "message",     "string", "Prompt to inject into the AI session",             TRUE  },
    { "sender",      "string", "Sender identity to attribute the message to",      FALSE },
    { "reply_alias", "string", "Route the reply here and return immediately",      FALSE })

SCHEMA_FN (schema_typing,
    { "alias",  "string",  "Channel alias",                        TRUE  },
    { "typing", "boolean", "TRUE to start typing, FALSE to stop",  FALSE })

SCHEMA_FN (schema_alias_write,
    { "name",    "string", "Alias name",  TRUE  },
    { "channel", "string", "Channel ID",  TRUE  },
    { "room",    "string", "Room ID",     FALSE })

SCHEMA_FN (schema_subagent_id,
    { "id", "string", "Job id returned by subagent_dispatch", TRUE })

SCHEMA_FN (schema_subagent_dispatch,
    { "command",     "string", "Shell command to run on the LibreClaw host",  TRUE  },
    { "label",       "string", "Short human-readable description of the job", FALSE },
    { "channel",     "string", "Channel to deliver the result to",            FALSE },
    { "room",        "string", "Room to deliver the result to",               FALSE },
    { "thread",      "string", "Thread to deliver the result to",             FALSE },
    { "session_key", "string", "Session key requesting the job",              FALSE })

SCHEMA_FN (schema_skill_name,
    { "name", "string", "Skill name as declared in its frontmatter", TRUE })

SCHEMA_FN (schema_costs,
    { "group_by", "string",  "One of: model, provider, room, day (default model)", FALSE },
    { "since",    "integer", "Unix timestamp in seconds; omit for all time",       FALSE })

SCHEMA_FN (schema_create_room,
    { "invitees",     "array",   "Matrix user ids to invite, e.g. "
                                 "'@alice:example.org'. 1 to 20, no repeats", TRUE  },
    { "name",         "string",  "Room name (optional)",                       FALSE },
    { "topic",        "string",  "Room topic (optional)",                      FALSE },
    { "encrypted",    "boolean", "End-to-end encrypted. Default true; pass "
                                 "false only when the room must be readable "
                                 "by clients without encryption",             FALSE },
    { "is_direct",    "boolean", "A direct chat (DM) rather than a group "
                                 "room. Default false",                       FALSE },
    { "parent_space", "string",  "Room id of a space this account has "
                                 "joined, to list the new room in",           FALSE },
    { "channel",      "string",  "Channel id (default 'matrix')",              FALSE })

SCHEMA_FN (schema_bridge_call,
    { "name",      "string", "Qualified tool name from bridge_list_tools", TRUE  },
    { "arguments", "object", "Arguments object to pass to the tool",       FALSE })

/* ------------------------------------------------------------------ */
/* Handlers                                                            */
/* ------------------------------------------------------------------ */

#define SIMPLE_GET(fn_name, call)                                       \
    static McpToolResult *                                              \
    fn_name (McpServer *server, const gchar *name,                      \
             JsonObject *args, gpointer user_data)                      \
    {                                                                   \
        LcClient *client = LC_CLIENT (user_data);                       \
        GError   *error  = NULL;                                        \
                                                                        \
        (void)server; (void)name; (void)args;                           \
                                                                        \
        return json_result (call (client, &error), error);              \
    }

SIMPLE_GET (tool_health,            lc_client_health)
SIMPLE_GET (tool_ready,             lc_client_ready)
SIMPLE_GET (tool_get_status,        lc_client_get_status)
SIMPLE_GET (tool_get_stats,         lc_client_get_stats)
SIMPLE_GET (tool_list_channels,     lc_client_list_channels)
SIMPLE_GET (tool_list_sessions,     lc_client_list_sessions)
SIMPLE_GET (tool_list_messages,     lc_client_list_messages)
SIMPLE_GET (tool_list_cron_jobs,    lc_client_list_cron_jobs)
SIMPLE_GET (tool_list_aliases,      lc_client_list_aliases)
SIMPLE_GET (tool_list_skills,       lc_client_list_skills)
SIMPLE_GET (tool_subagent_list,     lc_client_list_subagent_jobs)
SIMPLE_GET (tool_subagent_reap,     lc_client_reap_subagent_jobs)
SIMPLE_GET (tool_bridge_list_tools, lc_client_list_bridge_tools)

static McpToolResult *
tool_get_metrics (McpServer *server, const gchar *name,
                  JsonObject *args, gpointer user_data)
{
    LcClient         *client = LC_CLIENT (user_data);
    GError           *error  = NULL;
    g_autofree gchar *text   = NULL;
    McpToolResult    *result;

    (void)server; (void)name; (void)args;

    /* Prometheus text, not JSON — pass it through verbatim. */
    text   = lc_client_get_metrics (client, &error);
    result = mcp_tool_result_new (text == NULL);
    mcp_tool_result_add_text (result,
                               text ? text
                                    : (error ? error->message : "error"));
    g_clear_error (&error);

    return result;
}

static McpToolResult *
tool_get_session (McpServer *server, const gchar *name,
                  JsonObject *args, gpointer user_data)
{
    LcClient    *client = LC_CLIENT (user_data);
    GError      *error  = NULL;
    const gchar *key    = arg_str (args, "key");

    (void)server; (void)name;

    if (key == NULL) return missing_arg ("key");
        JsonNode *node = lc_client_get_session (client, key, &error);

    return json_result (node, error);
}

static McpToolResult *
tool_get_alias (McpServer *server, const gchar *name,
                JsonObject *args, gpointer user_data)
{
    LcClient    *client = LC_CLIENT (user_data);
    GError      *error  = NULL;
    const gchar *alias  = arg_str (args, "name");

    (void)server; (void)name;

    if (alias == NULL) return missing_arg ("name");
        JsonNode *node = lc_client_get_alias (client, alias, &error);

    return json_result (node, error);
}

static McpToolResult *
tool_archive_session (McpServer *server, const gchar *name,
                      JsonObject *args, gpointer user_data)
{
    LcClient    *client = LC_CLIENT (user_data);
    GError      *error  = NULL;
    const gchar *key    = arg_str (args, "key");

    (void)server; (void)name;

    if (key == NULL) return missing_arg ("key");
        gboolean ok = lc_client_delete_session_history (client, key, &error);

    return bool_result (ok, "archived", error);
}

static McpToolResult *
tool_send_message (McpServer *server, const gchar *name,
                   JsonObject *args, gpointer user_data)
{
    LcClient    *client  = LC_CLIENT (user_data);
    GError      *error   = NULL;
    const gchar *message = arg_str (args, "message");

    (void)server; (void)name;

    if (message == NULL) return missing_arg ("message");

    gboolean ok = lc_client_send (client,
                                         arg_str (args, "alias"),
                                         arg_str (args, "channel"),
                                         arg_str (args, "room"),
                                         message,
                                         arg_str (args, "send_at"),
                                         &error);

    return bool_result (ok, "sent", error);
}

static McpToolResult *
tool_broadcast (McpServer *server, const gchar *name,
                JsonObject *args, gpointer user_data)
{
    LcClient          *client  = LC_CLIENT (user_data);
    GError            *error   = NULL;
    const gchar       *message = arg_str (args, "message");
    const gchar       *aliases = arg_str (args, "aliases");
    g_auto(GStrv)      list    = NULL;

    (void)server; (void)name;

    if (message == NULL) return missing_arg ("message");
    if (aliases == NULL) return missing_arg ("aliases");

    list = g_strsplit (aliases, ",", -1);
        JsonNode *node = lc_client_broadcast (client, message,
                                              (const gchar *const *)list,
                                              &error);

    return json_result (node, error);
}

static McpToolResult *
tool_inject (McpServer *server, const gchar *name,
             JsonObject *args, gpointer user_data)
{
    LcClient    *client  = LC_CLIENT (user_data);
    GError      *error   = NULL;
    const gchar *message = arg_str (args, "message");

    (void)server; (void)name;

    if (message == NULL) return missing_arg ("message");

    JsonNode *node = lc_client_inject (client,
                                           arg_str (args, "alias"),
                                           arg_str (args, "channel"),
                                           arg_str (args, "room"),
                                           message,
                                           arg_str (args, "sender"),
                                           arg_str (args, "reply_alias"),
                                           &error);

    return json_result (node, error);
}

static McpToolResult *
tool_set_typing (McpServer *server, const gchar *name,
                 JsonObject *args, gpointer user_data)
{
    LcClient    *client = LC_CLIENT (user_data);
    GError      *error  = NULL;
    const gchar *alias  = arg_str (args, "alias");

    (void)server; (void)name;

    if (alias == NULL) return missing_arg ("alias");

    gboolean ok = lc_client_set_typing (client, alias,
                                               arg_bool (args, "typing", TRUE),
                                               &error);

    return bool_result (ok, "ok", error);
}

static McpToolResult *
tool_run_cron_job (McpServer *server, const gchar *name,
                   JsonObject *args, gpointer user_data)
{
    LcClient    *client = LC_CLIENT (user_data);
    GError      *error  = NULL;
    const gchar *job    = arg_str (args, "name");

    (void)server; (void)name;

    if (job == NULL) return missing_arg ("name");
        gboolean ok = lc_client_run_cron_job (client, job, &error);

    return bool_result (ok, "triggered", error);
}

static McpToolResult *
tool_create_alias (McpServer *server, const gchar *name,
                   JsonObject *args, gpointer user_data)
{
    LcClient    *client  = LC_CLIENT (user_data);
    GError      *error   = NULL;
    const gchar *alias   = arg_str (args, "name");
    const gchar *channel = arg_str (args, "channel");

    (void)server; (void)name;

    if (alias == NULL)   return missing_arg ("name");
    if (channel == NULL) return missing_arg ("channel");

    gboolean ok = lc_client_create_alias (client, alias, channel,
                                                 arg_str (args, "room"),
                                                 &error);

    return bool_result (ok, "created", error);
}

static McpToolResult *
tool_update_alias (McpServer *server, const gchar *name,
                   JsonObject *args, gpointer user_data)
{
    LcClient    *client  = LC_CLIENT (user_data);
    GError      *error   = NULL;
    const gchar *alias   = arg_str (args, "name");
    const gchar *channel = arg_str (args, "channel");

    (void)server; (void)name;

    if (alias == NULL)   return missing_arg ("name");
    if (channel == NULL) return missing_arg ("channel");

    gboolean ok = lc_client_update_alias (client, alias, channel,
                                                 arg_str (args, "room"),
                                                 &error);

    return bool_result (ok, "updated", error);
}

static McpToolResult *
tool_delete_alias (McpServer *server, const gchar *name,
                   JsonObject *args, gpointer user_data)
{
    LcClient    *client = LC_CLIENT (user_data);
    GError      *error  = NULL;
    const gchar *alias  = arg_str (args, "name");

    (void)server; (void)name;

    if (alias == NULL) return missing_arg ("name");
        gboolean ok = lc_client_delete_alias (client, alias, &error);

    return bool_result (ok, "deleted", error);
}

static McpToolResult *
tool_subagent_status (McpServer *server, const gchar *name,
                      JsonObject *args, gpointer user_data)
{
    LcClient    *client = LC_CLIENT (user_data);
    GError      *error  = NULL;
    const gchar *id     = arg_str (args, "id");

    (void)server; (void)name;

    if (id == NULL) return missing_arg ("id");
        JsonNode *node = lc_client_get_subagent_job (client, id, &error);

    return json_result (node, error);
}

static McpToolResult *
tool_subagent_dispatch (McpServer *server, const gchar *name,
                        JsonObject *args, gpointer user_data)
{
    LcClient    *client  = LC_CLIENT (user_data);
    GError      *error   = NULL;
    const gchar *command = arg_str (args, "command");

    (void)server; (void)name;

    if (command == NULL) return missing_arg ("command");

    JsonNode *node = lc_client_dispatch_subagent (client, command,
                                                      arg_str (args, "label"),
                                                      arg_str (args, "channel"),
                                                      arg_str (args, "room"),
                                                      arg_str (args, "thread"),
                                                      arg_str (args, "session_key"),
                                                      &error);

    return json_result (node, error);
}

static McpToolResult *
tool_skill_runs (McpServer *server, const gchar *name,
                 JsonObject *args, gpointer user_data)
{
    LcClient    *client = LC_CLIENT (user_data);
    GError      *error  = NULL;
    const gchar *skill  = arg_str (args, "name");

    (void)server; (void)name;

    if (skill == NULL) return missing_arg ("name");
        JsonNode *node = lc_client_get_skill_runs (client, skill, &error);

    return json_result (node, error);
}

static McpToolResult *
tool_get_costs (McpServer *server, const gchar *name,
                JsonObject *args, gpointer user_data)
{
    LcClient *client = LC_CLIENT (user_data);
    GError   *error  = NULL;

    (void)server; (void)name;

    JsonNode *node = lc_client_get_costs (client,
                                              arg_str (args, "group_by"),
                                              arg_int (args, "since", 0),
                                              &error);

    return json_result (node, error);
}

static McpToolResult *
tool_subagent_prompt (McpServer *server, const gchar *name,
                      JsonObject *args, gpointer user_data)
{
    LcClient    *client = LC_CLIENT (user_data);
    GError      *error  = NULL;
    const gchar *prompt = arg_str (args, "prompt");

    (void)server; (void)name;

    if (prompt == NULL)
        return missing_arg ("prompt");

    JsonNode *node = lc_client_dispatch_subagent_prompt (
                            client, prompt,
                            arg_str (args, "model"),
                            arg_str (args, "label"),
                            arg_str (args, "channel"),
                            arg_str (args, "room"),
                            arg_str (args, "thread"),
                            NULL,
                            arg_bool (args, "ephemeral", FALSE),
                            &error);

    return json_result (node, error);
}

static McpToolResult *
tool_whoami (McpServer *server, const gchar *name,
             JsonObject *args, gpointer user_data)
{
    LcClient *client = LC_CLIENT (user_data);
    GError   *error  = NULL;

    (void)server; (void)name; (void)args;

    JsonNode *node = lc_client_whoami (client, &error);

    return json_result (node, error);
}

static McpToolResult *
tool_query_audit (McpServer *server, const gchar *name,
                  JsonObject *args, gpointer user_data)
{
    LcClient *client = LC_CLIENT (user_data);
    GError   *error  = NULL;

    (void)server; (void)name;

    JsonNode *node = lc_client_query_audit (client,
                                                arg_str (args, "action"),
                                                arg_str (args, "channel"),
                                                arg_str (args, "sender"),
                                                arg_int (args, "since", 0),
                                                (gint)arg_int (args, "limit", 0),
                                                &error);

    return json_result (node, error);
}

static McpToolResult *
tool_run_skill (McpServer *server, const gchar *name,
                JsonObject *args, gpointer user_data)
{
    LcClient    *client = LC_CLIENT (user_data);
    GError      *error  = NULL;
    const gchar *sname  = arg_str (args, "name");

    (void)server; (void)name;

    if (sname == NULL)
        return missing_arg ("name");

    JsonNode *node = lc_client_run_skill (client, sname,
                                              arg_str (args, "channel"),
                                              arg_str (args, "room"),
                                              &error);

    return json_result (node, error);
}

static McpToolResult *
tool_inbox_list (McpServer *server, const gchar *name,
                 JsonObject *args, gpointer user_data)
{
    LcClient *client = LC_CLIENT (user_data);
    GError   *error  = NULL;

    (void)server; (void)name;

    JsonNode *node = lc_client_list_inbox (client,
                                               arg_str (args, "state"),
                                               arg_str (args, "kind"),
                                               arg_str (args, "session_key"),
                                               arg_int (args, "since", 0),
                                               (gint)arg_int (args, "limit", 0),
                                               &error);

    return json_result (node, error);
}

static McpToolResult *
tool_inbox_get (McpServer *server, const gchar *name,
                JsonObject *args, gpointer user_data)
{
    LcClient *client = LC_CLIENT (user_data);
    GError   *error  = NULL;
    gint64    id     = arg_int (args, "id", 0);

    (void)server; (void)name;

    if (id <= 0)
        return missing_arg ("id");

    JsonNode *node = lc_client_get_inbox_item (client, id, &error);

    return json_result (node, error);
}

static McpToolResult *
tool_inbox_create (McpServer *server, const gchar *name,
                   JsonObject *args, gpointer user_data)
{
    LcClient    *client = LC_CLIENT (user_data);
    GError      *error  = NULL;
    const gchar *title  = arg_str (args, "title");

    (void)server; (void)name;

    if (title == NULL)
        return missing_arg ("title");

    JsonNode *node = lc_client_create_inbox_item (
                            client,
                            arg_str (args, "kind"),
                            title,
                            arg_str (args, "body"),
                            arg_str (args, "priority"),
                            arg_int (args, "due_at", 0),
                            arg_str (args, "links"),
                            &error);

    return json_result (node, error);
}

static McpToolResult *
tool_inbox_update (McpServer *server, const gchar *name,
                   JsonObject *args, gpointer user_data)
{
    LcClient    *client = LC_CLIENT (user_data);
    GError      *error  = NULL;
    gint64       id     = arg_int (args, "id", 0);
    const gchar *state  = arg_str (args, "state");
    const gchar *answer = arg_str (args, "answer");

    (void)server; (void)name;

    if (id <= 0)
        return missing_arg ("id");
    if (state == NULL && answer == NULL)
        return missing_arg ("state or answer");

    gboolean ok = lc_client_update_inbox_item (client, id, state,
                                                      answer, &error);

    return bool_result (ok, "updated", error);
}

static McpToolResult *
tool_bridge_call_tool (McpServer *server, const gchar *name,
                       JsonObject *args, gpointer user_data)
{
    LcClient    *client    = LC_CLIENT (user_data);
    GError      *error     = NULL;
    const gchar *tool_name = arg_str (args, "name");
    JsonNode    *arguments = NULL;

    (void)server; (void)name;

    if (tool_name == NULL) return missing_arg ("name");

    if (args != NULL && json_object_has_member (args, "arguments"))
        arguments = json_object_get_member (args, "arguments");

    JsonNode *node = lc_client_call_bridge_tool (client, tool_name,
                                                     arguments, &error);

    return json_result (node, error);
}

static McpToolResult *
tool_reload_config (McpServer *server, const gchar *name,
                    JsonObject *args, gpointer user_data)
{
    LcClient *client = LC_CLIENT (user_data);
    GError   *error  = NULL;

    (void)server; (void)name; (void)args;

    gboolean ok = lc_client_reload (client, &error);

    return bool_result (ok, "reloaded", error);
}

/*
 * create_room is deferred (VENTURE #478): the REST call is a homeserver
 * round trip, and a synchronous handler would hold this server's loop
 * for all of it.  The call is answered from on_create_room_done().
 */
static void
on_create_room_done (GObject      *source,
                     GAsyncResult *result,
                     gpointer      user_data)
{
    g_autoptr(McpToolCall)   call   = MCP_TOOL_CALL (user_data);
    g_autoptr(McpToolResult) answer = NULL;
    GError                  *error  = NULL;
    JsonNode                *node;

    node   = lc_client_create_room_finish (LC_CLIENT (source), result,
                                           &error);
    answer = json_result (node, error);
    mcp_tool_call_return_result (call, answer);
}

static void
tool_create_room (McpServer   *server,
                  McpToolCall *call,
                  gpointer     user_data)
{
    LcClient   *client = LC_CLIENT (user_data);
    JsonObject *args   = mcp_tool_call_get_arguments (call);

    (void)server;

    /* Shape only: the daemon checks every member and refuses what it
     * does not know, so the model sees its exact reason. */
    if (args == NULL || !json_object_has_member (args, "invitees")) {
        g_autoptr(McpToolResult) missing = missing_arg ("invitees");

        mcp_tool_call_return_result (call, missing);
        return;
    }

    lc_client_create_room_async (client, args,
                                 mcp_tool_call_get_cancellable (call),
                                 on_create_room_done, g_object_ref (call));
}

/* ------------------------------------------------------------------ */
/* Every other tool: its REST call on a worker (VENTURE #704)          */
/* ------------------------------------------------------------------ */

/*
 * The handlers above make a synchronous REST call, and registered with
 * mcp_server_add_tool() they ran on this server's main loop: a slow
 * daemon held every other tool call, every ping and every cancellation
 * for as long as it took.  Each is now registered deferred and run on a
 * worker thread with a client of its own -- a SoupSession belongs to
 * the thread that uses it, so the main loop's client is never touched
 * from the worker; only its URL and key are copied.  The answer is
 * given back on the loop.
 */

typedef struct {
    McpToolHandler  handler;
    gchar          *base_url;
    gchar          *api_key;
    guint           timeout;
} WorkerTool;

typedef struct {
    McpToolHandler  handler;
    gchar          *name;
    gchar          *args_json;  /* the arguments, serialised: see below */
    gchar          *base_url;
    gchar          *api_key;
    guint           timeout;
} WorkerCall;

static void
worker_tool_free (gpointer data)
{
    WorkerTool *wt = data;

    g_free (wt->base_url);
    g_free (wt->api_key);
    g_free (wt);
}

static void
worker_call_free (gpointer data)
{
    WorkerCall *wc = data;

    g_free (wc->name);
    g_free (wc->args_json);
    g_free (wc->base_url);
    g_free (wc->api_key);
    g_free (wc);
}

static void
worker_call_run (GTask        *task,
                 gpointer      source_object,
                 gpointer      task_data,
                 GCancellable *cancellable)
{
    WorkerCall           *wc     = task_data;
    g_autoptr(LcClient)   client = NULL;
    g_autoptr(JsonParser) parser = NULL;
    JsonObject           *args   = NULL;
    McpToolResult        *result;

    (void)source_object;
    (void)cancellable;

    if (wc->args_json != NULL) {
        parser = json_parser_new ();
        if (json_parser_load_from_data (parser, wc->args_json, -1, NULL) &&
            JSON_NODE_HOLDS_OBJECT (json_parser_get_root (parser)))
            args = json_node_get_object (json_parser_get_root (parser));
    }

    client = lc_client_new (wc->base_url, wc->api_key);
    g_object_set (client, "timeout", wc->timeout, NULL);

    /* No McpServer here: it is the loop's, and no handler reads it. */
    result = wc->handler (NULL, wc->name, args, client);
    g_task_return_pointer (task, result,
                           (GDestroyNotify) mcp_tool_result_unref);
}

static void
worker_call_done (GObject      *source,
                  GAsyncResult *result,
                  gpointer      user_data)
{
    g_autoptr(McpToolCall)   call   = MCP_TOOL_CALL (user_data);
    g_autoptr(McpToolResult) answer = NULL;

    (void)source;

    answer = g_task_propagate_pointer (G_TASK (result), NULL);
    if (answer == NULL)
        answer = mcp_tool_result_new (TRUE);
    /* Ignored by the call when the client cancelled meanwhile. */
    mcp_tool_call_return_result (call, answer);
}

static void
tool_on_worker (McpServer   *server,
                McpToolCall *call,
                gpointer     user_data)
{
    WorkerTool *wt = user_data;
    WorkerCall *wc;
    JsonObject *args;
    GTask      *task;

    (void)server;

    wc = g_new0 (WorkerCall, 1);
    wc->handler  = wt->handler;
    wc->name     = g_strdup (mcp_tool_call_get_name (call));
    args         = mcp_tool_call_get_arguments (call);
    /* A copy the worker owns outright: json-glib's reference counts are
     * not atomic, so the worker must not share the call's object. */
    if (args != NULL) {
        g_autoptr(JsonNode) node = json_node_new (JSON_NODE_OBJECT);

        json_node_set_object (node, args);
        wc->args_json = json_to_string (node, FALSE);
    }
    wc->base_url = g_strdup (wt->base_url);
    wc->api_key  = g_strdup (wt->api_key);
    wc->timeout  = wt->timeout;

    task = g_task_new (NULL, NULL, worker_call_done, g_object_ref (call));
    g_task_set_source_tag (task, tool_on_worker);
    g_task_set_task_data (task, wc, worker_call_free);
    g_task_run_in_thread (task, worker_call_run);
    g_object_unref (task);
}

void
lc_mcp_tool_add (McpServer          *server,
                 McpTool            *tool,
                 const LcMcpToolDef *def,
                 LcClient           *client)
{
    WorkerTool *wt;

    g_return_if_fail (def != NULL);
    g_return_if_fail (def->deferred != NULL || def->handler != NULL);

    if (def->deferred != NULL) {
        mcp_server_add_deferred_tool (server, tool, def->deferred,
                                      client, NULL);
        return;
    }

    wt = g_new0 (WorkerTool, 1);
    wt->handler = def->handler;
    g_object_get (client,
                  "base-url", &wt->base_url,
                  "api-key",  &wt->api_key,
                  "timeout",  &wt->timeout,
                  NULL);
    mcp_server_add_deferred_tool (server, tool, tool_on_worker, wt,
                                  worker_tool_free);
}

/* ------------------------------------------------------------------ */
/* Categories                                                          */
/* ------------------------------------------------------------------ */

/*
 * Positional, so it must stay in lockstep with LcMcpCategory.  Using
 * designated initialisers means an inserted enum value leaves a NULL
 * hole rather than silently shifting every later name onto the wrong
 * category -- and the assertion below turns that hole into a build
 * failure instead of a tool listed under the wrong scope.
 */
static const gchar *CATEGORY_NAMES[LC_MCP_N_CATEGORIES] = {
    [LC_MCP_CAT_STATUS]    = "status",
    [LC_MCP_CAT_CHANNELS]  = "channels",
    [LC_MCP_CAT_SESSIONS]  = "sessions",
    [LC_MCP_CAT_MESSAGING] = "messaging",
    [LC_MCP_CAT_CRON]      = "cron",
    [LC_MCP_CAT_ALIASES]   = "aliases",
    [LC_MCP_CAT_SUBAGENT]  = "subagent",
    [LC_MCP_CAT_SKILLS]    = "skills",
    [LC_MCP_CAT_COSTS]     = "costs",
    [LC_MCP_CAT_METRICS]   = "metrics",
    [LC_MCP_CAT_BRIDGE]    = "bridge",
    [LC_MCP_CAT_INBOX]     = "inbox",
    [LC_MCP_CAT_AUDIT]     = "audit",
    [LC_MCP_CAT_ADMIN]     = "admin",
    [LC_MCP_CAT_ROOMS]     = "rooms"
};

const gchar *
lc_mcp_category_name (LcMcpCategory cat)
{
    if ((gint)cat < 0 || cat >= LC_MCP_N_CATEGORIES)
        return "unknown";
    /* A hole here means someone added a category without naming it, and
     * every --allow/--dont-allow token for it would silently miss. */
    g_assert (CATEGORY_NAMES[cat] != NULL);
    return CATEGORY_NAMES[cat];
}

gboolean
lc_mcp_category_from_name (const gchar *name, LcMcpCategory *out_cat)
{
    gint i;

    if (name == NULL)
        return FALSE;

    for (i = 0; i < LC_MCP_N_CATEGORIES; i++) {
        if (g_ascii_strcasecmp (name, CATEGORY_NAMES[i]) == 0) {
            if (out_cat != NULL)
                *out_cat = (LcMcpCategory)i;
            return TRUE;
        }
    }
    return FALSE;
}

/* ------------------------------------------------------------------ */
/* The table                                                           */
/* ------------------------------------------------------------------ */

/*
 * read_only == TRUE is exactly the default policy set.  When adding a
 * tool, the question to answer is "does calling this change anything
 * an operator would notice?" — not "is it dangerous". Danger is the
 * separate `destructive` column.
 */
static const LcMcpToolDef TOOLS[] = {
    /* ---- status ---- */
    { "health", LC_MCP_CAT_STATUS,
      "Liveness probe. Returns ok when the daemon is up.",
      TRUE, FALSE, schema_empty, tool_health, NULL },
    { "ready", LC_MCP_CAT_STATUS,
      "Readiness probe. Reports whether every channel is connected.",
      TRUE, FALSE, schema_empty, tool_ready, NULL },
    { "get_status", LC_MCP_CAT_STATUS,
      "Overview of the running instance: uptime, session and channel "
      "counts, messages in flight.",
      TRUE, FALSE, schema_empty, tool_get_status, NULL },
    { "whoami", LC_MCP_CAT_STATUS,
      "What this connection's API key is: its name, scopes, and whether "
      "it is bound to a single session. Call this first to find out what "
      "you are actually allowed to do.",
      TRUE, FALSE, schema_empty, tool_whoami, NULL },
    { "get_stats", LC_MCP_CAT_STATUS,
      "Detailed statistics: sessions by state, channels, cron jobs, "
      "commands, database provider.",
      TRUE, FALSE, schema_empty, tool_get_stats, NULL },

    /* ---- channels ---- */
    { "list_channels", LC_MCP_CAT_CHANNELS,
      "Every configured channel with its connection and health state.",
      TRUE, FALSE, schema_empty, tool_list_channels, NULL },
    { "set_typing", LC_MCP_CAT_CHANNELS,
      "Start or stop the typing indicator on a channel alias.",
      FALSE, FALSE, schema_typing, tool_set_typing, NULL },

    /* ---- sessions ---- */
    { "list_sessions", LC_MCP_CAT_SESSIONS,
      "Active AI sessions with model, queue depth and last activity.",
      TRUE, FALSE, schema_empty, tool_list_sessions, NULL },
    { "get_session", LC_MCP_CAT_SESSIONS,
      "One session by key, including its underlying AI session id.",
      TRUE, FALSE, schema_session_key, tool_get_session, NULL },
    { "list_messages", LC_MCP_CAT_SESSIONS,
      "Messages currently in flight through the tracker.",
      TRUE, FALSE, schema_empty, tool_list_messages, NULL },
    { "archive_session_history", LC_MCP_CAT_SESSIONS,
      "Archive a session's history and start it fresh. The prior "
      "conversation is retained but no longer in context.",
      FALSE, TRUE, schema_session_key, tool_archive_session, NULL },

    /* ---- messaging ---- */
    { "send_message", LC_MCP_CAT_MESSAGING,
      "Send a message to a channel, by alias or explicit channel+room. "
      "Optionally schedule it with an ISO 8601 send_at.",
      FALSE, FALSE, schema_send, tool_send_message, NULL },
    { "broadcast", LC_MCP_CAT_MESSAGING,
      "Send one message to several aliases at once.",
      FALSE, FALSE, schema_broadcast, tool_broadcast, NULL },
    { "inject_message", LC_MCP_CAT_MESSAGING,
      "Inject a prompt into an AI session as if it arrived from a "
      "channel. Without reply_alias this blocks until the AI responds.",
      FALSE, FALSE, schema_inject, tool_inject, NULL },

    /* ---- cron ---- */
    { "list_cron_jobs", LC_MCP_CAT_CRON,
      "Configured cron jobs with schedule and payload kind.",
      TRUE, FALSE, schema_empty, tool_list_cron_jobs, NULL },
    { "run_cron_job", LC_MCP_CAT_CRON,
      "Fire a named cron job immediately, off-schedule.",
      FALSE, FALSE, schema_cron_name, tool_run_cron_job, NULL },

    /* ---- aliases ---- */
    { "list_aliases", LC_MCP_CAT_ALIASES,
      "Configured channel+room aliases.",
      TRUE, FALSE, schema_empty, tool_list_aliases, NULL },
    { "get_alias", LC_MCP_CAT_ALIASES,
      "Resolve one alias to its channel and room.",
      TRUE, FALSE, schema_alias_name, tool_get_alias, NULL },
    { "create_alias", LC_MCP_CAT_ALIASES,
      "Create an alias. In-memory only; not persisted to config.",
      FALSE, FALSE, schema_alias_write, tool_create_alias, NULL },
    { "update_alias", LC_MCP_CAT_ALIASES,
      "Repoint an existing alias. In-memory only.",
      FALSE, FALSE, schema_alias_write, tool_update_alias, NULL },
    { "delete_alias", LC_MCP_CAT_ALIASES,
      "Remove an alias. In-memory only.",
      FALSE, TRUE, schema_alias_name, tool_delete_alias, NULL },

    /* ---- subagent ---- */
    { "subagent_list", LC_MCP_CAT_SUBAGENT,
      "Background jobs and their status.",
      TRUE, FALSE, schema_empty, tool_subagent_list, NULL },
    { "subagent_status", LC_MCP_CAT_SUBAGENT,
      "One job's status plus its captured output.",
      TRUE, FALSE, schema_subagent_id, tool_subagent_status, NULL },
    { "subagent_prompt", LC_MCP_CAT_SUBAGENT,
      "Run a PROMPT as a background agent. Prefer this over "
      "subagent_dispatch for anything you would phrase in words: the "
      "prompt is quoted for you, so apostrophes, backticks and $(...) "
      "are text rather than shell. Runs through ai.providers like any "
      "session, and its token spend is recorded.",
      FALSE, TRUE, schema_subagent_prompt, tool_subagent_prompt, NULL },
    { "subagent_dispatch", LC_MCP_CAT_SUBAGENT,
      "Run a shell command as a detached background job that outlives "
      "the current reply. Returns a job id immediately; the result is "
      "delivered to the originating channel when it finishes.",
      FALSE, TRUE, schema_subagent_dispatch, tool_subagent_dispatch, NULL },
    { "subagent_reap", LC_MCP_CAT_SUBAGENT,
      "Drop finished jobs older than the configured TTL.",
      FALSE, TRUE, schema_empty, tool_subagent_reap, NULL },

    /* ---- skills ---- */
    { "list_skills", LC_MCP_CAT_SKILLS,
      "Loaded skills with triggers, payload kind and run counts.",
      TRUE, FALSE, schema_empty, tool_list_skills, NULL },
    { "run_skill", LC_MCP_CAT_SKILLS,
      "Run a skill. A shell skill is dispatched as a background job and "
      "returns its job_id; an AI-prompt skill returns its prompt for you "
      "to run. Shell skills additionally require skills.execution.enabled.",
      FALSE, TRUE, schema_skill_run, tool_run_skill, NULL },
    { "skill_runs", LC_MCP_CAT_SKILLS,
      "Recent activations of one skill, newest first.",
      TRUE, FALSE, schema_skill_name, tool_skill_runs, NULL },

    /* ---- costs ---- */
    { "get_costs", LC_MCP_CAT_COSTS,
      "Aggregated token spend. Group by model, provider, room or day. "
      "A model with no configured price contributes zero, which is not "
      "the same as free.",
      TRUE, FALSE, schema_costs, tool_get_costs, NULL },

    /* ---- metrics ---- */
    { "get_metrics", LC_MCP_CAT_METRICS,
      "Prometheus exposition text: uptime, sessions, channels, tokens "
      "and cumulative cost.",
      TRUE, FALSE, schema_empty, tool_get_metrics, NULL },

    /* ---- bridge ---- */
    { "bridge_list_tools", LC_MCP_CAT_BRIDGE,
      "Tools exposed by every connected bridge tool host.",
      TRUE, FALSE, schema_empty, tool_bridge_list_tools, NULL },
    { "bridge_call_tool", LC_MCP_CAT_BRIDGE,
      "Invoke a tool on a connected bridge by its qualified name.",
      FALSE, FALSE, schema_bridge_call, tool_bridge_call_tool, NULL },

    /* ---- inbox ---- */
    { "inbox_list", LC_MCP_CAT_INBOX,
      "Durable work items filed by agents and operators. Unlike chat, "
      "these persist until someone resolves them.",
      TRUE, FALSE, schema_inbox_list, tool_inbox_list, NULL },
    { "inbox_get", LC_MCP_CAT_INBOX,
      "One inbox item by id, including any answer recorded on it.",
      TRUE, FALSE, schema_inbox_get, tool_inbox_get, NULL },
    { "inbox_create", LC_MCP_CAT_INBOX,
      "File an item. Use kind=question to ask a human something without "
      "blocking: keep working and read the answer on a later turn.",
      FALSE, FALSE, schema_inbox_create, tool_inbox_create, NULL },
    { "inbox_update", LC_MCP_CAT_INBOX,
      "Change an item's state, or record an answer on a question.",
      FALSE, FALSE, schema_inbox_update, tool_inbox_update, NULL },

    /* ---- audit ---- */
    { "query_audit", LC_MCP_CAT_AUDIT,
      "Audit log entries: who did what through the API and channels.",
      TRUE, FALSE, schema_audit, tool_query_audit, NULL },

    /* ---- rooms (VENTURE #478) ----
     * Not read-only, and destructive: an invitation reaches people
     * outside LibreClaw and cannot be taken back.  Its own category, so
     * no existing --allow list (messaging, say) starts admitting it. */
    { "create_room", LC_MCP_CAT_ROOMS,
      "Create a Matrix room or direct chat and invite people to it. "
      "Encrypted unless encrypted=false. Returns the new room_id, the "
      "session_keys its messages will route to, and warnings for any "
      "follow-up step (m.direct, space links) that did not happen -- the "
      "room exists whenever room_id is returned, so do not retry then. "
      "Needs the rooms.create scope.",
      FALSE, TRUE, schema_create_room, NULL, tool_create_room },

    /* ---- admin ---- */
    { "reload_config", LC_MCP_CAT_ADMIN,
      "Re-read config.yaml and apply it without restarting.",
      FALSE, TRUE, schema_empty, tool_reload_config, NULL },
};

const LcMcpToolDef *
lc_mcp_tools (gsize *out_n)
{
    if (out_n != NULL)
        *out_n = G_N_ELEMENTS (TOOLS);
    return TOOLS;
}
