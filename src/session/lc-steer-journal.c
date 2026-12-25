/*
 * lc-steer-journal.c - The record of messages folded into a running turn
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"
#include "util/lc-guarded-file.h"
#include <unistd.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <yaml-glib.h>
#include <json-glib/json-glib.h>
#include <glib/gstdio.h>
#include <string.h>
#include <errno.h>

/*
 * One steer: the message, the session whose turn took it, and what the
 * turn said.  Kept in arrival order so trimming drops the oldest.
 */
typedef struct {
    gchar  *message_id;
    gchar  *session_key;
    gchar  *outcome;
    gint64  at;
} SteerEntry;

struct _LcSteerJournal
{
    GObject     parent_instance;

    gchar      *path;      /* NULL: memory only */
    GQueue     *entries;   /* SteerEntry*, oldest first */
    GHashTable *by_id;     /* message id (borrowed) -> SteerEntry* */
    gboolean    torn;      /* the file ends inside an entry */
};

G_DEFINE_FINAL_TYPE(LcSteerJournal, lc_steer_journal, G_TYPE_OBJECT)

static void
steer_entry_free(SteerEntry *entry)
{
    if (entry == NULL)
        return;

    g_free(entry->message_id);
    g_free(entry->session_key);
    g_free(entry->outcome);
    g_free(entry);
}

static void
lc_steer_journal_finalize(GObject *object)
{
    LcSteerJournal *self = LC_STEER_JOURNAL(object);

    g_hash_table_unref(self->by_id);
    g_queue_free_full(self->entries, (GDestroyNotify)steer_entry_free);
    g_free(self->path);

    G_OBJECT_CLASS(lc_steer_journal_parent_class)->finalize(object);
}

static void
lc_steer_journal_class_init(LcSteerJournalClass *klass)
{
    G_OBJECT_CLASS(klass)->finalize = lc_steer_journal_finalize;
}

static void
lc_steer_journal_init(LcSteerJournal *self)
{
    self->entries = g_queue_new();
    self->by_id   = g_hash_table_new(g_str_hash, g_str_equal);
}

LcSteerJournal *
lc_steer_journal_new(const gchar *path)
{
    LcSteerJournal *self;

    self = g_object_new(LC_TYPE_STEER_JOURNAL, NULL);
    self->path = g_strdup(path);

    return self;
}

/* Adds one entry in memory, dropping the oldest past the cap. */
static void
journal_add(
    LcSteerJournal *self,
    const gchar    *message_id,
    const gchar    *session_key,
    const gchar    *outcome,
    gint64          at
){
    SteerEntry *entry;

    entry = g_new0(SteerEntry, 1);
    entry->message_id  = g_strdup(message_id);
    entry->session_key = g_strdup(session_key);
    entry->outcome     = g_strdup(outcome);
    entry->at          = at;

    g_queue_push_tail(self->entries, entry);
    g_hash_table_replace(self->by_id, entry->message_id, entry);

    while (g_queue_get_length(self->entries) > LC_STEER_JOURNAL_MAX_ENTRIES) {
        SteerEntry *oldest = g_queue_pop_head(self->entries);

        /* Only if the table still names this entry, not a newer one. */
        if (g_hash_table_lookup(self->by_id, oldest->message_id) == oldest)
            g_hash_table_remove(self->by_id, oldest->message_id);
        steer_entry_free(oldest);
    }
}

/*
 * A YAML double-quoted scalar for @text.  JSON's string escapes are a
 * subset of YAML's double-quoted ones, so json-glib's quoting is safe
 * here, and an id or a session key holding a colon or a quote cannot
 * break the entry -- session keys always hold a colon.
 */
static gchar *
yaml_quote(const gchar *text)
{
    g_autoptr(JsonNode) node = json_node_new(JSON_NODE_VALUE);

    json_node_set_string(node, text != NULL ? text : "");
    return json_to_string(node, FALSE);
}

/* One entry as the lines appended to the file. */
static gchar *
entry_to_yaml(const SteerEntry *entry)
{
    g_autofree gchar *id = yaml_quote(entry->message_id);
    g_autofree gchar *session = yaml_quote(entry->session_key);
    g_autofree gchar *outcome = yaml_quote(entry->outcome);

    return g_strdup_printf("- message_id: %s\n"
                           "  session: %s\n"
                           "  outcome: %s\n"
                           "  at: %" G_GINT64_FORMAT "\n",
                           id, session, outcome, entry->at);
}

/* Rewrites the whole file from memory, atomically. */
static gboolean
journal_rewrite(
    LcSteerJournal  *self,
    GError         **error
){
    g_autoptr(GString) out = g_string_new(NULL);
    GList *iter;

    if (self->path == NULL)
        return TRUE;

    for (iter = self->entries->head; iter != NULL; iter = iter->next) {
        g_autofree gchar *lines = entry_to_yaml(iter->data);

        g_string_append(out, lines);
    }

    return lc_guarded_set_contents(self->path, out->str, (gssize)out->len,
                                   0600, error);
}

/* Every entry of the sequence @parser read, into memory. */
static void
journal_add_parsed(LcSteerJournal *self, YamlParser *parser)
{
    YamlNode *root = yaml_parser_get_root(parser);
    YamlSequence *seq;
    guint count;
    guint i;

    /* An empty file is an empty journal. */
    if (root == NULL || yaml_node_get_node_type(root) != YAML_NODE_SEQUENCE)
        return;

    seq = yaml_node_get_sequence(root);
    count = yaml_sequence_get_length(seq);

    for (i = 0; i < count; i++) {
        YamlNode *elem = yaml_sequence_get_element(seq, i);
        YamlMapping *entry;
        const gchar *id;
        const gchar *outcome;

        if (elem == NULL || yaml_node_get_node_type(elem) != YAML_NODE_MAPPING)
            continue;

        entry = yaml_node_get_mapping(elem);
        id = yaml_mapping_get_string_member(entry, "message_id");
        outcome = yaml_mapping_get_string_member(entry, "outcome");

        /* No outcome: the entry a crash cut short, never recorded */
        if (id == NULL || *id == '\0' || outcome == NULL ||
            *outcome == '\0' || g_hash_table_contains(self->by_id, id))
            continue;

        journal_add(self, id,
                    yaml_mapping_get_string_member(entry, "session"),
                    outcome,
                    yaml_mapping_has_member(entry, "at")
                        ? yaml_mapping_get_int_member(entry, "at") : 0);
    }
}

/*
 * The first entry at or after @p in the file @text, or NULL: where a
 * damaged file is taken apart.  Quoted values hold no newline, so a line
 * that starts so is an entry's first.
 */
static const gchar *
journal_next_entry(const gchar *text, const gchar *p)
{
    static const gchar start[] = "- message_id: ";

    while ((p = strstr(p, start)) != NULL) {
        if (p == text || p[-1] == '\n')
            return p;
        p++;
    }
    return NULL;
}

/*
 * A file that is no YAML as a whole: a crash or a full disk cut an entry
 * short, and with it every entry before and after was lost to the parser.
 * Each entry is read by itself, so only the damaged one is.
 */
static void
journal_add_salvaged(LcSteerJournal *self, const gchar *text)
{
    const gchar *start = journal_next_entry(text, text);

    while (start != NULL) {
        g_autoptr(YamlParser) parser = yaml_parser_new();
        const gchar *next = journal_next_entry(text, start + 1);
        gssize length = next != NULL ? next - start : (gssize)strlen(start);

        if (yaml_parser_load_from_data(parser, start, length, NULL))
            journal_add_parsed(self, parser);
        start = next;
    }
}

gboolean
lc_steer_journal_load(
    LcSteerJournal  *self,
    GError         **error
){
    g_autoptr(YamlParser) parser = NULL;
    g_autoptr(GError) damage = NULL;
    g_autofree gchar *text = NULL;
    gsize length = 0;
    guint count = 0;
    const gchar *p;

    g_return_val_if_fail(LC_IS_STEER_JOURNAL(self), FALSE);

    if (self->path == NULL ||
        !lc_guarded_exists(self->path))
        return TRUE;

    if (!lc_guarded_get_contents(self->path, LC_GUARDED_STORE_MAX, &text,
                                 &length, error))
        return FALSE;

    parser = yaml_parser_new();
    if (yaml_parser_load_from_data(parser, text, (gssize)length, &damage)) {
        journal_add_parsed(self, parser);
    } else {
        journal_add_salvaged(self, text);
        g_warning("The steer journal %s was damaged (%s); %u entries were "
                  "read from it", self->path, damage->message,
                  g_queue_get_length(self->entries));
    }

    for (p = journal_next_entry(text, text); p != NULL;
         p = journal_next_entry(text, p + 1))
        count++;

    /*
     * Rewritten with what was kept when it was damaged, or ends without a
     * newline: the next entry would be appended to the torn line and be
     * lost as well.  And past the cap, so an append-only file does not
     * grow for ever on a long-lived agent.
     */
    if (damage != NULL || count != g_queue_get_length(self->entries) ||
        (length > 0 && text[length - 1] != '\n'))
        return journal_rewrite(self, error);

    return TRUE;
}

gboolean
lc_steer_journal_record(
    LcSteerJournal  *self,
    const gchar     *message_id,
    const gchar     *session_key,
    const gchar     *outcome,
    GError         **error
){
    g_autofree gchar *lines = NULL;
    SteerEntry *entry;
    FILE *file;
    gint fd;
    gboolean ok;

    g_return_val_if_fail(LC_IS_STEER_JOURNAL(self), FALSE);
    g_return_val_if_fail(message_id != NULL && *message_id != '\0', FALSE);
    g_return_val_if_fail(outcome != NULL, FALSE);

    /* Once: the same message steered twice is still one steer. */
    if (g_hash_table_contains(self->by_id, message_id))
        return TRUE;

    journal_add(self, message_id, session_key, outcome,
                g_get_real_time() / G_USEC_PER_SEC);

    if (self->path == NULL)
        return TRUE;

    /* The last append failed part-way: write the file afresh, or this
     * entry would go on the end of the torn one */
    if (self->torn) {
        if (!journal_rewrite(self, error))
            return FALSE;
        self->torn = FALSE;
        return TRUE;
    }

    entry = g_hash_table_lookup(self->by_id, message_id);
    lines = entry_to_yaml(entry);

    /*
     * Appended, not rewritten: one steer is one small write, and a
     * crash part-way through it loses at most this entry -- the rest of
     * the file is untouched.  0600 because a session key names who was
     * talking to whom.
     */
    fd = lc_guarded_open(self->path, O_WRONLY | O_CREAT | O_APPEND, 0600);
    file = fd >= 0 ? fdopen(fd, "a") : NULL;
    if (file == NULL) {
        gint saved = errno;

        if (fd >= 0)
            close(fd);
        g_set_error(error, G_FILE_ERROR, g_file_error_from_errno(saved),
                    "could not open the steer journal %s: %s", self->path,
                    g_strerror(saved));
        return FALSE;
    }

    (void)fchmod(fd, 0600);

    ok = fputs(lines, file) >= 0;
    ok = (fflush(file) == 0) && ok;

    if (fclose(file) != 0)
        ok = FALSE;

    if (!ok) {
        self->torn = TRUE;
        g_set_error(error, G_FILE_ERROR, G_FILE_ERROR_IO,
                    "could not write the steer journal %s", self->path);
        return FALSE;
    }

    return TRUE;
}

const gchar *
lc_steer_journal_lookup(
    LcSteerJournal *self,
    const gchar    *message_id
){
    SteerEntry *entry;

    g_return_val_if_fail(LC_IS_STEER_JOURNAL(self), NULL);

    if (message_id == NULL)
        return NULL;

    entry = g_hash_table_lookup(self->by_id, message_id);

    return entry != NULL ? entry->outcome : NULL;
}

guint
lc_steer_journal_get_count(LcSteerJournal *self)
{
    g_return_val_if_fail(LC_IS_STEER_JOURNAL(self), 0);

    return g_queue_get_length(self->entries);
}
