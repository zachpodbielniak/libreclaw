/*
 * lc-session-mcp.c - Per-session MCP config provisioning
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"

#include <glib/gstdio.h>

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>

struct _LcSessionMcpProvisioner
{
    GObject      parent_instance;

    LcApiServer *api_server;      /* borrowed */
    gchar       *server_command;
    gchar       *api_url;
    gchar       *allow_csv;
    GStrv        scopes;
    gint64       ttl_seconds;

    /* session_key -> config file path (both owned by the table) */
    GHashTable  *provisioned;
};

G_DEFINE_FINAL_TYPE(LcSessionMcpProvisioner, lc_session_mcp_provisioner,
                    G_TYPE_OBJECT)

#define DEFAULT_SERVER_COMMAND "libreclaw-mcp-server"
#define DEFAULT_API_URL        "http://127.0.0.1:8081"

/* ========================================================================= */
/* Runtime directory                                                         */
/* ========================================================================= */

/*
 * $XDG_RUNTIME_DIR/libreclaw, created 0700.
 *
 * The runtime dir is the right home for a short-lived secret: it is
 * per-user, on tmpfs, and cleared at logout.  g_get_user_runtime_dir()
 * falls back to the tmp dir when XDG_RUNTIME_DIR is unset, which is why
 * the mode is set explicitly rather than trusted.
 */
static gchar *
ensure_runtime_dir(GError **error)
{
    gchar *dir;

    dir = g_build_filename(g_get_user_runtime_dir(), "libreclaw", NULL);

    if (g_mkdir_with_parents(dir, 0700) != 0) {
        g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_IO,
                    "Cannot create %s: %s", dir, g_strerror(errno));
        g_free(dir);
        return NULL;
    }

    /* mkdir honours umask, so a permissive umask would leave this
     * group- or world-readable.  Set the mode outright. */
    if (g_chmod(dir, 0700) != 0) {
        g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_IO,
                    "Cannot secure %s: %s", dir, g_strerror(errno));
        g_free(dir);
        return NULL;
    }

    return dir;
}

/* ========================================================================= */
/* Config file                                                               */
/* ========================================================================= */

static gchar *
build_config_json(LcSessionMcpProvisioner *self, const gchar *token)
{
    g_autoptr(JsonBuilder) b = json_builder_new();
    g_autoptr(JsonNode)    root = NULL;
    g_autoptr(JsonGenerator) gen = json_generator_new();

    json_builder_begin_object(b);
    json_builder_set_member_name(b, "mcpServers");
    json_builder_begin_object(b);

    json_builder_set_member_name(b, "libreclaw");
    json_builder_begin_object(b);

    json_builder_set_member_name(b, "command");
    json_builder_add_string_value(b,
        self->server_command != NULL ? self->server_command
                                     : DEFAULT_SERVER_COMMAND);

    json_builder_set_member_name(b, "args");
    json_builder_begin_array(b);
    json_builder_add_string_value(b, "--api-url");
    json_builder_add_string_value(b,
        self->api_url != NULL ? self->api_url : DEFAULT_API_URL);
    if (self->allow_csv != NULL && self->allow_csv[0] != '\0') {
        json_builder_add_string_value(b, "--allow");
        json_builder_add_string_value(b, self->allow_csv);
    }
    json_builder_end_array(b);

    /*
     * The token rides in the config's own env block rather than the
     * daemon's environment.  Two reasons: AiCliClient has no API for
     * setting a child's environment, and putting it there would leak the
     * token to every other MCP server the session spawns.
     */
    json_builder_set_member_name(b, "env");
    json_builder_begin_object(b);
    json_builder_set_member_name(b, "LIBRECLAW_API_TOKEN");
    json_builder_add_string_value(b, token);
    json_builder_end_object(b);

    json_builder_end_object(b);   /* libreclaw */
    json_builder_end_object(b);   /* mcpServers */
    json_builder_end_object(b);   /* root */

    root = json_builder_get_root(b);
    json_generator_set_root(gen, root);
    json_generator_set_pretty(gen, TRUE);

    return json_generator_to_data(gen, NULL);
}

/*
 * Write 0600 from the start.
 *
 * g_file_set_contents() creates with 0666 & ~umask and only then would we
 * chmod, which leaves a window where the token is readable by anyone on
 * the box.  Creating with O_EXCL|0600 closes it.
 */
static gboolean
write_config_file(const gchar *path, const gchar *contents, GError **error)
{
    gint   fd;
    gsize  len;
    gssize written;

    /* A stale file from a crashed run must not survive as someone else's
     * token, so replace rather than fail on EEXIST. */
    g_unlink(path);

    fd = g_open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0) {
        g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_IO,
                    "Cannot create %s: %s", path, g_strerror(errno));
        return FALSE;
    }

    len = strlen(contents);
    written = write(fd, contents, len);
    close(fd);

    if (written < 0 || (gsize)written != len) {
        g_unlink(path);
        g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_IO,
                    "Short write to %s", path);
        return FALSE;
    }

    return TRUE;
}

/* ========================================================================= */
/* GObject                                                                   */
/* ========================================================================= */

static void
lc_session_mcp_provisioner_dispose(GObject *object)
{
    LcSessionMcpProvisioner *self = LC_SESSION_MCP_PROVISIONER(object);

    /* Unlink every file we created.  Leaving a live token on disk after
     * shutdown would outlive the server that could honour it, but it
     * would still be a readable secret. */
    if (self->provisioned != NULL) {
        GHashTableIter it;
        gpointer       key, value;

        g_hash_table_iter_init(&it, self->provisioned);
        while (g_hash_table_iter_next(&it, &key, &value))
            g_unlink((const gchar *)value);

        g_clear_pointer(&self->provisioned, g_hash_table_unref);
    }

    g_clear_pointer(&self->server_command, g_free);
    g_clear_pointer(&self->api_url, g_free);
    g_clear_pointer(&self->allow_csv, g_free);
    g_clear_pointer(&self->scopes, g_strfreev);

    G_OBJECT_CLASS(lc_session_mcp_provisioner_parent_class)->dispose(object);
}

static void
lc_session_mcp_provisioner_class_init(LcSessionMcpProvisionerClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);

    object_class->dispose = lc_session_mcp_provisioner_dispose;
}

static void
lc_session_mcp_provisioner_init(LcSessionMcpProvisioner *self)
{
    self->provisioned = g_hash_table_new_full(g_str_hash, g_str_equal,
                                              g_free, g_free);
    self->ttl_seconds = 0;
}

LcSessionMcpProvisioner *
lc_session_mcp_provisioner_new(LcApiServer *api_server)
{
    LcSessionMcpProvisioner *self;

    g_return_val_if_fail(LC_IS_API_SERVER(api_server), NULL);

    self = g_object_new(LC_TYPE_SESSION_MCP_PROVISIONER, NULL);
    self->api_server = api_server;

    return self;
}

/* ========================================================================= */
/* Configuration                                                             */
/* ========================================================================= */

void
lc_session_mcp_provisioner_set_server_command(
    LcSessionMcpProvisioner *self,
    const gchar             *command)
{
    g_return_if_fail(LC_IS_SESSION_MCP_PROVISIONER(self));

    g_free(self->server_command);
    self->server_command = g_strdup(command);
}

void
lc_session_mcp_provisioner_set_api_url(LcSessionMcpProvisioner *self,
                                       const gchar             *url)
{
    g_return_if_fail(LC_IS_SESSION_MCP_PROVISIONER(self));

    g_free(self->api_url);
    self->api_url = g_strdup(url);
}

void
lc_session_mcp_provisioner_set_allow(LcSessionMcpProvisioner *self,
                                     const gchar             *allow_csv)
{
    g_return_if_fail(LC_IS_SESSION_MCP_PROVISIONER(self));

    g_free(self->allow_csv);
    self->allow_csv = g_strdup(allow_csv);
}

void
lc_session_mcp_provisioner_set_scopes(LcSessionMcpProvisioner *self,
                                      const gchar * const     *scopes)
{
    g_return_if_fail(LC_IS_SESSION_MCP_PROVISIONER(self));

    g_strfreev(self->scopes);
    self->scopes = g_strdupv((GStrv)scopes);
}

void
lc_session_mcp_provisioner_set_ttl(LcSessionMcpProvisioner *self,
                                   gint64                   ttl_seconds)
{
    g_return_if_fail(LC_IS_SESSION_MCP_PROVISIONER(self));

    self->ttl_seconds = ttl_seconds > 0 ? ttl_seconds : 0;
}

/* ========================================================================= */
/* Provision / revoke                                                        */
/* ========================================================================= */

gboolean
lc_session_mcp_provision(LcSessionMcpProvisioner *self,
                         LcSession               *session,
                         GError                 **error)
{
    g_autoptr(LcApiKey) key = NULL;
    g_autofree gchar   *dir = NULL;
    g_autofree gchar   *path = NULL;
    g_autofree gchar   *json = NULL;
    g_autofree gchar   *basename = NULL;
    const gchar        *session_key;

    g_return_val_if_fail(LC_IS_SESSION_MCP_PROVISIONER(self), FALSE);
    g_return_val_if_fail(LC_IS_SESSION(session), FALSE);

    session_key = lc_session_get_session_key(session);
    if (session_key == NULL) {
        g_set_error_literal(error, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                            "Session has no key");
        return FALSE;
    }

    /* Replacing an existing provisioning: drop the old file and key
     * first, so a failure part-way through cannot leave the previous
     * token valid with no file, or vice versa. */
    lc_session_mcp_revoke(self, session_key);

    dir = ensure_runtime_dir(error);
    if (dir == NULL)
        return FALSE;

    key = lc_api_server_mint_session_key(self->api_server, session_key,
                                         (const gchar * const *)self->scopes,
                                         self->ttl_seconds);
    if (key == NULL) {
        g_set_error_literal(error, LC_ERROR, LC_ERROR_API_AUTH,
                            "Cannot mint session key");
        return FALSE;
    }

    /*
     * Name the file by a random UUID, not the session key: session keys
     * contain ':', '!' and '@' and are not filename-safe, and putting a
     * room and user id into a path is a needless disclosure.
     */
    {
        g_autofree gchar *uuid = g_uuid_string_random();

        basename = g_strdup_printf("mcp-%s.json", uuid);
    }
    path = g_build_filename(dir, basename, NULL);

    json = build_config_json(self, lc_api_key_get_key(key));

    if (!write_config_file(path, json, error)) {
        lc_api_server_remove_key(self->api_server,
                                 lc_api_key_get_name(key));
        return FALSE;
    }

    g_hash_table_insert(self->provisioned, g_strdup(session_key),
                        g_strdup(path));

    lc_session_set_mcp_config_path(session, path);

    g_debug("session-mcp: provisioned %s -> %s", session_key, path);

    return TRUE;
}

gboolean
lc_session_mcp_revoke(LcSessionMcpProvisioner *self,
                      const gchar             *session_key)
{
    g_autofree gchar *key_name = NULL;
    const gchar      *path;

    g_return_val_if_fail(LC_IS_SESSION_MCP_PROVISIONER(self), FALSE);
    g_return_val_if_fail(session_key != NULL, FALSE);

    path = g_hash_table_lookup(self->provisioned, session_key);
    if (path == NULL)
        return FALSE;

    g_unlink(path);

    /* Must match lc_api_server_mint_session_key()'s naming. */
    key_name = g_strdup_printf("session:%s", session_key);
    lc_api_server_remove_key(self->api_server, key_name);

    g_hash_table_remove(self->provisioned, session_key);

    g_debug("session-mcp: revoked %s", session_key);

    return TRUE;
}

guint
lc_session_mcp_provisioner_get_count(LcSessionMcpProvisioner *self)
{
    g_return_val_if_fail(LC_IS_SESSION_MCP_PROVISIONER(self), 0);

    return g_hash_table_size(self->provisioned);
}
