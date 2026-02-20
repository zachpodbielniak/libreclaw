/*
 * lc-session-manager.c - Session lifecycle manager
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"
#include <yaml-glib.h>

#define SESSION_PERSIST_FILENAME "sessions.yaml"

/* ========================================================================= */
/* LcSessionManager private structure                                        */
/* ========================================================================= */

struct _LcSessionManager
{
    GObject      parent_instance;

    GHashTable  *sessions;         /* gchar* -> LcSession* */
    gint         max_sessions;
    gint         timeout_minutes;
    gchar       *model;
    gchar       *system_prompt;
    gchar       *workspace;
    gchar       *persist_dir;
    LcHooks     *hooks;
    guint        reap_timer_id;
};

G_DEFINE_FINAL_TYPE(LcSessionManager, lc_session_manager, G_TYPE_OBJECT)

/* ========================================================================= */
/* Reap timer callback                                                       */
/* ========================================================================= */

/*
 * Periodic callback invoked every 60 seconds to remove sessions
 * that have exceeded the inactivity timeout.
 */
static gboolean
reap_timer_cb(gpointer user_data)
{
    LcSessionManager *self = LC_SESSION_MANAGER(user_data);

    lc_session_manager_reap_expired(self);
    return G_SOURCE_CONTINUE;
}

/* ========================================================================= */
/* Dispose / finalize                                                        */
/* ========================================================================= */

static void
lc_session_manager_dispose(GObject *object)
{
    LcSessionManager *self = LC_SESSION_MANAGER(object);

    /* Remove the reap timer if it is still active */
    if (self->reap_timer_id > 0) {
        g_source_remove(self->reap_timer_id);
        self->reap_timer_id = 0;
    }

    g_clear_pointer(&self->sessions, g_hash_table_destroy);

    G_OBJECT_CLASS(lc_session_manager_parent_class)->dispose(object);
}

static void
lc_session_manager_finalize(GObject *object)
{
    LcSessionManager *self = LC_SESSION_MANAGER(object);

    g_free(self->model);
    g_free(self->system_prompt);
    g_free(self->workspace);
    g_free(self->persist_dir);
    lc_hooks_free(self->hooks);

    G_OBJECT_CLASS(lc_session_manager_parent_class)->finalize(object);
}

/* ========================================================================= */
/* Class / instance init                                                     */
/* ========================================================================= */

static void
lc_session_manager_class_init(LcSessionManagerClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);

    object_class->dispose  = lc_session_manager_dispose;
    object_class->finalize = lc_session_manager_finalize;
}

static void
lc_session_manager_init(LcSessionManager *self)
{
    self->sessions       = NULL;
    self->max_sessions   = 0;
    self->timeout_minutes = 0;
    self->reap_timer_id  = 0;
}

/* ========================================================================= */
/* Constructor                                                               */
/* ========================================================================= */

/**
 * lc_session_manager_new:
 * @max_sessions: the maximum number of concurrent sessions allowed
 * @timeout_minutes: inactivity timeout in minutes before a session expires
 * @model: the AI model identifier to pass to new sessions
 * @system_prompt: the system prompt to prime new sessions with
 * @workspace: the filesystem path used as the working directory for sessions
 *
 * Creates a new #LcSessionManager. The manager maintains a hash table
 * of active sessions keyed by session key strings. It enforces the
 * maximum session limit and starts a periodic reap timer (every 60
 * seconds) to remove expired sessions.
 *
 * Returns: (transfer full): a new #LcSessionManager
 */
LcSessionManager *
lc_session_manager_new(
    gint         max_sessions,
    gint         timeout_minutes,
    const gchar *model,
    const gchar *system_prompt,
    const gchar *workspace
){
    LcSessionManager *self;

    g_return_val_if_fail(max_sessions > 0, NULL);
    g_return_val_if_fail(timeout_minutes > 0, NULL);
    g_return_val_if_fail(model != NULL, NULL);

    self = g_object_new(LC_TYPE_SESSION_MANAGER, NULL);

    self->sessions = g_hash_table_new_full(
        g_str_hash,
        g_str_equal,
        g_free,
        g_object_unref
    );

    self->max_sessions    = max_sessions;
    self->timeout_minutes = timeout_minutes;
    self->model           = g_strdup(model);
    self->system_prompt   = g_strdup(system_prompt);
    self->workspace       = g_strdup(workspace);

    /* Start the periodic reap timer (every 60 seconds) */
    self->reap_timer_id = g_timeout_add_seconds(60, reap_timer_cb, self);

    return self;
}

/* ========================================================================= */
/* Public API                                                                */
/* ========================================================================= */

/**
 * lc_session_manager_get_or_create:
 * @self: an #LcSessionManager
 * @session_key: the unique session key to look up or create
 *
 * Retrieves an existing session for @session_key, or creates a new one
 * if none exists. If the maximum session count has been reached and no
 * existing session matches, returns %NULL.
 *
 * Returns: (transfer none) (nullable): the session, or %NULL if the
 *   session limit has been reached
 */
LcSession *
lc_session_manager_get_or_create(
    LcSessionManager *self,
    const gchar      *session_key
){
    LcSession *session;

    g_return_val_if_fail(LC_IS_SESSION_MANAGER(self), NULL);
    g_return_val_if_fail(session_key != NULL, NULL);

    /* Try to find an existing session first */
    session = (LcSession *)g_hash_table_lookup(self->sessions, session_key);
    if (session != NULL)
        return session;

    /* Check whether we have room for a new session */
    if ((gint)g_hash_table_size(self->sessions) >= self->max_sessions)
        return NULL;

    /* Create a new session and insert it into the table */
    session = lc_session_new(
        session_key,
        self->model,
        self->system_prompt,
        self->workspace
    );

    /* Pass lifecycle hooks to the session */
    if (self->hooks != NULL)
        lc_session_set_hooks(session, self->hooks);

    g_hash_table_insert(self->sessions,
                        g_strdup(session_key),
                        session);

    g_info("Session created: '%s' (%u/%d active)",
           session_key,
           g_hash_table_size(self->sessions),
           self->max_sessions);

    return session;
}

/**
 * lc_session_manager_get:
 * @self: an #LcSessionManager
 * @session_key: the unique session key to look up
 *
 * Retrieves an existing session for @session_key without creating one.
 *
 * Returns: (transfer none) (nullable): the session, or %NULL if not found
 */
LcSession *
lc_session_manager_get(
    LcSessionManager *self,
    const gchar      *session_key
){
    g_return_val_if_fail(LC_IS_SESSION_MANAGER(self), NULL);
    g_return_val_if_fail(session_key != NULL, NULL);

    return (LcSession *)g_hash_table_lookup(self->sessions, session_key);
}

/**
 * lc_session_manager_remove:
 * @self: an #LcSessionManager
 * @session_key: the unique session key to remove
 *
 * Removes and unrefs the session identified by @session_key. If no
 * session exists for the key, this function does nothing.
 */
void
lc_session_manager_remove(
    LcSessionManager *self,
    const gchar      *session_key
){
    g_return_if_fail(LC_IS_SESSION_MANAGER(self));
    g_return_if_fail(session_key != NULL);

    if (g_hash_table_remove(self->sessions, session_key)) {
        g_info("Session removed: '%s' (%u remaining)",
               session_key, g_hash_table_size(self->sessions));
    }
}

/**
 * lc_session_manager_reap_expired:
 * @self: an #LcSessionManager
 *
 * Iterates over all managed sessions and removes any that have
 * exceeded the inactivity timeout configured at construction time.
 * Uses g_hash_table_iter_remove() for safe in-place removal.
 */
void
lc_session_manager_reap_expired(LcSessionManager *self)
{
    GHashTableIter  iter;
    gpointer        key;
    gpointer        value;

    g_return_if_fail(LC_IS_SESSION_MANAGER(self));

    g_hash_table_iter_init(&iter, self->sessions);
    while (g_hash_table_iter_next(&iter, &key, &value)) {
        LcSession *session = LC_SESSION(value);

        if (lc_session_is_expired(session, self->timeout_minutes)) {
            g_info("Reaping expired session: '%s'", (const gchar *)key);
            g_hash_table_iter_remove(&iter);
        }
    }
}

/**
 * lc_session_manager_list_sessions:
 * @self: an #LcSessionManager
 *
 * Returns a list of all currently managed sessions. The returned
 * list contains borrowed references to each #LcSession; free the
 * list itself with g_list_free() when done.
 *
 * Returns: (transfer container) (element-type LcSession): a #GList of
 *   sessions. Free the list with g_list_free() when done.
 */
GList *
lc_session_manager_list_sessions(LcSessionManager *self)
{
    g_return_val_if_fail(LC_IS_SESSION_MANAGER(self), NULL);

    return g_hash_table_get_values(self->sessions);
}

/**
 * lc_session_manager_get_count:
 * @self: an #LcSessionManager
 *
 * Returns the number of currently active sessions.
 *
 * Returns: the session count
 */
guint
lc_session_manager_get_count(LcSessionManager *self)
{
    g_return_val_if_fail(LC_IS_SESSION_MANAGER(self), 0);

    return g_hash_table_size(self->sessions);
}

/* ========================================================================= */
/* Session persistence                                                       */
/* ========================================================================= */

/**
 * lc_session_manager_set_persist_dir:
 * @self: an #LcSessionManager
 * @persist_dir: (nullable): the directory for session state files
 *
 * Sets the directory used for saving and loading session state.
 */
void
lc_session_manager_set_persist_dir(
    LcSessionManager *self,
    const gchar      *persist_dir
){
    g_return_if_fail(LC_IS_SESSION_MANAGER(self));

    g_free(self->persist_dir);
    self->persist_dir = g_strdup(persist_dir);
}

/**
 * lc_session_manager_set_hooks:
 * @self: an #LcSessionManager
 * @hooks: (nullable): an #LcHooks to deep-copy, or %NULL to clear
 *
 * Sets the lifecycle hooks that will be passed to each newly created
 * session. The hooks object is deep-copied.
 */
void
lc_session_manager_set_hooks(
    LcSessionManager *self,
    const LcHooks    *hooks
){
    g_return_if_fail(LC_IS_SESSION_MANAGER(self));

    lc_hooks_free(self->hooks);
    self->hooks = (hooks != NULL) ? lc_hooks_copy(hooks) : NULL;
}

/**
 * lc_session_manager_save_sessions:
 * @self: an #LcSessionManager
 * @error: (nullable): return location for a #GError
 *
 * Saves the mapping of session keys to AI session IDs as a YAML
 * file in the persist_dir. Only sessions that have an AI session
 * ID (i.e. have had at least one successful AI call) are saved.
 *
 * The YAML format is:
 *   sessions:
 *     "matrix:!room:@user": "uuid-here"
 *     "cron::heartbeat": "uuid-here"
 *
 * Returns: %TRUE on success
 */
gboolean
lc_session_manager_save_sessions(
    LcSessionManager *self,
    GError          **error
){
    GHashTableIter  iter;
    gpointer        key;
    gpointer        value;
    YamlMapping    *root;
    YamlMapping    *sessions_map;
    YamlDocument   *doc;
    YamlGenerator  *gen;
    YamlNode       *root_node;
    g_autofree gchar *filepath = NULL;
    gboolean         ret;

    g_return_val_if_fail(LC_IS_SESSION_MANAGER(self), FALSE);

    if (self->persist_dir == NULL) {
        g_set_error_literal(error, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                            "No persist_dir configured");
        return FALSE;
    }

    /* Ensure the directory exists */
    if (g_mkdir_with_parents(self->persist_dir, 0755) != 0) {
        g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_IO,
                    "Failed to create persist directory: %s",
                    self->persist_dir);
        return FALSE;
    }

    /* Build the YAML structure */
    root = yaml_mapping_new();
    sessions_map = yaml_mapping_new();

    g_hash_table_iter_init(&iter, self->sessions);
    while (g_hash_table_iter_next(&iter, &key, &value)) {
        LcSession   *session    = LC_SESSION(value);
        const gchar *session_id;

        session_id = lc_session_get_ai_session_id(session);
        if (session_id != NULL && session_id[0] != '\0') {
            yaml_mapping_set_string_member(
                sessions_map,
                (const gchar *)key,
                session_id
            );
        }
    }

    yaml_mapping_set_mapping_member(root, "sessions", sessions_map);
    yaml_mapping_unref(sessions_map);

    /* Write to file */
    root_node = yaml_node_new_mapping(root);
    doc = yaml_document_new_with_root(root_node);
    yaml_node_unref(root_node);
    yaml_mapping_unref(root);

    gen = yaml_generator_new();
    yaml_generator_set_document(gen, doc);

    filepath = g_build_filename(self->persist_dir,
                                SESSION_PERSIST_FILENAME, NULL);
    ret = yaml_generator_to_file(gen, filepath, error);

    g_object_unref(gen);
    g_object_unref(doc);

    if (ret)
        g_info("Persisted %u session(s) to %s",
               g_hash_table_size(self->sessions), filepath);

    return ret;
}

/**
 * lc_session_manager_load_sessions:
 * @self: an #LcSessionManager
 * @error: (nullable): return location for a #GError
 *
 * Loads session mappings from the persist_dir. For each stored
 * mapping, creates a new session and sets its AI session ID so
 * that the next AI call will use --resume.
 *
 * Returns: %TRUE on success (including when the file doesn't exist)
 */
gboolean
lc_session_manager_load_sessions(
    LcSessionManager *self,
    GError          **error
){
    g_autofree gchar *filepath = NULL;
    YamlParser       *parser;
    YamlNode         *root_node;
    YamlMapping      *root;
    YamlMapping      *sessions_map;
    GError           *local_error = NULL;
    guint             i;
    guint             count;

    g_return_val_if_fail(LC_IS_SESSION_MANAGER(self), FALSE);

    if (self->persist_dir == NULL)
        return TRUE;  /* no persistence configured, nothing to load */

    filepath = g_build_filename(self->persist_dir,
                                SESSION_PERSIST_FILENAME, NULL);

    /* If the file doesn't exist, that's fine -- first run */
    if (!g_file_test(filepath, G_FILE_TEST_EXISTS))
        return TRUE;

    /* Parse the YAML file */
    parser = yaml_parser_new();
    if (!yaml_parser_load_from_file(parser, filepath, &local_error)) {
        g_object_unref(parser);
        g_propagate_error(error, local_error);
        return FALSE;
    }

    /* Get the root node from the first (and only) document */
    root_node = yaml_parser_get_root(parser);
    if (root_node == NULL || yaml_node_get_node_type(root_node) != YAML_NODE_MAPPING) {
        g_object_unref(parser);
        return TRUE;  /* empty or invalid doc, skip */
    }

    root = yaml_node_get_mapping(root_node);
    sessions_map = yaml_mapping_get_mapping_member(root, "sessions");

    if (sessions_map == NULL) {
        g_object_unref(parser);
        return TRUE;
    }

    count = yaml_mapping_get_size(sessions_map);
    for (i = 0; i < count; i++) {
        const gchar *session_key;
        const gchar *session_id;
        LcSession   *session;

        session_key = yaml_mapping_get_key(sessions_map, i);
        session_id  = yaml_mapping_get_string_member(sessions_map,
                                                      session_key);

        if (session_key == NULL || session_id == NULL)
            continue;

        /* Create the session and restore its AI session ID */
        session = lc_session_manager_get_or_create(self, session_key);
        if (session != NULL)
            lc_session_set_ai_session_id(session, session_id);
    }

    g_object_unref(parser);

    g_info("Restored %u session(s) from %s", count, filepath);

    return TRUE;
}
