/*
 * lc-audit-log.c - Audit log for tracking all significant events
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"

#include <string.h>
#include <time.h>

/* ------------------------------------------------------------------ */
/* Private instance structure                                          */
/* ------------------------------------------------------------------ */

struct _LcAuditLog {
    GObject      parent_instance;
    LcDatabase  *database;      /* borrowed, not owned */
    GPtrArray   *hooks;         /* (element-type LcAuditHook) borrowed refs */
};

G_DEFINE_FINAL_TYPE(LcAuditLog, lc_audit_log, G_TYPE_OBJECT)

/* ------------------------------------------------------------------ */
/* GObject lifecycle                                                   */
/* ------------------------------------------------------------------ */

static void
lc_audit_log_dispose(GObject *object)
{
    LcAuditLog *self = LC_AUDIT_LOG(object);

    /* database and hooks are borrowed -- do not unref */
    self->database = NULL;
    g_clear_pointer(&self->hooks, g_ptr_array_unref);

    G_OBJECT_CLASS(lc_audit_log_parent_class)->dispose(object);
}

static void
lc_audit_log_class_init(LcAuditLogClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);
    object_class->dispose = lc_audit_log_dispose;
}

static void
lc_audit_log_init(LcAuditLog *self)
{
    self->database = NULL;
    self->hooks    = g_ptr_array_new();
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */

LcAuditLog *
lc_audit_log_new(LcDatabase *db)
{
    LcAuditLog *self;

    g_return_val_if_fail(LC_IS_DATABASE(db), NULL);

    self = g_object_new(LC_TYPE_AUDIT_LOG, NULL);
    self->database = db;

    return self;
}

void
lc_audit_log_add_hook(LcAuditLog *self, LcAuditHook *hook)
{
    g_return_if_fail(LC_IS_AUDIT_LOG(self));
    g_return_if_fail(LC_IS_AUDIT_HOOK(hook));

    g_ptr_array_add(self->hooks, hook);
}

void
lc_audit_log_record(
    LcAuditLog  *self,
    const gchar *action,
    const gchar *channel,
    const gchar *room,
    const gchar *sender,
    const gchar *session_key,
    const gchar *detail
)
{
    GError *error = NULL;
    guint   i;

    g_return_if_fail(LC_IS_AUDIT_LOG(self));
    g_return_if_fail(action != NULL);

    /* Notify all registered hooks before persisting */
    for (i = 0; i < self->hooks->len; i++) {
        lc_audit_hook_on_audit_event(
            LC_AUDIT_HOOK(g_ptr_array_index(self->hooks, i)),
            action, channel, room, sender, session_key, detail);
    }

    if (self->database == NULL ||
        !lc_database_is_open(self->database))
    {
        return;
    }

    if (!lc_database_add_audit_entry(self->database,
                                      action, channel, room,
                                      sender, session_key, detail,
                                      &error))
    {
        g_warning("Audit log record failed: %s",
                  error ? error->message : "unknown error");
        g_clear_error(&error);
    }
}

/**
 * format_timestamp:
 * @ts: Unix timestamp
 *
 * Formats a Unix timestamp as ISO 8601 (UTC).
 *
 * Returns: (transfer full): formatted string. Free with g_free().
 */
static gchar *
format_timestamp(gint64 ts)
{
    GDateTime *dt;
    gchar     *result;

    if (ts <= 0)
        return g_strdup("(unknown)");

    dt = g_date_time_new_from_unix_utc(ts);
    if (dt == NULL)
        return g_strdup("(invalid)");

    result = g_date_time_format(dt, "%Y-%m-%d %H:%M:%S UTC");
    g_date_time_unref(dt);

    return result;
}

gchar *
lc_audit_log_query_formatted(
    LcAuditLog  *self,
    const gchar *action,
    const gchar *channel,
    const gchar *sender,
    gint64       since,
    gint         limit,
    gboolean     show_messages,
    gboolean     show_responses
)
{
    GPtrArray *entries;
    GError    *error = NULL;
    GString   *out;
    guint      i;

    g_return_val_if_fail(LC_IS_AUDIT_LOG(self), g_strdup("(no audit log)\n"));

    if (self->database == NULL ||
        !lc_database_is_open(self->database))
    {
        return g_strdup("Audit log: no database available.\n");
    }

    if (limit <= 0)
        limit = 50;

    entries = lc_database_query_audit(self->database,
                                       action, channel, sender,
                                       since, limit, &error);
    if (entries == NULL) {
        g_autofree gchar *msg = NULL;

        msg = g_strdup_printf("Audit log query failed: %s\n",
                              error ? error->message : "unknown error");
        g_clear_error(&error);
        return g_steal_pointer(&msg);
    }

    out = g_string_new(NULL);

    if (entries->len == 0) {
        g_string_append(out, "Audit log: no entries found.\n");
    } else {
        g_string_append_printf(out, "Audit log (%u entries):\n\n",
                               entries->len);

        for (i = 0; i < entries->len; i++) {
            LcDbAuditEntry *entry;
            g_autofree gchar *ts_str = NULL;

            entry = (LcDbAuditEntry *)g_ptr_array_index(entries, i);
            ts_str = format_timestamp(entry->timestamp);

            g_string_append_printf(out, "  [%s] %s", ts_str, entry->action);

            if (entry->channel != NULL)
                g_string_append_printf(out, " ch=%s", entry->channel);
            if (entry->room != NULL)
                g_string_append_printf(out, " room=%s", entry->room);
            if (entry->sender != NULL)
                g_string_append_printf(out, " sender=%s", entry->sender);
            if (entry->session_key != NULL)
                g_string_append_printf(out, " session=%s", entry->session_key);

            /* Include detail body only if appropriate flags are set */
            if (entry->detail != NULL && entry->detail[0] != '\0') {
                gboolean show_detail = FALSE;

                if (g_strcmp0(entry->action, "message_received") == 0)
                    show_detail = show_messages;
                else if (g_strcmp0(entry->action, "ai_response_sent") == 0)
                    show_detail = show_responses;
                else
                    show_detail = TRUE;  /* Other actions always show detail */

                if (show_detail)
                    g_string_append_printf(out, " | %s", entry->detail);
            }

            g_string_append_c(out, '\n');
        }
    }

    g_ptr_array_unref(entries);

    return g_string_free(out, FALSE);
}

LcDatabase *
lc_audit_log_get_database(LcAuditLog *self)
{
    g_return_val_if_fail(LC_IS_AUDIT_LOG(self), NULL);
    return self->database;
}
