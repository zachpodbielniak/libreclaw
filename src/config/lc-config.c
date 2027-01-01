/*
 * lc-config.c - YAML configuration loader
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"
#include <yaml-glib.h>

/**
 * _LcConfig:
 *
 * Private instance structure for the YAML configuration loader.
 * Holds the parsed root mapping and any cached data derived from it.
 */
struct _LcConfig {
    GObject      parent_instance;

    YamlMapping *root;
    gchar       *config_path;

    /* cached values that require allocation */
    gchar       *agent_workspace;
    GStrv        identity_files;
    gchar       *session_persist_dir;
    GPtrArray   *cron_jobs;

    LcHooks     *hooks;

    /* command definitions */
    GPtrArray   *commands;

    /* bang passthrough rooms (cached GStrv) */
    GStrv        bang_passthrough_rooms;
    gboolean     bang_passthrough_parsed;

    /* per-channel caches: channel_id -> GStrv */
    GHashTable  *channel_string_list_cache;

    /* reply_parts warnings already given, so a reload can say them again */
    GHashTable  *reply_parts_warned;

    /* plugin caches */
    GStrv        plugins_dirs;

    /* permission caches */
    GStrv        session_allowed_users;
    gboolean     session_allowed_parsed;
    GStrv        message_allowed_users;
    gboolean     message_allowed_parsed;
    GStrv        subagent_allowed_users;
    gboolean     subagent_allowed_parsed;
    GPtrArray   *model_prices;
    gboolean     model_prices_parsed;
    GPtrArray   *budget_limits;
    gboolean     budget_limits_parsed;
    GStrv        skills_allowed_users;
    gboolean     skills_allowed_parsed;

    /* AI model chain cache */
    GStrv        ai_models;

    /* AI provider array cache */
    GPtrArray   *ai_providers;      /* (element-type LcProviderConfig) */
    gboolean     ai_providers_parsed;

    /* database backend cache */
    gchar       *database_provider;         /* "sqlite" or "postgres" */
    gchar       *database_credentials_file; /* tilde-expanded path */

    /* skills cache */
    gchar       *agent_skills_dir;

    /* heartbeat caches */
    gchar       *heartbeat_file;
    gchar       *heartbeat_prompt;
    gchar       *heartbeat_out_channel;
    gchar       *heartbeat_out_room;
    gchar       *heartbeat_out_thread;
    gchar       *heartbeat_model;       /* nullable: per-heartbeat model */
    gchar       *heartbeat_schedule;    /* nullable: 5-field cron expression */
    gboolean     heartbeat_suppress_ok;
    gboolean     heartbeat_parsed;

    /* per-room config cache */
    GPtrArray   *room_configs;          /* (element-type LcRoomConfig) */
    gboolean     room_configs_parsed;

    /* webhook endpoint cache */
    GPtrArray   *webhook_endpoints;     /* (element-type LcWebhookEndpoint) */
    gboolean     webhook_endpoints_parsed;

    /* smart routing config cache */
    LcRoutingConfig *routing_config;
    gboolean         routing_parsed;

    /* guardian config cache */
    LcGuardianConfig *guardian_config;
    gboolean          guardian_parsed;

    /* audio config caches */
    LcAudioConfig   *audio_config;          /* global defaults */
    gboolean         audio_config_parsed;
    GHashTable      *channel_audio_configs;  /* channel_id -> LcAudioConfig* */
    gboolean         channel_audio_parsed;

    /* attachments config cache (lazy single-shot parse) */
    LcAttachmentsConfig *attachments_config;
    gboolean             attachments_config_parsed;

    /* startup notify cache */
    GPtrArray       *startup_notify;         /* (element-type LcStartupNotify) */

    /* API server caches */
    gchar           *api_bind_address;
    gchar           *api_credentials_file;
    GPtrArray       *api_aliases;            /* (element-type LcApiAlias) */
    guint            api_port;
    gboolean         api_enabled;
    gboolean         api_parsed;

    /* Bridge subsystem caches (0.21.0+) */
    gchar           *bridge_bind_address;
    gchar           *bridge_path;            /* WS upgrade path */
    gchar           *bridge_credentials_file;
    guint            bridge_port;
    guint            bridge_max_connections;
    gboolean         bridge_enabled;
    gboolean         bridge_parsed;

    gchar           *ai_claude_settings;   /* "~" expanded */
    gchar           *ai_mcp_config;        /* "~" expanded */
    GHashTable      *ai_environment;       /* never changed once made */
};

G_DEFINE_FINAL_TYPE(LcConfig, lc_config, G_TYPE_OBJECT)

enum {
    SIGNAL_CONFIG_RELOADED,
    N_SIGNALS
};

static guint config_signals[N_SIGNALS];

/* forward declarations for internal helpers */
static LcAudioConfig *parse_audio_config_from_mapping(YamlMapping *audio_map);

/* ------------------------------------------------------------------ */
/* Helpers                                                             */
/* ------------------------------------------------------------------ */

/**
 * expand_tilde:
 * @path: a filesystem path that may begin with '~'
 *
 * Expands a leading tilde to the user's home directory. If @path
 * does not start with '~/' (or is just '~'), a plain g_strdup()
 * is returned.
 *
 * Returns: (transfer full): a newly allocated expanded path
 */
static gchar *
expand_tilde(const gchar *path)
{
    if (path && path[0] == '~' && (path[1] == '/' || path[1] == '\0'))
        return g_build_filename(g_get_home_dir(), path + 1, NULL);
    return g_strdup(path);
}

/*
 * read_config_dir:
 * @entry: the ai section, or an entry of ai.providers or ai.fallbacks
 *
 * The login directory @entry names, as the CLI is to be given it: no shell
 * reads that variable, so a "~" left in it is a directory of that name in
 * the CLI's working directory, the agent's workspace (VENTURE #1030).  The
 * one reader of the key.  Whether the result can be used is the session's
 * to say, which refuses the turns when it cannot.
 */
static gchar *
read_config_dir(YamlMapping *entry)
{
    return expand_tilde(yaml_mapping_get_string_member(entry, "config_dir"));
}

/*
 * read_command:
 * @entry: a mapping with a "command" that is split into words, not run by
 *   a shell
 *
 * The command with the home directory for a "~/" it begins with.  Quoted,
 * since the words are split afterwards.
 */
static gchar *
read_command(YamlMapping *entry)
{
    const gchar *command = yaml_mapping_get_string_member(entry, "command");
    g_autofree gchar *home = NULL;

    if (command == NULL || !g_str_has_prefix(command, "~/"))
        return g_strdup(command);

    home = g_shell_quote(g_get_home_dir());
    return g_strconcat(home, command + 1, NULL);
}

/**
 * parse_payload_kind:
 * @str: the string representation of a payload kind
 *
 * Converts a YAML payload_kind string into the corresponding
 * #LcCronPayloadKind enum value.
 *
 * Returns: the parsed enum, defaulting to %LC_CRON_PAYLOAD_SHELL_COMMAND
 */
static LcCronPayloadKind
parse_payload_kind(const gchar *str)
{
    if (str == NULL)
        return LC_CRON_PAYLOAD_SHELL_COMMAND;
    if (g_str_equal(str, "ai_prompt"))
        return LC_CRON_PAYLOAD_AI_PROMPT;
    if (g_str_equal(str, "report"))
        return LC_CRON_PAYLOAD_REPORT;
    if (g_str_equal(str, "thread_dump"))
        return LC_CRON_PAYLOAD_THREAD_DUMP;
    return LC_CRON_PAYLOAD_SHELL_COMMAND;
}

/* ------------------------------------------------------------------ */
/* GObject lifecycle                                                   */
/* ------------------------------------------------------------------ */

/*
 * config_clear:
 * @self: an #LcConfig
 *
 * Drops the parsed document and everything the getters have derived
 * from it, and re-arms every lazily parsed section.  The one list, for
 * a load and for dispose: they used to keep a copy each, and a member
 * missing from the load's copy answered the old file's value for the
 * life of the process after a reload that said it was complete --
 * ai.subagent.command_allowed_users among them, so taking a user off it
 * revoked nothing (VENTURE #1001).  A new cached member goes here.
 */
static void
config_clear(LcConfig *self)
{
    g_clear_pointer(&self->root, yaml_mapping_unref);
    g_clear_pointer(&self->agent_workspace, g_free);
    g_clear_pointer(&self->identity_files, g_strfreev);
    g_clear_pointer(&self->session_persist_dir, g_free);
    g_clear_pointer(&self->hooks, lc_hooks_free);
    g_clear_pointer(&self->cron_jobs, g_ptr_array_unref);
    g_clear_pointer(&self->commands, g_ptr_array_unref);
    g_clear_pointer(&self->bang_passthrough_rooms, g_strfreev);
    self->bang_passthrough_parsed = FALSE;
    if (self->channel_string_list_cache != NULL)
        g_hash_table_remove_all(self->channel_string_list_cache);
    if (self->reply_parts_warned != NULL)
        g_hash_table_remove_all(self->reply_parts_warned);
    g_clear_pointer(&self->plugins_dirs, g_strfreev);
    g_clear_pointer(&self->session_allowed_users, g_strfreev);
    self->session_allowed_parsed = FALSE;
    g_clear_pointer(&self->message_allowed_users, g_strfreev);
    self->message_allowed_parsed = FALSE;
    g_clear_pointer(&self->subagent_allowed_users, g_strfreev);
    self->subagent_allowed_parsed = FALSE;
    g_clear_pointer(&self->model_prices, g_ptr_array_unref);
    self->model_prices_parsed = FALSE;
    g_clear_pointer(&self->budget_limits, g_ptr_array_unref);
    self->budget_limits_parsed = FALSE;
    g_clear_pointer(&self->skills_allowed_users, g_strfreev);
    self->skills_allowed_parsed = FALSE;
    g_clear_pointer(&self->ai_models, g_strfreev);
    g_clear_pointer(&self->ai_claude_settings, g_free);
    g_clear_pointer(&self->ai_mcp_config, g_free);
    g_clear_pointer(&self->ai_environment, g_hash_table_unref);
    g_clear_pointer(&self->ai_providers, g_ptr_array_unref);
    self->ai_providers_parsed = FALSE;
    g_clear_pointer(&self->database_provider, g_free);
    g_clear_pointer(&self->database_credentials_file, g_free);
    g_clear_pointer(&self->agent_skills_dir, g_free);
    g_clear_pointer(&self->heartbeat_file, g_free);
    g_clear_pointer(&self->heartbeat_prompt, g_free);
    g_clear_pointer(&self->heartbeat_out_channel, g_free);
    g_clear_pointer(&self->heartbeat_out_room, g_free);
    g_clear_pointer(&self->heartbeat_out_thread, g_free);
    g_clear_pointer(&self->heartbeat_model, g_free);
    g_clear_pointer(&self->heartbeat_schedule, g_free);
    self->heartbeat_parsed = FALSE;
    g_clear_pointer(&self->room_configs, g_ptr_array_unref);
    self->room_configs_parsed = FALSE;
    g_clear_pointer(&self->webhook_endpoints, g_ptr_array_unref);
    self->webhook_endpoints_parsed = FALSE;
    g_clear_pointer(&self->routing_config, lc_routing_config_free);
    self->routing_parsed = FALSE;
    g_clear_pointer(&self->guardian_config, lc_guardian_config_free);
    self->guardian_parsed = FALSE;
    g_clear_pointer(&self->audio_config, lc_audio_config_free);
    self->audio_config_parsed = FALSE;
    g_clear_pointer(&self->channel_audio_configs, g_hash_table_unref);
    self->channel_audio_parsed = FALSE;
    g_clear_pointer(&self->attachments_config, lc_attachments_config_free);
    self->attachments_config_parsed = FALSE;
    g_clear_pointer(&self->startup_notify, g_ptr_array_unref);
    g_clear_pointer(&self->api_bind_address, g_free);
    g_clear_pointer(&self->api_credentials_file, g_free);
    g_clear_pointer(&self->api_aliases, g_ptr_array_unref);
    self->api_port    = 0;
    self->api_enabled = FALSE;
    self->api_parsed  = FALSE;
    g_clear_pointer(&self->bridge_bind_address, g_free);
    g_clear_pointer(&self->bridge_path, g_free);
    g_clear_pointer(&self->bridge_credentials_file, g_free);
    self->bridge_port            = 0;
    self->bridge_max_connections = 0;
    self->bridge_enabled         = FALSE;
    self->bridge_parsed          = FALSE;
}

static void
lc_config_dispose(GObject *object)
{
    LcConfig *self = LC_CONFIG(object);

    config_clear(self);
    g_clear_pointer(&self->config_path, g_free);
    g_clear_pointer(&self->channel_string_list_cache, g_hash_table_unref);
    g_clear_pointer(&self->reply_parts_warned, g_hash_table_unref);

    G_OBJECT_CLASS(lc_config_parent_class)->dispose(object);
}

static void
lc_config_class_init(LcConfigClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);
    object_class->dispose = lc_config_dispose;

    /**
     * LcConfig::config-reloaded:
     *
     * Emitted after the configuration file has been successfully
     * re-parsed by lc_config_reload().
     */
    config_signals[SIGNAL_CONFIG_RELOADED] = g_signal_new(
        "config-reloaded",
        G_TYPE_FROM_CLASS(klass),
        G_SIGNAL_RUN_LAST,
        0,                          /* class_offset */
        NULL, NULL,                 /* accumulator, accu_data */
        NULL,                       /* c_marshaller */
        G_TYPE_NONE,                /* return type */
        0                           /* n_params */
    );
}

static void
lc_config_init(LcConfig *self)
{
    self->root                    = NULL;
    self->config_path             = NULL;
    self->agent_workspace         = NULL;
    self->identity_files          = NULL;
    self->session_persist_dir     = NULL;
    self->hooks                   = NULL;
    self->cron_jobs               = NULL;
    self->commands                = NULL;
    self->bang_passthrough_rooms  = NULL;
    self->bang_passthrough_parsed = FALSE;
    self->channel_string_list_cache = g_hash_table_new_full(
        g_str_hash, g_str_equal, g_free, (GDestroyNotify)g_strfreev
    );
    self->reply_parts_warned = g_hash_table_new_full(
        g_str_hash, g_str_equal, g_free, NULL);
    self->plugins_dirs            = NULL;
    self->session_allowed_users   = NULL;
    self->session_allowed_parsed  = FALSE;
    self->message_allowed_users   = NULL;
    self->message_allowed_parsed  = FALSE;
    self->subagent_allowed_users  = NULL;
    self->subagent_allowed_parsed = FALSE;
    self->model_prices            = NULL;
    self->model_prices_parsed     = FALSE;
    self->budget_limits           = NULL;
    self->budget_limits_parsed    = FALSE;
    self->skills_allowed_users    = NULL;
    self->skills_allowed_parsed   = FALSE;
    self->ai_models               = NULL;
    self->ai_providers            = NULL;
    self->ai_providers_parsed     = FALSE;
    self->agent_skills_dir        = NULL;
    self->database_provider       = NULL;
    self->database_credentials_file = NULL;
    self->heartbeat_file          = NULL;
    self->heartbeat_prompt        = NULL;
    self->heartbeat_out_channel   = NULL;
    self->heartbeat_out_room      = NULL;
    self->heartbeat_out_thread    = NULL;
    self->heartbeat_model         = NULL;
    self->heartbeat_schedule      = NULL;
    self->heartbeat_parsed        = FALSE;
    self->room_configs            = NULL;
    self->room_configs_parsed     = FALSE;
    self->webhook_endpoints       = NULL;
    self->webhook_endpoints_parsed = FALSE;
    self->startup_notify          = NULL;
    self->api_bind_address        = NULL;
    self->api_credentials_file    = NULL;
    self->api_aliases             = NULL;
    self->api_port                = 0;
    self->api_enabled             = FALSE;
    self->api_parsed              = FALSE;

    self->bridge_bind_address     = NULL;
    self->bridge_path             = NULL;
    self->bridge_credentials_file = NULL;
    self->bridge_port             = 0;
    self->bridge_max_connections  = 0;
    self->bridge_enabled          = FALSE;
    self->bridge_parsed           = FALSE;
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */

/*
 * lc_config_new:
 *
 * Creates a new empty configuration object. Call
 * lc_config_load_from_path() to populate it from a YAML file.
 *
 * Returns: (transfer full): a new #LcConfig
 */
LcConfig *
lc_config_new(void)
{
    return (LcConfig *)g_object_new(LC_TYPE_CONFIG, NULL);
}

static gboolean message_rules_valid(YamlMapping  *root,
                                    const gchar  *path,
                                    GError      **error);

/*
 * lc_config_load_from_path:
 * @self: an #LcConfig
 * @path: filesystem path to a YAML configuration file
 * @error: (nullable): return location for a #GError, or %NULL
 *
 * Parses the YAML configuration file at @path and stores the root
 * mapping for later accessor calls. Any previously loaded data is
 * replaced on success and kept, whole, on failure.
 *
 * Returns: %TRUE on success, %FALSE if an error occurred
 */
gboolean
lc_config_load_from_path(
    LcConfig    *self,
    const gchar *path,
    GError     **error
){
    g_autoptr(YamlParser)   parser   = NULL;
    g_autoptr(YamlDocument) document = NULL;
    g_autofree gchar       *path_copy = NULL;
    YamlNode               *root_node;
    YamlMapping            *mapping;

    g_return_val_if_fail(LC_IS_CONFIG(self), FALSE);
    g_return_val_if_fail(path != NULL, FALSE);

    /* a first load that fails still says which file it was, so that a
     * later lc_config_reload() has something to read */
    if (self->root == NULL && self->config_path != path) {
        g_free(self->config_path);
        self->config_path = g_strdup(path);
    }

    /* parse the YAML file */
    parser = yaml_parser_new();
    if (!yaml_parser_load_from_file(parser, path, error))
        return FALSE;

    document = yaml_parser_dup_document(parser, 0);
    if (document == NULL) {
        g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_PARSE,
                    "No YAML document found in '%s'", path);
        return FALSE;
    }

    root_node = yaml_document_get_root(document);
    if (root_node == NULL ||
        yaml_node_get_node_type(root_node) != YAML_NODE_MAPPING)
    {
        g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_PARSE,
                    "Root node in '%s' is not a YAML mapping", path);
        return FALSE;
    }

    /*
     * Only a document that parsed replaces what is loaded.  Clearing
     * first meant one bad save of a hot-reloaded file left the running
     * agent on every getter's default -- another provider, no hooks, no
     * channels -- behind a log line that said only that the reload had
     * failed (VENTURE #1001).
     */
    mapping = yaml_node_get_mapping(root_node);
    if (!message_rules_valid(mapping, path, error))
        return FALSE;
    path_copy = g_strdup(path);
    config_clear(self);
    self->root = yaml_mapping_ref(mapping);
    g_free(self->config_path);
    self->config_path = g_steal_pointer(&path_copy);

    /* not @path, which may have been the one just freed */
    g_info("Configuration loaded from '%s'", self->config_path);

    return TRUE;
}

/*
 * lc_config_get_path:
 */
const gchar *
lc_config_get_path(LcConfig *self)
{
    g_return_val_if_fail(LC_IS_CONFIG(self), NULL);
    return self->config_path;
}

/*
 * lc_config_reload:
 */
gboolean
lc_config_reload(
    LcConfig *self,
    GError  **error
){
    g_autofree gchar *path_copy = NULL;

    g_return_val_if_fail(LC_IS_CONFIG(self), FALSE);

    if (self->config_path == NULL) {
        g_set_error_literal(error, LC_ERROR, LC_ERROR_CONFIG_PARSE,
                            "No config path set; cannot reload");
        return FALSE;
    }

    /* load_from_path replaces config_path, so hand it a copy */
    path_copy = g_strdup(self->config_path);

    if (!lc_config_load_from_path(self, path_copy, error))
        return FALSE;

    g_signal_emit(self, config_signals[SIGNAL_CONFIG_RELOADED], 0);
    return TRUE;
}

/* ---- Agent section ---- */

/*
 * lc_config_get_agent_name:
 * @self: an #LcConfig
 *
 * Drills into the "agent" mapping to retrieve the "name" key.
 *
 * Returns: (transfer none) (nullable): the agent name string
 */
const gchar *
lc_config_get_agent_name(LcConfig *self)
{
    YamlMapping *agent;

    g_return_val_if_fail(LC_IS_CONFIG(self), NULL);
    if (self->root == NULL)
        return NULL;

    agent = yaml_mapping_get_mapping_member(self->root, "agent");
    if (agent == NULL)
        return NULL;

    return yaml_mapping_get_string_member(agent, "name");
}

/*
 * lc_config_get_agent_prompt_suffix:
 * @self: an #LcConfig
 *
 * Drills into the "agent" mapping to retrieve "prompt_suffix".
 *
 * Text appended to the body of every turn, after the sender header and
 * any pre_prompt hook output.  For rules that must hold on turn 200 as
 * much as turn 1: a resumed CLI session never re-receives the system
 * prompt, and a long conversation drifts away from anything said only
 * once at the start.
 *
 * The mechanism already existed for the subagent routing directive but
 * was reachable only from inside libreclaw, so a host that renders these
 * configs -- clawtilla does -- had no way to add a standing rule of its
 * own.
 *
 * Returns: (transfer none) (nullable): the suffix
 *
 * Since: 0.26.0
 */
const gchar *
lc_config_get_agent_prompt_suffix(LcConfig *self)
{
    YamlMapping *agent;

    g_return_val_if_fail(LC_IS_CONFIG(self), NULL);
    if (self->root == NULL)
        return NULL;

    agent = yaml_mapping_get_mapping_member(self->root, "agent");
    if (agent == NULL)
        return NULL;

    return yaml_mapping_get_string_member(agent, "prompt_suffix");
}

/*
 * lc_config_get_agent_workspace:
 * @self: an #LcConfig
 *
 * Drills into the "agent" mapping to retrieve "workspace", expanding
 * a leading tilde to the home directory.
 *
 * Returns: (transfer none) (nullable): the workspace path
 */
const gchar *
lc_config_get_agent_workspace(LcConfig *self)
{
    YamlMapping *agent;
    const gchar *raw;

    g_return_val_if_fail(LC_IS_CONFIG(self), NULL);
    if (self->root == NULL)
        return NULL;

    /* return cached value if we already expanded it */
    if (self->agent_workspace != NULL)
        return self->agent_workspace;

    agent = yaml_mapping_get_mapping_member(self->root, "agent");
    if (agent == NULL)
        return NULL;

    raw = yaml_mapping_get_string_member(agent, "workspace");
    if (raw == NULL)
        return NULL;

    self->agent_workspace = expand_tilde(raw);
    return self->agent_workspace;
}

/*
 * lc_config_get_identity_files:
 * @self: an #LcConfig
 *
 * Retrieves the "identity_files" sequence from the "agent" section
 * and converts it to a %NULL-terminated string array.
 *
 * Returns: (transfer none) (nullable): a %NULL-terminated string array
 */
GStrv
lc_config_get_identity_files(LcConfig *self)
{
    YamlMapping  *agent;
    YamlSequence *seq;
    guint         len;
    guint         i;

    g_return_val_if_fail(LC_IS_CONFIG(self), NULL);
    if (self->root == NULL)
        return NULL;

    /* return cached value */
    if (self->identity_files != NULL)
        return self->identity_files;

    agent = yaml_mapping_get_mapping_member(self->root, "agent");
    if (agent == NULL)
        return NULL;

    seq = yaml_mapping_get_sequence_member(agent, "identity_files");
    if (seq == NULL)
        return NULL;

    len = yaml_sequence_get_length(seq);
    self->identity_files = g_new0(gchar *, len + 1);

    for (i = 0; i < len; i++) {
        YamlNode    *node;
        const gchar *val;

        node = yaml_sequence_get_element(seq, i);
        val  = yaml_node_get_string(node);
        self->identity_files[i] = g_strdup(val);
    }
    self->identity_files[len] = NULL;

    return self->identity_files;
}

const gchar *
lc_config_get_agent_skills_dir(LcConfig *self)
{
    YamlMapping *agent;
    const gchar *raw;

    g_return_val_if_fail(LC_IS_CONFIG(self), NULL);
    if (self->root == NULL)
        return NULL;

    if (self->agent_skills_dir != NULL)
        return self->agent_skills_dir;

    agent = yaml_mapping_get_mapping_member(self->root, "agent");
    if (agent == NULL)
        return NULL;

    raw = yaml_mapping_get_string_member(agent, "skills_dir");
    if (raw == NULL)
        return NULL;

    self->agent_skills_dir = expand_tilde(raw);
    return self->agent_skills_dir;
}

/* ---- AI section ---- */

/*
 * lc_config_get_ai_provider:
 *
 * Returns the backend type of the default AI provider. When
 * "ai.providers" is configured, reflects the default entry's type.
 * Falls back to the legacy "ai.provider" flat key, then "claude-code".
 */
const gchar *
lc_config_get_ai_provider(LcConfig *self)
{
    GPtrArray   *providers;
    const gchar *def_name;
    YamlMapping *ai;
    const gchar *val;
    guint        i;

    g_return_val_if_fail(LC_IS_CONFIG(self), "claude-code");

    if (self->root == NULL)
        return "claude-code";

    /* Prefer ai.providers */
    providers = lc_config_get_ai_providers(self);
    if (providers != NULL && providers->len > 0) {
        def_name = lc_config_get_ai_default_provider_name(self);
        if (def_name != NULL) {
            for (i = 0; i < providers->len; i++) {
                LcProviderConfig *pc = g_ptr_array_index(providers, i);
                if (g_str_equal(lc_provider_config_get_name(pc), def_name))
                    return lc_provider_config_get_provider_type(pc);
            }
        }
        return lc_provider_config_get_provider_type(
            g_ptr_array_index(providers, 0));
    }

    /* Legacy flat key */
    ai = yaml_mapping_get_mapping_member(self->root, "ai");
    if (ai == NULL)
        return "claude-code";

    val = yaml_mapping_get_string_member(ai, "provider");
    return (val != NULL) ? val : "claude-code";
}

/**
 * lc_config_get_ai_claude_settings:
 * @self: an #LcConfig
 *
 * `ai.claude.settings_path`: extra Claude settings (a file, usually of
 * hooks) for claude-code and claude-tmux sessions.  A leading `~/` is the
 * home directory.
 *
 * Returns: (nullable) (transfer none): the path, or %NULL
 *
 * Since: 0.27.0
 */
const gchar *
lc_config_get_ai_claude_settings(LcConfig *self)
{
    YamlMapping *ai;
    YamlMapping *claude;

    g_return_val_if_fail(LC_IS_CONFIG(self), NULL);
    if (self->root == NULL)
        return NULL;
    if (self->ai_claude_settings != NULL)
        return self->ai_claude_settings;

    ai = yaml_mapping_get_mapping_member(self->root, "ai");
    claude = ai != NULL ? yaml_mapping_get_mapping_member(ai, "claude") : NULL;
    if (claude != NULL)
        self->ai_claude_settings = expand_tilde(
            yaml_mapping_get_string_member(claude, "settings_path"));
    return self->ai_claude_settings;
}

GPtrArray *
lc_config_get_ai_fallbacks(LcConfig *self)
{
    GPtrArray    *out;
    YamlMapping  *ai;
    YamlSequence *seq;
    guint         len;
    guint         i;

    g_return_val_if_fail(LC_IS_CONFIG(self), NULL);

    out = g_ptr_array_new_with_free_func(
        (GDestroyNotify)lc_failover_entry_free);

    if (self->root == NULL)
        return out;

    ai = yaml_mapping_get_mapping_member(self->root, "ai");
    seq = ai != NULL ? yaml_mapping_get_sequence_member(ai, "fallbacks") : NULL;
    if (seq == NULL)
        return out;

    len = yaml_sequence_get_length(seq);
    for (i = 0; i < len; i++) {
        YamlNode    *node = yaml_sequence_get_element(seq, i);
        YamlMapping *entry;
        const gchar *provider;
        const gchar *model;
        g_autofree gchar *dir = NULL;
        gboolean     pay_per_use = FALSE;

        if (node == NULL || yaml_node_get_node_type(node) != YAML_NODE_MAPPING) {
            g_warning("ai.fallbacks entry %u: not a mapping, skipping", i);
            continue;
        }

        entry = yaml_node_get_mapping(node);
        provider = yaml_mapping_get_string_member(entry, "provider");
        model = yaml_mapping_get_string_member(entry, "model");

        /*
         * Both required.  A fallback with no provider would quietly be
         * Claude Code (lc_provider_type_normalize()'s default), and one
         * with no model would be whatever the CLI defaults to -- neither
         * is a backend somebody chose.
         */
        if (provider == NULL || *provider == '\0' ||
            model == NULL || *model == '\0') {
            g_warning("ai.fallbacks entry %u: needs both provider and "
                      "model, skipping", i);
            continue;
        }

        /* An unknown type is refused here, not run on claude-code. */
        if (lc_provider_type_normalize(provider, "fallback") == NULL)
            continue;

        dir = read_config_dir(entry);

        if (yaml_mapping_has_member(entry, "pay_per_use"))
            pay_per_use = yaml_mapping_get_boolean_member(entry,
                                                          "pay_per_use");

        g_ptr_array_add(out, lc_failover_entry_new(provider, model, dir,
                                                   pay_per_use));
    }

    return out;
}

/*
 * lc_config_get_ai_api_key:
 */
const gchar *
lc_config_get_ai_api_key(LcConfig *self)
{
    YamlMapping *ai;

    g_return_val_if_fail(LC_IS_CONFIG(self), NULL);

    if (self->root == NULL)
        return NULL;

    ai = yaml_mapping_get_mapping_member(self->root, "ai");
    if (ai == NULL)
        return NULL;

    return yaml_mapping_get_string_member(ai, "api_key");
}

/*
 * lc_config_get_ai_base_url:
 */
const gchar *
lc_config_get_ai_base_url(LcConfig *self)
{
    YamlMapping *ai;

    g_return_val_if_fail(LC_IS_CONFIG(self), NULL);

    if (self->root == NULL)
        return NULL;

    ai = yaml_mapping_get_mapping_member(self->root, "ai");
    if (ai == NULL)
        return NULL;

    return yaml_mapping_get_string_member(ai, "base_url");
}

/*
 * lc_config_get_ai_debug_preserve_tmux:
 * @self: an #LcConfig
 *
 * Reads ai.debug.debug_preserve_tmux from config.yaml.  When %TRUE,
 * the claude-tmux client leaves its tmux session and per-turn
 * artifacts in place after each turn for post-mortem inspection
 * (attach with `tmux -L <ai.tmux.socket> attach -t
 * claudetmux-<session-uuid>` — the -L is required, our sessions are not
 * on the user's default tmux socket).
 *
 * Returns: the configured value, or %FALSE if absent.
 */
gboolean
lc_config_get_ai_debug_preserve_tmux(LcConfig *self)
{
    YamlMapping *ai;
    YamlMapping *debug;
    const gchar *val;

    g_return_val_if_fail(LC_IS_CONFIG(self), FALSE);

    if (self->root == NULL)
        return FALSE;

    ai = yaml_mapping_get_mapping_member(self->root, "ai");
    if (ai == NULL)
        return FALSE;

    debug = yaml_mapping_get_mapping_member(ai, "debug");
    if (debug == NULL)
        return FALSE;

    val = yaml_mapping_get_string_member(debug, "debug_preserve_tmux");
    if (val == NULL)
        return FALSE;

    return g_ascii_strcasecmp(val, "true") == 0
        || g_ascii_strcasecmp(val, "yes") == 0
        || g_ascii_strcasecmp(val, "1") == 0;
}

/*
 * Common helper for the two ai.tmux.* integer knobs.  Returns -1 when
 * the key is absent or fails to parse — callers leave the ai-glib
 * property at its built-in default in that case.
 */
static gint
read_ai_tmux_int(LcConfig *self, const gchar *member)
{
    YamlMapping *ai;
    YamlMapping *tmux;
    const gchar *val;
    gchar       *end = NULL;
    gint64       parsed;

    if (self->root == NULL)
        return -1;

    ai = yaml_mapping_get_mapping_member(self->root, "ai");
    if (ai == NULL)
        return -1;

    tmux = yaml_mapping_get_mapping_member(ai, "tmux");
    if (tmux == NULL)
        return -1;

    val = yaml_mapping_get_string_member(tmux, member);
    if (val == NULL || val[0] == '\0')
        return -1;

    parsed = g_ascii_strtoll(val, &end, 10);
    if (end == val || parsed <= 0 || parsed > G_MAXINT)
        return -1;

    return (gint)parsed;
}

/*
 * lc_config_get_ai_tmux_socket:
 * @self: an #LcConfig
 *
 * Reads ai.tmux.socket from config.yaml — the tmux server socket the
 * claude-tmux client runs its sessions on (`tmux -L <name>`).
 *
 * Defaults to %LC_DEFAULT_AI_TMUX_SOCKET when the key is absent or empty.
 * There is deliberately no way to select tmux's shared "default" socket
 * through this knob's fallback path: sharing a server with the user's own
 * tmux is what let a LibreClaw session teardown reap their sessions.  A
 * user who really wants that can still spell it out explicitly.
 *
 * Returns: (transfer full): the socket name; never %NULL or empty
 */
gchar *
lc_config_get_ai_tmux_socket(LcConfig *self)
{
    YamlMapping *ai;
    YamlMapping *tmux;
    const gchar *val;

    g_return_val_if_fail(LC_IS_CONFIG(self), g_strdup(LC_DEFAULT_AI_TMUX_SOCKET));

    if (self->root == NULL)
        return g_strdup(LC_DEFAULT_AI_TMUX_SOCKET);

    ai = yaml_mapping_get_mapping_member(self->root, "ai");
    if (ai == NULL)
        return g_strdup(LC_DEFAULT_AI_TMUX_SOCKET);

    tmux = yaml_mapping_get_mapping_member(ai, "tmux");
    if (tmux == NULL)
        return g_strdup(LC_DEFAULT_AI_TMUX_SOCKET);

    val = yaml_mapping_get_string_member(tmux, "socket");
    if (val == NULL || val[0] == '\0')
        return g_strdup(LC_DEFAULT_AI_TMUX_SOCKET);

    return g_strdup(val);
}

gint
lc_config_get_ai_tmux_prompt_resend_interval_ms(LcConfig *self)
{
    g_return_val_if_fail(LC_IS_CONFIG(self), -1);
    return read_ai_tmux_int(self, "prompt_resend_interval_ms");
}

gint
lc_config_get_ai_tmux_max_prompt_send_attempts(LcConfig *self)
{
    g_return_val_if_fail(LC_IS_CONFIG(self), -1);
    return read_ai_tmux_int(self, "max_prompt_send_attempts");
}

gint
lc_config_get_ai_tmux_prompt_send_exponential_backoff(LcConfig *self)
{
    YamlMapping *ai;
    YamlMapping *tmux;
    const gchar *val;

    g_return_val_if_fail(LC_IS_CONFIG(self), -1);

    if (self->root == NULL)
        return -1;

    ai = yaml_mapping_get_mapping_member(self->root, "ai");
    if (ai == NULL)
        return -1;

    tmux = yaml_mapping_get_mapping_member(ai, "tmux");
    if (tmux == NULL)
        return -1;

    val = yaml_mapping_get_string_member(tmux,
        "prompt_send_exponential_backoff");
    if (val == NULL || val[0] == '\0')
        return -1;

    if (g_ascii_strcasecmp(val, "true") == 0
        || g_ascii_strcasecmp(val, "yes") == 0
        || g_ascii_strcasecmp(val, "1") == 0)
        return 1;

    if (g_ascii_strcasecmp(val, "false") == 0
        || g_ascii_strcasecmp(val, "no") == 0
        || g_ascii_strcasecmp(val, "0") == 0)
        return 0;

    /* Unparseable — leave the ai-glib default in force. */
    return -1;
}

/* Defined further down, in the channel-accessor section. */
static YamlMapping *get_channel_mapping(LcConfig    *self,
                                        const gchar *channel_id);

/*
 * Parse a non-negative integer knob from @mapping.  Returns -1 when
 * the key is absent or unparseable — callers keep their built-in
 * default.  Unlike read_ai_tmux_int(), an explicit 0 is VALID: for
 * the timeout knobs below it means "disable the bound".
 */
static gint
read_nonneg_int_member(YamlMapping *mapping, const gchar *member)
{
    const gchar *val;
    gchar       *end = NULL;
    gint64       parsed;

    if (mapping == NULL)
        return -1;

    val = yaml_mapping_get_string_member(mapping, member);
    if (val == NULL || val[0] == '\0')
        return -1;

    parsed = g_ascii_strtoll(val, &end, 10);
    if (end == val || parsed < 0 || parsed > G_MAXINT)
        return -1;

    return (gint)parsed;
}

gint
lc_config_get_ai_tmux_command_timeout_ms(LcConfig *self)
{
    YamlMapping *ai;
    YamlMapping *tmux;

    g_return_val_if_fail(LC_IS_CONFIG(self), -1);
    if (self->root == NULL)
        return -1;

    ai = yaml_mapping_get_mapping_member(self->root, "ai");
    if (ai == NULL)
        return -1;

    tmux = yaml_mapping_get_mapping_member(ai, "tmux");
    return read_nonneg_int_member(tmux, "command_timeout_ms");
}

gint
lc_config_get_ai_process_timeout_ms(LcConfig *self)
{
    YamlMapping *ai;

    g_return_val_if_fail(LC_IS_CONFIG(self), -1);
    if (self->root == NULL)
        return 0;

    ai = yaml_mapping_get_mapping_member(self->root, "ai");
    return MAX(read_nonneg_int_member(ai, "process_timeout_ms"), 0);
}

gint
lc_config_get_ai_background_wait_ms(LcConfig *self)
{
    YamlMapping *ai;

    g_return_val_if_fail(LC_IS_CONFIG(self), -1);
    if (self->root == NULL)
        return -1;

    ai = yaml_mapping_get_mapping_member(self->root, "ai");
    return read_nonneg_int_member(ai, "background_wait_ms");
}

gboolean
lc_config_get_ai_confine_tools(LcConfig *self)
{
    YamlMapping *ai;
    const gchar *val;

    g_return_val_if_fail(LC_IS_CONFIG(self), FALSE);

    if (self->root == NULL)
        return FALSE;

    ai = yaml_mapping_get_mapping_member(self->root, "ai");
    if (ai == NULL || !yaml_mapping_has_member(ai, "confine_tools"))
        return FALSE;

    val = yaml_mapping_get_string_member(ai, "confine_tools");
    if (val == NULL)
        return FALSE;

    /*
     * Only an explicit yes turns it on.  The opposite default from
     * ai.steer on purpose: a misspelt value here must not be taken as
     * consent to anything, and off is what every agent did before.
     */
    return g_ascii_strcasecmp(val, "true") == 0 ||
           g_ascii_strcasecmp(val, "yes") == 0 ||
           g_ascii_strcasecmp(val, "on") == 0 ||
           g_strcmp0(val, "1") == 0;
}

/*
 * What libreclaw gives a CLI itself, turn by turn, or takes away again: a
 * value from the config would answer for a turn that has none.
 */
static const gchar *const own_variables[] = {
    "CLAWTILLA_TASK_ID", "CLAWTILLA_ROOM_ID", "CLAWTILLA_CHANNEL_ID",
    "CLAWTILLA_SESSION_PEER", "CLAWT_SESSION_DIR", NULL
};

GHashTable *
lc_config_get_ai_environment(LcConfig *self)
{
    YamlMapping *ai;
    YamlMapping *map;
    guint i;

    g_return_val_if_fail(LC_IS_CONFIG(self), NULL);

    if (self->ai_environment != NULL)
        return self->ai_environment;

    self->ai_environment = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                 g_free, g_free);
    ai = self->root != NULL
        ? yaml_mapping_get_mapping_member(self->root, "ai") : NULL;
    if (ai == NULL || !yaml_mapping_has_member(ai, "environment"))
        return self->ai_environment;

    map = yaml_mapping_get_mapping_member(ai, "environment");
    if (map == NULL) {
        if (!yaml_mapping_get_null_member(ai, "environment"))
            g_warning("ai.environment is not a map of names to values; "
                      "none of it is used");
        return self->ai_environment;
    }

    /* A value may be a credential: no message here has one, nor what
     * follows a '=' in a name. */
    for (i = 0; i < yaml_mapping_get_size(map); i++) {
        const gchar *name = yaml_mapping_get_key(map, i);
        YamlNode *node = yaml_mapping_get_value(map, i);
        const gchar *value = node != NULL ? yaml_node_get_string(node) : NULL;
        const gchar *equals = name != NULL ? strchr(name, '=') : NULL;

        if (name == NULL || *name == '\0')
            g_warning("ai.environment: a variable with no name is not used");
        else if (equals != NULL)
            g_warning("ai.environment: '%.*s=...' is not a variable's name; "
                      "write it as a key and a value. It is not used",
                      (gint)(equals - name), name);
        else if (value == NULL)
            g_warning("ai.environment: %s is not used: its value is not a "
                      "string (write \"\" for an empty one)", name);
        else if (g_strv_contains(own_variables, name))
            g_warning("ai.environment: %s is not used: libreclaw sets it "
                      "itself, for each turn", name);
        else
            g_hash_table_replace(self->ai_environment, g_strdup(name),
                                 g_strdup(value));
    }

    return self->ai_environment;
}

const gchar *
lc_config_get_mcp_config(LcConfig *self)
{
    YamlMapping *ai;
    const gchar *path;

    g_return_val_if_fail(LC_IS_CONFIG(self), NULL);

    if (self->root == NULL)
        return NULL;
    if (self->ai_mcp_config != NULL)
        return self->ai_mcp_config;

    ai = yaml_mapping_get_mapping_member(self->root, "ai");
    path = ai != NULL && yaml_mapping_has_member(ai, "mcp_config")
        ? yaml_mapping_get_string_member(ai, "mcp_config") : NULL;
    if (path != NULL && *path != '\0')
        self->ai_mcp_config = expand_tilde(path);
    return self->ai_mcp_config;
}

const gchar *
lc_config_get_ai_command_for(LcConfig    *self,
                             const gchar *cli_type)
{
    GPtrArray *providers;
    guint i;

    g_return_val_if_fail(LC_IS_CONFIG(self), NULL);

    if (cli_type == NULL)
        return NULL;

    providers = lc_config_get_ai_providers(self);

    /* The first entry of that type with a command, as config_dir does. */
    for (i = 0; providers != NULL && i < providers->len; i++) {
        LcProviderConfig *pc = g_ptr_array_index(providers, i);
        const gchar *command = lc_provider_config_get_command(pc);

        if (command == NULL)
            continue;
        if (g_strcmp0(lc_provider_type_normalize(
                          lc_provider_config_get_provider_type(pc),
                          lc_provider_config_get_name(pc)), cli_type) == 0)
            return command;
    }

    return NULL;
}

gboolean
lc_config_get_ai_steer(LcConfig *self)
{
    YamlMapping *ai;
    const gchar *val;

    g_return_val_if_fail(LC_IS_CONFIG(self), TRUE);

    if (self->root == NULL)
        return TRUE;

    ai = yaml_mapping_get_mapping_member(self->root, "ai");
    if (ai == NULL || !yaml_mapping_has_member(ai, "steer"))
        return TRUE;

    val = yaml_mapping_get_string_member(ai, "steer");
    if (val == NULL)
        return TRUE;

    /* Anything but an explicit no leaves it on, as an absent key does. */
    return !(g_ascii_strcasecmp(val, "false") == 0 ||
             g_ascii_strcasecmp(val, "no") == 0 ||
             g_ascii_strcasecmp(val, "off") == 0 ||
             g_strcmp0(val, "0") == 0);
}

const gchar *
lc_config_get_ai_codex_transport(LcConfig *self)
{
    YamlMapping *ai;
    YamlMapping *codex;
    const gchar *val;

    g_return_val_if_fail(LC_IS_CONFIG(self), "exec");

    if (self->root == NULL)
        return "exec";

    ai = yaml_mapping_get_mapping_member(self->root, "ai");
    codex = ai != NULL ? yaml_mapping_get_mapping_member(ai, "codex") : NULL;
    val = codex != NULL
        ? yaml_mapping_get_string_member(codex, "transport") : NULL;

    /*
     * Only the one other value is honoured.  app-server is built from
     * codex's published protocol and has not been run against a real
     * codex (ai-glib docs/steering.org), so a typo must not turn it on
     * -- and must not silently mean exec either: it is reported.
     */
    if (val == NULL || g_strcmp0(val, "exec") == 0)
        return "exec";

    if (g_strcmp0(val, "app-server") == 0)
        return "app-server";

    g_warning("config: ai.codex.transport '%s' is not exec or app-server; "
              "using exec", val);
    return "exec";
}

const gchar *
lc_config_get_ai_claude_refused_drafts(LcConfig *self)
{
    YamlMapping *ai;
    YamlMapping *claude;
    const gchar *val;

    g_return_val_if_fail(LC_IS_CONFIG(self), "keep");

    if (self->root == NULL)
        return "keep";

    ai = yaml_mapping_get_mapping_member(self->root, "ai");
    claude = ai != NULL ? yaml_mapping_get_mapping_member(ai, "claude") : NULL;
    val = claude != NULL
        ? yaml_mapping_get_string_member(claude, "refused_drafts") : NULL;

    if (val == NULL || g_strcmp0(val, "keep") == 0)
        return "keep";

    if (g_strcmp0(val, "drop") == 0)
        return "drop";

    g_warning("config: ai.claude.refused_drafts '%s' is not keep or drop; "
              "using keep", val);
    return "keep";
}

gint
lc_config_get_session_watchdog_timeout_seconds(LcConfig *self)
{
    YamlMapping *session;

    g_return_val_if_fail(LC_IS_CONFIG(self), -1);
    if (self->root == NULL)
        return 0;

    session = yaml_mapping_get_mapping_member(self->root, "session");
    return MAX(read_nonneg_int_member(session, "watchdog_timeout_seconds"), 0);
}

gint
lc_config_get_matrix_http_timeout_seconds(LcConfig *self)
{
    g_return_val_if_fail(LC_IS_CONFIG(self), -1);
    if (self->root == NULL)
        return -1;

    return read_nonneg_int_member(get_channel_mapping(self, "matrix"),
                                  "http_timeout_seconds");
}

/*
 * lc_config_get_matrix_upload_deadline_seconds:
 * @self: an #LcConfig
 *
 * Reads "channels.matrix.upload_deadline_seconds".
 */
gint
lc_config_get_matrix_upload_deadline_seconds(LcConfig *self)
{
    g_return_val_if_fail(LC_IS_CONFIG(self), -1);
    if (self->root == NULL)
        return -1;

    return read_nonneg_int_member(get_channel_mapping(self, "matrix"),
                                  "upload_deadline_seconds");
}

static gint
read_ai_subagent_int(LcConfig *self, const gchar *member)
{
    YamlMapping *ai;
    YamlMapping *sa;
    const gchar *val;
    gchar       *end = NULL;
    gint64       parsed;

    if (self->root == NULL)
        return -1;
    ai = yaml_mapping_get_mapping_member(self->root, "ai");
    if (ai == NULL)
        return -1;
    sa = yaml_mapping_get_mapping_member(ai, "subagent");
    if (sa == NULL)
        return -1;
    val = yaml_mapping_get_string_member(sa, member);
    if (val == NULL || val[0] == '\0')
        return -1;
    parsed = g_ascii_strtoll(val, &end, 10);
    if (end == val || parsed < 0 || parsed > G_MAXINT)
        return -1;
    return (gint)parsed;
}

gboolean
lc_config_get_ai_subagent_enabled(LcConfig *self)
{
    YamlMapping *ai;
    YamlMapping *sa;
    const gchar *val;

    g_return_val_if_fail(LC_IS_CONFIG(self), FALSE);
    if (self->root == NULL)
        return FALSE;
    ai = yaml_mapping_get_mapping_member(self->root, "ai");
    if (ai == NULL)
        return FALSE;
    sa = yaml_mapping_get_mapping_member(ai, "subagent");
    if (sa == NULL)
        return FALSE;
    val = yaml_mapping_get_string_member(sa, "enabled");
    if (val == NULL || val[0] == '\0')
        return FALSE;
    return g_ascii_strcasecmp(val, "true") == 0
        || g_ascii_strcasecmp(val, "yes")  == 0
        || g_ascii_strcasecmp(val, "1")    == 0;
}

gchar *
lc_config_get_ai_subagent_state_dir(LcConfig *self)
{
    YamlMapping *ai;
    YamlMapping *sa;
    const gchar *val;

    g_return_val_if_fail(LC_IS_CONFIG(self), NULL);
    if (self->root == NULL)
        return NULL;
    ai = yaml_mapping_get_mapping_member(self->root, "ai");
    if (ai == NULL)
        return NULL;
    sa = yaml_mapping_get_mapping_member(ai, "subagent");
    if (sa == NULL)
        return NULL;
    val = yaml_mapping_get_string_member(sa, "state_dir");
    if (val == NULL || val[0] == '\0')
        return NULL;
    /* The documented default in data/default-config.yaml is
     * "~/.local/state/libreclaw/subagent", so a literal copy of it must
     * not create a directory named "~" in the daemon's cwd. */
    return expand_tilde(val);
}

gint
lc_config_get_ai_subagent_max_concurrent_jobs(LcConfig *self)
{
    g_return_val_if_fail(LC_IS_CONFIG(self), -1);
    return read_ai_subagent_int(self, "max_concurrent_jobs");
}

gint
lc_config_get_ai_subagent_job_ttl_seconds(LcConfig *self)
{
    g_return_val_if_fail(LC_IS_CONFIG(self), -1);
    return read_ai_subagent_int(self, "job_ttl_seconds");
}

/* ---- Search section ---- */

/*
 * lc_config_get_search_provider:
 */
const gchar *
lc_config_get_search_provider(LcConfig *self)
{
    YamlMapping *search;

    g_return_val_if_fail(LC_IS_CONFIG(self), NULL);

    if (self->root == NULL)
        return NULL;

    search = yaml_mapping_get_mapping_member(self->root, "search");
    if (search == NULL)
        return NULL;

    return yaml_mapping_get_string_member(search, "provider");
}

/*
 * lc_config_get_search_api_key:
 */
const gchar *
lc_config_get_search_api_key(LcConfig *self)
{
    YamlMapping *search;

    g_return_val_if_fail(LC_IS_CONFIG(self), NULL);

    if (self->root == NULL)
        return NULL;

    search = yaml_mapping_get_mapping_member(self->root, "search");
    if (search == NULL)
        return NULL;

    return yaml_mapping_get_string_member(search, "api_key");
}

/*
 * lc_config_get_ai_model:
 * @self: an #LcConfig
 *
 * Returns the model identifier for the default AI provider. When
 * "ai.providers" is configured, this is the default entry's model.
 * Otherwise reads the legacy "ai.model" scalar or first sequence entry.
 *
 * Returns: (transfer none) (nullable): the model string
 */
const gchar *
lc_config_get_ai_model(LcConfig *self)
{
    GPtrArray   *providers;
    const gchar *def_name;
    YamlMapping *ai;
    const gchar *val;
    GStrv        models;
    guint        i;

    g_return_val_if_fail(LC_IS_CONFIG(self), NULL);
    if (self->root == NULL)
        return NULL;

    /* Prefer ai.providers */
    providers = lc_config_get_ai_providers(self);
    if (providers != NULL && providers->len > 0) {
        def_name = lc_config_get_ai_default_provider_name(self);
        if (def_name != NULL) {
            for (i = 0; i < providers->len; i++) {
                LcProviderConfig *pc = g_ptr_array_index(providers, i);
                if (g_str_equal(lc_provider_config_get_name(pc), def_name))
                    return lc_provider_config_get_model(pc);
            }
        }
        return lc_provider_config_get_model(g_ptr_array_index(providers, 0));
    }

    /* Legacy flat key */
    ai = yaml_mapping_get_mapping_member(self->root, "ai");
    if (ai == NULL)
        return NULL;

    val = yaml_mapping_get_string_member(ai, "model");
    if (val != NULL)
        return val;

    models = lc_config_get_ai_models(self);
    if (models != NULL && models[0] != NULL)
        return models[0];

    return NULL;
}

/*
 * lc_config_get_ai_default_effort:
 * @self: an #LcConfig
 *
 * Returns the global default reasoning effort level from the
 * "ai.default_effort" key, or %NULL if not configured.
 *
 * Returns: (transfer none) (nullable): the effort level string
 */
const gchar *
lc_config_get_ai_default_effort(LcConfig *self)
{
    YamlMapping *ai;

    g_return_val_if_fail(LC_IS_CONFIG(self), NULL);

    if (self->root == NULL)
        return NULL;

    ai = yaml_mapping_get_mapping_member(self->root, "ai");
    if (ai == NULL)
        return NULL;

    return yaml_mapping_get_string_member(ai, "default_effort");
}

/*
 * Resolve a chain entry through the providers list.  If @name matches
 * a provider's `name:` field, returns the provider's `model:` string
 * (the same resolution lc_config_get_ai_model() performs for the
 * singular case).  If no provider matches, returns @name verbatim so
 * literal model strings (e.g. "claude-opus-5") still work.
 *
 * Returns a newly-allocated string in either case; caller owns it.
 */
static gchar *
resolve_chain_entry(LcConfig *self, const gchar *name)
{
    GPtrArray *providers;
    guint      i;

    if (name == NULL)
        return NULL;

    providers = lc_config_get_ai_providers(self);
    if (providers == NULL)
        return g_strdup(name);

    for (i = 0; i < providers->len; i++) {
        LcProviderConfig *pc;
        const gchar      *pc_name;
        const gchar      *pc_model;

        pc      = g_ptr_array_index(providers, i);
        pc_name = lc_provider_config_get_name(pc);
        if (pc_name == NULL || !g_str_equal(pc_name, name))
            continue;

        pc_model = lc_provider_config_get_model(pc);
        /* If the provider exists but has no model: field, fall back to
         * the bare name — there's nothing to resolve to. */
        return g_strdup(pc_model != NULL ? pc_model : name);
    }

    return g_strdup(name);
}

/*
 * lc_config_get_ai_models:
 * @self: an #LcConfig
 *
 * Returns the model chain. If ai.model is a scalar, wraps it in a
 * single-element GStrv. If it is a YAML sequence, converts all
 * entries. Each entry is resolved through the ai.providers list:
 * names that match a configured provider are replaced with that
 * provider's `model:` string (the same resolution the singular
 * lc_config_get_ai_model() performs), so `ai.model: ["opus","sonnet"]`
 * paired with `ai.providers` entries named "opus"/"sonnet" yields the
 * actual model identifiers downstream rather than bare aliases.
 * Entries that don't match any provider are passed through verbatim,
 * so literal model strings (e.g. "claude-opus-5") still work.
 * The result is cached.
 *
 * Returns: (transfer none) (nullable): a %NULL-terminated string array
 */
GStrv
lc_config_get_ai_models(LcConfig *self)
{
    YamlMapping *ai;
    YamlNode    *model_node;

    g_return_val_if_fail(LC_IS_CONFIG(self), NULL);
    if (self->root == NULL)
        return NULL;

    /* return cached value */
    if (self->ai_models != NULL)
        return self->ai_models;

    ai = yaml_mapping_get_mapping_member(self->root, "ai");
    if (ai == NULL)
        return NULL;

    model_node = yaml_mapping_get_member(ai, "model");
    if (model_node == NULL)
        return NULL;

    if (yaml_node_get_node_type(model_node) == YAML_NODE_SCALAR) {
        /* Single model string -> 1-element array */
        const gchar *val;

        val = yaml_node_get_string(model_node);
        if (val == NULL)
            return NULL;

        self->ai_models = g_new0(gchar *, 2);
        self->ai_models[0] = resolve_chain_entry(self, val);
        self->ai_models[1] = NULL;
    } else if (yaml_node_get_node_type(model_node) == YAML_NODE_SEQUENCE) {
        /* Sequence of model strings */
        YamlSequence *seq;
        guint         len;
        guint         i;

        seq = yaml_node_get_sequence(model_node);
        if (seq == NULL)
            return NULL;

        len = yaml_sequence_get_length(seq);
        if (len == 0)
            return NULL;

        self->ai_models = g_new0(gchar *, len + 1);
        for (i = 0; i < len; i++) {
            YamlNode    *elem;
            const gchar *val;

            elem = yaml_sequence_get_element(seq, i);
            val  = yaml_node_get_string(elem);
            self->ai_models[i] = resolve_chain_entry(self, val);
        }
        self->ai_models[len] = NULL;
    }

    return self->ai_models;
}

/*
 * lc_config_get_ai_providers:
 * @self: an #LcConfig
 *
 * Parses the "ai.providers" YAML sequence into a #GPtrArray of
 * #LcProviderConfig. Each entry is a mapping with the keys:
 *   name (required), provider (optional, defaults to "claude-code"),
 *   model (optional), api_key_env (optional), base_url (optional).
 *
 * If "ai.providers" is absent, synthesizes a single "default" entry
 * from the legacy "ai.model" / "ai.provider" / "ai.base_url" flat keys.
 * The result is cached and invalidated on reload.
 *
 * Returns: (transfer none) (element-type LcProviderConfig) (nullable):
 *   a #GPtrArray of #LcProviderConfig, or %NULL if nothing configured
 */
GPtrArray *
lc_config_get_ai_providers(LcConfig *self)
{
    YamlMapping  *ai;
    YamlSequence *seq;
    guint         len;
    guint         i;

    g_return_val_if_fail(LC_IS_CONFIG(self), NULL);
    if (self->root == NULL)
        return NULL;

    /* Return cached value */
    if (self->ai_providers_parsed)
        return self->ai_providers;

    self->ai_providers_parsed = TRUE;

    ai = yaml_mapping_get_mapping_member(self->root, "ai");
    if (ai == NULL)
        return NULL;

    seq = yaml_mapping_get_sequence_member(ai, "providers");
    if (seq == NULL) {
        /* Synthesize a single entry from legacy flat keys */
        const gchar      *type  = yaml_mapping_get_string_member(ai, "provider");
        const gchar      *model = yaml_mapping_get_string_member(ai, "model");
        const gchar      *url   = yaml_mapping_get_string_member(ai, "base_url");
        g_autofree gchar *dir     = read_config_dir(ai);
        g_autofree gchar *command = read_command(ai);
        LcProviderConfig *pc;

        if (type == NULL && model == NULL)
            return NULL;

        self->ai_providers = g_ptr_array_new_with_free_func(
            (GDestroyNotify)lc_provider_config_free);

        pc = lc_provider_config_new(
            "default",
            type != NULL ? type : "claude-code",
            model,
            NULL,   /* api_key_env: legacy used api_key directly */
            url);
        lc_provider_config_set_config_dir(pc, dir);
        lc_provider_config_set_command(pc, command);
        g_ptr_array_add(self->ai_providers, pc);
        return self->ai_providers;
    }

    len = yaml_sequence_get_length(seq);
    if (len == 0)
        return NULL;

    self->ai_providers = g_ptr_array_new_with_free_func(
        (GDestroyNotify)lc_provider_config_free);

    for (i = 0; i < len; i++) {
        YamlNode         *node;
        YamlMapping      *entry;
        const gchar      *name;
        const gchar      *type;
        const gchar      *model;
        const gchar      *api_key_env;
        const gchar      *base_url;
        g_autofree gchar *dir = NULL;
        g_autofree gchar *command = NULL;
        LcProviderConfig *pc;

        node = yaml_sequence_get_element(seq, i);
        if (yaml_node_get_node_type(node) != YAML_NODE_MAPPING) {
            g_warning("ai.providers entry %u: not a mapping, skipping", i);
            continue;
        }

        entry = yaml_node_get_mapping(node);

        name = yaml_mapping_get_string_member(entry, "name");
        if (name == NULL) {
            g_warning("ai.providers entry %u: missing 'name', skipping", i);
            continue;
        }

        type        = yaml_mapping_get_string_member(entry, "provider");
        model       = yaml_mapping_get_string_member(entry, "model");
        api_key_env = yaml_mapping_get_string_member(entry, "api_key_env");
        base_url    = yaml_mapping_get_string_member(entry, "base_url");

        pc = lc_provider_config_new(name, type, model, api_key_env, base_url);
        dir = read_config_dir(entry);
        command = read_command(entry);
        lc_provider_config_set_config_dir(pc, dir);
        lc_provider_config_set_command(pc, command);
        g_ptr_array_add(self->ai_providers, pc);
    }

    if (self->ai_providers->len == 0) {
        g_clear_pointer(&self->ai_providers, g_ptr_array_unref);
        return NULL;
    }

    return self->ai_providers;
}

/*
 * lc_config_get_ai_default_provider_name:
 * @self: an #LcConfig
 *
 * Returns the name of the default AI provider. The explicit "ai.default"
 * key takes priority; otherwise the first provider's name is returned.
 *
 * Returns: (transfer none) (nullable): the default provider name
 */
const gchar *
lc_config_get_ai_default_provider_name(LcConfig *self)
{
    YamlMapping *ai;
    const gchar *val;
    GPtrArray   *providers;

    g_return_val_if_fail(LC_IS_CONFIG(self), NULL);
    if (self->root == NULL)
        return NULL;

    ai = yaml_mapping_get_mapping_member(self->root, "ai");
    if (ai == NULL)
        return NULL;

    /* Explicit ai.default key */
    val = yaml_mapping_get_string_member(ai, "default");
    if (val != NULL)
        return val;

    /* Fall back to first provider's name */
    providers = lc_config_get_ai_providers(self);
    if (providers != NULL && providers->len > 0)
        return lc_provider_config_get_name(g_ptr_array_index(providers, 0));

    return NULL;
}

/* ---- Session section ---- */

/*
 * lc_config_get_max_sessions:
 * @self: an #LcConfig
 *
 * Retrieves the "max_sessions" integer from the "session" section.
 * Defaults to 10 if not present.
 *
 * Returns: the maximum session count
 */
gint
lc_config_get_max_sessions(LcConfig *self)
{
    YamlMapping *session;
    gint         val;

    g_return_val_if_fail(LC_IS_CONFIG(self), 10);
    if (self->root == NULL)
        return 10;

    session = yaml_mapping_get_mapping_member(self->root, "session");
    if (session == NULL)
        return 10;

    val = (gint)yaml_mapping_get_int_member(session, "max_sessions");
    return (val > 0) ? val : 10;
}

/*
 * lc_config_get_session_timeout_minutes:
 * @self: an #LcConfig
 *
 * Retrieves the "timeout_minutes" integer from the "session" section.
 * Defaults to 30 if not present. A value of -1 means sessions never
 * expire.
 *
 * Returns: the timeout in minutes, or -1 for no expiration
 */
gint
lc_config_get_session_timeout_minutes(LcConfig *self)
{
    YamlMapping *session;
    gint         val;

    g_return_val_if_fail(LC_IS_CONFIG(self), 30);
    if (self->root == NULL)
        return 30;

    session = yaml_mapping_get_mapping_member(self->root, "session");
    if (session == NULL)
        return 30;

    val = (gint)yaml_mapping_get_int_member(session, "timeout_minutes");
    if (val == -1)
        return -1;
    return (val > 0) ? val : 30;
}

/*
 * lc_config_get_session_persist_dir:
 * @self: an #LcConfig
 *
 * Retrieves the "persist_dir" string from the "session" section,
 * expanding a leading tilde to the home directory.
 *
 * Returns: (transfer none) (nullable): the persistence directory path
 */
const gchar *
lc_config_get_session_persist_dir(LcConfig *self)
{
    YamlMapping *session;
    const gchar *raw;

    g_return_val_if_fail(LC_IS_CONFIG(self), NULL);

    /* Before the root check: a value set through the setter is an
     * embedder's explicit choice and holds whether or not a config file
     * was ever loaded. */
    if (self->session_persist_dir != NULL)
        return self->session_persist_dir;

    if (self->root == NULL)
        return NULL;

    session = yaml_mapping_get_mapping_member(self->root, "session");
    raw = (session != NULL)
        ? yaml_mapping_get_string_member(session, "persist_dir")
        : NULL;

    /*
     * Present but empty means "do not persist" -- the way to turn it off
     * now that an absent key defaults.  Empty is spelled two ways: a
     * quoted "" is the empty string (YAML 1.2, and yaml-glib since
     * 1fca2ba) while a bare `persist_dir:` is null, which the reader
     * returns as NULL just as it does for an absent key -- so that case
     * is told apart through has_member.  Before yaml-glib read "" as
     * null, only the second check was needed, and once it stopped, the
     * documented way to turn persistence off turned it on.
     */
    if (raw != NULL && raw[0] == '\0')
        return NULL;

    if (raw == NULL)
    {
        if (session != NULL
            && yaml_mapping_has_member(session, "persist_dir"))
            return NULL;

        /*
         * Otherwise default rather than leave it unset.  Unset does not
         * mean "do not persist" anywhere in the code that reads this:
         * the session manager and the message tracker both go on
         * attempting saves and fail each one with "No persist_dir
         * configured", so an absent key bought a warning per save and no
         * saved sessions.  Somewhere sensible under XDG is what every
         * caller wanted.
         */
        self->session_persist_dir =
            g_build_filename(g_get_user_state_dir(), "libreclaw",
                             "sessions", NULL);
        return self->session_persist_dir;
    }

    self->session_persist_dir = expand_tilde(raw);
    return self->session_persist_dir;
}

/*
 * lc_config_set_session_persist_dir:
 * @self: an #LcConfig
 * @dir: (nullable): directory for session persistence, or %NULL to unset
 *
 * Overrides the "persist_dir" the config file supplies.
 *
 * For an embedder that has its own idea of where state belongs.  cmacs,
 * for one, keeps everything under the XDG state directory and should not
 * need a libreclaw config file just to say so -- without this the only
 * way to configure persistence was a YAML key, and leaving it out made
 * every session save fail with a warning.
 *
 * A leading tilde is expanded, as it is for the config-file value.
 */
void
lc_config_set_session_persist_dir(LcConfig *self, const gchar *dir)
{
    g_return_if_fail(LC_IS_CONFIG(self));

    g_clear_pointer(&self->session_persist_dir, g_free);
    if (dir != NULL && dir[0] != '\0')
        self->session_persist_dir = expand_tilde(dir);
}

/* ---- Database section ---- */

/*
 * lc_config_get_database_provider:
 * @self: an #LcConfig
 *
 * Returns the database provider type from the "database" config
 * section. Recognized values are "sqlite" (default) and "postgres".
 *
 * Returns: (transfer none): the provider string (never %NULL)
 */
const gchar *
lc_config_get_database_provider(LcConfig *self)
{
    YamlMapping *db_section;
    const gchar *raw;

    g_return_val_if_fail(LC_IS_CONFIG(self), "sqlite");
    if (self->root == NULL)
        return "sqlite";

    if (self->database_provider != NULL)
        return self->database_provider;

    db_section = yaml_mapping_get_mapping_member(self->root, "database");
    if (db_section == NULL)
        return "sqlite";

    raw = yaml_mapping_get_string_member(db_section, "provider");
    if (raw == NULL)
        return "sqlite";

    self->database_provider = g_strdup(raw);
    return self->database_provider;
}

/*
 * lc_config_get_database_credentials_file:
 * @self: an #LcConfig
 *
 * Returns the path to the database credentials file from the
 * "database" config section, with tilde expansion applied.
 *
 * Returns: (transfer none) (nullable): the credentials file path
 */
const gchar *
lc_config_get_database_credentials_file(LcConfig *self)
{
    YamlMapping *db_section;
    const gchar *raw;

    g_return_val_if_fail(LC_IS_CONFIG(self), NULL);
    if (self->root == NULL)
        return NULL;

    if (self->database_credentials_file != NULL)
        return self->database_credentials_file;

    db_section = yaml_mapping_get_mapping_member(self->root, "database");
    if (db_section == NULL)
        return NULL;

    raw = yaml_mapping_get_string_member(db_section, "credentials_file");
    if (raw == NULL)
        return NULL;

    self->database_credentials_file = expand_tilde(raw);
    return self->database_credentials_file;
}

/*
 * lc_config_get_routing_mode:
 * @self: an #LcConfig
 *
 * Retrieves the "routing_mode" string from the "session" section.
 * Recognized values are "sender-room", "room" and "agent" -- the
 * #LcRoutingMode nicknames -- plus "sender_room", the spelling this
 * key documented before the nicknames existed.  Defaults to
 * LC_ROUTING_MODE_SENDER_ROOM if not present or unrecognized.
 *
 * Returns: the #LcRoutingMode value
 */
LcRoutingMode
lc_config_get_routing_mode(LcConfig *self)
{
    YamlMapping *session;
    const gchar *raw;

    g_return_val_if_fail(LC_IS_CONFIG(self), LC_ROUTING_MODE_SENDER_ROOM);
    if (self->root == NULL)
        return LC_ROUTING_MODE_SENDER_ROOM;

    session = yaml_mapping_get_mapping_member(self->root, "session");
    if (session == NULL)
        return LC_ROUTING_MODE_SENDER_ROOM;

    raw = yaml_mapping_get_string_member(session, "routing_mode");
    if (raw == NULL)
        return LC_ROUTING_MODE_SENDER_ROOM;

    if (g_str_equal(raw, "room"))
        return LC_ROUTING_MODE_ROOM;

    if (g_str_equal(raw, "agent"))
        return LC_ROUTING_MODE_AGENT;

    /*
     * Both spellings, deliberately.  The underscore form is what this
     * key documented first; the hyphen form is the enum's own nickname,
     * which is what a downstream config generator walking
     * lc_routing_mode_get_type() emits.  Accepting only one of them
     * turns the other into a warning that silently reverts the mode.
     */
    if (g_str_equal(raw, "sender_room") || g_str_equal(raw, "sender-room"))
        return LC_ROUTING_MODE_SENDER_ROOM;

    g_warning("session.routing_mode: unknown value '%s', "
              "defaulting to 'sender_room' (recognized: sender-room, "
              "room, agent)", raw);
    return LC_ROUTING_MODE_SENDER_ROOM;
}

/**
 * parse_hooks_sequence:
 * @hooks_map: the "hooks" YamlMapping
 * @key: the hook point key (e.g. "session_start")
 *
 * Helper that reads a YAML sequence at @key within @hooks_map and
 * converts it to a %NULL-terminated string array.
 *
 * Returns: (transfer full) (nullable): a newly allocated GStrv, or %NULL
 */
static GStrv
parse_hooks_sequence(
    YamlMapping *hooks_map,
    const gchar *key
){
    YamlSequence *seq;
    guint         len;
    guint         i;
    GStrv         result;

    seq = yaml_mapping_get_sequence_member(hooks_map, key);
    if (seq == NULL)
        return NULL;

    len = yaml_sequence_get_length(seq);
    result = g_new0(gchar *, len + 1);

    for (i = 0; i < len; i++) {
        YamlNode    *node;
        const gchar *val;

        node = yaml_sequence_get_element(seq, i);
        val  = yaml_node_get_string(node);
        result[i] = g_strdup(val);
    }
    result[len] = NULL;

    return result;
}

/*
 * lc_config_get_hooks:
 * @self: an #LcConfig
 *
 * Parses the top-level "hooks" section from the configuration and
 * builds an #LcHooks object. The hooks section must have
 * "enabled: true" to be active. If the section is missing or
 * disabled, returns %NULL.
 *
 * YAML format:
 *   hooks:
 *     enabled: true
 *     session_start:
 *       - "echo bootstrap"
 *     pre_receive:
 *       - "echo pre"
 *     post_receive:
 *       - "echo post"
 *     pre_prompt:
 *       - "echo before-ai"
 *     post_prompt:
 *       - "echo after-ai"
 *
 * Returns: (transfer none) (nullable): the parsed #LcHooks, or %NULL
 */
LcHooks *
lc_config_get_hooks(LcConfig *self)
{
    YamlMapping *hooks_map;
    const gchar *enabled_str;
    GStrv        cmds;

    g_return_val_if_fail(LC_IS_CONFIG(self), NULL);
    if (self->root == NULL)
        return NULL;

    /* return cached value */
    if (self->hooks != NULL)
        return self->hooks;

    hooks_map = yaml_mapping_get_mapping_member(self->root, "hooks");
    if (hooks_map == NULL)
        return NULL;

    /* Check enabled flag -- defaults to false if missing */
    enabled_str = yaml_mapping_get_string_member(hooks_map, "enabled");
    if (enabled_str == NULL)
        return NULL;

    if (g_ascii_strcasecmp(enabled_str, "true") != 0 &&
        g_ascii_strcasecmp(enabled_str, "yes") != 0  &&
        !g_str_equal(enabled_str, "1"))
    {
        return NULL;
    }

    self->hooks = lc_hooks_new();

    /* A bound on each command (VENTURE #712): post_receive holds its
     * session's later messages until it answers, so a hook that never
     * exits must not hold them for ever.  0 means no limit; absent or
     * negative keeps the default. */
    if (yaml_mapping_has_member(hooks_map, "timeout_seconds")) {
        gint64 tmo;

        tmo = yaml_mapping_get_int_member(hooks_map, "timeout_seconds");
        if (tmo >= 0)
            lc_hooks_set_timeout_seconds(self->hooks,
                                         (guint)MIN(tmo, (gint64)86400));
        else
            g_warning("hooks.timeout_seconds: %" G_GINT64_FORMAT
                      " is negative; keeping %u", tmo,
                      (guint)LC_HOOKS_DEFAULT_TIMEOUT_SECONDS);
    }

    /* Parse each hook point */
    cmds = parse_hooks_sequence(hooks_map, "session_start");
    if (cmds != NULL) {
        lc_hooks_set_commands(self->hooks, LC_HOOK_SESSION_START, cmds);
        g_strfreev(cmds);
    }

    cmds = parse_hooks_sequence(hooks_map, "pre_receive");
    if (cmds != NULL) {
        lc_hooks_set_commands(self->hooks, LC_HOOK_PRE_RECEIVE, cmds);
        g_strfreev(cmds);
    }

    cmds = parse_hooks_sequence(hooks_map, "post_receive");
    if (cmds != NULL) {
        lc_hooks_set_commands(self->hooks, LC_HOOK_POST_RECEIVE, cmds);
        g_strfreev(cmds);
    }

    cmds = parse_hooks_sequence(hooks_map, "pre_prompt");
    if (cmds != NULL) {
        lc_hooks_set_commands(self->hooks, LC_HOOK_PRE_PROMPT, cmds);
        g_strfreev(cmds);
    }

    cmds = parse_hooks_sequence(hooks_map, "post_prompt");
    if (cmds != NULL) {
        lc_hooks_set_commands(self->hooks, LC_HOOK_POST_PROMPT, cmds);
        g_strfreev(cmds);
    }

    cmds = parse_hooks_sequence(hooks_map, "compaction");
    if (cmds != NULL) {
        lc_hooks_set_commands(self->hooks, LC_HOOK_COMPACTION, cmds);
        g_strfreev(cmds);
    }

    cmds = parse_hooks_sequence(hooks_map, "pre_stt");
    if (cmds != NULL) {
        lc_hooks_set_commands(self->hooks, LC_HOOK_PRE_STT, cmds);
        g_strfreev(cmds);
    }

    cmds = parse_hooks_sequence(hooks_map, "post_stt");
    if (cmds != NULL) {
        lc_hooks_set_commands(self->hooks, LC_HOOK_POST_STT, cmds);
        g_strfreev(cmds);
    }

    cmds = parse_hooks_sequence(hooks_map, "pre_tts");
    if (cmds != NULL) {
        lc_hooks_set_commands(self->hooks, LC_HOOK_PRE_TTS, cmds);
        g_strfreev(cmds);
    }

    cmds = parse_hooks_sequence(hooks_map, "post_tts");
    if (cmds != NULL) {
        lc_hooks_set_commands(self->hooks, LC_HOOK_POST_TTS, cmds);
        g_strfreev(cmds);
    }

    /* ---- Per-channel overrides (Since 0.21.0) ----
     *
     * The optional "channels:" subsection lets users register
     * per-channel-type hook overrides.  Each key under "channels:"
     * is a channel id; matching is exact, with a fallback to the
     * substring up to the first ':' (so a key of "bridge" matches
     * the per-instance ids like "bridge:cmacs-zach:1" that
     * LcBridgeChannel produces).  See lc_hooks_resolve_commands().
     *
     * YAML shape:
     *   hooks:
     *     enabled: true
     *     pre_receive: ["echo global"]
     *     channels:
     *       matrix:
     *         pre_receive: ["echo matrix-only"]
     *       bridge:
     *         post_prompt: ["echo bridge response landed"]
     */
    {
        YamlMapping *channels_map;

        channels_map = yaml_mapping_get_mapping_member(hooks_map,
                                                       "channels");
        if (channels_map != NULL)
        {
            gsize      nkeys;
            gsize      i;
            /* Pair each YAML hook-point key to its enum value so we
             * can iterate the table instead of repeating 11 lookups
             * per channel. */
            static const struct {
                const gchar *name;
                LcHookPoint  point;
            } HOOK_POINTS[] = {
                { "session_start", LC_HOOK_SESSION_START },
                { "pre_receive",   LC_HOOK_PRE_RECEIVE   },
                { "post_receive",  LC_HOOK_POST_RECEIVE  },
                { "pre_prompt",    LC_HOOK_PRE_PROMPT    },
                { "post_prompt",   LC_HOOK_POST_PROMPT   },
                { "compaction",    LC_HOOK_COMPACTION    },
                { "pre_stt",       LC_HOOK_PRE_STT       },
                { "post_stt",      LC_HOOK_POST_STT      },
                { "pre_tts",       LC_HOOK_PRE_TTS       },
                { "post_tts",      LC_HOOK_POST_TTS      },
                { "guardian",      LC_HOOK_GUARDIAN      }
            };

            nkeys = yaml_mapping_get_size(channels_map);
            for (i = 0; i < nkeys; i++)
            {
                const gchar *channel_id;
                YamlMapping *chan_block;
                gsize        j;

                channel_id = yaml_mapping_get_key(channels_map,
                                                   (guint)i);
                if (channel_id == NULL || channel_id[0] == '\0')
                    continue;

                chan_block = yaml_mapping_get_mapping_member(channels_map,
                                                              channel_id);
                if (chan_block == NULL)
                    continue;

                for (j = 0; j < G_N_ELEMENTS(HOOK_POINTS); j++)
                {
                    GStrv chan_cmds;

                    chan_cmds = parse_hooks_sequence(chan_block,
                                                      HOOK_POINTS[j].name);
                    if (chan_cmds != NULL)
                    {
                        lc_hooks_set_channel_commands(self->hooks,
                            channel_id,
                            HOOK_POINTS[j].point,
                            chan_cmds);
                        g_strfreev(chan_cmds);
                    }
                }
            }
        }
    }

    return self->hooks;
}

/* ---- Channel section ---- */

/**
 * get_channel_mapping:
 * @self: an #LcConfig
 * @channel_id: identifier of the channel (e.g. "matrix", "local")
 *
 * Helper that navigates root -> "channels" -> @channel_id to
 * retrieve the per-channel mapping.
 *
 * Returns: (transfer none) (nullable): the channel's YamlMapping
 */
static YamlMapping *
get_channel_mapping(
    LcConfig    *self,
    const gchar *channel_id
){
    YamlMapping *channels;

    if (self->root == NULL)
        return NULL;

    channels = yaml_mapping_get_mapping_member(self->root, "channels");
    if (channels == NULL)
        return NULL;

    return yaml_mapping_get_mapping_member(channels, channel_id);
}

/*
 * lc_config_get_channel_enabled:
 * @self: an #LcConfig
 * @channel_id: identifier of the channel
 *
 * Checks whether the specified channel has "enabled: true" in the
 * configuration. A missing channel or missing key returns %FALSE.
 *
 * Returns: %TRUE if the channel is enabled
 */
gboolean
lc_config_get_channel_enabled(
    LcConfig    *self,
    const gchar *channel_id
){
    YamlMapping *ch;
    const gchar *val;

    g_return_val_if_fail(LC_IS_CONFIG(self), FALSE);
    g_return_val_if_fail(channel_id != NULL, FALSE);

    ch = get_channel_mapping(self, channel_id);
    if (ch == NULL)
        return FALSE;

    val = yaml_mapping_get_string_member(ch, "enabled");
    if (val == NULL)
        return FALSE;

    return g_ascii_strcasecmp(val, "true") == 0 ||
           g_ascii_strcasecmp(val, "yes") == 0  ||
           g_str_equal(val, "1");
}

/*
 * lc_config_get_channel_string:
 * @self: an #LcConfig
 * @channel_id: identifier of the channel
 * @key: the configuration key to look up
 *
 * Retrieves a string value from a channel's configuration section.
 *
 * Returns: (transfer none) (nullable): the string value
 */
const gchar *
lc_config_get_channel_string(
    LcConfig    *self,
    const gchar *channel_id,
    const gchar *key
){
    YamlMapping *ch;

    g_return_val_if_fail(LC_IS_CONFIG(self), NULL);
    g_return_val_if_fail(channel_id != NULL, NULL);
    g_return_val_if_fail(key != NULL, NULL);

    ch = get_channel_mapping(self, channel_id);
    if (ch == NULL)
        return NULL;

    return yaml_mapping_get_string_member(ch, key);
}

/*
 * One warning per load for one reply_parts mistake.  config_clear()
 * drops the set, so a reload says it again.
 */
static void
reply_parts_warn(LcConfig *self, const gchar *key, const gchar *text)
{
    if (self->reply_parts_warned == NULL)
        self->reply_parts_warned = g_hash_table_new_full(
            g_str_hash, g_str_equal, g_free, NULL);

    if (g_hash_table_contains(self->reply_parts_warned, key))
        return;

    g_hash_table_add(self->reply_parts_warned, g_strdup(key));
    g_warning("%s", text);
}

static LcReplyParts
reply_parts_parse(LcConfig *self, const gchar *where, const gchar *value)
{
    g_autofree gchar *key = NULL;
    g_autofree gchar *text = NULL;

    if (value == NULL || value[0] == '\0' || g_strcmp0(value, "end") == 0)
        return LC_REPLY_PARTS_END;

    if (g_strcmp0(value, "live") == 0)
        return LC_REPLY_PARTS_LIVE;

    if (g_strcmp0(value, "last") == 0)
        return LC_REPLY_PARTS_LAST;

    key = g_strdup_printf("unknown:%s", where);
    text = g_strdup_printf(
        "reply_parts '%s' at %s is unknown; sending every part at the end",
        value, where);
    reply_parts_warn(self, key, text);

    return LC_REPLY_PARTS_END;
}

/* A Matrix room's reply_parts, or NULL when the room lists none. */
static const gchar *
reply_parts_room_value(LcConfig *self, const gchar *room_id)
{
    YamlMapping *ch;
    YamlSequence *seq;
    guint len;
    guint i;

    if (room_id == NULL)
        return NULL;

    ch = get_channel_mapping(self, "matrix");
    if (ch == NULL)
        return NULL;

    seq = yaml_mapping_get_sequence_member(ch, "rooms");
    if (seq == NULL)
        return NULL;

    len = yaml_sequence_get_length(seq);

    for (i = 0; i < len; i++) {
        YamlNode *node;
        YamlMapping *entry;
        const gchar *id;

        node = yaml_sequence_get_element(seq, i);
        if (yaml_node_get_node_type(node) != YAML_NODE_MAPPING)
            continue;

        entry = yaml_node_get_mapping(node);
        id = yaml_mapping_get_string_member(entry, "room_id");

        if (g_strcmp0(id, room_id) != 0)
            continue;

        if (yaml_mapping_get_member(entry, "reply_parts") == NULL)
            return NULL;

        return yaml_mapping_get_string_member(entry, "reply_parts");
    }

    return NULL;
}

LcReplyParts
lc_config_get_reply_parts(
    LcConfig    *self,
    const gchar *channel_id,
    const gchar *room_id
){
    const gchar *value;
    g_autofree gchar *where = NULL;

    g_return_val_if_fail(LC_IS_CONFIG(self), LC_REPLY_PARTS_END);
    g_return_val_if_fail(channel_id != NULL, LC_REPLY_PARTS_END);

    /*
     * Each part of a clawtilla reply wakes the agent that asked
     * (clawtilla #135).  The key is refused, and the channel stays as
     * it is.
     */
    if (g_strcmp0(channel_id, "clawtilla") == 0) {
        if (lc_config_get_channel_string(self, "clawtilla",
                                         "reply_parts") != NULL)
            reply_parts_warn(self, "clawtilla",
                "channels.clawtilla.reply_parts is ignored: each part "
                "would wake the agent that asked");

        return LC_REPLY_PARTS_END;
    }

    if (g_strcmp0(channel_id, "matrix") == 0) {
        value = reply_parts_room_value(self, room_id);

        if (value != NULL) {
            where = g_strdup_printf("channels.matrix room %s", room_id);
            return reply_parts_parse(self, where, value);
        }
    }

    value = lc_config_get_channel_string(self, channel_id, "reply_parts");
    where = g_strdup_printf("channels.%s.reply_parts", channel_id);

    return reply_parts_parse(self, where, value);
}

static void
reply_parts_wants_cb(
    YamlMapping *mapping,
    const gchar *member_name,
    YamlNode    *member_node,
    gpointer     user_data
){
    gboolean *wants = user_data;
    YamlMapping *ch;
    const gchar *value;
    YamlSequence *rooms;
    guint len;
    guint i;

    (void)mapping;

    if (*wants)
        return;

    if (member_node == NULL ||
        yaml_node_get_node_type(member_node) != YAML_NODE_MAPPING)
        return;

    if (g_strcmp0(member_name, "clawtilla") == 0)
        return;

    ch = yaml_node_get_mapping(member_node);
    value = yaml_mapping_get_string_member(ch, "reply_parts");

    if (g_strcmp0(value, "live") == 0 || g_strcmp0(value, "last") == 0) {
        *wants = TRUE;
        return;
    }

    if (g_strcmp0(member_name, "matrix") != 0)
        return;

    rooms = yaml_mapping_get_sequence_member(ch, "rooms");
    if (rooms == NULL)
        return;

    len = yaml_sequence_get_length(rooms);

    for (i = 0; i < len; i++) {
        YamlNode *node;
        YamlMapping *entry;
        const gchar *room_value;

        node = yaml_sequence_get_element(rooms, i);
        if (yaml_node_get_node_type(node) != YAML_NODE_MAPPING)
            continue;

        entry = yaml_node_get_mapping(node);
        room_value = yaml_mapping_get_string_member(entry, "reply_parts");

        if (g_strcmp0(room_value, "live") == 0 ||
            g_strcmp0(room_value, "last") == 0) {
            *wants = TRUE;
            return;
        }
    }
}

gboolean
lc_config_reply_parts_wants_early(LcConfig *self)
{
    YamlMapping *channels;
    gboolean wants = FALSE;

    g_return_val_if_fail(LC_IS_CONFIG(self), FALSE);

    if (self->root == NULL)
        return FALSE;

    channels = yaml_mapping_get_mapping_member(self->root, "channels");
    if (channels == NULL)
        return FALSE;

    yaml_mapping_foreach_member(channels, reply_parts_wants_cb, &wants);

    return wants;
}

/*
 * lc_config_get_channel_string_list:
 * @self: an #LcConfig
 * @channel_id: identifier of the channel
 * @key: the configuration key to look up
 *
 * Retrieves a sequence value from a channel's configuration and
 * converts it to a %NULL-terminated string array. The result is
 * cached internally.
 *
 * Returns: (transfer none) (nullable): a %NULL-terminated string array
 */
GStrv
lc_config_get_channel_string_list(
    LcConfig    *self,
    const gchar *channel_id,
    const gchar *key
){
    YamlMapping  *ch;
    YamlSequence *seq;
    guint         len;
    guint         i;
    GStrv         result;
    g_autofree gchar *cache_key = NULL;

    g_return_val_if_fail(LC_IS_CONFIG(self), NULL);
    g_return_val_if_fail(channel_id != NULL, NULL);
    g_return_val_if_fail(key != NULL, NULL);

    /* build a composite cache key "channel_id::key" */
    cache_key = g_strdup_printf("%s::%s", channel_id, key);

    /* check cache first */
    result = (GStrv)g_hash_table_lookup(self->channel_string_list_cache,
                                        cache_key);
    if (result != NULL)
        return result;

    ch = get_channel_mapping(self, channel_id);
    if (ch == NULL)
        return NULL;

    seq = yaml_mapping_get_sequence_member(ch, key);
    if (seq == NULL)
        return NULL;

    len    = yaml_sequence_get_length(seq);
    result = g_new0(gchar *, len + 1);

    for (i = 0; i < len; i++) {
        YamlNode    *node;
        const gchar *val;

        node = yaml_sequence_get_element(seq, i);
        val  = yaml_node_get_string(node);
        result[i] = g_strdup(val);
    }
    result[len] = NULL;

    /* transfer ownership of result into the cache */
    g_hash_table_insert(self->channel_string_list_cache,
                        g_strdup(cache_key), result);

    return result;
}

/*
 * lc_config_get_channel_boolean:
 * @self: an #LcConfig
 * @channel_id: identifier of the channel
 * @key: the configuration key to look up
 * @default_val: value to return if the key is not set
 *
 * Retrieves a boolean value from a channel's configuration section.
 * Interprets "true"/"yes"/"1" as %TRUE (case-insensitive).
 *
 * Returns: the boolean value, or @default_val if not set
 */
gboolean
lc_config_get_channel_boolean(
    LcConfig    *self,
    const gchar *channel_id,
    const gchar *key,
    gboolean     default_val
){
    YamlMapping *ch;
    const gchar *val;

    g_return_val_if_fail(LC_IS_CONFIG(self), default_val);
    g_return_val_if_fail(channel_id != NULL, default_val);
    g_return_val_if_fail(key != NULL, default_val);

    ch = get_channel_mapping(self, channel_id);
    if (ch == NULL)
        return default_val;

    val = yaml_mapping_get_string_member(ch, key);
    if (val == NULL)
        return default_val;

    if (g_ascii_strcasecmp(val, "true") == 0 ||
        g_ascii_strcasecmp(val, "yes") == 0  ||
        g_str_equal(val, "1"))
    {
        return TRUE;
    }

    if (g_ascii_strcasecmp(val, "false") == 0 ||
        g_ascii_strcasecmp(val, "no") == 0    ||
        g_str_equal(val, "0"))
    {
        return FALSE;
    }

    return default_val;
}

/*
 * lc_config_get_channel_int:
 * @self: an #LcConfig
 * @channel_id: identifier of the channel
 * @key: the configuration key to look up
 * @default_val: value to return if the key is not set
 *
 * Retrieves an integer value from a channel's configuration section.
 * If the key is not present, @default_val is returned.
 *
 * Returns: the integer value, or @default_val if not set
 */
gint
lc_config_get_channel_int(
    LcConfig    *self,
    const gchar *channel_id,
    const gchar *key,
    gint         default_val
){
    YamlMapping *ch;
    gint64       val;

    g_return_val_if_fail(LC_IS_CONFIG(self), default_val);
    g_return_val_if_fail(channel_id != NULL, default_val);
    g_return_val_if_fail(key != NULL, default_val);

    ch = get_channel_mapping(self, channel_id);
    if (ch == NULL)
        return default_val;

    if (!yaml_mapping_has_member(ch, key))
        return default_val;

    /*
     * Parsed here, whole and in range, rather than by
     * yaml_mapping_get_int_member(), which answers 0 for "2MB" or
     * "1048576.0" and was then cast to gint, so 3000000000 became
     * negative (VENTURE #909).  For the body caps 0 means no cap, so a
     * typo switched a pre-auth limit off in silence.  Anything that is
     * not an integer gint can hold is reported and the default kept.
     */
    {
        YamlNode    *node = yaml_mapping_get_member(ch, key);
        const gchar *text = NULL;
        g_autoptr(GError) error = NULL;

        if (node != NULL &&
            yaml_node_get_node_type(node) == YAML_NODE_SCALAR)
            text = yaml_node_get_string(node);

        if (text == NULL ||
            !g_ascii_string_to_signed(text, 10, G_MININT, G_MAXINT,
                                      &val, &error))
        {
            g_warning("Config: channels.%s.%s is not an integer from %d "
                      "to %d (%s); using %d",
                      channel_id, key, G_MININT, G_MAXINT,
                      error != NULL ? error->message : "not a scalar",
                      default_val);
            return default_val;
        }
    }
    return (gint)val;
}

/* ---- Plugin section ---- */

/**
 * get_plugin_mapping:
 * @self: an #LcConfig
 * @plugin_id: identifier of the plugin
 *
 * Helper that navigates root -> "plugins" -> @plugin_id to
 * retrieve the per-plugin mapping.
 *
 * Returns: (transfer none) (nullable): the plugin's YamlMapping
 */
static YamlMapping *
get_plugin_mapping(
    LcConfig    *self,
    const gchar *plugin_id
){
    YamlMapping *plugins;

    if (self->root == NULL)
        return NULL;

    plugins = yaml_mapping_get_mapping_member(self->root, "plugins");
    if (plugins == NULL)
        return NULL;

    return yaml_mapping_get_mapping_member(plugins, plugin_id);
}

/*
 * lc_config_get_plugins_enabled:
 * @self: an #LcConfig
 *
 * Checks whether plugins are enabled in the configuration.
 * If the "plugins" section exists and has "enabled: false", returns
 * %FALSE. Otherwise defaults to %TRUE.
 *
 * Returns: %TRUE if plugins are enabled
 */
gboolean
lc_config_get_plugins_enabled(LcConfig *self)
{
    YamlMapping *plugins;
    const gchar *val;

    g_return_val_if_fail(LC_IS_CONFIG(self), FALSE);
    if (self->root == NULL)
        return FALSE;

    plugins = yaml_mapping_get_mapping_member(self->root, "plugins");
    if (plugins == NULL)
        return FALSE;

    val = yaml_mapping_get_string_member(plugins, "enabled");
    if (val == NULL)
        return TRUE;

    return g_ascii_strcasecmp(val, "true") == 0 ||
           g_ascii_strcasecmp(val, "yes") == 0  ||
           g_str_equal(val, "1");
}

/*
 * lc_config_get_plugins_dirs:
 * @self: an #LcConfig
 *
 * Retrieves the "dirs" sequence from the "plugins" section and
 * converts it to a %NULL-terminated string array. Each path has
 * leading tildes expanded.
 *
 * Returns: (transfer none) (nullable): a %NULL-terminated string array
 */
GStrv
lc_config_get_plugins_dirs(LcConfig *self)
{
    YamlMapping  *plugins;
    YamlSequence *seq;
    guint         len;
    guint         i;

    g_return_val_if_fail(LC_IS_CONFIG(self), NULL);
    if (self->root == NULL)
        return NULL;

    /* return cached value */
    if (self->plugins_dirs != NULL)
        return self->plugins_dirs;

    plugins = yaml_mapping_get_mapping_member(self->root, "plugins");
    if (plugins == NULL)
        return NULL;

    seq = yaml_mapping_get_sequence_member(plugins, "dirs");
    if (seq == NULL)
        return NULL;

    len = yaml_sequence_get_length(seq);
    self->plugins_dirs = g_new0(gchar *, len + 1);

    for (i = 0; i < len; i++) {
        YamlNode    *node;
        const gchar *val;

        node = yaml_sequence_get_element(seq, i);
        val  = yaml_node_get_string(node);
        self->plugins_dirs[i] = expand_tilde(val);
    }
    self->plugins_dirs[len] = NULL;

    return self->plugins_dirs;
}

/*
 * lc_config_get_plugin_string:
 * @self: an #LcConfig
 * @plugin_id: identifier of the plugin
 * @key: the configuration key to look up
 *
 * Retrieves a string value from a plugin's configuration section.
 *
 * Returns: (transfer none) (nullable): the string value
 */
const gchar *
lc_config_get_plugin_string(
    LcConfig    *self,
    const gchar *plugin_id,
    const gchar *key
){
    YamlMapping *pl;

    g_return_val_if_fail(LC_IS_CONFIG(self), NULL);
    g_return_val_if_fail(plugin_id != NULL, NULL);
    g_return_val_if_fail(key != NULL, NULL);

    pl = get_plugin_mapping(self, plugin_id);
    if (pl == NULL)
        return NULL;

    return yaml_mapping_get_string_member(pl, key);
}

/*
 * lc_config_get_plugin_boolean:
 * @self: an #LcConfig
 * @plugin_id: identifier of the plugin
 * @key: the configuration key to look up
 * @default_val: value to return if the key is not set
 *
 * Retrieves a boolean value from a plugin's configuration section.
 * Interprets "true"/"yes"/"1" as %TRUE (case-insensitive).
 *
 * Returns: the boolean value, or @default_val if not set
 */
gboolean
lc_config_get_plugin_boolean(
    LcConfig    *self,
    const gchar *plugin_id,
    const gchar *key,
    gboolean     default_val
){
    YamlMapping *pl;
    const gchar *val;

    g_return_val_if_fail(LC_IS_CONFIG(self), default_val);
    g_return_val_if_fail(plugin_id != NULL, default_val);
    g_return_val_if_fail(key != NULL, default_val);

    pl = get_plugin_mapping(self, plugin_id);
    if (pl == NULL)
        return default_val;

    val = yaml_mapping_get_string_member(pl, key);
    if (val == NULL)
        return default_val;

    if (g_ascii_strcasecmp(val, "true") == 0 ||
        g_ascii_strcasecmp(val, "yes") == 0  ||
        g_str_equal(val, "1"))
    {
        return TRUE;
    }

    if (g_ascii_strcasecmp(val, "false") == 0 ||
        g_ascii_strcasecmp(val, "no") == 0    ||
        g_str_equal(val, "0"))
    {
        return FALSE;
    }

    return default_val;
}

/* ---- Cron section ---- */

/*
 * lc_config_get_cron_jobs:
 * @self: an #LcConfig
 *
 * Parses the "cron" sequence from the configuration and builds a
 * #GPtrArray of #LcCronJob objects. Each entry in the YAML sequence
 * is a mapping with keys: name, interval_seconds, payload_kind,
 * command (for shell) or prompt (for ai_prompt), enabled, and an
 * optional output sub-mapping (channel, room, thread).
 *
 * Invalid entries are skipped with a warning. Duplicate job names
 * are rejected.
 *
 * Returns: (transfer none) (element-type LcCronJob) (nullable): the
 *   array of cron jobs, or %NULL if none are configured
 */
GPtrArray *
lc_config_get_cron_jobs(LcConfig *self)
{
    YamlSequence *seq;
    guint         len;
    guint         i;

    g_return_val_if_fail(LC_IS_CONFIG(self), NULL);
    if (self->root == NULL)
        return NULL;

    /* return cached value */
    if (self->cron_jobs != NULL)
        return self->cron_jobs;

    seq = yaml_mapping_get_sequence_member(self->root, "cron");
    if (seq == NULL)
        return NULL;

    len = yaml_sequence_get_length(seq);
    self->cron_jobs = g_ptr_array_new_with_free_func(
        (GDestroyNotify)lc_cron_job_free
    );

    for (i = 0; i < len; i++) {
        YamlNode          *node;
        YamlMapping       *entry;
        const gchar       *name;
        gint64             interval;
        const gchar       *schedule;
        const gchar       *kind_str;
        LcCronPayloadKind  kind;
        const gchar       *payload;
        const gchar       *enabled_str;
        gboolean           enabled;
        const gchar       *out_channel = NULL;
        const gchar       *out_room    = NULL;
        const gchar       *out_thread  = NULL;
        YamlMapping       *output_map;
        gboolean           duplicate;
        guint              j;
        LcCronJob         *job;

        node = yaml_sequence_get_element(seq, i);
        if (yaml_node_get_node_type(node) != YAML_NODE_MAPPING) {
            g_warning("Cron entry %u: not a mapping, skipping", i);
            continue;
        }

        entry = yaml_node_get_mapping(node);

        name = yaml_mapping_get_string_member(entry, "name");
        if (name == NULL) {
            g_warning("Cron entry %u: missing 'name', skipping", i);
            continue;
        }

        /* Accept either interval_seconds (interval mode) or schedule
         * (5-field cron expression).  Exactly one must be set. */
        schedule = yaml_mapping_get_string_member(entry, "schedule");
        interval = yaml_mapping_get_int_member(entry, "interval_seconds");

        if (schedule == NULL && interval <= 0) {
            g_warning("Cron '%s': must specify either 'schedule' or a "
                      "positive 'interval_seconds', skipping", name);
            continue;
        }
        if (schedule != NULL && interval > 0) {
            g_warning("Cron '%s': 'schedule' and 'interval_seconds' are "
                      "mutually exclusive; using 'schedule'", name);
            interval = 0;
        }

        kind_str = yaml_mapping_get_string_member(entry, "payload_kind");
        kind     = parse_payload_kind(kind_str);

        /* Warn on unrecognized payload_kind values */
        if (kind_str != NULL &&
            !g_str_equal(kind_str, "shell_command") &&
            !g_str_equal(kind_str, "ai_prompt") &&
            !g_str_equal(kind_str, "report") &&
            !g_str_equal(kind_str, "thread_dump"))
        {
            g_warning("Cron '%s': unknown payload_kind '%s', "
                      "defaulting to shell_command",
                      name, kind_str);
        }

        /* pick the right payload key based on kind */
        if (kind == LC_CRON_PAYLOAD_THREAD_DUMP) {
            /* thread_dump is self-contained; pass empty string to satisfy
             * the non-null assertion in lc_cron_job_new(). */
            payload = "";
        } else if (kind == LC_CRON_PAYLOAD_AI_PROMPT) {
            payload = yaml_mapping_get_string_member(entry, "prompt");
        } else if (kind == LC_CRON_PAYLOAD_REPORT) {
            payload = yaml_mapping_get_string_member(entry, "template");
        } else {
            payload = yaml_mapping_get_string_member(entry, "command");
        }

        if (payload == NULL) {
            const gchar *key_name;
            if (kind == LC_CRON_PAYLOAD_AI_PROMPT)
                key_name = "prompt";
            else if (kind == LC_CRON_PAYLOAD_REPORT)
                key_name = "template";
            else
                key_name = "command";
            g_warning("Cron '%s': missing '%s' for payload_kind '%s', skipping",
                      name, key_name,
                      kind_str ? kind_str : "shell_command");
            continue;
        }

        /* "enabled" defaults to TRUE if not specified */
        enabled_str = yaml_mapping_get_string_member(entry, "enabled");
        if (enabled_str != NULL)
            enabled = (g_ascii_strcasecmp(enabled_str, "true") == 0 ||
                       g_ascii_strcasecmp(enabled_str, "yes") == 0  ||
                       g_str_equal(enabled_str, "1"));
        else
            enabled = TRUE;

        /* Parse optional output routing sub-mapping */
        output_map = yaml_mapping_get_mapping_member(entry, "output");
        if (output_map != NULL) {
            out_channel = yaml_mapping_get_string_member(output_map, "channel");
            out_room    = yaml_mapping_get_string_member(output_map, "room");
            out_thread  = yaml_mapping_get_string_member(output_map, "thread");
        }

        /* Parse suppress_heartbeat_ok (defaults to FALSE) */
        {
            const gchar *suppress_str;
            gboolean     suppress_ok = FALSE;

            suppress_str = yaml_mapping_get_string_member(
                entry, "suppress_heartbeat_ok");
            if (suppress_str != NULL) {
                suppress_ok =
                    (g_ascii_strcasecmp(suppress_str, "true") == 0 ||
                     g_ascii_strcasecmp(suppress_str, "yes") == 0  ||
                     g_str_equal(suppress_str, "1"));
            }

            /* Reject duplicate names */
            duplicate = FALSE;
            for (j = 0; j < self->cron_jobs->len; j++) {
                LcCronJob *existing = (LcCronJob *)g_ptr_array_index(
                    self->cron_jobs, j);
                if (g_str_equal(lc_cron_job_get_name(existing), name)) {
                    g_warning("Cron '%s': duplicate name (entry %u), skipping",
                              name, i);
                    duplicate = TRUE;
                    break;
                }
            }
            if (duplicate)
                continue;

            {
                const gchar *model_override;

                model_override = yaml_mapping_get_string_member(
                    entry, "model");

                job = lc_cron_job_new(name, (guint)interval, schedule,
                                      kind, payload,
                                      enabled, out_channel, out_room,
                                      out_thread, suppress_ok,
                                      model_override);
            }

            /*
             * One run at a time unless the job says otherwise; 0 is no
             * limit.  "cron" is a list, so there is no place in it for a
             * default of the operator's own.
             */
            {
                gint64 max_concurrent = 1;

                if (yaml_mapping_has_member(entry, "max_concurrent"))
                    max_concurrent = yaml_mapping_get_int_member(
                        entry, "max_concurrent");
                if (max_concurrent < 0) {
                    g_warning("Cron '%s': max_concurrent is negative, "
                              "using 1", name);
                    max_concurrent = 1;
                }
                lc_cron_job_set_max_concurrent(job, (guint)max_concurrent);
            }
            g_ptr_array_add(self->cron_jobs, job);
        }
    }

    return self->cron_jobs;
}

/* ---- Commands section ---- */

/*
 * lc_config_get_commands:
 * @self: an #LcConfig
 *
 * Parses the "commands" sequence from the configuration and builds a
 * #GPtrArray of #LcCommand objects. Each entry in the YAML sequence
 * is a mapping with keys: name, description (optional), payload_kind,
 * and command (for shell) or prompt (for ai_prompt).
 *
 * Invalid entries are skipped with a warning. Duplicate command names
 * are rejected.
 *
 * YAML format:
 *   commands:
 *     - name: "healthcheck"
 *       description: "Check service health"
 *       payload_kind: "shell_command"
 *       command: "systemctl --user is-active libreclaw.service"
 *     - name: "status"
 *       description: "Ask AI for a status report"
 *       payload_kind: "ai_prompt"
 *       prompt: "Give a brief status update on all systems"
 *
 * Returns: (transfer none) (element-type LcCommand) (nullable): the
 *   array of commands, or %NULL if none are configured
 */
GPtrArray *
lc_config_get_commands(LcConfig *self)
{
    YamlSequence *seq;
    guint         len;
    guint         i;

    g_return_val_if_fail(LC_IS_CONFIG(self), NULL);
    if (self->root == NULL)
        return NULL;

    /* return cached value */
    if (self->commands != NULL)
        return self->commands;

    seq = yaml_mapping_get_sequence_member(self->root, "commands");
    if (seq == NULL)
        return NULL;

    len = yaml_sequence_get_length(seq);
    self->commands = g_ptr_array_new_with_free_func(
        (GDestroyNotify)lc_command_free
    );

    for (i = 0; i < len; i++) {
        YamlNode          *node;
        YamlMapping       *entry;
        const gchar       *name;
        const gchar       *description;
        const gchar       *kind_str;
        LcCronPayloadKind  kind;
        const gchar       *payload;
        gboolean           duplicate;
        guint              j;
        LcCommand         *cmd;

        node = yaml_sequence_get_element(seq, i);
        if (yaml_node_get_node_type(node) != YAML_NODE_MAPPING) {
            g_warning("Command entry %u: not a mapping, skipping", i);
            continue;
        }

        entry = yaml_node_get_mapping(node);

        name = yaml_mapping_get_string_member(entry, "name");
        if (name == NULL) {
            g_warning("Command entry %u: missing 'name', skipping", i);
            continue;
        }

        description = yaml_mapping_get_string_member(entry, "description");

        kind_str = yaml_mapping_get_string_member(entry, "payload_kind");
        kind     = parse_payload_kind(kind_str);

        /* Warn on unrecognized payload_kind values */
        if (kind_str != NULL &&
            !g_str_equal(kind_str, "shell_command") &&
            !g_str_equal(kind_str, "ai_prompt") &&
            !g_str_equal(kind_str, "thread_dump"))
        {
            g_warning("Command '%s': unknown payload_kind '%s', "
                      "defaulting to shell_command",
                      name, kind_str);
        }

        /* pick the right payload key based on kind */
        if (kind == LC_CRON_PAYLOAD_THREAD_DUMP) {
            /* thread_dump is self-contained; pass empty string to satisfy
             * the non-null assertion in lc_command_new(). */
            payload = "";
        } else if (kind == LC_CRON_PAYLOAD_AI_PROMPT) {
            payload = yaml_mapping_get_string_member(entry, "prompt");
        } else {
            payload = yaml_mapping_get_string_member(entry, "command");
        }

        if (payload == NULL) {
            g_warning("Command '%s': missing '%s' for payload_kind '%s', "
                      "skipping",
                      name,
                      kind == LC_CRON_PAYLOAD_AI_PROMPT ? "prompt" : "command",
                      kind_str ? kind_str : "shell_command");
            continue;
        }

        /* Reject duplicate names */
        duplicate = FALSE;
        for (j = 0; j < self->commands->len; j++) {
            LcCommand *existing = (LcCommand *)g_ptr_array_index(
                self->commands, j);
            if (g_str_equal(lc_command_get_name(existing), name)) {
                g_warning("Command '%s': duplicate name (entry %u), skipping",
                          name, i);
                duplicate = TRUE;
                break;
            }
        }
        if (duplicate)
            continue;

        /* optional channels restriction */
        {
            YamlSequence *ch_seq;
            GStrv         ch_list = NULL;

            ch_seq = yaml_mapping_get_sequence_member(entry, "channels");
            if (ch_seq != NULL) {
                guint ch_len;
                guint ci;

                ch_len  = yaml_sequence_get_length(ch_seq);
                ch_list = g_new0(gchar *, ch_len + 1);

                for (ci = 0; ci < ch_len; ci++) {
                    YamlNode    *ch_node;
                    const gchar *ch_val;

                    ch_node = yaml_sequence_get_element(ch_seq, ci);
                    ch_val  = yaml_node_get_string(ch_node);
                    ch_list[ci] = g_strdup(ch_val);
                }
            }

            cmd = lc_command_new(name, description, kind, payload,
                                 (const gchar *const *)ch_list);
            g_strfreev(ch_list);
        }
        g_ptr_array_add(self->commands, cmd);
    }

    return self->commands;
}

/* ---- Bang passthrough rooms ---- */

/*
 * lc_config_get_bang_passthrough_rooms:
 * @self: an #LcConfig
 *
 * Returns the list of room IDs for which unrecognized `!`-prefixed
 * messages are forwarded to the AI instead of being dropped.
 * Reads from the top-level `allow_bang_passthrough` YAML sequence.
 * The result is cached internally.
 *
 * Returns: (transfer none) (nullable): a %NULL-terminated string
 *   array of room IDs, or %NULL if not configured
 */
GStrv
lc_config_get_bang_passthrough_rooms(LcConfig *self)
{
    YamlSequence *seq;
    guint         len;
    guint         i;

    g_return_val_if_fail(LC_IS_CONFIG(self), NULL);

    if (self->bang_passthrough_parsed)
        return self->bang_passthrough_rooms;

    self->bang_passthrough_parsed = TRUE;

    seq = yaml_mapping_get_sequence_member(self->root,
                                           "allow_bang_passthrough");
    if (seq == NULL)
        return NULL;

    len = yaml_sequence_get_length(seq);
    if (len == 0)
        return NULL;

    self->bang_passthrough_rooms = g_new0(gchar *, len + 1);

    for (i = 0; i < len; i++) {
        YamlNode    *node;
        const gchar *val;

        node = yaml_sequence_get_element(seq, i);
        val  = yaml_node_get_string(node);
        self->bang_passthrough_rooms[i] = g_strdup(val);
    }

    return self->bang_passthrough_rooms;
}

/* ---- Permission section ---- */

/**
 * parse_allowed_users:
 * @section: a YamlMapping containing a "command_allowed_users" sequence
 *
 * Helper that reads the "command_allowed_users" YAML sequence and
 * converts it to a %NULL-terminated string array.
 *
 * Returns: (transfer full) (nullable): a newly allocated GStrv
 */
static GStrv
parse_allowed_users(YamlMapping *section)
{
    YamlSequence *seq;
    guint         len;
    guint         i;
    GStrv         result;

    if (section == NULL)
        return NULL;

    seq = yaml_mapping_get_sequence_member(section, "command_allowed_users");
    if (seq == NULL)
        return NULL;

    len = yaml_sequence_get_length(seq);
    if (len == 0)
        return NULL;

    result = g_new0(gchar *, len + 1);

    for (i = 0; i < len; i++) {
        YamlNode    *node;
        const gchar *val;

        node = yaml_sequence_get_element(seq, i);
        val  = yaml_node_get_string(node);
        result[i] = g_strdup(val);
    }
    result[len] = NULL;

    return result;
}

GStrv
lc_config_get_session_command_allowed_users(LcConfig *self)
{
    YamlMapping *session;

    g_return_val_if_fail(LC_IS_CONFIG(self), NULL);

    if (self->session_allowed_parsed)
        return self->session_allowed_users;

    self->session_allowed_parsed = TRUE;

    if (self->root == NULL)
        return NULL;

    session = yaml_mapping_get_mapping_member(self->root, "session");
    self->session_allowed_users = parse_allowed_users(session);

    return self->session_allowed_users;
}

GStrv
lc_config_get_message_command_allowed_users(LcConfig *self)
{
    YamlMapping *messages;

    g_return_val_if_fail(LC_IS_CONFIG(self), NULL);

    if (self->message_allowed_parsed)
        return self->message_allowed_users;

    self->message_allowed_parsed = TRUE;

    if (self->root == NULL)
        return NULL;

    messages = yaml_mapping_get_mapping_member(self->root, "messages");
    self->message_allowed_users = parse_allowed_users(messages);

    return self->message_allowed_users;
}

GStrv
lc_config_get_subagent_command_allowed_users(LcConfig *self)
{
    YamlMapping *ai;
    YamlMapping *sa;

    g_return_val_if_fail(LC_IS_CONFIG(self), NULL);

    if (self->subagent_allowed_parsed)
        return self->subagent_allowed_users;

    self->subagent_allowed_parsed = TRUE;

    if (self->root == NULL)
        return NULL;

    ai = yaml_mapping_get_mapping_member(self->root, "ai");
    if (ai == NULL)
        return NULL;

    sa = yaml_mapping_get_mapping_member(ai, "subagent");
    self->subagent_allowed_users = parse_allowed_users(sa);

    return self->subagent_allowed_users;
}

/* ---- Skills execution (Since 0.24.0) ---- */

gboolean
lc_config_get_skills_execution_enabled(LcConfig *self)
{
    YamlMapping *skills;
    YamlMapping *exec;
    const gchar *val;

    g_return_val_if_fail(LC_IS_CONFIG(self), FALSE);
    if (self->root == NULL)
        return FALSE;

    skills = yaml_mapping_get_mapping_member(self->root, "skills");
    if (skills == NULL)
        return FALSE;

    exec = yaml_mapping_get_mapping_member(skills, "execution");
    if (exec == NULL)
        return FALSE;

    val = yaml_mapping_get_string_member(exec, "enabled");
    if (val == NULL)
        return FALSE;

    return g_ascii_strcasecmp(val, "true") == 0 ||
           g_ascii_strcasecmp(val, "yes")  == 0 ||
           g_str_equal(val, "1");
}

GStrv
lc_config_get_skills_command_allowed_users(LcConfig *self)
{
    YamlMapping *skills;

    g_return_val_if_fail(LC_IS_CONFIG(self), NULL);

    if (self->skills_allowed_parsed)
        return self->skills_allowed_users;

    self->skills_allowed_parsed = TRUE;

    if (self->root == NULL)
        return NULL;

    skills = yaml_mapping_get_mapping_member(self->root, "skills");
    self->skills_allowed_users = parse_allowed_users(skills);

    return self->skills_allowed_users;
}

/* ---- Model pricing (Since 0.24.0) ---- */

static void
model_price_free(gpointer data)
{
    LcConfigModelPrice *p = data;

    if (p == NULL)
        return;

    g_free(p->model);
    g_slice_free(LcConfigModelPrice, p);
}

/*
 * Reads a numeric member that may be written as a YAML float, an
 * integer, or a quoted string.  yaml-glib hands scalars back as
 * strings, so parse rather than assume a type.
 */
static gdouble
price_member_to_double(YamlMapping *m, const gchar *key, gboolean *found)
{
    const gchar *val;
    gchar       *end = NULL;
    gdouble      parsed;

    if (found != NULL)
        *found = FALSE;

    val = yaml_mapping_get_string_member(m, key);
    if (val == NULL || val[0] == '\0')
        return 0.0;

    parsed = g_ascii_strtod(val, &end);
    if (end == val)
        return 0.0;

    if (found != NULL)
        *found = TRUE;
    return parsed;
}

GPtrArray *
lc_config_get_model_prices(LcConfig *self)
{
    YamlMapping  *pricing;
    YamlSequence *models;
    guint         len;
    guint         i;

    g_return_val_if_fail(LC_IS_CONFIG(self), NULL);

    if (self->model_prices_parsed)
        return self->model_prices;

    self->model_prices_parsed = TRUE;

    if (self->root == NULL)
        return NULL;

    pricing = yaml_mapping_get_mapping_member(self->root, "pricing");
    if (pricing == NULL)
        return NULL;

    models = yaml_mapping_get_sequence_member(pricing, "models");
    if (models == NULL)
        return NULL;

    len = yaml_sequence_get_length(models);
    if (len == 0)
        return NULL;

    self->model_prices = g_ptr_array_new_with_free_func(model_price_free);

    for (i = 0; i < len; i++) {
        YamlNode           *node;
        YamlMapping        *m;
        LcConfigModelPrice *entry;
        const gchar        *name;
        const gchar        *free_val;
        gboolean            have_in = FALSE;
        gboolean            have_out = FALSE;
        gdouble             in_price;
        gdouble             out_price;

        node = yaml_sequence_get_element(models, i);
        if (node == NULL ||
            yaml_node_get_node_type(node) != YAML_NODE_MAPPING)
            continue;

        m    = yaml_node_get_mapping(node);
        name = yaml_mapping_get_string_member(m, "model");
        if (name == NULL || name[0] == '\0') {
            g_warning("pricing.models[%u] has no 'model' key; skipping", i);
            continue;
        }

        in_price  = price_member_to_double(m, "input_per_mtok",  &have_in);
        out_price = price_member_to_double(m, "output_per_mtok", &have_out);

        entry = g_slice_new0(LcConfigModelPrice);
        entry->model           = g_strdup(name);
        entry->input_per_mtok  = in_price;
        entry->output_per_mtok = out_price;

        free_val = yaml_mapping_get_string_member(m, "free");
        entry->is_free = (free_val != NULL) &&
            (g_ascii_strcasecmp(free_val, "true") == 0 ||
             g_ascii_strcasecmp(free_val, "yes")  == 0 ||
             g_str_equal(free_val, "1"));

        /* An entry with neither price nor an explicit free flag is
         * almost certainly a typo, and silently pricing it at zero
         * would understate spend.  Treat it as free but say so. */
        if (!entry->is_free && !have_in && !have_out) {
            g_warning("pricing.models[%u] ('%s') has no prices and is not "
                      "marked free; treating as free", i, name);
            entry->is_free = TRUE;
        }

        g_ptr_array_add(self->model_prices, entry);
    }

    return self->model_prices;
}

/* ---- Cost budget limits (Since 0.24.0) ---- */

static void
budget_limit_free(gpointer data)
{
    LcConfigBudgetLimit *b = data;

    if (b == NULL)
        return;

    g_free(b->channel);
    g_free(b->room);
    g_slice_free(LcConfigBudgetLimit, b);
}

/*
 * Reads "daily_limit_tokens" from a channel or room mapping.
 *
 * 0 means unlimited (the documented default), and is therefore
 * indistinguishable from "absent" — both leave the budget unset for
 * that scope, which is what LcCostBudget expects.
 */
static gint64
read_daily_limit(YamlMapping *m)
{
    const gchar *val;
    gchar       *end = NULL;
    gint64       parsed;

    if (m == NULL)
        return 0;

    val = yaml_mapping_get_string_member(m, "daily_limit_tokens");
    if (val == NULL || val[0] == '\0')
        return 0;

    parsed = g_ascii_strtoll(val, &end, 10);
    if (end == val || parsed < 0)
        return 0;

    return parsed;
}

typedef struct {
    GPtrArray   *out;
    const gchar *channel;
} RoomLimitCtx;

static void
collect_room_limit(YamlMapping *mapping,
                   const gchar *room_id,
                   YamlNode    *node,
                   gpointer     user_data)
{
    RoomLimitCtx        *ctx = user_data;
    LcConfigBudgetLimit *entry;
    gint64               limit;

    (void)mapping;

    if (node == NULL || yaml_node_get_node_type(node) != YAML_NODE_MAPPING)
        return;

    limit = read_daily_limit(yaml_node_get_mapping(node));
    if (limit <= 0)
        return;

    entry = g_slice_new0(LcConfigBudgetLimit);
    entry->channel           = g_strdup(ctx->channel);
    entry->room              = g_strdup(room_id);
    entry->daily_token_limit = limit;

    g_ptr_array_add(ctx->out, entry);
}

static void
collect_channel_limits(YamlMapping *mapping,
                       const gchar *channel_id,
                       YamlNode    *node,
                       gpointer     user_data)
{
    GPtrArray    *out = user_data;
    YamlMapping  *chan;
    YamlMapping  *rooms;
    gint64        limit;

    (void)mapping;

    if (node == NULL || yaml_node_get_node_type(node) != YAML_NODE_MAPPING)
        return;

    chan = yaml_node_get_mapping(node);

    /* Channel-wide limit, applying to every room without its own. */
    limit = read_daily_limit(chan);
    if (limit > 0) {
        LcConfigBudgetLimit *entry = g_slice_new0(LcConfigBudgetLimit);

        entry->channel           = g_strdup(channel_id);
        entry->room              = NULL;
        entry->daily_token_limit = limit;
        g_ptr_array_add(out, entry);
    }

    /* Per-room limits, which take precedence in LcCostBudget's lookup. */
    rooms = yaml_mapping_get_mapping_member(chan, "rooms");
    if (rooms != NULL) {
        RoomLimitCtx ctx;

        ctx.out     = out;
        ctx.channel = channel_id;
        yaml_mapping_foreach_member(rooms, collect_room_limit, &ctx);
    }
}

GPtrArray *
lc_config_get_budget_limits(LcConfig *self)
{
    YamlMapping *budget;

    g_return_val_if_fail(LC_IS_CONFIG(self), NULL);

    if (self->budget_limits_parsed)
        return self->budget_limits;

    self->budget_limits_parsed = TRUE;

    if (self->root == NULL)
        return NULL;

    budget = yaml_mapping_get_mapping_member(self->root, "cost_budget");
    if (budget == NULL)
        return NULL;

    self->budget_limits = g_ptr_array_new_with_free_func(budget_limit_free);

    yaml_mapping_foreach_member(budget, collect_channel_limits,
                                self->budget_limits);

    if (self->budget_limits->len == 0)
        g_clear_pointer(&self->budget_limits, g_ptr_array_unref);

    return self->budget_limits;
}

/* ---- Heartbeat section ---- */

#define LC_HEARTBEAT_DEFAULT_INTERVAL   (1800)
#define LC_HEARTBEAT_DEFAULT_FILE       "HEARTBEAT.md"
#define LC_HEARTBEAT_DEFAULT_PROMPT \
    "Review the HEARTBEAT.md file in your workspace. " \
    "Follow any instructions strictly. Do not infer or repeat " \
    "old tasks from prior conversations. If nothing needs " \
    "attention, reply with only: HEARTBEAT_OK"

/**
 * ensure_heartbeat_parsed:
 * @self: an #LcConfig
 *
 * Lazily parses the top-level "heartbeat" mapping from the YAML
 * config and caches the results. Safe to call multiple times --
 * parsing happens only once per config load.
 */
static void
ensure_heartbeat_parsed(LcConfig *self)
{
    YamlMapping *hb_map;
    YamlMapping *output_map;
    const gchar *raw;

    if (self->heartbeat_parsed)
        return;
    self->heartbeat_parsed = TRUE;

    if (self->root == NULL)
        return;

    hb_map = yaml_mapping_get_mapping_member(self->root, "heartbeat");
    if (hb_map == NULL)
        return;

    /* file: relative path to the heartbeat instructions file */
    raw = yaml_mapping_get_string_member(hb_map, "file");
    self->heartbeat_file = g_strdup(raw != NULL
        ? raw : LC_HEARTBEAT_DEFAULT_FILE);

    /* prompt: the template sent to the AI alongside file contents */
    raw = yaml_mapping_get_string_member(hb_map, "prompt");
    self->heartbeat_prompt = g_strdup(raw != NULL
        ? raw : LC_HEARTBEAT_DEFAULT_PROMPT);

    /* suppress_heartbeat_ok: defaults to TRUE for backward compat */
    raw = yaml_mapping_get_string_member(hb_map, "suppress_heartbeat_ok");
    if (raw != NULL) {
        self->heartbeat_suppress_ok =
            (g_ascii_strcasecmp(raw, "true") == 0 ||
             g_ascii_strcasecmp(raw, "yes") == 0  ||
             g_str_equal(raw, "1"));
    } else {
        self->heartbeat_suppress_ok = TRUE;
    }

    /* model: optional per-heartbeat AI model override */
    raw = yaml_mapping_get_string_member(hb_map, "model");
    self->heartbeat_model = g_strdup(raw);   /* NULL if not specified */

    /* schedule: optional 5-field cron expression; mutually exclusive with interval_seconds */
    raw = yaml_mapping_get_string_member(hb_map, "schedule");
    self->heartbeat_schedule = g_strdup(raw);   /* NULL if not specified */

    /* output: optional routing sub-mapping */
    output_map = yaml_mapping_get_mapping_member(hb_map, "output");
    if (output_map != NULL) {
        self->heartbeat_out_channel = g_strdup(
            yaml_mapping_get_string_member(output_map, "channel"));
        self->heartbeat_out_room = g_strdup(
            yaml_mapping_get_string_member(output_map, "room"));
        self->heartbeat_out_thread = g_strdup(
            yaml_mapping_get_string_member(output_map, "thread"));
    }
}

/* ---- Dashboard section ---- */

gboolean
lc_config_get_dashboard_enabled(LcConfig *self)
{
    YamlMapping *dash;
    const gchar *val;

    g_return_val_if_fail(LC_IS_CONFIG(self), FALSE);
    if (self->root == NULL)
        return FALSE;

    dash = yaml_mapping_get_mapping_member(self->root, "dashboard");
    if (dash == NULL)
        return FALSE;

    val = yaml_mapping_get_string_member(dash, "enabled");
    if (val == NULL)
        return FALSE;

    return g_ascii_strcasecmp(val, "true") == 0 ||
           g_ascii_strcasecmp(val, "yes") == 0  ||
           g_str_equal(val, "1");
}

guint
lc_config_get_dashboard_port(LcConfig *self)
{
    YamlMapping *dash;
    gint64       val;

    g_return_val_if_fail(LC_IS_CONFIG(self), 8484);
    if (self->root == NULL)
        return 8484;

    dash = yaml_mapping_get_mapping_member(self->root, "dashboard");
    if (dash == NULL)
        return 8484;

    val = yaml_mapping_get_int_member(dash, "port");
    return (val > 0 && val <= 65535) ? (guint)val : 8484;
}

const gchar *
lc_config_get_dashboard_bind_address(LcConfig *self)
{
    YamlMapping *dash;
    const gchar *val;

    g_return_val_if_fail(LC_IS_CONFIG(self), "127.0.0.1");
    if (self->root == NULL)
        return "127.0.0.1";

    dash = yaml_mapping_get_mapping_member(self->root, "dashboard");
    if (dash == NULL)
        return "127.0.0.1";

    val = yaml_mapping_get_string_member(dash, "bind_address");
    return (val != NULL && val[0] != '\0') ? val : "127.0.0.1";
}

GStrv
lc_config_get_dashboard_allowed_hosts(LcConfig *self)
{
    YamlMapping  *dash;
    YamlSequence *seq;
    GPtrArray    *out;
    guint         i;
    guint         len;

    g_return_val_if_fail(LC_IS_CONFIG(self), NULL);
    if (self->root == NULL)
        return NULL;
    dash = yaml_mapping_get_mapping_member(self->root, "dashboard");
    if (dash == NULL)
        return NULL;
    seq = yaml_mapping_get_sequence_member(dash, "allowed_hosts");
    if (seq == NULL)
        return NULL;

    out = g_ptr_array_new();
    len = yaml_sequence_get_length(seq);
    for (i = 0; i < len; i++) {
        const gchar *val = yaml_node_get_string(
            yaml_sequence_get_element(seq, i));

        if (val != NULL && val[0] != '\0')
            g_ptr_array_add(out, g_strdup(val));
    }
    g_ptr_array_add(out, NULL);
    return (GStrv)g_ptr_array_free(out, FALSE);
}

const gchar *
lc_config_get_dashboard_visualizer_path(LcConfig *self)
{
    YamlMapping *dash;
    const gchar *val;

    g_return_val_if_fail(LC_IS_CONFIG(self), NULL);
    if (self->root == NULL)
        return NULL;

    dash = yaml_mapping_get_mapping_member(self->root, "dashboard");
    if (dash == NULL)
        return NULL;

    val = yaml_mapping_get_string_member(dash, "visualizer_path");
    return (val != NULL && val[0] != '\0') ? val : NULL;
}

/* ---- API server section ---- */

static void
ensure_api_parsed(LcConfig *self)
{
    YamlMapping  *api_map;
    YamlSequence *alias_seq;
    const gchar  *raw;
    gint64        val;
    guint         i, n;

    if (self->api_parsed)
        return;
    self->api_parsed = TRUE;

    if (self->root == NULL)
        return;

    api_map = yaml_mapping_get_mapping_member(self->root, "api");
    if (api_map == NULL)
        return;

    /* enabled: boolean */
    raw = yaml_mapping_get_string_member(api_map, "enabled");
    self->api_enabled = (raw != NULL &&
        (g_ascii_strcasecmp(raw, "true") == 0 ||
         g_ascii_strcasecmp(raw, "yes") == 0  ||
         g_str_equal(raw, "1")));

    /* port: integer (default 8081) */
    val = yaml_mapping_get_int_member(api_map, "port");
    self->api_port = (val > 0 && val <= 65535) ? (guint)val : 8081;

    /* bind_address: string */
    raw = yaml_mapping_get_string_member(api_map, "bind_address");
    self->api_bind_address = g_strdup(
        (raw != NULL && raw[0] != '\0') ? raw : "127.0.0.1");

    /* credentials_file: nullable, tilde-expanded */
    raw = yaml_mapping_get_string_member(api_map, "credentials_file");
    if (raw != NULL && raw[0] != '\0') {
        if (raw[0] == '~' && raw[1] == '/') {
            const gchar *home = g_get_home_dir();
            self->api_credentials_file = g_build_filename(home, raw + 2, NULL);
        } else {
            self->api_credentials_file = g_strdup(raw);
        }
    }

    /* aliases: optional sequence of {name, channel, room} */
    alias_seq = yaml_mapping_get_sequence_member(api_map, "aliases");
    if (alias_seq != NULL) {
        n = yaml_sequence_get_length(alias_seq);
        self->api_aliases = g_ptr_array_new_with_free_func(
            (GDestroyNotify)lc_api_alias_free);

        for (i = 0; i < n; i++) {
            YamlMapping *entry;
            const gchar *name, *channel, *room;

            entry = yaml_sequence_get_mapping_element(alias_seq, i);
            if (entry == NULL)
                continue;

            name    = yaml_mapping_get_string_member(entry, "name");
            channel = yaml_mapping_get_string_member(entry, "channel");
            if (name == NULL || channel == NULL)
                continue;

            room = yaml_mapping_get_string_member(entry, "room");

            g_ptr_array_add(self->api_aliases,
                            lc_api_alias_new(name, channel, room));
        }

        if (self->api_aliases->len == 0)
            g_clear_pointer(&self->api_aliases, g_ptr_array_unref);
    }
}

gboolean
lc_config_get_api_enabled(LcConfig *self)
{
    g_return_val_if_fail(LC_IS_CONFIG(self), FALSE);
    ensure_api_parsed(self);
    return self->api_enabled;
}

guint
lc_config_get_api_port(LcConfig *self)
{
    g_return_val_if_fail(LC_IS_CONFIG(self), 8081);
    ensure_api_parsed(self);
    return self->api_port > 0 ? self->api_port : 8081;
}

const gchar *
lc_config_get_api_bind_address(LcConfig *self)
{
    g_return_val_if_fail(LC_IS_CONFIG(self), "127.0.0.1");
    ensure_api_parsed(self);
    return self->api_bind_address != NULL
        ? self->api_bind_address
        : "127.0.0.1";
}

const gchar *
lc_config_get_api_credentials_file(LcConfig *self)
{
    g_return_val_if_fail(LC_IS_CONFIG(self), NULL);
    ensure_api_parsed(self);
    return self->api_credentials_file;
}

GPtrArray *
lc_config_get_api_aliases(LcConfig *self)
{
    g_return_val_if_fail(LC_IS_CONFIG(self), NULL);
    ensure_api_parsed(self);
    return self->api_aliases;
}

/* ---- Bridge subsystem section (0.21.0+) ---- */

static void
ensure_bridge_parsed(LcConfig *self)
{
    YamlMapping *br_map;
    const gchar *raw;
    gint64       val;

    if (self->bridge_parsed)
        return;
    self->bridge_parsed = TRUE;

    if (self->root == NULL)
        return;

    br_map = yaml_mapping_get_mapping_member(self->root, "bridge");
    if (br_map == NULL)
        return;

    /* enabled: boolean */
    raw = yaml_mapping_get_string_member(br_map, "enabled");
    self->bridge_enabled = (raw != NULL &&
        (g_ascii_strcasecmp(raw, "true") == 0 ||
         g_ascii_strcasecmp(raw, "yes") == 0  ||
         g_str_equal(raw, "1")));

    /* port: integer (default 7077, the canonical bridge port) */
    val = yaml_mapping_get_int_member(br_map, "port");
    self->bridge_port = (val > 0 && val <= 65535) ? (guint)val : 7077;

    /* bind_address: string (default 127.0.0.1 — explicit opt-in
     * required for remote access). */
    raw = yaml_mapping_get_string_member(br_map, "bind_address");
    self->bridge_bind_address = g_strdup(
        (raw != NULL && raw[0] != '\0') ? raw : "127.0.0.1");

    /* path: WSS upgrade path (default /api/v1/bridge to keep the
     * URL stable with the existing client-side default). */
    raw = yaml_mapping_get_string_member(br_map, "path");
    self->bridge_path = g_strdup(
        (raw != NULL && raw[0] != '\0') ? raw : "/api/v1/bridge");

    /* max_connections: 0 = unlimited */
    val = yaml_mapping_get_int_member(br_map, "max_connections");
    self->bridge_max_connections = (val > 0) ? (guint)val : 0;

    /* credentials_file: nullable, tilde-expanded.  Same format as
     * the api server's credentials file (top-level `keys:` sequence
     * of {name, key, scopes, rate_limit?, allowed_ips?}). */
    raw = yaml_mapping_get_string_member(br_map, "credentials_file");
    if (raw != NULL && raw[0] != '\0')
    {
        if (raw[0] == '~' && raw[1] == '/')
        {
            const gchar *home = g_get_home_dir();
            self->bridge_credentials_file =
                g_build_filename(home, raw + 2, NULL);
        }
        else
        {
            self->bridge_credentials_file = g_strdup(raw);
        }
    }
}

/*
 * lc_config_get_bridge_enabled:
 * @self: an #LcConfig
 *
 * Checks whether the agent-bridge listener is enabled.  Off by
 * default.  When on, an #LcBridgeServer is started by #LcApp at the
 * configured bind address / port.
 *
 * Since: 0.21.0
 * Returns: %TRUE if enabled
 */
gboolean
lc_config_get_bridge_enabled(LcConfig *self)
{
    g_return_val_if_fail(LC_IS_CONFIG(self), FALSE);
    ensure_bridge_parsed(self);
    return self->bridge_enabled;
}

/*
 * lc_config_get_bridge_port:
 * @self: an #LcConfig
 *
 * Returns the bridge listener port.  Defaults to 7077.
 *
 * Since: 0.21.0
 */
guint
lc_config_get_bridge_port(LcConfig *self)
{
    g_return_val_if_fail(LC_IS_CONFIG(self), 7077);
    ensure_bridge_parsed(self);
    return self->bridge_port > 0 ? self->bridge_port : 7077;
}

/*
 * lc_config_get_bridge_bind_address:
 * @self: an #LcConfig
 *
 * Returns the bridge bind address.  Defaults to "127.0.0.1" —
 * opt in to "0.0.0.0" explicitly for remote access.
 *
 * Since: 0.21.0
 * Returns: (transfer none): the bind address
 */
const gchar *
lc_config_get_bridge_bind_address(LcConfig *self)
{
    g_return_val_if_fail(LC_IS_CONFIG(self), "127.0.0.1");
    ensure_bridge_parsed(self);
    return self->bridge_bind_address != NULL
        ? self->bridge_bind_address
        : "127.0.0.1";
}

/*
 * lc_config_get_bridge_path:
 * @self: an #LcConfig
 *
 * Returns the WSS upgrade path.  Defaults to "/api/v1/bridge".
 *
 * Since: 0.21.0
 * Returns: (transfer none): the path
 */
const gchar *
lc_config_get_bridge_path(LcConfig *self)
{
    g_return_val_if_fail(LC_IS_CONFIG(self), "/api/v1/bridge");
    ensure_bridge_parsed(self);
    return self->bridge_path != NULL
        ? self->bridge_path
        : "/api/v1/bridge";
}

/*
 * lc_config_get_bridge_max_connections:
 * @self: an #LcConfig
 *
 * Returns the hard cap on concurrent bridge connections, or 0 for
 * unlimited.
 *
 * Since: 0.21.0
 */
guint
lc_config_get_bridge_max_connections(LcConfig *self)
{
    g_return_val_if_fail(LC_IS_CONFIG(self), 0);
    ensure_bridge_parsed(self);
    return self->bridge_max_connections;
}

/*
 * lc_config_get_bridge_credentials_file:
 * @self: an #LcConfig
 *
 * Returns the path to the bridge credentials YAML file (same shape
 * as the API server's credentials file), with ~ expanded.  Keys in
 * this file must have @code{"bridge"} in their scope set.
 *
 * Since: 0.21.0
 * Returns: (transfer none) (nullable): the credentials file path
 */
const gchar *
lc_config_get_bridge_credentials_file(LcConfig *self)
{
    g_return_val_if_fail(LC_IS_CONFIG(self), NULL);
    ensure_bridge_parsed(self);
    return self->bridge_credentials_file;
}

/* ---- Heartbeat section ---- */

/*
 * lc_config_get_heartbeat_enabled:
 * @self: an #LcConfig
 *
 * Checks whether the heartbeat feature is enabled. The "heartbeat"
 * section must exist and have "enabled: true".
 *
 * Returns: %TRUE if the heartbeat is enabled
 */
gboolean
lc_config_get_heartbeat_enabled(LcConfig *self)
{
    YamlMapping *hb_map;
    const gchar *val;

    g_return_val_if_fail(LC_IS_CONFIG(self), FALSE);
    if (self->root == NULL)
        return FALSE;

    hb_map = yaml_mapping_get_mapping_member(self->root, "heartbeat");
    if (hb_map == NULL)
        return FALSE;

    val = yaml_mapping_get_string_member(hb_map, "enabled");
    if (val == NULL)
        return FALSE;

    return g_ascii_strcasecmp(val, "true") == 0 ||
           g_ascii_strcasecmp(val, "yes") == 0  ||
           g_str_equal(val, "1");
}

/*
 * lc_config_get_heartbeat_interval_seconds:
 * @self: an #LcConfig
 *
 * Returns the heartbeat interval in seconds. Defaults to 1800 (30
 * minutes) if not specified.
 *
 * Returns: the interval in seconds
 */
guint
lc_config_get_heartbeat_interval_seconds(LcConfig *self)
{
    YamlMapping *hb_map;
    gint64       val;

    g_return_val_if_fail(LC_IS_CONFIG(self), LC_HEARTBEAT_DEFAULT_INTERVAL);
    if (self->root == NULL)
        return LC_HEARTBEAT_DEFAULT_INTERVAL;

    hb_map = yaml_mapping_get_mapping_member(self->root, "heartbeat");
    if (hb_map == NULL)
        return LC_HEARTBEAT_DEFAULT_INTERVAL;

    val = yaml_mapping_get_int_member(hb_map, "interval_seconds");
    return (val > 0) ? (guint)val : LC_HEARTBEAT_DEFAULT_INTERVAL;
}

/*
 * lc_config_get_heartbeat_file:
 * @self: an #LcConfig
 *
 * Returns the heartbeat filename relative to the agent workspace.
 * Defaults to "HEARTBEAT.md".
 *
 * Returns: (transfer none): the filename string
 */
const gchar *
lc_config_get_heartbeat_file(LcConfig *self)
{
    g_return_val_if_fail(LC_IS_CONFIG(self), LC_HEARTBEAT_DEFAULT_FILE);
    ensure_heartbeat_parsed(self);
    return self->heartbeat_file != NULL
        ? self->heartbeat_file
        : LC_HEARTBEAT_DEFAULT_FILE;
}

/*
 * lc_config_get_heartbeat_prompt:
 * @self: an #LcConfig
 *
 * Returns the heartbeat prompt template. The file contents are
 * appended to this prompt when the heartbeat fires.
 *
 * Returns: (transfer none): the prompt string
 */
const gchar *
lc_config_get_heartbeat_prompt(LcConfig *self)
{
    g_return_val_if_fail(LC_IS_CONFIG(self), LC_HEARTBEAT_DEFAULT_PROMPT);
    ensure_heartbeat_parsed(self);
    return self->heartbeat_prompt != NULL
        ? self->heartbeat_prompt
        : LC_HEARTBEAT_DEFAULT_PROMPT;
}

/*
 * lc_config_get_heartbeat_suppress_ok:
 * @self: an #LcConfig
 *
 * Checks whether heartbeat responses starting with "HEARTBEAT_OK"
 * should be suppressed (logged but not forwarded to the output
 * channel). Defaults to %TRUE if not specified, preserving the
 * original hardcoded behavior.
 *
 * Returns: %TRUE if HEARTBEAT_OK suppression is enabled
 */
gboolean
lc_config_get_heartbeat_suppress_ok(LcConfig *self)
{
    g_return_val_if_fail(LC_IS_CONFIG(self), TRUE);
    ensure_heartbeat_parsed(self);
    return self->heartbeat_suppress_ok;
}

/*
 * lc_config_get_heartbeat_output_channel:
 * @self: an #LcConfig
 *
 * Returns the output channel ID for heartbeat responses, or %NULL
 * if results should only be logged.
 *
 * Returns: (transfer none) (nullable): the channel ID
 */
const gchar *
lc_config_get_heartbeat_output_channel(LcConfig *self)
{
    g_return_val_if_fail(LC_IS_CONFIG(self), NULL);
    ensure_heartbeat_parsed(self);
    return self->heartbeat_out_channel;
}

/*
 * lc_config_get_heartbeat_output_room:
 * @self: an #LcConfig
 *
 * Returns the output room for heartbeat responses, or %NULL.
 *
 * Returns: (transfer none) (nullable): the room ID
 */
const gchar *
lc_config_get_heartbeat_output_room(LcConfig *self)
{
    g_return_val_if_fail(LC_IS_CONFIG(self), NULL);
    ensure_heartbeat_parsed(self);
    return self->heartbeat_out_room;
}

/*
 * lc_config_get_heartbeat_output_thread:
 * @self: an #LcConfig
 *
 * Returns the output thread for heartbeat responses, or %NULL.
 *
 * Returns: (transfer none) (nullable): the thread ID
 */
const gchar *
lc_config_get_heartbeat_output_thread(LcConfig *self)
{
    g_return_val_if_fail(LC_IS_CONFIG(self), NULL);
    ensure_heartbeat_parsed(self);
    return self->heartbeat_out_thread;
}

/*
 * lc_config_get_heartbeat_schedule:
 * @self: an #LcConfig
 *
 * Returns the per-heartbeat cron schedule, or %NULL if the heartbeat
 * uses a fixed interval instead.
 *
 * Returns: (transfer none) (nullable): the 5-field cron expression
 */
const gchar *
lc_config_get_heartbeat_schedule(LcConfig *self)
{
    g_return_val_if_fail(LC_IS_CONFIG(self), NULL);
    ensure_heartbeat_parsed(self);
    return self->heartbeat_schedule;
}

/*
 * lc_config_get_heartbeat_model:
 * @self: an #LcConfig
 *
 * Returns the per-heartbeat model override, or %NULL if the heartbeat
 * should use the global model configured in the AI section.
 *
 * Returns: (transfer none) (nullable): the model identifier
 */
const gchar *
lc_config_get_heartbeat_model(LcConfig *self)
{
    g_return_val_if_fail(LC_IS_CONFIG(self), NULL);
    ensure_heartbeat_parsed(self);
    return self->heartbeat_model;
}

/* ---- Per-room configuration ---- */

/*
 * lc_config_get_matrix_room_configs:
 * @self: an #LcConfig
 *
 * Parses the channels.matrix.rooms YAML sequence as an array of
 * room config objects. Each element is a mapping with "room_id"
 * (required) and "model" (optional).
 *
 * Returns: (transfer none) (element-type LcRoomConfig) (nullable):
 *   a #GPtrArray of #LcRoomConfig, or %NULL if not configured
 */
/* ---- Smart routing configuration ---- */

/**
 * parse_bool_string:
 *
 * Parses "true"/"yes"/"1" as TRUE, everything else FALSE.
 */
static gboolean
parse_bool_string(const gchar *val)
{
    if (val == NULL)
        return FALSE;
    return g_ascii_strcasecmp(val, "true") == 0 ||
           g_ascii_strcasecmp(val, "yes")  == 0 ||
           g_str_equal(val, "1");
}

/**
 * parse_tier_mapping:
 *
 * Parses a profile mapping from a YAML mapping with keys
 * "simple", "moderate", "complex", "reasoning".
 */
static LcTierMapping *
parse_tier_mapping(YamlMapping *map)
{
    if (map == NULL)
        return NULL;

    return lc_tier_mapping_new(
        yaml_mapping_get_string_member(map, "simple"),
        yaml_mapping_get_string_member(map, "moderate"),
        yaml_mapping_get_string_member(map, "complex"),
        yaml_mapping_get_string_member(map, "reasoning"));
}

const LcRoutingConfig *
lc_config_get_routing_config(LcConfig *self)
{
    YamlMapping      *routing;
    YamlMapping      *profiles;
    YamlMapping      *scoring;
    LcRoutingConfig  *rc;

    g_return_val_if_fail(LC_IS_CONFIG(self), NULL);

    if (self->routing_parsed)
        return self->routing_config;
    self->routing_parsed = TRUE;

    if (self->root == NULL)
        return NULL;

    routing = yaml_mapping_get_mapping_member(self->root, "routing");
    if (routing == NULL)
        return NULL;

    rc = lc_routing_config_new();

    /* enabled (default false) */
    lc_routing_config_set_enabled(
        rc, parse_bool_string(
            yaml_mapping_get_string_member(routing, "enabled")));

    /* default_profile */
    lc_routing_config_set_default_profile(
        rc, lc_routing_profile_from_string(
            yaml_mapping_get_string_member(routing, "default_profile")));

    /* debug_output (default false) */
    lc_routing_config_set_debug_output(
        rc, parse_bool_string(
            yaml_mapping_get_string_member(routing, "debug_output")));

    /* profiles sub-mapping */
    profiles = yaml_mapping_get_mapping_member(routing, "profiles");
    if (profiles != NULL) {
        LcTierMapping *m;

        m = parse_tier_mapping(
            yaml_mapping_get_mapping_member(profiles, "eco"));
        if (m != NULL) {
            lc_routing_config_set_profile_mapping(rc, LC_ROUTING_PROFILE_ECO, m);
            lc_tier_mapping_free(m);
        }

        m = parse_tier_mapping(
            yaml_mapping_get_mapping_member(profiles, "auto"));
        if (m != NULL) {
            lc_routing_config_set_profile_mapping(rc, LC_ROUTING_PROFILE_AUTO, m);
            lc_tier_mapping_free(m);
        }

        m = parse_tier_mapping(
            yaml_mapping_get_mapping_member(profiles, "premium"));
        if (m != NULL) {
            lc_routing_config_set_profile_mapping(rc, LC_ROUTING_PROFILE_PREMIUM, m);
            lc_tier_mapping_free(m);
        }

        m = parse_tier_mapping(
            yaml_mapping_get_mapping_member(profiles, "free"));
        if (m != NULL) {
            lc_routing_config_set_profile_mapping(rc, LC_ROUTING_PROFILE_FREE, m);
            lc_tier_mapping_free(m);
        }
    }

    /* scorer overrides */
    scoring = yaml_mapping_get_mapping_member(routing, "scoring");
    if (scoring != NULL) {
        g_autoptr(AiScorerConfig) sc = ai_scorer_config_new_defaults();
        YamlMapping *boundaries;
        const gchar *val;

        boundaries = yaml_mapping_get_mapping_member(scoring, "tier_boundaries");
        if (boundaries != NULL) {
            const gchar *sm, *mc, *cr;
            sm = yaml_mapping_get_string_member(boundaries, "simple_medium");
            mc = yaml_mapping_get_string_member(boundaries, "medium_complex");
            cr = yaml_mapping_get_string_member(boundaries, "complex_reasoning");
            ai_scorer_config_set_tier_boundaries(
                sc,
                sm ? g_ascii_strtod(sm, NULL) : 0.0,
                mc ? g_ascii_strtod(mc, NULL) : 0.3,
                cr ? g_ascii_strtod(cr, NULL) : 0.5);
        }

        val = yaml_mapping_get_string_member(scoring, "confidence_threshold");
        if (val != NULL)
            ai_scorer_config_set_confidence_threshold(sc, g_ascii_strtod(val, NULL));

        val = yaml_mapping_get_string_member(scoring, "max_tokens_force_complex");
        if (val != NULL)
            ai_scorer_config_set_max_tokens_force_complex(sc, (guint)g_ascii_strtoull(val, NULL, 10));

        lc_routing_config_set_scorer_config(rc, sc);
    }

    self->routing_config = rc;
    return self->routing_config;
}

/* ---- Guardian configuration ---- */

static void
guardian_room_override_cb(YamlMapping *mapping,
                          const gchar *member_name,
                          YamlNode    *member_node,
                          gpointer     user_data)
{
    LcGuardianConfig *gc = (LcGuardianConfig *)user_data;
    YamlMapping      *room_map;
    const gchar      *ge_str;

    (void)mapping;

    if (member_name == NULL ||
        yaml_node_get_node_type(member_node) != YAML_NODE_MAPPING)
        return;

    room_map = yaml_node_get_mapping(member_node);
    ge_str   = yaml_mapping_get_string_member(room_map, "guardian_enabled");

    if (ge_str != NULL)
        lc_guardian_config_set_room_override(
            gc, member_name, parse_bool_string(ge_str));
}

static LcGuardianVerdict
guardian_severity_from_string(const gchar *str)
{
    if (str == NULL)
        return LC_GUARDIAN_VERDICT_WARN;
    if (g_ascii_strcasecmp(str, "block") == 0)
        return LC_GUARDIAN_VERDICT_BLOCK;
    if (g_ascii_strcasecmp(str, "warn") == 0)
        return LC_GUARDIAN_VERDICT_WARN;
    return LC_GUARDIAN_VERDICT_WARN;
}

const LcGuardianConfig *
lc_config_get_guardian_config(LcConfig *self)
{
    YamlMapping      *guardian;
    YamlMapping      *model_sec;
    YamlSequence     *constraints_seq;
    YamlSequence     *whitelist_seq;
    YamlMapping      *rooms_sec;
    LcGuardianConfig *gc;

    g_return_val_if_fail(LC_IS_CONFIG(self), NULL);

    if (self->guardian_parsed)
        return self->guardian_config;
    self->guardian_parsed = TRUE;

    if (self->root == NULL)
        return NULL;

    guardian = yaml_mapping_get_mapping_member(self->root, "guardian");
    if (guardian == NULL)
        return NULL;

    gc = lc_guardian_config_new();

    /* enabled (default false) */
    lc_guardian_config_set_enabled(
        gc, parse_bool_string(
            yaml_mapping_get_string_member(guardian, "enabled")));

    /* constraints sequence */
    constraints_seq = yaml_mapping_get_sequence_member(guardian, "constraints");
    if (constraints_seq != NULL) {
        guint len;
        guint ci;

        len = yaml_sequence_get_length(constraints_seq);
        for (ci = 0; ci < len; ci++) {
            YamlMapping  *cm;
            const gchar  *name;
            const gchar  *pattern;
            const gchar  *severity_str;
            const gchar  *priority_str;
            const gchar  *desc;
            GError       *err = NULL;
            LcGuardianConstraint *c;

            cm = yaml_sequence_get_mapping_element(constraints_seq, ci);
            if (cm == NULL)
                continue;

            name         = yaml_mapping_get_string_member(cm, "name");
            pattern      = yaml_mapping_get_string_member(cm, "pattern");
            severity_str = yaml_mapping_get_string_member(cm, "severity");
            priority_str = yaml_mapping_get_string_member(cm, "priority");
            desc         = yaml_mapping_get_string_member(cm, "description");

            if (name == NULL || pattern == NULL)
                continue;

            c = lc_guardian_constraint_new(
                name, pattern,
                guardian_severity_from_string(severity_str),
                priority_str != NULL ? (gint)g_ascii_strtoll(priority_str, NULL, 10) : 100,
                desc != NULL ? desc : name,
                &err);

            if (c != NULL) {
                GPtrArray *arr;
                arr = lc_guardian_config_get_constraints(gc);
                g_ptr_array_add(arr, c);
            } else {
                g_warning("Guardian: failed to compile constraint '%s': %s",
                          name, err ? err->message : "unknown");
                g_clear_error(&err);
            }
        }
    }

    /* model sub-section */
    model_sec = yaml_mapping_get_mapping_member(guardian, "model");
    if (model_sec != NULL) {
        const gchar *provider_str;
        const gchar *model_name;
        const gchar *sys_prompt;
        const gchar *timeout_str;

        lc_guardian_config_set_model_enabled(
            gc, parse_bool_string(
                yaml_mapping_get_string_member(model_sec, "enabled")));

        provider_str = yaml_mapping_get_string_member(model_sec, "provider");
        if (provider_str != NULL)
            lc_guardian_config_set_model_provider(
                gc, ai_provider_type_from_string(provider_str));

        model_name = yaml_mapping_get_string_member(model_sec, "model");
        if (model_name != NULL)
            lc_guardian_config_set_model_name(gc, model_name);

        sys_prompt = yaml_mapping_get_string_member(model_sec, "system_prompt");
        if (sys_prompt != NULL)
            lc_guardian_config_set_system_prompt(gc, sys_prompt);

        timeout_str = yaml_mapping_get_string_member(model_sec, "timeout");
        if (timeout_str != NULL)
            lc_guardian_config_set_timeout(
                gc, (guint)g_ascii_strtoull(timeout_str, NULL, 10));
    }

    /* override_whitelist */
    whitelist_seq = yaml_mapping_get_sequence_member(guardian, "override_whitelist");
    if (whitelist_seq != NULL) {
        guint   wlen;
        guint   wi;
        GPtrArray *wl;

        wlen = yaml_sequence_get_length(whitelist_seq);
        wl   = g_ptr_array_new();

        for (wi = 0; wi < wlen; wi++) {
            const gchar *uid;

            /* Borrowed: the setter takes its own copy (g_strdupv), so a
             * g_strdup() here leaked every entry -- caught by ASan. */
            uid = yaml_sequence_get_string_element(whitelist_seq, wi);
            if (uid != NULL)
                g_ptr_array_add(wl, (gpointer)uid);
        }

        g_ptr_array_add(wl, NULL);  /* NULL-terminate */
        lc_guardian_config_set_override_whitelist(
            gc, (GStrv)wl->pdata);
        g_ptr_array_unref(wl);
    }

    /* per-room overrides */
    rooms_sec = yaml_mapping_get_mapping_member(guardian, "rooms");
    if (rooms_sec != NULL) {
        yaml_mapping_foreach_member(rooms_sec,
            guardian_room_override_cb, gc);
    }

    self->guardian_config = gc;
    return self->guardian_config;
}

/* ---- Per-room configuration ---- */

GPtrArray *
lc_config_get_matrix_room_configs(LcConfig *self)
{
    YamlMapping  *ch;
    YamlSequence *seq;
    guint         len;
    guint         ri;

    g_return_val_if_fail(LC_IS_CONFIG(self), NULL);

    if (self->room_configs_parsed)
        return self->room_configs;

    self->room_configs_parsed = TRUE;

    ch = get_channel_mapping(self, "matrix");
    if (ch == NULL)
        return NULL;

    seq = yaml_mapping_get_sequence_member(ch, "rooms");
    if (seq == NULL)
        return NULL;

    len = yaml_sequence_get_length(seq);
    self->room_configs = g_ptr_array_new_with_free_func(
        (GDestroyNotify)lc_room_config_free);

    for (ri = 0; ri < len; ri++) {
        YamlNode    *node;
        YamlMapping *entry;
        const gchar *room_id;
        const gchar *model;

        node = yaml_sequence_get_element(seq, ri);
        if (yaml_node_get_node_type(node) != YAML_NODE_MAPPING) {
            g_warning("Room entry %u: not a mapping, skipping", ri);
            continue;
        }

        entry = yaml_node_get_mapping(node);

        room_id = yaml_mapping_get_string_member(entry, "room_id");
        if (room_id == NULL) {
            g_warning("Room entry %u: missing 'room_id', skipping", ri);
            continue;
        }

        model = yaml_mapping_get_string_member(entry, "model");

        {
            LcAudioConfig *room_audio = NULL;
            YamlNode      *audio_node;
            gboolean       progress_on;
            guint          progress_sec;
            gint64         interval;

            audio_node = yaml_mapping_get_member(entry, "audio");
            if (audio_node != NULL &&
                yaml_node_get_node_type(audio_node) == YAML_NODE_MAPPING)
            {
                room_audio = parse_audio_config_from_mapping(
                    yaml_node_get_mapping(audio_node));
            }

            /*
             * Progress messages: what the room says, else what the
             * channel does.  A fixed default here replaced the channel's
             * setting in every listed room (VENTURE #1076).
             */
            progress_on = yaml_mapping_get_member(entry,
                              "progress_enabled") != NULL
                          ? yaml_mapping_get_boolean_member(
                                entry, "progress_enabled")
                          : lc_config_get_channel_boolean(
                                self, "matrix", "progress_enabled", TRUE);
            interval = yaml_mapping_get_member(entry,
                           "progress_interval") != NULL
                       ? yaml_mapping_get_int_member(
                             entry, "progress_interval")
                       : lc_config_get_channel_int(
                             self, "matrix", "progress_interval", 300);
            /* Zero is the default, to LcRoomConfig. */
            progress_sec = (guint)CLAMP(interval, 0, (gint64)G_MAXINT);

            g_ptr_array_add(self->room_configs,
                            lc_room_config_new(room_id, model,
                                yaml_mapping_get_string_member(
                                    entry, "routing_profile"),
                                yaml_mapping_get_string_member(
                                    entry, "effort_level"),
                                room_audio,
                                progress_on,
                                progress_sec));
            if (room_audio != NULL)
                lc_audio_config_free(room_audio);
        }
    }

    return self->room_configs;
}

/* ---- Webhook endpoint configuration ---- */

/*
 * lc_config_get_webhook_endpoints:
 * @self: an #LcConfig
 *
 * Parses the channels.webhook.endpoints YAML sequence.
 *
 * Returns: (transfer none) (element-type LcWebhookEndpoint) (nullable):
 *   array of #LcWebhookEndpoint, or %NULL if not configured
 */
GPtrArray *
lc_config_get_webhook_endpoints(LcConfig *self)
{
    YamlMapping  *ch;
    YamlSequence *seq;
    guint         len;
    guint         i;

    g_return_val_if_fail(LC_IS_CONFIG(self), NULL);

    if (self->webhook_endpoints_parsed)
        return self->webhook_endpoints;

    self->webhook_endpoints_parsed = TRUE;

    ch = get_channel_mapping(self, "webhook");
    if (ch == NULL)
        return NULL;

    seq = yaml_mapping_get_sequence_member(ch, "endpoints");
    if (seq == NULL)
        return NULL;

    len = yaml_sequence_get_length(seq);
    self->webhook_endpoints = g_ptr_array_new_with_free_func(
        (GDestroyNotify)lc_webhook_endpoint_free);

    for (i = 0; i < len; i++) {
        YamlNode     *node;
        YamlMapping  *entry;
        const gchar  *name;
        const gchar  *path;
        const gchar  *mode;
        const gchar  *shell_command;
        const gchar  *prompt;
        const gchar  *credentials_file;
        YamlNode     *targets_node;
        YamlSequence *targets_seq;
        GPtrArray    *targets = NULL;
        guint         ti;
        guint         tlen;

        node = yaml_sequence_get_element(seq, i);
        if (yaml_node_get_node_type(node) != YAML_NODE_MAPPING) {
            g_warning("Webhook endpoint entry %u: not a mapping, skipping", i);
            continue;
        }

        entry = yaml_node_get_mapping(node);

        name = yaml_mapping_get_string_member(entry, "name");
        path = yaml_mapping_get_string_member(entry, "path");
        mode = yaml_mapping_get_string_member(entry, "mode");

        if (name == NULL || path == NULL || mode == NULL) {
            g_warning("Webhook endpoint entry %u: missing required field "
                      "(name/path/mode), skipping", i);
            continue;
        }

        shell_command    = yaml_mapping_get_string_member(entry, "shell_command");
        prompt           = yaml_mapping_get_string_member(entry, "prompt");
        credentials_file = yaml_mapping_get_string_member(entry, "credentials_file");

        /* Parse targets array */
        targets_node = yaml_mapping_get_member(entry, "targets");
        if (targets_node == NULL ||
            yaml_node_get_node_type(targets_node) != YAML_NODE_SEQUENCE)
        {
            g_warning("Webhook endpoint '%s': missing or invalid 'targets' array, "
                      "skipping", name);
            continue;
        }

        targets_seq = yaml_node_get_sequence(targets_node);
        tlen = yaml_sequence_get_length(targets_seq);
        if (tlen == 0) {
            g_warning("Webhook endpoint '%s': empty 'targets' array, skipping",
                      name);
            continue;
        }

        targets = g_ptr_array_new_with_free_func(
            (GDestroyNotify)lc_webhook_target_free);

        for (ti = 0; ti < tlen; ti++) {
            YamlNode     *tnode;
            YamlMapping  *tentry;
            const gchar  *channel;
            GPtrArray    *rooms = NULL;
            GPtrArray    *users = NULL;
            YamlNode     *arr_node;
            YamlSequence *arr_seq;
            guint         ai;
            guint         alen;

            tnode = yaml_sequence_get_element(targets_seq, ti);
            if (yaml_node_get_node_type(tnode) != YAML_NODE_MAPPING) {
                g_warning("Webhook endpoint '%s': target %u is not a mapping, "
                          "skipping", name, ti);
                continue;
            }

            tentry  = yaml_node_get_mapping(tnode);
            channel = yaml_mapping_get_string_member(tentry, "channel");
            if (channel == NULL) {
                g_warning("Webhook endpoint '%s': target %u missing 'channel', "
                          "skipping", name, ti);
                continue;
            }

            /* Parse rooms array */
            arr_node = yaml_mapping_get_member(tentry, "rooms");
            if (arr_node != NULL &&
                yaml_node_get_node_type(arr_node) == YAML_NODE_SEQUENCE)
            {
                arr_seq = yaml_node_get_sequence(arr_node);
                alen = yaml_sequence_get_length(arr_seq);
                if (alen > 0) {
                    rooms = g_ptr_array_new_with_free_func(g_free);
                    for (ai = 0; ai < alen; ai++) {
                        const gchar *s = yaml_node_get_string(
                            yaml_sequence_get_element(arr_seq, ai));
                        if (s != NULL)
                            g_ptr_array_add(rooms, g_strdup(s));
                    }
                }
            }

            /* Parse users array */
            arr_node = yaml_mapping_get_member(tentry, "users");
            if (arr_node != NULL &&
                yaml_node_get_node_type(arr_node) == YAML_NODE_SEQUENCE)
            {
                arr_seq = yaml_node_get_sequence(arr_node);
                alen = yaml_sequence_get_length(arr_seq);
                if (alen > 0) {
                    users = g_ptr_array_new_with_free_func(g_free);
                    for (ai = 0; ai < alen; ai++) {
                        const gchar *s = yaml_node_get_string(
                            yaml_sequence_get_element(arr_seq, ai));
                        if (s != NULL)
                            g_ptr_array_add(users, g_strdup(s));
                    }
                }
            }

            g_ptr_array_add(targets,
                            lc_webhook_target_new(channel, rooms, users));

            if (rooms != NULL)
                g_ptr_array_unref(rooms);
            if (users != NULL)
                g_ptr_array_unref(users);
        }

        if (targets->len > 0) {
            g_ptr_array_add(self->webhook_endpoints,
                            lc_webhook_endpoint_new(name, path, targets,
                                                    mode, shell_command,
                                                    prompt, credentials_file));
        } else {
            g_warning("Webhook endpoint '%s': no valid targets, skipping",
                      name);
        }

        g_ptr_array_unref(targets);
    }

    return self->webhook_endpoints;
}

/* ---- Audio configuration ---- */

/**
 * parse_audio_config_from_mapping:
 * @audio_map: YAML mapping for an "audio:" section
 *
 * Parses an audio config from a YAML mapping with optional stt and
 * tts sub-sections.
 *
 * Returns: (transfer full): a new #LcAudioConfig
 */
static GHashTable *
parse_options_mapping(YamlMapping *parent, const gchar *key)
{
    YamlNode    *node;
    YamlMapping *opts;
    GHashTable  *ht;
    guint        i;
    guint        len;

    node = yaml_mapping_get_member(parent, key);
    if (node == NULL ||
        yaml_node_get_node_type(node) != YAML_NODE_MAPPING)
        return NULL;

    opts = yaml_node_get_mapping(node);
    len  = yaml_mapping_get_size(opts);
    if (len == 0)
        return NULL;

    ht = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    for (i = 0; i < len; i++) {
        const gchar *k;
        const gchar *v;

        k = yaml_mapping_get_key(opts, i);
        v = yaml_mapping_get_string_member(opts, k);
        if (k != NULL && v != NULL)
            g_hash_table_insert(ht, g_strdup(k), g_strdup(v));
    }

    return ht;
}

static gint
parse_bool_tristate(const gchar *val)
{
    if (val == NULL)
        return LC_AUDIO_CONFIG_INHERIT;
    if (g_ascii_strcasecmp(val, "true") == 0 ||
        g_ascii_strcasecmp(val, "yes") == 0)
        return 1;
    return 0;
}

static LcAudioConfig *
parse_audio_config_from_mapping(YamlMapping *audio_map)
{
    gint         stt_enabled = LC_AUDIO_CONFIG_INHERIT;
    const gchar *stt_provider = NULL;
    gint         tts_enabled = LC_AUDIO_CONFIG_INHERIT;
    const gchar *tts_provider = NULL;
    const gchar *tts_voice = NULL;
    GHashTable  *stt_options = NULL;
    GHashTable  *tts_options = NULL;
    YamlNode    *node;
    LcAudioConfig *ac;

    /* Parse stt sub-section */
    node = yaml_mapping_get_member(audio_map, "stt");
    if (node != NULL &&
        yaml_node_get_node_type(node) == YAML_NODE_MAPPING)
    {
        YamlMapping *stt_map = yaml_node_get_mapping(node);

        stt_enabled  = parse_bool_tristate(
            yaml_mapping_get_string_member(stt_map, "enabled"));
        stt_provider = yaml_mapping_get_string_member(stt_map, "provider");
        stt_options  = parse_options_mapping(stt_map, "options");
    }

    /* Parse tts sub-section */
    node = yaml_mapping_get_member(audio_map, "tts");
    if (node != NULL &&
        yaml_node_get_node_type(node) == YAML_NODE_MAPPING)
    {
        YamlMapping *tts_map = yaml_node_get_mapping(node);

        tts_enabled  = parse_bool_tristate(
            yaml_mapping_get_string_member(tts_map, "enabled"));
        tts_provider = yaml_mapping_get_string_member(tts_map, "provider");
        tts_voice    = yaml_mapping_get_string_member(tts_map, "voice");
        tts_options  = parse_options_mapping(tts_map, "options");
    }

    ac = lc_audio_config_new(stt_enabled, stt_provider,
                              tts_enabled, tts_provider, tts_voice,
                              stt_options, tts_options);

    if (stt_options != NULL)
        g_hash_table_unref(stt_options);
    if (tts_options != NULL)
        g_hash_table_unref(tts_options);

    return ac;
}

const LcAudioConfig *
lc_config_get_audio_config(LcConfig *self)
{
    YamlNode *node;

    g_return_val_if_fail(LC_IS_CONFIG(self), NULL);

    if (self->audio_config_parsed)
        return self->audio_config;

    self->audio_config_parsed = TRUE;

    if (self->root == NULL)
        return NULL;

    node = yaml_mapping_get_member(self->root, "audio");
    if (node == NULL ||
        yaml_node_get_node_type(node) != YAML_NODE_MAPPING)
        return NULL;

    self->audio_config = parse_audio_config_from_mapping(
        yaml_node_get_mapping(node));

    return self->audio_config;
}

/* ---- Attachments configuration ----------------------------------------- */

/*
 * Parse the `attachments:` YAML section into an LcAttachmentsConfig.
 * All fields are optional -- anything missing falls back to the
 * compiled-in defaults via lc_attachments_config_new().
 */
static LcAttachmentsConfig *
parse_attachments_config_from_mapping(YamlMapping *att_map)
{
    const gchar *enabled_raw;
    g_autofree gchar *tmpdir = NULL;
    gint64       max_size_mb;
    gint64       cleanup_secs;
    gboolean     enabled;

    enabled_raw  = yaml_mapping_get_string_member(att_map, "enabled");
    tmpdir       = expand_tilde(yaml_mapping_get_string_member(att_map, "tmpdir"));
    max_size_mb  = yaml_mapping_get_int_member(att_map, "max_size_mb");
    cleanup_secs = yaml_mapping_get_int_member(att_map, "cleanup_after_seconds");

    /*
     * Default to enabled when the section is present but "enabled" is
     * unspecified -- if the operator wrote an attachments: block at all
     * they presumably want the feature active.  Any explicit
     * "false"/"no" disables it.
     */
    enabled = TRUE;
    if (enabled_raw != NULL) {
        enabled = (g_ascii_strcasecmp(enabled_raw, "true") == 0 ||
                   g_ascii_strcasecmp(enabled_raw, "yes") == 0 ||
                   g_ascii_strcasecmp(enabled_raw, "on") == 0);
    }

    /*
     * yaml_mapping_get_int_member returns 0 when the key is absent,
     * which maps cleanly onto "use the default" in our constructor.
     * Negative values are clamped to 0 so user error doesn't produce
     * a pathological config.
     */
    if (max_size_mb  < 0) max_size_mb  = 0;
    if (cleanup_secs < 0) cleanup_secs = 0;

    return lc_attachments_config_new(
        enabled,
        tmpdir,
        (guint)max_size_mb,
        (guint)cleanup_secs
    );
}

const LcAttachmentsConfig *
lc_config_get_attachments_config(LcConfig *self)
{
    YamlNode *node;

    g_return_val_if_fail(LC_IS_CONFIG(self), NULL);

    if (self->attachments_config_parsed)
        return self->attachments_config;

    self->attachments_config_parsed = TRUE;

    if (self->root == NULL)
        return NULL;

    node = yaml_mapping_get_member(self->root, "attachments");
    if (node == NULL ||
        yaml_node_get_node_type(node) != YAML_NODE_MAPPING)
        return NULL;

    self->attachments_config = parse_attachments_config_from_mapping(
        yaml_node_get_mapping(node));

    return self->attachments_config;
}

const LcAudioConfig *
lc_config_get_channel_audio_config(LcConfig    *self,
                                   const gchar *channel_id)
{
    LcAudioConfig *cached;
    YamlMapping   *ch;
    YamlNode      *node;

    g_return_val_if_fail(LC_IS_CONFIG(self), NULL);
    g_return_val_if_fail(channel_id != NULL, NULL);

    /* Lazy-init cache */
    if (self->channel_audio_configs == NULL) {
        self->channel_audio_configs = g_hash_table_new_full(
            g_str_hash, g_str_equal, g_free,
            (GDestroyNotify)lc_audio_config_free);
    }

    cached = g_hash_table_lookup(self->channel_audio_configs, channel_id);
    if (cached != NULL)
        return cached;

    ch = get_channel_mapping(self, channel_id);
    if (ch == NULL)
        return NULL;

    node = yaml_mapping_get_member(ch, "audio");
    if (node == NULL ||
        yaml_node_get_node_type(node) != YAML_NODE_MAPPING)
        return NULL;

    cached = parse_audio_config_from_mapping(yaml_node_get_mapping(node));
    g_hash_table_insert(self->channel_audio_configs,
                        g_strdup(channel_id), cached);

    return cached;
}

LcAudioConfig *
lc_config_resolve_audio_config(LcConfig    *self,
                               const gchar *channel_id,
                               const gchar *room_id)
{
    const LcAudioConfig *global_ac;
    const LcAudioConfig *channel_ac;
    const LcAudioConfig *room_ac = NULL;
    LcAudioConfig       *merged;

    g_return_val_if_fail(LC_IS_CONFIG(self), NULL);

    /* Start with global */
    global_ac = lc_config_get_audio_config(self);
    if (global_ac == NULL) {
        /* No global audio config at all -- create empty base */
        merged = lc_audio_config_new(LC_AUDIO_CONFIG_INHERIT, NULL,
                                         LC_AUDIO_CONFIG_INHERIT, NULL,
                                         NULL, NULL, NULL);
    } else {
        merged = lc_audio_config_copy(global_ac);
    }

    /* Merge channel-level override */
    if (channel_id != NULL) {
        channel_ac = lc_config_get_channel_audio_config(self, channel_id);
        if (channel_ac != NULL) {
            LcAudioConfig *tmp;
            tmp = lc_audio_config_merge(merged, channel_ac);
            lc_audio_config_free(merged);
            merged = tmp;
        }
    }

    /* Merge room-level override */
    if (room_id != NULL) {
        GPtrArray *room_cfgs;
        guint      ri;

        room_cfgs = lc_config_get_matrix_room_configs(self);
        if (room_cfgs != NULL) {
            for (ri = 0; ri < room_cfgs->len; ri++) {
                const LcRoomConfig *rc;
                rc = g_ptr_array_index(room_cfgs, ri);
                if (g_strcmp0(lc_room_config_get_room_id(rc),
                              room_id) == 0)
                {
                    room_ac = lc_room_config_get_audio_override(rc);
                    break;
                }
            }
        }

        if (room_ac != NULL) {
            LcAudioConfig *tmp;
            tmp = lc_audio_config_merge(merged, room_ac);
            lc_audio_config_free(merged);
            merged = tmp;
        }
    }

    return merged;
}

/* ------------------------------------------------------------------ */
/* Startup notify                                                       */
/* ------------------------------------------------------------------ */

static void
startup_notify_free(gpointer data)
{
    LcStartupNotify *sn = (LcStartupNotify *)data;

    if (sn == NULL)
        return;

    g_free(sn->channel);
    g_free(sn->room);
    g_free(sn->thread);
    g_free(sn->message);
    g_slice_free(LcStartupNotify, sn);
}

/*
 * lc_config_get_startup_notify:
 * @self: an #LcConfig
 *
 * Parses the "startup.notify" YAML sequence and returns the list of
 * startup notification entries.  The list is cached; subsequent calls
 * return the same array.
 *
 * Returns: (transfer none) (element-type LcStartupNotify) (nullable):
 *   the notify entries, or %NULL if none are configured
 */
GPtrArray *
lc_config_get_startup_notify(LcConfig *self)
{
    YamlMapping  *startup_map;
    YamlSequence *notify_seq;
    guint         len;
    guint         i;

    g_return_val_if_fail(LC_IS_CONFIG(self), NULL);

    if (self->root == NULL)
        return NULL;

    if (self->startup_notify != NULL)
        return self->startup_notify;

    startup_map = yaml_mapping_get_mapping_member(self->root, "startup");
    if (startup_map == NULL)
        return NULL;

    notify_seq = yaml_mapping_get_sequence_member(startup_map, "notify");
    if (notify_seq == NULL)
        return NULL;

    len = yaml_sequence_get_length(notify_seq);
    if (len == 0)
        return NULL;

    self->startup_notify = g_ptr_array_new_with_free_func(startup_notify_free);

    for (i = 0; i < len; i++) {
        YamlNode        *node;
        YamlMapping     *entry;
        const gchar     *channel;
        const gchar     *message;
        LcStartupNotify *sn;

        node = yaml_sequence_get_element(notify_seq, i);
        if (yaml_node_get_node_type(node) != YAML_NODE_MAPPING) {
            g_warning("startup.notify[%u]: not a mapping, skipping", i);
            continue;
        }

        entry   = yaml_node_get_mapping(node);
        channel = yaml_mapping_get_string_member(entry, "channel");
        message = yaml_mapping_get_string_member(entry, "message");

        if (channel == NULL || message == NULL) {
            g_warning("startup.notify[%u]: missing 'channel' or 'message'",
                      i);
            continue;
        }

        sn          = g_slice_new0(LcStartupNotify);
        sn->channel = g_strdup(channel);
        sn->room    = g_strdup(yaml_mapping_get_string_member(entry, "room"));
        sn->thread  = g_strdup(yaml_mapping_get_string_member(entry, "thread"));
        sn->message = g_strdup(message);

        g_ptr_array_add(self->startup_notify, sn);
    }

    if (self->startup_notify->len == 0) {
        g_clear_pointer(&self->startup_notify, g_ptr_array_unref);
        return NULL;
    }

    return self->startup_notify;
}

/* ---- Audit section ---- */

gboolean
lc_config_get_audit_log_messages(LcConfig *self)
{
    YamlMapping *audit;
    const gchar *val;

    g_return_val_if_fail(LC_IS_CONFIG(self), FALSE);
    if (self->root == NULL)
        return FALSE;

    audit = yaml_mapping_get_mapping_member(self->root, "audit");
    if (audit == NULL)
        return FALSE;

    val = yaml_mapping_get_string_member(audit, "log_messages");
    if (val == NULL)
        return FALSE;

    return g_ascii_strcasecmp(val, "true") == 0 ||
           g_ascii_strcasecmp(val, "yes") == 0  ||
           g_str_equal(val, "1");
}

gboolean
lc_config_get_audit_log_responses(LcConfig *self)
{
    YamlMapping *audit;
    const gchar *val;

    g_return_val_if_fail(LC_IS_CONFIG(self), FALSE);
    if (self->root == NULL)
        return FALSE;

    audit = yaml_mapping_get_mapping_member(self->root, "audit");
    if (audit == NULL)
        return FALSE;

    val = yaml_mapping_get_string_member(audit, "log_responses");
    if (val == NULL)
        return FALSE;

    return g_ascii_strcasecmp(val, "true") == 0 ||
           g_ascii_strcasecmp(val, "yes") == 0  ||
           g_str_equal(val, "1");
}

gboolean
lc_config_get_tts_strip_code_blocks(LcConfig *self)
{
    YamlNode    *audio_node;
    YamlNode    *tts_node;
    YamlMapping *tts_map;
    const gchar *val;

    g_return_val_if_fail(LC_IS_CONFIG(self), TRUE);

    if (self->root == NULL)
        return TRUE;

    audio_node = yaml_mapping_get_member(self->root, "audio");
    if (audio_node == NULL ||
        yaml_node_get_node_type(audio_node) != YAML_NODE_MAPPING)
        return TRUE;

    tts_node = yaml_mapping_get_member(
        yaml_node_get_mapping(audio_node), "tts");
    if (tts_node == NULL ||
        yaml_node_get_node_type(tts_node) != YAML_NODE_MAPPING)
        return TRUE;

    tts_map = yaml_node_get_mapping(tts_node);
    val = yaml_mapping_get_string_member(tts_map, "strip_code_blocks");
    if (val == NULL)
        return TRUE;

    return !(g_ascii_strcasecmp(val, "false") == 0 ||
             g_ascii_strcasecmp(val, "no") == 0     ||
             g_str_equal(val, "0"));
}

/* ---- Delivery queue (dead letter queue) ---- */

guint
lc_config_get_delivery_queue_max_retries(LcConfig *self)
{
    YamlMapping *dq;
    gint         val;

    g_return_val_if_fail(LC_IS_CONFIG(self), 5);
    if (self->root == NULL)
        return 5;

    dq = yaml_mapping_get_mapping_member(self->root, "delivery_queue");
    if (dq == NULL)
        return 5;

    val = (gint)yaml_mapping_get_int_member(dq, "max_retries");
    return (val > 0) ? (guint)val : 5;
}

guint
lc_config_get_delivery_queue_retry_base_seconds(LcConfig *self)
{
    YamlMapping *dq;
    gint         val;

    g_return_val_if_fail(LC_IS_CONFIG(self), 30);
    if (self->root == NULL)
        return 30;

    dq = yaml_mapping_get_mapping_member(self->root, "delivery_queue");
    if (dq == NULL)
        return 30;

    val = (gint)yaml_mapping_get_int_member(dq, "retry_base_seconds");
    return (val > 0) ? (guint)val : 30;
}

guint
lc_config_get_delivery_queue_ttl_hours(LcConfig *self)
{
    YamlMapping *dq;
    gint         val;

    g_return_val_if_fail(LC_IS_CONFIG(self), 24);
    if (self->root == NULL)
        return 24;

    dq = yaml_mapping_get_mapping_member(self->root, "delivery_queue");
    if (dq == NULL)
        return 24;

    val = (gint)yaml_mapping_get_int_member(dq, "ttl_hours");
    return (val > 0) ? (guint)val : 24;
}

/* ---- Provider health ---- */

guint
lc_config_get_provider_health_failure_threshold(LcConfig *self)
{
    YamlMapping *ph;
    gint         val;

    g_return_val_if_fail(LC_IS_CONFIG(self), 5);
    if (self->root == NULL)
        return 5;

    ph = yaml_mapping_get_mapping_member(self->root, "provider_health");
    if (ph == NULL)
        return 5;

    val = (gint)yaml_mapping_get_int_member(ph, "failure_threshold");
    return (val > 0) ? (guint)val : 5;
}

guint
lc_config_get_provider_health_cooldown_seconds(LcConfig *self)
{
    YamlMapping *ph;
    gint         val;

    g_return_val_if_fail(LC_IS_CONFIG(self), 60);
    if (self->root == NULL)
        return 60;

    ph = yaml_mapping_get_mapping_member(self->root, "provider_health");
    if (ph == NULL)
        return 60;

    val = (gint)yaml_mapping_get_int_member(ph, "cooldown_seconds");
    return (val > 0) ? (guint)val : 60;
}

/* ---- Session backpressure ---- */

guint
lc_config_get_session_max_queue_depth(LcConfig *self)
{
    YamlMapping *session;
    gint         val;

    g_return_val_if_fail(LC_IS_CONFIG(self), 0);
    if (self->root == NULL)
        return 0;

    session = yaml_mapping_get_mapping_member(self->root, "session");
    if (session == NULL)
        return 0;

    val = (gint)yaml_mapping_get_int_member(session, "max_queue_depth");
    return (val > 0) ? (guint)val : 0;
}

const gchar *
lc_config_get_session_queue_overflow(LcConfig *self)
{
    YamlMapping *session;
    const gchar *val;

    g_return_val_if_fail(LC_IS_CONFIG(self), "reject");
    if (self->root == NULL)
        return "reject";

    session = yaml_mapping_get_mapping_member(self->root, "session");
    if (session == NULL)
        return "reject";

    val = yaml_mapping_get_string_member(session, "queue_overflow");
    if (val == NULL)
        return "reject";

    return val;
}

/*
 * A non-negative integer from the session section.  -1 means the key
 * is absent, negative, or unparseable, and the caller keeps its
 * default.  An explicit 0 is returned as 0: for these knobs it is a
 * real setting, not "missing".
 */
static gint
read_session_nonneg(LcConfig *self, const gchar *key)
{
    YamlMapping *session;

    if (self->root == NULL)
        return -1;

    session = yaml_mapping_get_mapping_member(self->root, "session");
    return read_nonneg_int_member(session, key);
}

guint
lc_config_get_session_max_wait_queue_depth(LcConfig *self)
{
    gint val;

    g_return_val_if_fail(LC_IS_CONFIG(self), 32);

    val = read_session_nonneg(self, "max_wait_queue_depth");
    if (val < 0)
        return 32;

    return (guint)val;
}

guint
lc_config_get_session_max_queue_wait_seconds(LcConfig *self)
{
    gint val;

    g_return_val_if_fail(LC_IS_CONFIG(self), 300);

    val = read_session_nonneg(self, "max_queue_wait_seconds");
    if (val < 0)
        return 300;

    return (guint)val;
}

guint
lc_config_get_session_max_parked(LcConfig *self)
{
    gint val;

    g_return_val_if_fail(LC_IS_CONFIG(self), 0);

    val = read_session_nonneg(self, "max_parked");
    if (val < 0)
        return 0;

    return (guint)val;
}

guint
lc_config_get_session_fork_history(LcConfig *self)
{
    gint val;

    g_return_val_if_fail(LC_IS_CONFIG(self), LC_SESSION_FORK_HISTORY_DEFAULT);

    val = read_session_nonneg(self, "fork_history");
    if (val < 0)
        return LC_SESSION_FORK_HISTORY_DEFAULT;

    return (guint)val;
}

/* ---- Loop detection ---- */

guint
lc_config_get_loop_detection_window_seconds(LcConfig *self)
{
    YamlMapping *ld;
    gint         val;

    g_return_val_if_fail(LC_IS_CONFIG(self), 60);
    if (self->root == NULL)
        return 60;

    ld = yaml_mapping_get_mapping_member(self->root, "loop_detection");
    if (ld == NULL)
        return 60;

    val = (gint)yaml_mapping_get_int_member(ld, "window_seconds");
    return (val > 0) ? (guint)val : 60;
}

guint
lc_config_get_loop_detection_max_duplicates(LcConfig *self)
{
    YamlMapping *ld;
    gint         val;

    g_return_val_if_fail(LC_IS_CONFIG(self), 3);
    if (self->root == NULL)
        return 3;

    ld = yaml_mapping_get_mapping_member(self->root, "loop_detection");
    if (ld == NULL)
        return 3;

    val = (gint)yaml_mapping_get_int_member(ld, "max_duplicates");
    return (val > 0) ? (guint)val : 3;
}

/* ---- Cron overlap prevention ---- */

guint
lc_config_get_cron_default_max_concurrent(LcConfig *self)
{
    YamlMapping *cron;
    gint         val;

    g_return_val_if_fail(LC_IS_CONFIG(self), 1);
    if (self->root == NULL)
        return 1;

    cron = yaml_mapping_get_mapping_member(self->root, "cron");
    if (cron == NULL)
        return 1;

    val = (gint)yaml_mapping_get_int_member(cron, "default_max_concurrent");
    /* 0 = unlimited is valid, so only treat negative as default */
    return (val >= 0) ? (guint)val : 1;
}

/* ---- Podomation section ---- */

gboolean
lc_config_get_podomation_enabled(LcConfig *self)
{
    YamlMapping *pod;
    const gchar *val;

    g_return_val_if_fail(LC_IS_CONFIG(self), FALSE);
    if (self->root == NULL)
        return FALSE;

    pod = yaml_mapping_get_mapping_member(self->root, "podomation");
    if (pod == NULL)
        return FALSE;

    val = yaml_mapping_get_string_member(pod, "enabled");
    if (val == NULL)
        return FALSE;

    return (g_ascii_strcasecmp(val, "true") == 0 ||
            g_strcmp0(val, "1") == 0);
}

gchar *
lc_config_get_podomation_config_yaml(LcConfig *self)
{
    YamlMapping *pod;
    YamlMapping *cfg_map;
    YamlNode *node;
    YamlGenerator *gen;
    gchar *yaml_text;

    g_return_val_if_fail(LC_IS_CONFIG(self), NULL);
    if (self->root == NULL)
        return NULL;

    pod = yaml_mapping_get_mapping_member(self->root, "podomation");
    if (pod == NULL)
        return NULL;

    cfg_map = yaml_mapping_get_mapping_member(pod, "config");
    if (cfg_map == NULL)
        return NULL;

    /* Wrap the mapping in a YamlNode and serialize it */
    node = yaml_node_new_mapping(cfg_map);
    gen = yaml_generator_new();
    yaml_generator_set_root(gen, node);
    yaml_text = yaml_generator_to_data(gen, NULL, NULL);

    g_object_unref(gen);
    yaml_node_unref(node);

    return yaml_text;
}

const gchar *
lc_config_get_podomation_dsl(LcConfig *self)
{
    YamlMapping *pod;

    g_return_val_if_fail(LC_IS_CONFIG(self), NULL);
    if (self->root == NULL)
        return NULL;

    pod = yaml_mapping_get_mapping_member(self->root, "podomation");
    if (pod == NULL)
        return NULL;

    return yaml_mapping_get_string_member(pod, "dsl");
}

/* A scalar of podomation.message_rules, or NULL. */
static const gchar *
message_rule(YamlMapping *root, const gchar *key)
{
    YamlMapping *pod = root != NULL
        ? yaml_mapping_get_mapping_member(root, "podomation") : NULL;
    YamlMapping *rules = pod != NULL
        ? yaml_mapping_get_mapping_member(pod, "message_rules") : NULL;

    return rules != NULL ? yaml_mapping_get_string_member(rules, key) : NULL;
}

#define DEADLINE_DEFAULT (30)
#define DEADLINE_MAX     (600)

/*
 * Whether podomation.message_rules says something that can be done.  A
 * mistake in here is refused and not passed over: what it is about is
 * whether a message goes by the rules that were to hold it back.
 */
static gboolean
message_rules_valid(YamlMapping *root, const gchar *path, GError **error)
{
    static const gchar *const known[] = {
        "on_unfiltered", "deadline_seconds", NULL
    };
    YamlMapping *pod = yaml_mapping_get_mapping_member(root, "podomation");
    YamlMapping *rules;
    const gchar *value;
    guint64 seconds;
    guint i;

    if (pod == NULL || yaml_mapping_get_member(pod, "message_rules") == NULL)
        return TRUE;

    rules = yaml_mapping_get_mapping_member(pod, "message_rules");
    if (rules == NULL) {
        g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                    "podomation.message_rules in '%s' is not a mapping",
                    path);
        return FALSE;
    }

    for (i = 0; i < yaml_mapping_get_size(rules); i++) {
        const gchar *key = yaml_mapping_get_key(rules, i);

        if (key == NULL || !g_strv_contains(known, key)) {
            g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                        "podomation.message_rules in '%s' has the unknown "
                        "key '%s'", path, key != NULL ? key : "");
            return FALSE;
        }
    }

    value = yaml_mapping_get_string_member(rules, "on_unfiltered");
    if (yaml_mapping_get_member(rules, "on_unfiltered") != NULL &&
        g_strcmp0(value, "block") != 0 && g_strcmp0(value, "pass") != 0) {
        g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                    "podomation.message_rules.on_unfiltered in '%s' is "
                    "'%s'; it has to be 'block' or 'pass'", path,
                    value != NULL ? value : "");
        return FALSE;
    }

    value = yaml_mapping_get_string_member(rules, "deadline_seconds");
    if (yaml_mapping_get_member(rules, "deadline_seconds") != NULL &&
        (value == NULL ||
         !g_ascii_string_to_unsigned(value, 10, 1, DEADLINE_MAX, &seconds,
                                     NULL))) {
        g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                    "podomation.message_rules.deadline_seconds in '%s' is "
                    "'%s'; it has to be a number from 1 to %d", path,
                    value != NULL ? value : "", DEADLINE_MAX);
        return FALSE;
    }

    return TRUE;
}

gboolean
lc_config_get_podomation_unfiltered_passes(LcConfig *self)
{
    g_return_val_if_fail(LC_IS_CONFIG(self), FALSE);

    return g_strcmp0(message_rule(self->root, "on_unfiltered"), "pass") == 0;
}

guint
lc_config_get_podomation_deadline(LcConfig *self)
{
    const gchar *value;
    guint64 seconds = DEADLINE_DEFAULT;

    g_return_val_if_fail(LC_IS_CONFIG(self), DEADLINE_DEFAULT);

    value = message_rule(self->root, "deadline_seconds");
    if (value != NULL)
        (void)g_ascii_string_to_unsigned(value, 10, 1, DEADLINE_MAX,
                                         &seconds, NULL);
    return (guint)seconds;
}

/* ---- OTel section ---- */

gboolean
lc_config_get_otel_enabled(LcConfig *self)
{
    YamlMapping *otel;
    const gchar *val;

    g_return_val_if_fail(LC_IS_CONFIG(self), FALSE);
    if (self->root == NULL)
        return FALSE;

    otel = yaml_mapping_get_mapping_member(self->root, "otel");
    if (otel == NULL)
        return FALSE;

    val = yaml_mapping_get_string_member(otel, "enabled");
    if (val == NULL)
        return FALSE;

    return (g_ascii_strcasecmp(val, "true") == 0 ||
            g_strcmp0(val, "1") == 0);
}

const gchar *
lc_config_get_otel_endpoint(LcConfig *self)
{
    YamlMapping *otel;
    const gchar *val;

    g_return_val_if_fail(LC_IS_CONFIG(self), "http://localhost:4318");
    if (self->root == NULL)
        return "http://localhost:4318";

    otel = yaml_mapping_get_mapping_member(self->root, "otel");
    if (otel == NULL)
        return "http://localhost:4318";

    val = yaml_mapping_get_string_member(otel, "endpoint");
    return (val != NULL) ? val : "http://localhost:4318";
}

const gchar *
lc_config_get_otel_service_name(LcConfig *self)
{
    YamlMapping *otel;
    const gchar *val;

    g_return_val_if_fail(LC_IS_CONFIG(self), "libreclaw");
    if (self->root == NULL)
        return "libreclaw";

    otel = yaml_mapping_get_mapping_member(self->root, "otel");
    if (otel == NULL)
        return "libreclaw";

    val = yaml_mapping_get_string_member(otel, "service_name");
    return (val != NULL) ? val : "libreclaw";
}

/* ========================================================================= */
/* MCP session provisioning (Since 0.25.0)                                   */
/* ========================================================================= */

/*
 * All of these read `mcp.session_provisioning.*`.  Kept together and
 * kept simple: the whole feature is off unless `enabled` is explicitly
 * true, because it hands every spawned session a live credential for the
 * running daemon.  That is not something to switch on by accident.
 */
static YamlMapping *
mcp_provisioning_map(LcConfig *self)
{
    YamlMapping *mcp;

    if (self->root == NULL)
        return NULL;

    mcp = yaml_mapping_get_mapping_member(self->root, "mcp");
    if (mcp == NULL)
        return NULL;

    return yaml_mapping_get_mapping_member(mcp, "session_provisioning");
}

gboolean
lc_config_get_mcp_provisioning_enabled(LcConfig *self)
{
    YamlMapping *map;
    const gchar *val;

    g_return_val_if_fail(LC_IS_CONFIG(self), FALSE);

    map = mcp_provisioning_map(self);
    if (map == NULL)
        return FALSE;

    val = yaml_mapping_get_string_member(map, "enabled");
    if (val == NULL)
        return FALSE;

    return g_ascii_strcasecmp(val, "true") == 0 ||
           g_ascii_strcasecmp(val, "yes")  == 0 ||
           g_str_equal(val, "1");
}

gchar *
lc_config_get_mcp_provisioning_command(LcConfig *self)
{
    YamlMapping *map;

    g_return_val_if_fail(LC_IS_CONFIG(self), NULL);

    map = mcp_provisioning_map(self);
    if (map == NULL)
        return NULL;

    /* A program, not a command line. */
    return expand_tilde(yaml_mapping_get_string_member(map, "command"));
}

gchar *
lc_config_get_mcp_provisioning_api_url(LcConfig *self)
{
    YamlMapping *map;
    const gchar *val;

    g_return_val_if_fail(LC_IS_CONFIG(self), NULL);

    map = mcp_provisioning_map(self);
    if (map == NULL)
        return NULL;

    val = yaml_mapping_get_string_member(map, "api_url");
    return val != NULL ? g_strdup(val) : NULL;
}

gchar *
lc_config_get_mcp_provisioning_allow(LcConfig *self)
{
    YamlMapping *map;
    const gchar *val;

    g_return_val_if_fail(LC_IS_CONFIG(self), NULL);

    map = mcp_provisioning_map(self);
    if (map == NULL)
        return NULL;

    val = yaml_mapping_get_string_member(map, "allow");
    return val != NULL ? g_strdup(val) : NULL;
}

gint64
lc_config_get_mcp_provisioning_ttl(LcConfig *self)
{
    YamlMapping *map;
    gint64       val;

    g_return_val_if_fail(LC_IS_CONFIG(self), 0);

    map = mcp_provisioning_map(self);
    if (map == NULL)
        return 0;

    val = yaml_mapping_get_int_member(map, "ttl_seconds");
    /* Absent reads as 0, which means "no expiry" -- the same thing the
     * caller wants when the key is missing. */
    return val > 0 ? val : 0;
}
