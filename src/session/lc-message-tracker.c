/*
 * lc-message-tracker.c - In-flight message tracking
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"
#include "util/lc-guarded-file.h"
#include "db/lc-database-private.h"
#include <yaml-glib.h>
#include <string.h>

#define MESSAGE_PERSIST_FILENAME "messages.yaml"
#define BODY_PREVIEW_LEN 50

/* ========================================================================= */
/* LcTrackedMessage                                                          */
/* ========================================================================= */

struct _LcTrackedMessage
{
    gchar  *id;
    gchar  *session_key;
    gchar  *ai_session_id;
    gchar  *channel;
    gchar  *room;
    gchar  *sender;
    gchar  *body_preview;
    gint64  received_at;
    gchar  *body;          /* full text, only when body_kept == 1 */
    gint    body_kept;     /* -1 unknown, 0 no, 1 yes */
    gint    turn_started;  /* -1 unknown, 0 no, 1 yes */
};

static LcTrackedMessage *
lc_tracked_message_new(
    const gchar *id,
    const gchar *session_key,
    const gchar *ai_session_id,
    const gchar *channel,
    const gchar *room,
    const gchar *sender,
    const gchar *body_preview,
    gint64       received_at,
    const gchar *body,
    gint         body_kept,
    gint         turn_started
){
    LcTrackedMessage *msg;

    msg = g_slice_new0(LcTrackedMessage);
    msg->id             = g_strdup(id);
    msg->session_key    = g_strdup(session_key);
    msg->ai_session_id  = lc_stored_session_id(session_key, ai_session_id);
    msg->channel        = g_strdup(channel);
    msg->room           = g_strdup(room);
    msg->sender         = g_strdup(sender);
    msg->body_preview   = g_strdup(body_preview);
    msg->received_at    = received_at;
    msg->turn_started   = turn_started;
    msg->body_kept      = body_kept;
    /*
     * A kept flag with no text is not a message.  Drop the flag so a
     * resume asks for it again instead of sending an empty invention.
     */
    if (msg->body_kept == 1 && body == NULL)
        msg->body_kept = 0;
    if (msg->body_kept == 1)
        msg->body = g_strdup(body);

    return msg;
}

static void
lc_tracked_message_free(LcTrackedMessage *msg)
{
    if (msg == NULL)
        return;

    g_free(msg->id);
    g_free(msg->session_key);
    g_free(msg->ai_session_id);
    g_free(msg->channel);
    g_free(msg->room);
    g_free(msg->sender);
    g_free(msg->body_preview);
    g_free(msg->body);
    g_slice_free(LcTrackedMessage, msg);
}

const gchar *
lc_tracked_message_get_id(const LcTrackedMessage *msg)
{
    return msg ? msg->id : NULL;
}

const gchar *
lc_tracked_message_get_session_key(const LcTrackedMessage *msg)
{
    return msg ? msg->session_key : NULL;
}

const gchar *
lc_tracked_message_get_ai_session_id(const LcTrackedMessage *msg)
{
    return msg ? msg->ai_session_id : NULL;
}

const gchar *
lc_tracked_message_get_channel(const LcTrackedMessage *msg)
{
    return msg ? msg->channel : NULL;
}

const gchar *
lc_tracked_message_get_room(const LcTrackedMessage *msg)
{
    return msg ? msg->room : NULL;
}

const gchar *
lc_tracked_message_get_sender(const LcTrackedMessage *msg)
{
    return msg ? msg->sender : NULL;
}

const gchar *
lc_tracked_message_get_body_preview(const LcTrackedMessage *msg)
{
    return msg ? msg->body_preview : NULL;
}

gint64
lc_tracked_message_get_received_at(const LcTrackedMessage *msg)
{
    return msg ? msg->received_at : 0;
}

const gchar *
lc_tracked_message_get_body(const LcTrackedMessage *msg)
{
    return msg ? msg->body : NULL;
}

gint
lc_tracked_message_get_body_kept(const LcTrackedMessage *msg)
{
    return msg ? msg->body_kept : -1;
}

gint
lc_tracked_message_get_turn_started(const LcTrackedMessage *msg)
{
    return msg ? msg->turn_started : -1;
}

/* The numeric prefix of msg-<seq>-<unix>, or 0 when the id is not that. */
static guint
tracked_id_seq(const gchar *id)
{
    const gchar *p;
    guint n;

    if (id == NULL || strncmp(id, "msg-", 4) != 0)
        return 0;

    p = id + 4;
    if (*p < '0' || *p > '9')
        return 0;

    n = 0;
    while (*p >= '0' && *p <= '9') {
        n = (n * 10u) + (guint)(*p - '0');
        p++;
    }
    if (*p != '-')
        return 0;

    return n;
}

static gint
tracked_message_cmp(gconstpointer a, gconstpointer b)
{
    const LcTrackedMessage *ma;
    const LcTrackedMessage *mb;
    guint sa;
    guint sb;

    ma = *(LcTrackedMessage * const *)a;
    mb = *(LcTrackedMessage * const *)b;

    if (ma->received_at < mb->received_at)
        return -1;
    if (ma->received_at > mb->received_at)
        return 1;

    sa = tracked_id_seq(ma->id);
    sb = tracked_id_seq(mb->id);
    if (sa < sb)
        return -1;
    if (sa > sb)
        return 1;

    return g_strcmp0(ma->id, mb->id);
}

/* ========================================================================= */
/* LcMessageTracker                                                          */
/* ========================================================================= */

struct _LcMessageTracker
{
    GObject     parent_instance;

    GPtrArray  *messages;     /* array of LcTrackedMessage* */
    gchar      *persist_dir;
    LcDatabase *database;     /* optional SQLite backend */
    guint       next_seq;     /* monotonic sequence for ID generation */
    GMutex      lock;         /* held across the in-memory row and its write */
};

G_DEFINE_FINAL_TYPE(LcMessageTracker, lc_message_tracker, G_TYPE_OBJECT)

static gboolean tracker_save_unlocked(LcMessageTracker *self, GError **error);
static gboolean tracker_load_unlocked(LcMessageTracker *self, GError **error);

static void
lc_message_tracker_dispose(GObject *object)
{
    LcMessageTracker *self = LC_MESSAGE_TRACKER(object);

    if (self->messages != NULL) {
        g_ptr_array_unref(self->messages);
        self->messages = NULL;
    }
    g_clear_object(&self->database);

    G_OBJECT_CLASS(lc_message_tracker_parent_class)->dispose(object);
}

static void
lc_message_tracker_finalize(GObject *object)
{
    LcMessageTracker *self = LC_MESSAGE_TRACKER(object);

    g_free(self->persist_dir);
    g_mutex_clear(&self->lock);

    G_OBJECT_CLASS(lc_message_tracker_parent_class)->finalize(object);
}

static void
lc_message_tracker_class_init(LcMessageTrackerClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);

    object_class->dispose  = lc_message_tracker_dispose;
    object_class->finalize = lc_message_tracker_finalize;
}

static void
lc_message_tracker_init(LcMessageTracker *self)
{
    self->messages   = NULL;
    self->next_seq   = 1;
    g_mutex_init(&self->lock);
}

/**
 * make_body_preview:
 *
 * Truncates body to ~BODY_PREVIEW_LEN chars at word boundary.
 */
static gchar *
make_body_preview(const gchar *body)
{
    gsize len;
    gsize cut;

    if (body == NULL)
        return g_strdup("(empty)");

    len = strlen(body);
    if (len <= BODY_PREVIEW_LEN)
        return g_strdup(body);

    cut = BODY_PREVIEW_LEN;
    while (cut > 0 && body[cut] != ' ')
        cut--;
    /*
     * No space at all (unspaced CJK, a run of emoji): cut there, but at a
     * character boundary.  Half a character makes PostgreSQL refuse the
     * row, and with it the rest of the save.
     */
    if (cut == 0) {
        cut = BODY_PREVIEW_LEN;
        while (cut > 0 && ((guchar)body[cut] & 0xC0) == 0x80)
            cut--;
    }

    return g_strndup(body, cut);
}

static void
tracker_sort_unlocked(LcMessageTracker *self)
{
    if (self->messages == NULL)
        return;

    g_ptr_array_sort(self->messages, tracked_message_cmp);
}

LcMessageTracker *
lc_message_tracker_new(const gchar *persist_dir)
{
    LcMessageTracker *self;

    self = g_object_new(LC_TYPE_MESSAGE_TRACKER, NULL);

    self->messages = g_ptr_array_new_with_free_func(
        (GDestroyNotify)lc_tracked_message_free);
    self->persist_dir = g_strdup(persist_dir);

    return self;
}

const gchar *
lc_message_tracker_add(
    LcMessageTracker *self,
    const gchar      *session_key,
    const gchar      *ai_session_id,
    const gchar      *channel,
    const gchar      *room,
    const gchar      *sender,
    const gchar      *body
){
    return lc_message_tracker_add_tracked(self, session_key, ai_session_id,
                                          channel, room, sender, body, TRUE);
}

const gchar *
lc_message_tracker_add_tracked(
    LcMessageTracker *self,
    const gchar      *session_key,
    const gchar      *ai_session_id,
    const gchar      *channel,
    const gchar      *room,
    const gchar      *sender,
    const gchar      *body,
    gboolean          keep_body
){
    LcTrackedMessage *msg;
    g_autofree gchar *id = NULL;
    g_autofree gchar *preview = NULL;
    g_autofree gchar *stored = NULL;
    gint64            now;
    gint              body_kept;
    const gchar      *ret;

    g_return_val_if_fail(LC_IS_MESSAGE_TRACKER(self), NULL);
    g_return_val_if_fail(session_key != NULL, NULL);

    now = g_get_real_time() / G_USEC_PER_SEC;
    preview = make_body_preview(body);
    /*
     * The bound is bytes of the body, not characters.  An empty body is
     * kept.  A NULL body, one past the bound, or one the caller cannot
     * keep (an attachment) stores the preview only.
     */
    body_kept = 0;
    if (keep_body && body != NULL &&
        strlen(body) <= LC_MESSAGE_TRACKER_BODY_MAX) {
        stored = g_strdup(body);
        body_kept = 1;
    }

    g_mutex_lock(&self->lock);

    id = g_strdup_printf("msg-%u-%" G_GINT64_FORMAT, self->next_seq++, now);
    msg = lc_tracked_message_new(
        id, session_key, ai_session_id,
        channel, room, sender, preview, now,
        stored, body_kept, 0);
    g_ptr_array_add(self->messages, msg);

    g_info("Message tracked: '%s' (session '%s', sender '%s')",
           msg->id, session_key, sender ? sender : "(unknown)");

    {
        GError *error = NULL;

        if (!tracker_save_unlocked(self, &error)) {
            g_warning("Failed to save message tracker: %s",
                      error->message);
            g_error_free(error);
        }
    }

    ret = msg->id;
    g_mutex_unlock(&self->lock);
    return ret;
}

gboolean
lc_message_tracker_mark_started(
    LcMessageTracker *self,
    const gchar      *message_id,
    GError          **error
){
    LcTrackedMessage *found;
    guint i;

    g_return_val_if_fail(LC_IS_MESSAGE_TRACKER(self), FALSE);
    g_return_val_if_fail(message_id != NULL, FALSE);

    /*
     * The turn worker calls this, and the write finishes before it
     * returns, which is before the text is given to the CLI.  The
     * tracker lock is held across that write (then the database lock):
     * the flag in memory moves only after the row does.
     */
    g_mutex_lock(&self->lock);

    found = NULL;
    for (i = 0; i < self->messages->len; i++) {
        LcTrackedMessage *msg;

        msg = (LcTrackedMessage *)g_ptr_array_index(self->messages, i);
        if (g_strcmp0(msg->id, message_id) == 0) {
            found = msg;
            break;
        }
    }

    if (found == NULL) {
        g_mutex_unlock(&self->lock);
        if (error == NULL || *error == NULL)
            g_set_error(error, LC_ERROR, LC_ERROR_DATABASE,
                        "tracked message '%s' is not in the tracker",
                        message_id);
        return FALSE;
    }

    if (found->turn_started == 1) {
        g_mutex_unlock(&self->lock);
        return TRUE;
    }

    if (self->database != NULL && lc_database_is_open(self->database)) {
        if (!lc_database_mark_message_started(self->database,
                                              message_id, error)) {
            g_mutex_unlock(&self->lock);
            return FALSE;
        }
        found->turn_started = 1;
        g_mutex_unlock(&self->lock);
        return TRUE;
    }

    found->turn_started = 1;
    if (!tracker_save_unlocked(self, error)) {
        found->turn_started = 0;
        g_mutex_unlock(&self->lock);
        return FALSE;
    }

    g_mutex_unlock(&self->lock);
    return TRUE;
}

gboolean
lc_message_tracker_remove(
    LcMessageTracker *self,
    const gchar      *message_id
){
    guint i;

    g_return_val_if_fail(LC_IS_MESSAGE_TRACKER(self), FALSE);
    g_return_val_if_fail(message_id != NULL, FALSE);

    g_mutex_lock(&self->lock);

    for (i = 0; i < self->messages->len; i++) {
        LcTrackedMessage *msg;

        msg = (LcTrackedMessage *)g_ptr_array_index(self->messages, i);
        if (g_strcmp0(msg->id, message_id) == 0) {
            g_info("Message completed: '%s'", message_id);

            if (self->database != NULL &&
                lc_database_is_open(self->database))
            {
                GError *error = NULL;

                if (!lc_database_remove_message(self->database,
                        message_id, &error))
                {
                    g_warning("Failed to remove message from DB: %s",
                              error->message);
                    g_error_free(error);
                }
            }

            g_ptr_array_remove_index(self->messages, i);

            if (self->database == NULL ||
                !lc_database_is_open(self->database))
            {
                GError *error = NULL;

                if (!tracker_save_unlocked(self, &error)) {
                    g_warning("Failed to save message tracker: %s",
                              error->message);
                    g_error_free(error);
                }
            }
            g_mutex_unlock(&self->lock);
            return TRUE;
        }
    }

    g_mutex_unlock(&self->lock);
    return FALSE;
}

void
lc_message_tracker_clear(LcMessageTracker *self)
{
    guint i;

    g_return_if_fail(LC_IS_MESSAGE_TRACKER(self));

    g_mutex_lock(&self->lock);

    if (self->messages->len == 0) {
        g_mutex_unlock(&self->lock);
        return;
    }

    if (self->database != NULL && lc_database_is_open(self->database)) {
        for (i = 0; i < self->messages->len; i++) {
            LcTrackedMessage *msg;
            GError *error = NULL;

            msg = (LcTrackedMessage *)g_ptr_array_index(self->messages, i);
            if (!lc_database_remove_message(self->database, msg->id, &error)) {
                g_warning("Failed to remove message '%s' from DB: %s",
                          msg->id, error->message);
                g_error_free(error);
            }
        }
    }

    g_info("Message tracker cleared (%u entr%s discarded before restart)",
           self->messages->len,
           self->messages->len == 1 ? "y" : "ies");

    g_ptr_array_set_size(self->messages, 0);

    if (self->database == NULL || !lc_database_is_open(self->database)) {
        GError *error = NULL;

        if (!tracker_save_unlocked(self, &error)) {
            g_warning("Failed to save cleared message tracker: %s",
                      error->message);
            g_error_free(error);
        }
    }

    g_mutex_unlock(&self->lock);
}

guint
lc_message_tracker_get_count(LcMessageTracker *self)
{
    guint n;

    g_return_val_if_fail(LC_IS_MESSAGE_TRACKER(self), 0);

    g_mutex_lock(&self->lock);
    n = self->messages->len;
    g_mutex_unlock(&self->lock);
    return n;
}

GList *
lc_message_tracker_list(LcMessageTracker *self)
{
    GList *list = NULL;
    guint  i;

    g_return_val_if_fail(LC_IS_MESSAGE_TRACKER(self), NULL);

    g_mutex_lock(&self->lock);
    for (i = 0; i < self->messages->len; i++)
        list = g_list_prepend(list,
            g_ptr_array_index(self->messages, i));
    g_mutex_unlock(&self->lock);

    return g_list_reverse(list);
}

gchar *
lc_message_tracker_format(LcMessageTracker *self)
{
    GString *buf;
    guint    i;

    g_return_val_if_fail(LC_IS_MESSAGE_TRACKER(self), NULL);

    g_mutex_lock(&self->lock);

    buf = g_string_new(NULL);
    g_string_append_printf(buf, "In-flight messages (%u):\n",
                            self->messages->len);

    if (self->messages->len == 0) {
        g_string_append(buf, "  (none)\n");
        g_mutex_unlock(&self->lock);
        return g_string_free(buf, FALSE);
    }

    for (i = 0; i < self->messages->len; i++) {
        LcTrackedMessage *msg;

        msg = (LcTrackedMessage *)g_ptr_array_index(self->messages, i);

        g_string_append_printf(buf,
            "\n  %s\n"
            "    Session:  %s\n"
            "    AI:       %s\n"
            "    Sender:   %s\n"
            "    Channel:  %s\n"
            "    Room:     %s\n"
            "    Prompt:   %s\n",
            msg->id,
            msg->session_key  ? msg->session_key  : "(unknown)",
            msg->ai_session_id ? msg->ai_session_id : "(pending)",
            msg->sender        ? msg->sender        : "(unknown)",
            msg->channel       ? msg->channel       : "(unknown)",
            msg->room          ? msg->room          : "(none)",
            msg->body_preview  ? msg->body_preview  : "(empty)");

        if (msg->received_at > 0) {
            g_autoptr(GDateTime) dt = NULL;
            g_autofree gchar    *ts = NULL;

            dt = g_date_time_new_from_unix_utc(msg->received_at);
            if (dt != NULL) {
                ts = g_date_time_format_iso8601(dt);
                g_string_append_printf(buf,
                    "    Received: %s\n", ts);
            }
        }
    }

    g_mutex_unlock(&self->lock);
    return g_string_free(buf, FALSE);
}

/* ========================================================================= */
/* Database backend                                                          */
/* ========================================================================= */

void
lc_message_tracker_set_database(
    LcMessageTracker *self,
    LcDatabase       *db
){
    g_return_if_fail(LC_IS_MESSAGE_TRACKER(self));

    g_mutex_lock(&self->lock);
    g_clear_object(&self->database);
    if (db != NULL)
        self->database = g_object_ref(db);
    g_mutex_unlock(&self->lock);
}

static gboolean
save_messages_to_db(LcMessageTracker *self, GError **error)
{
    guint i;

    for (i = 0; i < self->messages->len; i++) {
        LcTrackedMessage *msg;

        msg = (LcTrackedMessage *)g_ptr_array_index(self->messages, i);
        /*
         * The resume write, not the older eight columns.  A negative
         * flag is stored as unknown, and the body only when it was kept,
         * so a later full save does not invent text or wipe a flag.
         */
        if (!lc_database_save_message_resume(self->database,
                msg->id, msg->session_key, msg->ai_session_id,
                msg->channel, msg->room, msg->sender,
                msg->body_preview, msg->received_at,
                msg->body_kept == 1 ? msg->body : NULL,
                msg->body_kept, msg->turn_started, error))
            return FALSE;
    }

    if (!lc_database_save_next_seq(self->database, self->next_seq, error))
        return FALSE;

    return TRUE;
}

static gboolean
load_messages_from_db(LcMessageTracker *self, GError **error)
{
    GPtrArray *rows;
    guint      i;

    rows = lc_database_load_messages(self->database, error);
    if (rows == NULL)
        return FALSE;

    for (i = 0; i < rows->len; i++) {
        LcDbMessage *row;

        row = (LcDbMessage *)g_ptr_array_index(rows, i);
        g_ptr_array_add(self->messages,
            lc_tracked_message_new(
                row->id, row->session_key, row->ai_session_id,
                row->channel, row->room, row->sender,
                row->body_preview, row->received_at,
                row->body, row->body_kept, row->turn_started));
    }

    g_info("Loaded %u in-flight message(s) from database", rows->len);
    g_ptr_array_unref(rows);

    {
        guint restored;

        restored = lc_database_load_next_seq(self->database);
        if (restored > self->next_seq)
            self->next_seq = restored;
    }

    tracker_sort_unlocked(self);
    return TRUE;
}

/* ========================================================================= */
/* Persistence                                                               */
/* ========================================================================= */

static gboolean
tracker_save_unlocked(
    LcMessageTracker *self,
    GError          **error
){
    YamlMapping    *root;
    YamlSequence   *messages_seq;
    YamlDocument   *doc;
    YamlGenerator  *gen;
    YamlNode       *root_node;
    g_autofree gchar *filepath = NULL;
    gboolean         ret;
    guint            i;

    if (self->database != NULL && lc_database_is_open(self->database))
        return save_messages_to_db(self, error);

    if (self->persist_dir == NULL) {
        g_set_error_literal(error, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                            "No persist_dir configured");
        return FALSE;
    }

    if (lc_guarded_mkdir(self->persist_dir, 0755) != 0) {
        g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_IO,
                    "Failed to create persist directory: %s",
                    self->persist_dir);
        return FALSE;
    }

    root = yaml_mapping_new();
    messages_seq = yaml_sequence_new();

    for (i = 0; i < self->messages->len; i++) {
        LcTrackedMessage *msg;
        YamlMapping      *entry;
        YamlNode         *entry_node;

        msg = (LcTrackedMessage *)g_ptr_array_index(self->messages, i);
        entry = yaml_mapping_new();

        yaml_mapping_set_string_member(entry, "id", msg->id);
        yaml_mapping_set_string_member(entry, "session_key",
                                        msg->session_key);
        if (msg->ai_session_id != NULL)
            yaml_mapping_set_string_member(entry, "ai_session_id",
                                            msg->ai_session_id);
        if (msg->channel != NULL)
            yaml_mapping_set_string_member(entry, "channel", msg->channel);
        if (msg->room != NULL)
            yaml_mapping_set_string_member(entry, "room", msg->room);
        if (msg->sender != NULL)
            yaml_mapping_set_string_member(entry, "sender", msg->sender);
        if (msg->body_preview != NULL)
            yaml_mapping_set_string_member(entry, "body_preview",
                                            msg->body_preview);
        if (msg->received_at > 0)
            yaml_mapping_set_int_member(entry, "received_at",
                                         msg->received_at);
        /*
         * Unknown (-1) is omitted, so a file an older version reads
         * still loads, and a key that is absent loads back as unknown.
         * The body is written only when it was kept.
         */
        if (msg->body_kept >= 0)
            yaml_mapping_set_int_member(entry, "body_kept",
                                         (gint64)msg->body_kept);
        if (msg->turn_started >= 0)
            yaml_mapping_set_int_member(entry, "turn_started",
                                         (gint64)msg->turn_started);
        if (msg->body_kept == 1 && msg->body != NULL)
            yaml_mapping_set_string_member(entry, "body", msg->body);

        entry_node = yaml_node_new_mapping(entry);
        yaml_sequence_add_element(messages_seq, entry_node);
        yaml_node_unref(entry_node);
        yaml_mapping_unref(entry);
    }

    yaml_mapping_set_sequence_member(root, "messages", messages_seq);
    yaml_sequence_unref(messages_seq);

    yaml_mapping_set_int_member(root, "next_seq", (gint64)self->next_seq);

    root_node = yaml_node_new_mapping(root);
    doc = yaml_document_new_with_root(root_node);
    yaml_node_unref(root_node);
    yaml_mapping_unref(root);

    gen = yaml_generator_new();
    yaml_generator_set_document(gen, doc);

    filepath = g_build_filename(self->persist_dir,
                                MESSAGE_PERSIST_FILENAME, NULL);
    ret = lc_guarded_yaml_save(gen, filepath, error);

    g_object_unref(gen);
    g_object_unref(doc);

    return ret;
}

gboolean
lc_message_tracker_save(
    LcMessageTracker *self,
    GError          **error
){
    gboolean ok;

    g_return_val_if_fail(LC_IS_MESSAGE_TRACKER(self), FALSE);

    g_mutex_lock(&self->lock);
    ok = tracker_save_unlocked(self, error);
    g_mutex_unlock(&self->lock);
    return ok;
}

static gboolean
tracker_load_unlocked(
    LcMessageTracker *self,
    GError          **error
){
    g_autofree gchar *filepath = NULL;
    YamlParser       *parser;
    YamlNode         *root_node;
    YamlMapping      *root;
    YamlNode         *messages_node;
    GError           *local_error = NULL;

    if (self->database != NULL && lc_database_is_open(self->database))
        return load_messages_from_db(self, error);

    if (self->persist_dir == NULL)
        return TRUE;

    filepath = g_build_filename(self->persist_dir,
                                MESSAGE_PERSIST_FILENAME, NULL);

    if (!lc_guarded_exists(filepath))
        return TRUE;

    parser = yaml_parser_new();
    if (!lc_guarded_yaml_load(parser, filepath, &local_error)) {
        g_object_unref(parser);
        g_propagate_error(error, local_error);
        return FALSE;
    }

    root_node = yaml_parser_get_root(parser);
    if (root_node == NULL ||
        yaml_node_get_node_type(root_node) != YAML_NODE_MAPPING)
    {
        g_object_unref(parser);
        return TRUE;
    }

    root = yaml_node_get_mapping(root_node);
    messages_node = yaml_mapping_get_member(root, "messages");

    if (messages_node != NULL &&
        yaml_node_get_node_type(messages_node) == YAML_NODE_SEQUENCE)
    {
        YamlSequence *seq;
        guint         count;
        guint         i;

        seq   = yaml_node_get_sequence(messages_node);
        count = yaml_sequence_get_length(seq);

        for (i = 0; i < count; i++) {
            YamlNode    *elem;
            YamlMapping *entry;
            const gchar *id;
            const gchar *session_key;
            const gchar *body;
            gint         body_kept;
            gint         turn_started;

            elem = yaml_sequence_get_element(seq, i);
            if (elem == NULL ||
                yaml_node_get_node_type(elem) != YAML_NODE_MAPPING)
                continue;

            entry = yaml_node_get_mapping(elem);
            id = yaml_mapping_get_string_member(entry, "id");
            session_key = yaml_mapping_get_string_member(entry,
                                                          "session_key");

            if (id == NULL || session_key == NULL)
                continue;

            body = NULL;
            body_kept = -1;
            turn_started = -1;
            if (yaml_mapping_has_member(entry, "body_kept"))
                body_kept = (gint)yaml_mapping_get_int_member(entry,
                                                               "body_kept");
            if (yaml_mapping_has_member(entry, "turn_started"))
                turn_started = (gint)yaml_mapping_get_int_member(entry,
                                                              "turn_started");
            if (yaml_mapping_has_member(entry, "body"))
                body = yaml_mapping_get_string_member(entry, "body");

            g_ptr_array_add(self->messages,
                lc_tracked_message_new(
                    id, session_key,
                    yaml_mapping_get_string_member(entry, "ai_session_id"),
                    yaml_mapping_get_string_member(entry, "channel"),
                    yaml_mapping_get_string_member(entry, "room"),
                    yaml_mapping_get_string_member(entry, "sender"),
                    yaml_mapping_get_string_member(entry, "body_preview"),
                    yaml_mapping_has_member(entry, "received_at")
                        ? yaml_mapping_get_int_member(entry, "received_at")
                        : 0,
                    body, body_kept, turn_started));
        }

        g_info("Loaded %u in-flight message(s) from %s",
               self->messages->len, filepath);
    }

    if (yaml_mapping_has_member(root, "next_seq")) {
        guint restored = (guint)yaml_mapping_get_int_member(root, "next_seq");
        if (restored > self->next_seq)
            self->next_seq = restored;
    }

    tracker_sort_unlocked(self);
    g_object_unref(parser);
    return TRUE;
}

gboolean
lc_message_tracker_load(
    LcMessageTracker *self,
    GError          **error
){
    gboolean ok;

    g_return_val_if_fail(LC_IS_MESSAGE_TRACKER(self), FALSE);

    g_mutex_lock(&self->lock);
    ok = tracker_load_unlocked(self, error);
    g_mutex_unlock(&self->lock);
    return ok;
}
