/*
 * lc-email-channel.c - Email messaging channel via IMAP/SMTP
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"
#include "util/lc-source.h"
#include "channel/lc-email-channel-private.h"
#include "channel/lc-email-mime.h"
#include "channel/lc-email-transport.h"

#include <json-glib/json-glib.h>
#include <libetpan/libetpan.h>
#include <yaml-glib.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>

#define DEFAULT_POLL_INTERVAL 30
#define DEFAULT_MAX_EMAIL_SIZE (10 * 1024 * 1024)  /* 10MB */
#define IDLE_TIMEOUT_SECONDS (29 * 60)  /* 29 minutes - server timeout */
#define ATTACHMENT_DIR_DEFAULT "attachments"
#define EMAIL_CACHE_MAX_SIZE 50         /* max cached original emails */
#define DEFAULT_CONVERTER_TIMEOUT_MS (30 * 1000)

/* ========================================================================= */
/* EmailCacheEntry — stores original email data for thread-reply support      */
/* ========================================================================= */

typedef struct {
    gchar  *message_id; /* Message-ID header value (without angle brackets) */
    gchar  *subject;    /* original subject line */
    gchar  *body;       /* plain-text body of original email */
    gint64  timestamp;  /* g_get_monotonic_time() for LRU eviction */
} EmailCacheEntry;

static void
email_cache_entry_free(gpointer data)
{
    EmailCacheEntry *e = (EmailCacheEntry *)data;

    if (e == NULL)
        return;

    g_free(e->message_id);
    g_free(e->subject);
    g_free(e->body);
    g_slice_free(EmailCacheEntry, e);
}

/* ========================================================================= */
/* FetchedEmail — result of one email collected by the poll thread            */
/* ========================================================================= */

typedef struct {
    gchar    *from;
    gchar    *folder;
    gchar    *subject;
    gchar    *message_id;
    gchar    *body;       /* formatted body for LcInboundMessage */
    gchar    *email_body; /* raw body text kept for email_cache_put */
    guint32   uid;
    gboolean  sender_trusted; /* lc_email_channel_sender_trusted() (#714) */
    GPtrArray *attachments;   /* LcAttachment*, saved by the worker */
} FetchedEmail;

static void
fetched_email_free(gpointer data)
{
    FetchedEmail *fe = (FetchedEmail *)data;

    if (fe == NULL)
        return;

    g_free(fe->from);
    g_free(fe->folder);
    g_free(fe->subject);
    g_free(fe->message_id);
    g_free(fe->body);
    g_free(fe->email_body);
    g_clear_pointer(&fe->attachments, g_ptr_array_unref);
    g_slice_free(FetchedEmail, fe);
}

/*
 * How far one folder has been read.  The main thread owns it; a poll works
 * on a copy, which replaces it when the poll is done.
 */
typedef struct {
    guint32  uid_validity;  /* what the UIDs below belong to; 0 is unknown */
    guint32  last_uid;      /* read up to here */
    gboolean unseen;        /* the unread mail of the start is not all read
                             * yet, so that is what to ask for */
    guint32  failed_uid;    /* the message that could not be fetched, or 0 */
    guint    failures;      /* how many polls in a row it could not */
    gboolean closed;        /* it could not be selected, and that is said */
} FolderState;

/* The state of @folder in @states, made when there is none yet. */
static FolderState *
folder_state(
    GHashTable  *states,
    const gchar *folder
){
    FolderState *state = g_hash_table_lookup(states, folder);

    if (state == NULL) {
        state = g_new0(FolderState, 1);
        state->unseen = TRUE;
        g_hash_table_insert(states, g_strdup(folder), state);
    }
    return state;
}

/*
 * folder_selected:
 *
 * Says when a folder stops being readable and when it is again, once each
 * and not at every poll (VENTURE #1014).  A folder that is misspelt, or
 * was removed, was mentioned only at info: the channel read as connected
 * and its mail never came.  @result is what SELECT returned.
 */
static void
folder_selected(
    FolderState *state,
    const gchar *folder,
    mailimap    *imap,
    int          result
){
    g_autofree gchar *why = NULL;

    if (result == MAILIMAP_NO_ERROR) {
        if (state->closed)
            g_message("Email: folder '%s' can be read again", folder);
        state->closed = FALSE;
        return;
    }
    if (state->closed)
        return;
    state->closed = TRUE;

    /* libetpan keeps the text of the last answer; it is this SELECT's
     * only when the server did answer.  Its words, so no control
     * characters. */
    if (result == MAILIMAP_ERROR_SELECT && imap->imap_response != NULL &&
        imap->imap_response[0] != '\0')
        why = g_strescape(imap->imap_response, NULL);
    else
        why = g_strdup_printf("no usable answer, libetpan error %d", result);
    g_warning("Email: folder '%s' cannot be selected: %s; no mail is read "
              "from it until this works", folder, why);
}

/* How many polls a message that cannot be fetched is waited for. */
#define FETCH_TRIES (3)

static GHashTable *
folder_states_copy(GHashTable *states)
{
    GHashTable *copy = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                             g_free);
    GHashTableIter iter;
    gpointer folder;
    gpointer state;

    g_hash_table_iter_init(&iter, states);
    while (g_hash_table_iter_next(&iter, &folder, &state))
        g_hash_table_insert(copy, g_strdup(folder),
                            g_memdup2(state, sizeof(FolderState)));
    return copy;
}

/*
 * fetch_failed:
 *
 * Whether to stop reading the folder at @uid, which could not be fetched,
 * and ask for it again at the next poll.  Reading on moved the last seen
 * UID past it, and it was never asked for again (VENTURE #1002).  After
 * FETCH_TRIES polls it is given up, so one bad message does not hold every
 * later one.
 */
static gboolean
fetch_failed(
    FolderState *state,
    const gchar *folder,
    guint32      uid
){
    if (state->failed_uid != uid) {
        state->failed_uid = uid;
        state->failures = 0;
    }
    state->failures++;
    if (state->failures < FETCH_TRIES) {
        g_info("Email: UID %u in '%s' could not be fetched; the next poll "
               "tries again", uid, folder);
        return TRUE;
    }

    g_warning("Email: message UID %u in '%s' could not be fetched in %u "
              "polls; going on without it", uid, folder, state->failures);
    return FALSE;
}

/* The message is done with, whatever became of it. */
static void
folder_read_to(
    FolderState *state,
    guint32      uid
){
    state->last_uid = MAX(state->last_uid, uid);
    state->failed_uid = 0;
    state->failures = 0;
}

static gint
compare_uids(
    gconstpointer a,
    gconstpointer b
){
    guint32 x = *(const guint32 *)a;
    guint32 y = *(const guint32 *)b;

    return x < y ? -1 : x > y;
}

static void lc_email_channel_iface_init(LcChannelInterface *iface);

struct _LcEmailChannel
{
    GObject parent_instance;

    /* IMAP Configuration */
    gchar *imap_host;
    guint imap_port;
    gchar *imap_credentials_file;

    /* SMTP Configuration */
    gchar *smtp_host;
    guint smtp_port;
    gchar *smtp_credentials_file;
    gchar *from_address;

    /* Runtime configuration */
    gchar **folders;
    guint poll_interval;
    gchar **allowed_senders;
    LcEmailReplyMode reply_mode;
    gchar *output_address;
    gchar *attachment_dir;
    gsize max_email_size;
    LcEmailHtmlHandling html_handling;
    gchar *html_converter_command;
    guint  converter_timeout_ms; /* run_converter()'s deadline (#830) */

    /* What a server's certificate is checked against; %NULL is the
     * system's trust store.  A test sets its own. */
    GTlsDatabase *tls_database;

    /* Runtime state */
    LcChannelState state;
    guint poll_timer_id;        /* 0 unless connected or trying to be */
    GTask *connect_task;        /* a connect waiting for the first login */
    gchar *last_failure;        /* the login failure already reported */

    /* Outgoing mail, one at a time and in order: GTask* whose data is a
     * SendJob.  The one being sent is off the queue. */
    GQueue    sends;
    gboolean  sending;
    GQueue    disconnects;      /* GTask* waiting for @sends to finish */

    /* Folder tracking: folder name -> FolderState */
    GHashTable *folder_states;

    /* Thread reply support */
    gboolean    thread_replies; /* if TRUE, reply with Re: subject + quoted body */
    GHashTable *email_cache;    /* message_id -> EmailCacheEntry* (LRU, max 50) */

    /* Async poll state */
    gboolean    is_polling;     /* TRUE while a poll GTask is in flight */

    /*
     * Sender authentication (VENTURE #714).  The From header is whatever
     * the sender typed; only a DMARC pass stamped by our own MTA says
     * the domain sent it.  Read on the poll thread, like
     * allowed_senders: set before connect and not changed after.
     */
    gboolean    require_dmarc;      /* default TRUE */
    gchar      *trusted_authserv_id;
    gboolean    dmarc_warned;       /* the start-up note was given */
};

G_DEFINE_FINAL_TYPE_WITH_CODE(
    LcEmailChannel, lc_email_channel, G_TYPE_OBJECT,
    G_IMPLEMENT_INTERFACE(LC_TYPE_CHANNEL, lc_email_channel_iface_init))

/* ========================================================================= */
/* Forward declarations                                                      */
/* ========================================================================= */

static void start_poll(LcEmailChannel *self);
static void stop_poll(LcEmailChannel *self);
static void deliver_fetched(LcEmailChannel *self, FetchedEmail *fe);
static gboolean check_sender_allowed(LcEmailChannel *self, const gchar *sender);
static void fetch_new_emails_thread(GTask *task, gpointer source_obj,
                                    gpointer task_data, GCancellable *cancellable);
static void fetch_new_emails_done(GObject *source_obj, GAsyncResult *res,
                                  gpointer user_data);
static void dispatch_email_poll(LcEmailChannel *self);
static gchar *convert_html_to_text(LcEmailChannel *self, const gchar *html);
static void email_cache_put(LcEmailChannel *self, const gchar *message_id,
                             const gchar *subject, const gchar *body);

/* ========================================================================= */
/* Helpers                                                                   */
/* ========================================================================= */

/**
 * read_credentials_file:
 * @path: the file path to read (.yaml/.yml or .json)
 * @username: (out): location to store username
 * @password: (out): location to store password
 * @error: return location for a #GError
 *
 * Reads a credentials file and extracts username and password.
 * Supports both YAML (.yaml/.yml) and JSON formats.
 *
 * YAML format:
 *   username: user@example.com
 *   password: app_password
 *
 * Returns: %TRUE on success
 */
static gboolean
read_credentials_file(
    const gchar  *path,
    gchar       **username,
    gchar       **password,
    GError     **error
){
    if (path == NULL) {
        g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_IO,
                    "Credentials file path is NULL");
        return FALSE;
    }

    /* YAML branch — detected by file extension */
    if (g_str_has_suffix(path, ".yaml") || g_str_has_suffix(path, ".yml")) {
        g_autoptr(YamlParser)   parser   = NULL;
        g_autoptr(YamlDocument) document = NULL;
        YamlNode    *root_node;
        YamlMapping *mapping;
        const gchar *u, *p;

        parser = yaml_parser_new();
        if (!yaml_parser_load_from_file(parser, path, error))
            return FALSE;

        document = yaml_parser_dup_document(parser, 0);
        if (document == NULL) {
            g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                        "Credentials YAML file is empty or invalid");
            return FALSE;
        }

        root_node = yaml_document_get_root(document);
        if (root_node == NULL ||
            yaml_node_get_node_type(root_node) != YAML_NODE_MAPPING) {
            g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                        "Credentials YAML must be a mapping at the root");
            return FALSE;
        }

        mapping = yaml_node_get_mapping(root_node);
        u = yaml_mapping_get_string_member(mapping, "username");
        p = yaml_mapping_get_string_member(mapping, "password");

        if (u == NULL || p == NULL) {
            g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                        "Credentials YAML missing 'username' or 'password'");
            return FALSE;
        }

        *username = g_strdup(u);
        *password = g_strdup(p);
        return TRUE;
    }

    /* JSON branch (legacy / default) */
    {
        g_autoptr(GFile)      file     = NULL;
        g_autofree gchar     *contents = NULL;
        g_autoptr(JsonParser) parser   = NULL;
        JsonNode   *root;
        JsonObject *obj;
        const gchar *u, *p;

        file = g_file_new_for_path(path);
        if (!g_file_load_contents(file, NULL, &contents, NULL, NULL, error))
            return FALSE;

        parser = json_parser_new();
        if (!json_parser_load_from_data(parser, contents, -1, error))
            return FALSE;

        root = json_parser_get_root(parser);
        if (root == NULL || !JSON_NODE_HOLDS_OBJECT(root)) {
            g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                        "Credentials file is not a JSON object");
            return FALSE;
        }

        obj = json_node_get_object(root);

        u = json_object_get_string_member_with_default(obj, "username",
                                                       NULL);
        p = json_object_get_string_member_with_default(obj, "password",
                                                       NULL);
        if (u == NULL || p == NULL) {
            g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                        "Credentials file missing username or password");
            return FALSE;
        }

        *username = g_strdup(u);
        *password = g_strdup(p);
        return TRUE;
    }
}

/*
 * address_domain:
 *
 * The domain of the address @address: what follows its last '@', which
 * is the right one even for a quoted local part holding an '@' of its
 * own ("a@b"@example.com).  %NULL when there is none.
 */
static const gchar *
address_domain(const gchar *address)
{
    const gchar *at;

    if (address == NULL)
        return NULL;
    at = strrchr(address, '@');
    if (at == NULL || at == address || at[1] == '\0')
        return NULL;
    return at + 1;
}

/*
 * domain_within:
 *
 * Whether @domain is @pattern or a subdomain of it, without regard to
 * case.  The boundary is the whole point (VENTURE #744): a bare suffix
 * test let "@example.com" admit attacker@evilexample.com, whose owner
 * can pass DMARC for it and so be *trusted* as well as answered.  A
 * subdomain needs the dot before the pattern -- mail.example.com is
 * example.com's to run; evilexample.com is not.
 */
static gboolean
domain_within(
    const gchar *domain,
    const gchar *pattern
){
    gsize dlen;
    gsize plen;

    if (domain == NULL || pattern == NULL || *pattern == '\0')
        return FALSE;
    dlen = strlen(domain);
    plen = strlen(pattern);
    if (dlen == plen)
        return g_ascii_strcasecmp(domain, pattern) == 0;
    if (dlen > plen && domain[dlen - plen - 1] == '.')
        return g_ascii_strcasecmp(domain + dlen - plen, pattern) == 0;
    return FALSE;
}

/**
 * check_sender_allowed:
 * @self: the email channel
 * @sender: the sender email address
 *
 * Checks if the sender matches any of the allowed sender patterns:
 * "@domain" admits that domain and its subdomains, anything else is a
 * whole address compared without regard to case.
 *
 * Returns: %TRUE if the sender is allowed
 */
static gboolean
check_sender_allowed(
    LcEmailChannel *self,
    const gchar     *sender
){
    const gchar *domain;
    guint i;

    if (self->allowed_senders == NULL || self->allowed_senders[0] == NULL) {
        g_debug("Email: No allowed senders configured, rejecting email from %s",
                sender);
        return FALSE;
    }

    domain = address_domain(sender);
    if (domain == NULL) {
        g_debug("Email: Sender %s has no domain, rejecting",
                sender != NULL ? sender : "(null)");
        return FALSE;
    }

    for (i = 0; self->allowed_senders[i] != NULL; i++) {
        const gchar *pattern = self->allowed_senders[i];

        if (g_str_has_prefix(pattern, "@")) {
            if (domain_within(domain, pattern + 1))
                return TRUE;
        } else if (g_ascii_strcasecmp(sender, pattern) == 0) {
            return TRUE;
        }
    }

    g_debug("Email: Sender %s not in allowlist, rejecting", sender);
    return FALSE;
}

/*
 * lc_email_channel_sender_allowed:
 *
 * See lc-email-channel-private.h.
 */
gboolean
lc_email_channel_sender_allowed(
    LcEmailChannel *self,
    const gchar    *sender
){
    g_return_val_if_fail(LC_IS_EMAIL_CHANNEL(self), FALSE);
    return check_sender_allowed(self, sender);
}

/**
 * find_header_value:
 * @headers: the raw header block text
 * @name: the header name to find (e.g. "From")
 *
 * Finds the value of a header by matching only at the start of a line.
 * This avoids false matches inside DKIM-Signature h= fields and similar.
 *
 * Returns: pointer into @headers at the start of the value (after the colon+space),
 *          or %NULL if not found. Does NOT allocate memory.
 */

/**
 * email_cache_put:
 * @self: the email channel
 * @message_id: Message-ID header value (without angle brackets)
 * @subject: original subject line
 * @body: plain-text body of the original email
 *
 * Inserts an entry into the thread-reply cache. If the cache is at
 * %EMAIL_CACHE_MAX_SIZE the oldest entry (by monotonic timestamp) is
 * evicted first.
 */
static void
email_cache_put(LcEmailChannel *self,
                const gchar    *message_id,
                const gchar    *subject,
                const gchar    *body)
{
    EmailCacheEntry *entry;

    if (message_id == NULL || message_id[0] == '\0')
        return;

    /* Evict oldest entry when cache is full */
    if (g_hash_table_size(self->email_cache) >= EMAIL_CACHE_MAX_SIZE) {
        GHashTableIter  iter;
        gpointer        key, value;
        const gchar    *oldest_key  = NULL;
        gint64          oldest_time = G_MAXINT64;

        g_hash_table_iter_init(&iter, self->email_cache);
        while (g_hash_table_iter_next(&iter, &key, &value)) {
            EmailCacheEntry *e = (EmailCacheEntry *)value;
            if (e->timestamp < oldest_time) {
                oldest_time = e->timestamp;
                oldest_key  = (const gchar *)key;
            }
        }
        if (oldest_key != NULL)
            g_hash_table_remove(self->email_cache, oldest_key);
    }

    entry            = g_slice_new0(EmailCacheEntry);
    entry->message_id = g_strdup(message_id);
    entry->subject    = g_strdup(subject != NULL ? subject : "(no subject)");
    entry->body       = g_strdup(body != NULL ? body : "");
    entry->timestamp  = g_get_monotonic_time();

    g_hash_table_insert(self->email_cache, g_strdup(message_id), entry);
}

static const gchar *
find_header_value(const gchar *headers, const gchar *name)
{
    gchar *prefix;
    const gchar *p;

    if (headers == NULL || name == NULL)
        return NULL;

    /* Check if it starts the very first line */
    prefix = g_strdup_printf("%s:", name);
    if (g_ascii_strncasecmp(headers, prefix, strlen(prefix)) == 0) {
        g_free(prefix);
        p = headers + strlen(name) + 1;
        while (*p == ' ' || *p == '\t')
            p++;
        return p;
    }

    /* Search for \n<name>: */
    {
        gchar *nl_prefix = g_strdup_printf("\n%s:", name);
        p = strcasestr(headers, nl_prefix);
        g_free(nl_prefix);
        g_free(prefix);
        if (p != NULL) {
            p++;  /* skip the \n */
            p += strlen(name) + 1;  /* skip name and colon */
            while (*p == ' ' || *p == '\t')
                p++;
            return p;
        }
    }

    return NULL;
}

/* ========================================================================= */
/* Authentication-Results (VENTURE #714)                                     */
/* ========================================================================= */

/*
 * auth_results_fields:
 *
 * Every Authentication-Results field of the header block @headers,
 * unfolded (continuation lines joined with a space), in the order they
 * appear -- topmost first, which is the one the last MTA to handle the
 * message added.  Stops at the blank line that ends the header.
 *
 * Returns: (transfer full): a #GPtrArray of the field values
 */
static GPtrArray *
auth_results_fields(const gchar *headers)
{
    GPtrArray *fields = g_ptr_array_new_with_free_func(g_free);
    g_auto(GStrv) lines = NULL;
    GString *current = NULL;
    gboolean in_ar = FALSE;
    guint i;

    if (headers == NULL)
        return fields;

    lines = g_strsplit(headers, "\n", -1);
    for (i = 0; lines[i] != NULL; i++) {
        gchar *line = lines[i];
        gsize len = strlen(line);

        if (len > 0 && line[len - 1] == '\r')
            line[--len] = '\0';

        /* A continuation belongs to the field above it. */
        if (len > 0 && (line[0] == ' ' || line[0] == '\t')) {
            if (in_ar && current != NULL) {
                g_string_append_c(current, ' ');
                g_string_append(current, line);
            }
            continue;
        }

        if (current != NULL) {
            g_ptr_array_add(fields, g_string_free(current, FALSE));
            current = NULL;
        }
        in_ar = FALSE;

        if (len == 0)
            break;

        if (g_ascii_strncasecmp(line, "Authentication-Results:",
                                strlen("Authentication-Results:")) == 0)
        {
            in_ar = TRUE;
            current = g_string_new(line + strlen("Authentication-Results:"));
        }
    }
    if (current != NULL)
        g_ptr_array_add(fields, g_string_free(current, FALSE));

    return fields;
}

/*
 * auth_results_uncomment:
 *
 * @value without its RFC 5322 comments (parenthesised, nested, with
 * backslash escapes), which the grammar allows almost anywhere --
 * "dmarc=pass (p=none dis=none) header.from=example.com".  A quoted
 * string is kept as it is.
 *
 * Returns: (transfer full): the text
 */
static gchar *
auth_results_uncomment(const gchar *value)
{
    GString *out = g_string_new(NULL);
    const gchar *p;
    guint depth = 0;
    gboolean quoted = FALSE;

    for (p = value; *p != '\0'; p++) {
        if (*p == '\\' && p[1] != '\0') {
            if (depth == 0) {
                g_string_append_c(out, p[0]);
                g_string_append_c(out, p[1]);
            }
            p++;
            continue;
        }
        if (depth == 0 && *p == '"')
            quoted = !quoted;
        if (!quoted && *p == '(') {
            depth++;
            continue;
        }
        if (!quoted && *p == ')' && depth > 0) {
            depth--;
            if (depth == 0)
                g_string_append_c(out, ' ');
            continue;
        }
        if (depth == 0)
            g_string_append_c(out, *p);
    }
    return g_string_free(out, FALSE);
}

/*
 * auth_results_split:
 *
 * @value split at every ';' outside a quoted string, each part stripped.
 *
 * Returns: (transfer full): the parts
 */
static GPtrArray *
auth_results_split(const gchar *value)
{
    GPtrArray *parts = g_ptr_array_new_with_free_func(g_free);
    GString *cur = g_string_new(NULL);
    gboolean quoted = FALSE;
    const gchar *p;

    for (p = value; *p != '\0'; p++) {
        if (*p == '"')
            quoted = !quoted;
        if (*p == ';' && !quoted) {
            g_ptr_array_add(parts, g_strstrip(g_string_free(cur, FALSE)));
            cur = g_string_new(NULL);
            continue;
        }
        g_string_append_c(cur, *p);
    }
    g_ptr_array_add(parts, g_strstrip(g_string_free(cur, FALSE)));
    return parts;
}

/*
 * auth_results_words:
 *
 * The words of one resinfo ("dmarc = pass header.from=example.com"):
 * whitespace around '=' is dropped first, since the grammar allows it,
 * so each word is "name=value".
 *
 * Returns: (transfer full): a %NULL-terminated array of words
 */
static GStrv
auth_results_words(const gchar *resinfo)
{
    GString *joined = g_string_new(NULL);
    GPtrArray *words;
    const gchar *p;

    for (p = resinfo; *p != '\0'; p++) {
        if (g_ascii_isspace(*p)) {
            const gchar *q = p;

            while (g_ascii_isspace(*q))
                q++;
            /* Space before '=' or after it is not a word break. */
            if (*q == '=' || (joined->len > 0 &&
                              joined->str[joined->len - 1] == '='))
            {
                p = q - 1;
                continue;
            }
            g_string_append_c(joined, ' ');
            p = q - 1;
            continue;
        }
        g_string_append_c(joined, *p);
    }

    words = g_ptr_array_new();
    {
        g_auto(GStrv) split = g_strsplit(joined->str, " ", -1);
        guint i;

        for (i = 0; split[i] != NULL; i++)
            if (split[i][0] != '\0')
                g_ptr_array_add(words, g_strdup(split[i]));
    }
    g_ptr_array_add(words, NULL);
    g_string_free(joined, TRUE);
    return (GStrv)g_ptr_array_free(words, FALSE);
}

/* @value without one pair of surrounding double quotes. */
static gchar *
auth_results_unquote(const gchar *value)
{
    gsize len = strlen(value);

    if (len >= 2 && value[0] == '"' && value[len - 1] == '"')
        return g_strndup(value + 1, len - 2);
    return g_strdup(value);
}

/* Whether domain @a is domain @b, case and a trailing dot aside. */
static gboolean
domain_equal(
    const gchar *a,
    const gchar *b
){
    gsize la = strlen(a);
    gsize lb = strlen(b);

    if (la > 0 && a[la - 1] == '.')
        la--;
    if (lb > 0 && b[lb - 1] == '.')
        lb--;
    return la > 0 && la == lb && g_ascii_strncasecmp(a, b, la) == 0;
}

/*
 * dmarc_passed:
 *
 * Whether the topmost Authentication-Results field of @headers whose
 * authserv-id is @authserv_id says dmarc=pass for @from_domain.  Every
 * other field is ignored: one written upstream -- below ours, or naming
 * another authserv-id -- is the sender's to forge.  Within ours, a
 * DMARC result about the From domain that is not "pass" refuses even
 * beside a pass, and a pass that names no header.from does not count.
 */
static gboolean
dmarc_passed(
    const gchar *headers,
    const gchar *from_domain,
    const gchar *authserv_id
){
    g_autoptr(GPtrArray) fields = auth_results_fields(headers);
    guint i;

    for (i = 0; i < fields->len; i++) {
        g_autofree gchar *plain = auth_results_uncomment(
            g_ptr_array_index(fields, i));
        g_autoptr(GPtrArray) parts = auth_results_split(plain);
        g_auto(GStrv) id_words = NULL;
        gboolean pass = FALSE;
        gboolean refused = FALSE;
        guint r;

        /* The authserv-id, optionally followed by a version. */
        id_words = g_strsplit_set(g_ptr_array_index(parts, 0), " \t", 2);
        if (id_words[0] == NULL ||
            g_ascii_strcasecmp(id_words[0], authserv_id) != 0)
            continue;

        /* Ours, and the topmost of ours: it alone decides. */
        for (r = 1; r < parts->len; r++) {
            g_auto(GStrv) words = auth_results_words(
                g_ptr_array_index(parts, r));
            g_autofree gchar *header_from = NULL;
            const gchar *eq;
            gsize mlen;
            guint w;

            if (words[0] == NULL || (eq = strchr(words[0], '=')) == NULL)
                continue;
            /* "dmarc" or "dmarc/1". */
            mlen = (gsize)(eq - words[0]);
            if (strchr(words[0], '/') != NULL &&
                strchr(words[0], '/') < eq)
                mlen = (gsize)(strchr(words[0], '/') - words[0]);
            if (mlen != 5 || g_ascii_strncasecmp(words[0], "dmarc", 5) != 0)
                continue;

            for (w = 1; words[w] != NULL; w++) {
                if (g_ascii_strncasecmp(words[w], "header.from=",
                                        strlen("header.from=")) == 0)
                {
                    g_autofree gchar *v = auth_results_unquote(
                        words[w] + strlen("header.from="));
                    const gchar *at = strrchr(v, '@');

                    g_free(header_from);
                    header_from = g_strdup(at != NULL ? at + 1 : v);
                }
            }

            if (header_from != NULL && !domain_equal(header_from, from_domain))
                continue;

            if (g_ascii_strcasecmp(eq + 1, "pass") == 0 && header_from != NULL)
                pass = TRUE;
            else
                refused = TRUE;
        }
        return pass && !refused;
    }
    return FALSE;
}

/*
 * lc_email_channel_sender_trusted:
 *
 * See the header.
 */
gboolean
lc_email_channel_sender_trusted(
    LcEmailChannel *self,
    const gchar    *headers,
    const gchar    *from_address
){
    const gchar *at;

    g_return_val_if_fail(LC_IS_EMAIL_CHANNEL(self), FALSE);

    if (!self->require_dmarc)
        return TRUE;
    if (self->trusted_authserv_id == NULL || headers == NULL ||
        from_address == NULL)
        return FALSE;
    at = strrchr(from_address, '@');
    if (at == NULL || at[1] == '\0')
        return FALSE;
    return dmarc_passed(headers, at + 1, self->trusted_authserv_id);
}

/* ========================================================================= */
/* From parsing (VENTURE #745)                                               */
/* ========================================================================= */

/*
 * skip_comment:
 *
 * @p points at a '('.  Returns the character after the matching ')',
 * comments nesting and a backslash quoting the next character (RFC
 * 5322, 3.2.2), or %NULL if the comment never closes.
 */
static const gchar *
skip_comment(const gchar *p)
{
    guint depth = 0;

    for (; *p != '\0'; p++) {
        if (*p == '\\') {
            if (p[1] == '\0')
                return NULL;
            p++;
        } else if (*p == '(') {
            depth++;
        } else if (*p == ')') {
            if (--depth == 0)
                return p + 1;
        }
    }
    return NULL;
}

/*
 * copy_quoted:
 *
 * @p points at a '"'.  Appends the quoted string, quotes and all, to
 * @out (which may be %NULL to skip it) and returns the character after
 * the closing quote, or %NULL if it never closes.
 */
static const gchar *
copy_quoted(
    const gchar *p,
    GString     *out
){
    if (out != NULL)
        g_string_append_c(out, '"');
    for (p++; *p != '\0'; p++) {
        if (*p == '\\') {
            if (p[1] == '\0')
                return NULL;
            if (out != NULL) {
                g_string_append_c(out, '\\');
                g_string_append_c(out, p[1]);
            }
            p++;
        } else if (*p == '"') {
            if (out != NULL)
                g_string_append_c(out, '"');
            return p + 1;
        } else if (out != NULL) {
            g_string_append_c(out, *p);
        }
    }
    return NULL;
}

/*
 * addr_spec_valid:
 *
 * Whether @spec is one addr-spec: a local part (dot-atom or quoted
 * string) and a domain (dot-atom or domain literal) around exactly one
 * '@' outside quotes.  Anything looser would hand the allowlist a
 * string with two readings.
 */
static gboolean
addr_spec_valid(const gchar *spec)
{
    const gchar *p = spec;
    const gchar *at = NULL;

    if (*p == '"') {
        p = copy_quoted(p, NULL);
        if (p == NULL || *p != '@')
            return FALSE;
        at = p;
    } else {
        for (; *p != '\0' && *p != '@'; p++)
            if (g_ascii_iscntrl(*p) || strchr(" \t\"(),:;<>[]\\", *p) != NULL)
                return FALSE;
        if (*p != '@' || p == spec)
            return FALSE;
        at = p;
    }

    p = at + 1;
    if (*p == '\0')
        return FALSE;
    if (*p == '[') {
        const gchar *close = strchr(p, ']');

        return close != NULL && close[1] == '\0';
    }
    for (; *p != '\0'; p++)
        if (!g_ascii_isalnum(*p) && *p != '.' && *p != '-' && *p != '_')
            return FALSE;
    return at[1] != '.';
}

/*
 * addr_spec_join:
 *
 * @raw is an addr-spec as written, comments gone and each run of
 * whitespace one space.  CFWS is legal around its dots and its '@'
 * (john @ example.com), so a space next to one goes; a space anywhere
 * else outside a quoted string separates two words, which makes it a
 * phrase rather than an address, and %NULL.
 */
static gchar *
addr_spec_join(GString *raw)
{
    g_autoptr(GString) spec = g_string_new(NULL);
    gboolean quoted = FALSE;
    gsize i;

    g_strstrip(raw->str);
    raw->len = strlen(raw->str);
    for (i = 0; i < raw->len; i++) {
        gchar c = raw->str[i];

        /* Inside a quoted local part a space is the address's own. */
        if (quoted) {
            if (c == '\\' && i + 1 < raw->len) {
                g_string_append_c(spec, c);
                c = raw->str[++i];
            } else if (c == '"') {
                quoted = FALSE;
            }
            g_string_append_c(spec, c);
            continue;
        }
        if (c == '"')
            quoted = TRUE;
        if (c == ' ') {
            gchar prev = spec->len > 0 ? spec->str[spec->len - 1] : '\0';
            gchar next = raw->str[i + 1];

            if (prev == '@' || prev == '.' || next == '@' || next == '.')
                continue;
            return NULL;
        }
        g_string_append_c(spec, c);
    }
    return g_string_free(g_steal_pointer(&spec), FALSE);
}

/*
 * lc_email_address_from_header:
 *
 * See lc-email-channel-private.h.
 *
 * A small RFC 5322 reader for an address list.  The old one took the
 * first '<' anywhere, so `From: "<boss@example.com>" <x@evil.net>`
 * named boss -- the allowlist admitted it and the agent was told the
 * mail was from boss.  Here a quoted string and a comment are skipped
 * as wholes, the address is the angle-addr when there is one and the
 * bare addr-spec when there is not, and anything that is not exactly
 * one well-formed mailbox is refused: a From with two authors, a group,
 * stray text after the angle-addr, an unterminated quote or comment.
 */
gchar *
lc_email_address_from_header(const gchar *value)
{
    g_autoptr(GString) bare = g_string_new(NULL);
    g_autoptr(GString) angle = NULL;
    gboolean after_angle = FALSE;
    const gchar *p;

    if (value == NULL)
        return NULL;

    for (p = value; *p != '\0';) {
        if (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
            p++;
            /* A space ends a word of the phrase; a bare addr-spec has
             * none, so remember that one was here. */
            if (bare->len > 0 && bare->str[bare->len - 1] != ' ')
                g_string_append_c(bare, ' ');
        } else if (*p == '(') {
            p = skip_comment(p);
            if (p == NULL)
                return NULL;
        } else if (*p == '"') {
            if (after_angle)
                return NULL;
            p = copy_quoted(p, bare);
            if (p == NULL)
                return NULL;
        } else if (*p == '<') {
            /* One angle-addr per mailbox, and nothing but CFWS after it. */
            if (angle != NULL)
                return NULL;
            angle = g_string_new(NULL);
            for (p++; *p != '>'; ) {
                if (*p == '\0')
                    return NULL;
                if (*p == '(') {
                    p = skip_comment(p);
                    if (p == NULL)
                        return NULL;
                } else if (*p == '"') {
                    p = copy_quoted(p, angle);
                    if (p == NULL)
                        return NULL;
                } else if (*p == ' ' || *p == '\t' || *p == '\r' ||
                           *p == '\n') {
                    p++;
                    if (angle->len > 0 && angle->str[angle->len - 1] != ' ')
                        g_string_append_c(angle, ' ');
                } else if (*p == '<') {
                    return NULL;
                } else {
                    g_string_append_c(angle, *p++);
                }
            }
            p++;
            after_angle = TRUE;
        } else if (*p == ',' || *p == ':' || *p == ';') {
            /* A second mailbox, or a group: not one author. */
            return NULL;
        } else {
            if (after_angle)
                return NULL;
            g_string_append_c(bare, *p++);
        }
    }

    if (angle != NULL) {
        g_autofree gchar *spec = addr_spec_join(angle);
        gchar *route_end;

        if (spec == NULL)
            return NULL;
        /* obs-route: <@relay.example:user@example.com>. */
        if (spec[0] == '@' && (route_end = strchr(spec, ':')) != NULL)
            memmove(spec, route_end + 1, strlen(route_end + 1) + 1);
        if (!addr_spec_valid(spec))
            return NULL;
        return g_steal_pointer(&spec);
    }

    /* No angle-addr: the whole value is one addr-spec. */
    {
        g_autofree gchar *spec = addr_spec_join(bare);

        if (spec == NULL || !addr_spec_valid(spec))
            return NULL;
        return g_steal_pointer(&spec);
    }
}

/*
 * from_address_of:
 *
 * The author's address from the header block @headers: exactly one
 * From field holding exactly one mailbox, or %NULL.
 */
static gchar *
from_address_of(const gchar *headers)
{
    g_autofree gchar *value = NULL;
    guint count = 0;

    value = lc_email_header_field(headers, "From", &count);
    if (count != 1) {
        if (count > 1)
            g_info("Email: %u From fields; refusing to choose one", count);
        return NULL;
    }
    return lc_email_address_from_header(value);
}

/*
 * Tags out, whitespace collapsed.  Not a renderer -- it is what a
 * missing or failing converter falls back to.
 *
 * Its own function because the failure paths in convert_html_to_text()
 * used to "fall back" by calling convert_html_to_text() again, with
 * html_converter_command and html_handling unchanged -- so the call took
 * the identical branch and recursed until the stack ran out.  The
 * comment on each said "Recursive fallback", which is two of the three
 * words.
 */
static gchar *
strip_html_tags(const gchar *html)
{
    g_autoptr(GString) text = g_string_new("");
    GString *collapsed = g_string_new("");
    const gchar *p = html;
    gboolean in_tag = FALSE;
    gboolean in_whitespace = FALSE;
    guint i;

    while (*p != '\0') {
        if (*p == '<') {
            in_tag = TRUE;
        } else if (*p == '>') {
            in_tag = FALSE;
            /* Replace with space to preserve word boundaries */
            if (text->len > 0 && text->str[text->len - 1] != ' ')
                g_string_append_c(text, ' ');
        } else if (!in_tag) {
            g_string_append_c(text, *p);
        }
        p++;
    }

    /* Collapse runs of whitespace */
    for (i = 0; i < text->len; i++) {
        gunichar c = g_utf8_get_char_validated(text->str + i, -1);

        /*
         * A converter's output need not be valid UTF-8 -- w3m and lynx
         * both emit the page's own encoding -- and
         * g_utf8_get_char_validated() answers (gunichar)-1 or -2 there.
         * Appending that produces a string g_unichar_isspace() and every
         * later reader disagree about; the byte is dropped instead.
         */
        if (c == (gunichar)-1 || c == (gunichar)-2)
            continue;

        if (g_unichar_isspace(c)) {
            if (!in_whitespace && collapsed->len > 0) {
                g_string_append_c(collapsed, ' ');
                in_whitespace = TRUE;
            }
        } else {
            g_string_append_unichar(collapsed, c);
            in_whitespace = FALSE;
        }
    }

    /*
     * Not g_autoptr on @collapsed.  g_string_free(s, FALSE) frees the
     * GString and hands back its buffer, so an autoptr cleanup then
     * frees the same struct again -- `free(): invalid pointer`, which
     * this function did the first time it was ever called.  It had never
     * been called: its only caller was parse_email_body(), which was
     * marked __attribute__((unused)) and had no callers of its own.
     */
    return g_string_free(collapsed, FALSE);
}

/*
 * fetch_rfc822_size:
 *
 * The server's RFC822.SIZE for @uid.  %FALSE when it would not say,
 * in which case the body is fetched and cut afterwards.
 */
static gboolean
fetch_rfc822_size(
    mailimap *imap,
    guint32   uid,
    guint32  *size
){
    struct mailimap_set *set = mailimap_set_new_single(uid);
    struct mailimap_fetch_att *att = mailimap_fetch_att_new(
        MAILIMAP_FETCH_ATT_RFC822_SIZE, NULL, 0, 0, NULL);
    struct mailimap_fetch_type *type = mailimap_fetch_type_new(
        MAILIMAP_FETCH_TYPE_FETCH_ATT, att, NULL);
    clist *result = NULL;
    clistiter *fit;
    gboolean found = FALSE;
    int r;

    r = mailimap_uid_fetch(imap, set, type, &result);
    mailimap_fetch_type_free(type);
    mailimap_set_free(set);
    /* With an error, libetpan has freed what it leaves in result. */
    if (r != MAILIMAP_NO_ERROR || result == NULL)
        return FALSE;
    for (fit = clist_begin(result); fit != NULL && !found;
         fit = clist_next(fit)) {
        struct mailimap_msg_att *msg_att = clist_content(fit);
        clistiter *ait;

        for (ait = clist_begin(msg_att->att_list); ait != NULL;
             ait = clist_next(ait)) {
            struct mailimap_msg_att_item *item = clist_content(ait);

            if (item->att_type == MAILIMAP_MSG_ATT_ITEM_STATIC &&
                item->att_data.att_static->att_type ==
                    MAILIMAP_MSG_ATT_RFC822_SIZE) {
                *size = item->att_data.att_static->att_data.att_rfc822_size;
                found = TRUE;
                break;
            }
        }
    }
    mailimap_fetch_list_free(result);
    return found;
}

/* State for one run_converter() call, on its own context. */
typedef struct {
    gboolean  done;
    gboolean  timed_out;
    gchar    *out;
    GError   *error;
    GPid      pgid;
    GCancellable *cancellable;
} ConverterRun;

static void
converter_child_setup(gpointer data)
{
    /* Its own process group, so the deadline reaches whatever sh starts:
     * a grandchild holding stdout would otherwise keep the read open
     * after sh itself was killed. */
    setpgid(0, 0);
}

static void
converter_communicated(
    GObject      *source,
    GAsyncResult *res,
    gpointer      user_data
){
    ConverterRun *run = user_data;

    g_subprocess_communicate_utf8_finish(G_SUBPROCESS(source), res,
                                         &run->out, NULL, &run->error);
    run->done = TRUE;
}

static gboolean
converter_deadline(gpointer user_data)
{
    ConverterRun *run = user_data;

    run->timed_out = TRUE;
    if (run->pgid > 0)
        kill(-run->pgid, SIGKILL);
    g_cancellable_cancel(run->cancellable);
    return G_SOURCE_REMOVE;
}

/*
 * run_converter:
 *
 * Runs @command under `/bin/sh -c` with @input on its stdin and returns
 * its stdout in @out and its exit status in @status, giving up after
 * @timeout_ms (VENTURE #830).  The synchronous communicate it replaced
 * had no deadline, so one converter that never finished -- a page that
 * sent w3m into a loop, a command waiting on a terminal -- held the
 * poll for ever, and with it every later message.
 *
 * Runs on the calling thread with a context of its own, pushed for the
 * wait and popped after, so it touches no loop anybody else iterates.
 */
static gboolean
run_converter(
    const gchar *command,
    const gchar *input,
    guint        timeout_ms,
    gchar      **out,
    gint        *status,
    GError     **error
){
    g_autoptr(GMainContext) ctx = g_main_context_new();
    g_autoptr(GSubprocessLauncher) launcher = NULL;
    g_autoptr(GSubprocess) proc = NULL;
    g_autoptr(GCancellable) cancellable = g_cancellable_new();
    GSource *deadline;
    ConverterRun run = { 0 };
    const gchar *ident;
    gboolean ok;

    launcher = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDIN_PIPE |
                                         G_SUBPROCESS_FLAGS_STDOUT_PIPE);
    g_subprocess_launcher_set_child_setup(launcher, converter_child_setup,
                                          NULL, NULL);
    proc = g_subprocess_launcher_spawn(launcher, error, "/bin/sh", "-c",
                                       command, NULL);
    if (proc == NULL)
        return FALSE;

    ident = g_subprocess_get_identifier(proc);
    run.pgid = ident != NULL ? (GPid)g_ascii_strtoll(ident, NULL, 10) : 0;
    run.cancellable = cancellable;

    g_main_context_push_thread_default(ctx);
    deadline = g_timeout_source_new(timeout_ms > 0 ? timeout_ms : 1);
    g_source_set_callback(deadline, converter_deadline, &run, NULL);
    g_source_attach(deadline, ctx);
    g_subprocess_communicate_utf8_async(proc, input, cancellable,
                                        converter_communicated, &run);
    while (!run.done)
        g_main_context_iteration(ctx, TRUE);
    g_source_destroy(deadline);
    g_source_unref(deadline);

    /* Reap it here; after a kill this returns at once. */
    if (run.timed_out && run.pgid > 0)
        kill(-run.pgid, SIGKILL);
    g_subprocess_wait(proc, NULL, NULL);
    g_main_context_pop_thread_default(ctx);

    if (run.timed_out) {
        g_clear_error(&run.error);
        g_free(run.out);
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT,
                    "did not finish within %u ms", timeout_ms);
        return FALSE;
    }
    if (run.error != NULL) {
        g_propagate_error(error, run.error);
        g_free(run.out);
        return FALSE;
    }

    ok = g_subprocess_get_if_exited(proc);
    *status = ok ? g_subprocess_get_exit_status(proc) : -1;
    *out = run.out;
    return TRUE;
}

/**
 * convert_html_to_text:
 * @self: the email channel
 * @html: the HTML content
 *
 * Converts HTML to plain text using the configured converter command.
 * Falls back to strip_html_tags() when no converter is configured, when
 * `html_handling` is not `convert`, or when the converter fails.
 *
 * Returns: (transfer full): plain text content
 */
static gchar *
convert_html_to_text(
    LcEmailChannel *self,
    const gchar     *html
){
    if (self->html_converter_command == NULL ||
        self->html_handling != LC_EMAIL_HTML_CONVERT) {
        return strip_html_tags(html);
    }

    /* Use configured converter command, under a deadline (#830). */
    {
        g_autoptr(GError) error = NULL;
        g_autofree gchar *stdout_data = NULL;
        gint status = 0;

        if (!run_converter(self->html_converter_command, html,
                           self->converter_timeout_ms, &stdout_data,
                           &status, &error)) {
            /*
             * A converter that emits non-UTF-8 lands here -- w3m and
             * lynx both do on a windows-1252 page, which is exactly what
             * the documented converters are pointed at -- and so does
             * one that did not finish in time.
             */
            g_warning("Email: html_converter_command '%s' failed: %s; "
                      "falling back to stripping tags",
                      self->html_converter_command,
                      error ? error->message : "unknown error");
            return strip_html_tags(html);
        }

        /*
         * And whether it worked.  The command runs under `/bin/sh -c`,
         * so a converter that is not installed still *starts* -- sh
         * starts, reports "not found" on its own stderr and exits 127 --
         * and the read calls that a success with empty output.
         * Unchecked, the email arrived with no body at all, which reads
         * as a message that had none.
         */
        if (status != 0) {
            g_warning("Email: html_converter_command '%s' exited %d; "
                      "falling back to stripping tags",
                      self->html_converter_command, status);
            return strip_html_tags(html);
        }

        if (stdout_data == NULL || *stdout_data == '\0') {
            g_warning("Email: html_converter_command '%s' produced nothing; "
                      "falling back to stripping tags",
                      self->html_converter_command);
            return strip_html_tags(html);
        }

        return g_steal_pointer(&stdout_data);
    }
}


/* ========================================================================= */
/* IMAP Implementation (libetpan)                                           */
/* ========================================================================= */

/* An HTML part as `html_handling` wants it (LcEmailHtmlFunc). */
static gchar *
html_for_agent(
    const gchar *html,
    gpointer     user_data
){
    LcEmailChannel *self = user_data;

    if (self->html_handling == LC_EMAIL_HTML_RAW_HTML)
        return g_strdup(html);
    return convert_html_to_text(self, html);
}

/*
 * read_fetched_body:
 *
 * What the agent reads of a fetched body: its text, with the saved
 * attachments added to @attachments.  A server that understated the
 * size is still held to max_email_size, before anything is decoded.
 */
static gchar *
read_fetched_body(
    LcEmailChannel *self,
    const gchar    *headers,
    const gchar    *body,
    gsize           length,
    GPtrArray      *attachments
){
    gboolean cut = self->max_email_size > 0 && length > self->max_email_size;
    gchar *text;
    gchar *noted;

    text = lc_email_read_body(headers, body,
                              cut ? self->max_email_size : length, cut,
                              html_for_agent, self, self->attachment_dir,
                              attachments);
    if (!cut)
        return text;
    noted = g_strdup_printf("%s\n\n(Body cut at max_email_size: %"
                            G_GSIZE_FORMAT " bytes)",
                            text, self->max_email_size);
    g_free(text);
    return noted;
}

/* One poll's input. */
typedef struct {
    GHashTable *folders;        /* folder -> FolderState, the poll's own */
    gboolean    check_smtp;     /* read the SMTP credentials too */
} PollJob;

static void
poll_job_free(gpointer data)
{
    PollJob *job = data;

    g_hash_table_unref(job->folders);
    g_free(job);
}

/*
 * poll_login:
 *
 * The blocking start of a poll: reads the credentials and logs in to
 * the IMAP server.  Worker thread.  The files are read each time, so a
 * corrected or rotated password needs no restart.
 */
static mailimap *
poll_login(
    LcEmailChannel  *self,
    const PollJob   *job,
    GError         **error
){
    g_autofree gchar *username = NULL;
    g_autofree gchar *password = NULL;

    if (job->check_smtp && self->smtp_credentials_file != NULL) {
        if (!read_credentials_file(self->smtp_credentials_file, &username,
                                   &password, error)) {
            g_prefix_error(error, "smtp_credentials_file: ");
            return NULL;
        }
        g_clear_pointer(&username, g_free);
        g_clear_pointer(&password, g_free);
    }
    if (self->imap_credentials_file == NULL) {
        g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                    "imap_credentials_file is not set");
        return NULL;
    }
    if (!read_credentials_file(self->imap_credentials_file, &username,
                               &password, error)) {
        g_prefix_error(error, "imap_credentials_file: ");
        return NULL;
    }
    return lc_email_imap_open(self->imap_host, self->imap_port, username,
                              password, self->tls_database, error);
}

/*
 * poll_succeeded:
 *
 * A poll logged in: the channel is connected, and a connect waiting to
 * hear so is told.  Nothing to say if it was disconnected meanwhile.
 */
static void
poll_succeeded(LcEmailChannel *self)
{
    g_autoptr(GTask) connect = NULL;

    if (self->poll_timer_id == 0)
        return;
    if (self->last_failure != NULL) {
        g_message("Email: %s:%u: logged in again", self->imap_host,
                  self->imap_port);
        g_clear_pointer(&self->last_failure, g_free);
    }
    connect = g_steal_pointer(&self->connect_task);
    if (self->state != LC_CHANNEL_STATE_CONNECTED) {
        self->state = LC_CHANNEL_STATE_CONNECTED;
        g_signal_emit_by_name(self, "connection-changed", TRUE);
    }
    if (connect != NULL)
        g_task_return_boolean(connect, TRUE);
}

/*
 * poll_failed:
 *
 * A poll could not log in.  The channel is not connected, whatever it
 * was before, and polls go on: the server may come back and the
 * credentials file may be corrected.  Warned about once for each
 * different failure, not at every poll.
 */
static void
poll_failed(
    LcEmailChannel *self,
    const GError   *error
){
    g_autoptr(GTask) connect = NULL;
    gboolean was_connected = self->state == LC_CHANNEL_STATE_CONNECTED;

    if (self->poll_timer_id == 0)
        return;
    if (g_strcmp0(self->last_failure, error->message) != 0) {
        g_warning("Email: %s; no mail is read until this works, trying "
                  "again every %u s", error->message,
                  self->poll_interval > 0 ? self->poll_interval
                                          : DEFAULT_POLL_INTERVAL);
        g_free(self->last_failure);
        self->last_failure = g_strdup(error->message);
    }
    connect = g_steal_pointer(&self->connect_task);
    self->state = LC_CHANNEL_STATE_ERROR;
    if (was_connected)
        g_signal_emit_by_name(self, "connection-changed", FALSE);
    if (connect != NULL)
        g_task_return_error(connect, g_error_copy(error));
}

static gboolean
on_poll_logged_in(gpointer data)
{
    poll_succeeded(LC_EMAIL_CHANNEL(data));
    return G_SOURCE_REMOVE;
}

/* Marks @uid as read at the server.  Worker thread. */
static void
mark_seen(
    mailimap *imap,
    guint32   uid
){
    struct mailimap_set *set = mailimap_set_new_single(uid);
    struct mailimap_flag_list *flags = mailimap_flag_list_new(clist_new());
    struct mailimap_store_att_flags *store;
    int r;

    clist_append(flags->fl_list, mailimap_flag_new_seen());
    store = mailimap_store_att_flags_new_add_flags_silent(flags);
    r = mailimap_uid_store(imap, set, store);
    if (r != MAILIMAP_NO_ERROR)
        g_info("Email: UID %u could not be marked read (code %d)", uid, r);
    mailimap_store_att_flags_free(store);
    mailimap_set_free(set);
}

/**
 * fetch_new_emails_thread:
 * @task: the GTask
 * @source_obj: the LcEmailChannel (strong ref held by GTask)
 * @task_data: the PollJob, owned by task
 * @cancellable: unused
 *
 * Thread function: performs all blocking IMAP work and collects results
 * into a GPtrArray of FetchedEmail*. Returns the array via
 * g_task_return_pointer(), or the error when it could not log in. Never
 * touches main-thread-only state (folder_states, email_cache, signals).
 *
 * The configuration and allowed_senders are read-only after
 * construction, so accessing them from the thread is safe.
 */
static void
fetch_new_emails_thread(GTask        *task,
                        gpointer      source_obj,
                        gpointer      task_data,
                        GCancellable *cancellable)
{
    LcEmailChannel *self = LC_EMAIL_CHANNEL(source_obj);
    PollJob        *job  = task_data;
    GPtrArray      *results;

    (void)cancellable;

    g_info("Email: fetch_new_emails_thread() starting");

    {
    mailimap *imap = NULL;
    GError   *error = NULL;
    GSource  *logged_in;
    guint     i;
    gchar *default_folders[] = { "INBOX", NULL };
    gchar **folders_to_check;

    /* Connect to IMAP server (blocking) */
    imap = poll_login(self, job, &error);
    if (imap == NULL) {
        g_task_return_error(task, error);
        return;
    }

    /* Said now rather than with the result: a mailbox with a backlog
     * takes a while to read. */
    logged_in = g_idle_source_new();
    g_source_set_priority(logged_in, G_PRIORITY_DEFAULT);
    g_source_set_callback(logged_in, on_poll_logged_in, g_object_ref(self),
                          g_object_unref);
    g_source_attach(logged_in, g_task_get_context(task));
    g_source_unref(logged_in);

    results = g_ptr_array_new_with_free_func(fetched_email_free);
    g_info("Email: Connected to %s:%u successfully",
              self->imap_host, self->imap_port);

    folders_to_check = self->folders != NULL ? self->folders : default_folders;
    g_info("Email: folders configured=%s, checking %s",
              self->folders != NULL ? "yes" : "no (using default INBOX)",
              folders_to_check[0]);

    /* For each folder, check for new messages */
    for (i = 0; folders_to_check != NULL && folders_to_check[i] != NULL; i++) {
        const gchar *folder = folders_to_check[i];
        g_autoptr(GArray) uids = NULL;
        FolderState *state;
        guint32 uid_validity = 0;
        guint32 last_uid;
        guint u;
        struct mailimap_search_key *search_key;
        clist *search_result = NULL;
        clistiter *cur;
        int r;

        /* SELECT folder */
        g_info("Email: Selecting folder '%s'...", folder);
        r = mailimap_select(imap, folder);
        state = folder_state(job->folders, folder);
        folder_selected(state, folder, imap, r);
        if (r != MAILIMAP_NO_ERROR)
            continue;

        g_info("Email: Selected folder '%s' OK, searching for messages...", folder);

        /*
         * A UID means nothing under another UIDVALIDITY: a mailbox made
         * anew counts from 1 again, and all its mail was below the last
         * UID seen and never read (VENTURE #1002).
         */
        if (imap->imap_selection_info != NULL)
            uid_validity = imap->imap_selection_info->sel_uidvalidity;
        if (uid_validity != 0 && state->uid_validity != uid_validity) {
            if (state->uid_validity != 0) {
                g_message("Email: the server numbered '%s' anew; reading its "
                          "unread mail", folder);
                memset(state, 0, sizeof *state);
                state->unseen = TRUE;
            }
            state->uid_validity = uid_validity;
        }

        last_uid = state->last_uid;
        g_info("Email: last_uid for '%s' = %u (first_run=%s)",
                  folder, last_uid, state->unseen ? "yes" : "no");

        /* Build search key: UID range or UNSEEN for first run */
        if (!state->unseen) {
            struct mailimap_set *uid_set;
            struct mailimap_set_item *item;

            item = mailimap_set_item_new(last_uid + 1, 0);  /* 0 = * */
            uid_set = mailimap_set_new(clist_new());
            clist_append(uid_set->set_list, item);
            search_key = mailimap_search_key_new(MAILIMAP_SEARCH_KEY_UID,
                NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL,
                NULL, NULL, NULL, NULL, NULL, 0, NULL, NULL, NULL,
                NULL, NULL, NULL, 0, uid_set, NULL, NULL);
        } else {
            /* Use UNSEEN instead of RECENT - RECENT is unreliable when
             * other clients (web, phone) access the mailbox */
            search_key = mailimap_search_key_new(MAILIMAP_SEARCH_KEY_UNSEEN,
                NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL,
                NULL, NULL, NULL, NULL, NULL, 0, NULL, NULL, NULL,
                NULL, NULL, NULL, 0, NULL, NULL, NULL);
        }

        /* UID SEARCH */
        g_info("Email: Running UID SEARCH on '%s' (search_type=%s)...",
                  folder, state->unseen ? "UNSEEN" : "UID range");
        r = mailimap_uid_search(imap, NULL, search_key, &search_result);
        /*
         * The key is the caller's to free (with its UID set): it leaked
         * on every poll of every folder, unseen until the poll ran
         * under a test (the email-channel poll tests, VENTURE #830).
         */
        mailimap_search_key_free(search_key);
        if (r != MAILIMAP_NO_ERROR) {
            g_info("Email: UID SEARCH failed for '%s' (code %d)", folder, r);
            continue;
        }

        /* In order, so that "read up to" is true of what it says. */
        uids = g_array_new(FALSE, FALSE, sizeof(guint32));
        for (cur = search_result != NULL ? clist_begin(search_result) : NULL;
             cur != NULL; cur = clist_next(cur)) {
            guint32 found = *(uint32_t *)clist_content(cur);

            if (found != state->failed_uid)
                g_array_append_val(uids, found);
        }
        if (search_result != NULL)
            mailimap_search_result_free(search_result);
        /* Asked for by name: an attempt that broke off half way may have
         * marked it read. */
        if (state->failed_uid != 0)
            g_array_append_val(uids, state->failed_uid);
        g_array_sort(uids, compare_uids);

        if (uids->len == 0) {
            g_info("Email: No new messages in '%s' (search returned empty)", folder);
            continue;
        }

        g_info("Email: Found %u new message(s) in '%s'", uids->len, folder);

        /* For each UID, fetch RFC822.HEADER and RFC822.TEXT */
        for (u = 0; u < uids->len; u++) {
            guint32 uid = g_array_index(uids, guint32, u);
            char *header_text = NULL;
            g_autofree gchar *from       = NULL;
            g_autofree gchar *subject    = NULL;
            g_autofree gchar *message_id = NULL;
            g_autofree gchar *email_body = NULL;
            g_autoptr(GPtrArray) attachments =
                g_ptr_array_new_with_free_func(
                    (GDestroyNotify)lc_attachment_free);
            gboolean sender_trusted = FALSE;

            g_info("Email: Processing UID %u (last_uid=%u)", uid, last_uid);

            if (uid <= last_uid) {
                g_info("Email: Skipping UID %u (already seen)", uid);
                continue;  /* Already seen (UID SEARCH N:* includes N) */
            }

            /* UID FETCH for RFC822.HEADER (must use uid_fetch, not the
             * helper mailimap_fetch_rfc822_header which uses seq numbers) */
            {
                struct mailimap_set *fetch_set = mailimap_set_new_single(uid);
                struct mailimap_fetch_att *fetch_att =
                    mailimap_fetch_att_new(MAILIMAP_FETCH_ATT_RFC822_HEADER,
                                          NULL, 0, 0, NULL);
                struct mailimap_fetch_type *fetch_type =
                    mailimap_fetch_type_new(MAILIMAP_FETCH_TYPE_FETCH_ATT,
                                           fetch_att, NULL);
                clist *fetch_result = NULL;
                int att_count = 0;

                g_info("Email: UID FETCH RFC822.HEADER for UID %u...", uid);
                r = mailimap_uid_fetch(imap, fetch_set, fetch_type,
                                       &fetch_result);
                mailimap_fetch_type_free(fetch_type);
                mailimap_set_free(fetch_set);

                if (r != MAILIMAP_NO_ERROR || fetch_result == NULL) {
                    g_info("Email: UID FETCH failed for UID %u (code %d, result=%s)",
                              uid, r, fetch_result == NULL ? "null" : "non-null");
                    /* What libetpan leaves in fetch_result with an error is
                     * freed already: freeing it again was a crash.
                     * "OK" and nothing is a message deleted meanwhile. */
                    if (r != MAILIMAP_NO_ERROR &&
                        fetch_failed(state, folder, uid))
                        break;
                    folder_read_to(state, uid);
                    continue;
                }

                g_info("Email: UID FETCH OK, parsing %d msg_att items",
                          clist_count(fetch_result));

                /* Extract header text from fetch result */
                clistiter *fit;
                for (fit = clist_begin(fetch_result); fit != NULL;
                     fit = clist_next(fit)) {
                    struct mailimap_msg_att *msg_att = clist_content(fit);
                    clistiter *ait;
                    att_count += clist_count(msg_att->att_list);
                    for (ait = clist_begin(msg_att->att_list); ait != NULL;
                         ait = clist_next(ait)) {
                        struct mailimap_msg_att_item *item = clist_content(ait);
                        g_info("Email: msg_att_item type=%d (static=%d att_type=%d)",
                                  item->att_type,
                                  MAILIMAP_MSG_ATT_ITEM_STATIC,
                                  item->att_type == MAILIMAP_MSG_ATT_ITEM_STATIC
                                      ? item->att_data.att_static->att_type : -1);
                        if (item->att_type == MAILIMAP_MSG_ATT_ITEM_STATIC &&
                            item->att_data.att_static->att_type ==
                                MAILIMAP_MSG_ATT_RFC822_HEADER) {
                            header_text = g_strdup(
                                item->att_data.att_static->att_data
                                    .att_rfc822_header.att_content);
                            g_info("Email: Got header_text (%zu bytes)",
                                      header_text ? strlen(header_text) : 0);
                            break;
                        }
                    }
                    if (header_text != NULL)
                        break;
                }
                g_info("Email: Parsed %d att items, header_text=%s",
                          att_count, header_text != NULL ? "found" : "NOT FOUND");
                mailimap_fetch_list_free(fetch_result);
            }

            if (header_text == NULL) {
                g_info("Email: No RFC822.HEADER in fetch result for UID %u", uid);
                folder_read_to(state, uid);
                continue;
            }

            /* The author, read as RFC 5322 reads it (#745). */
            from = from_address_of(header_text);

            g_info("Email: Extracted from='%s'", from ? from : "(null)");

            /*
             * No author we can read is no author.  This used to become
             * "unknown@example.com", which an "@example.com" allowlist
             * entry then admitted.
             */
            if (from == NULL) {
                g_info("Email: no single readable From address, skipping "
                       "UID %u", uid);
                g_free(header_text);
                continue;
            }

            if (!check_sender_allowed(self, from)) {
                g_info("Email: Sender '%s' not in allowlist, skipping UID %u",
                          from, uid);
                g_free(header_text);
                continue;
            }

            g_info("Email: Sender '%s' allowed, processing message UID %u", from, uid);

            /*
             * Allowed is not authenticated (#714): the From header is
             * the sender's to write.  Trusted only on a DMARC pass our
             * own MTA stamped, unless require_dmarc is off.
             */
            sender_trusted = lc_email_channel_sender_trusted(self,
                                                             header_text,
                                                             from);
            if (!sender_trusted)
                g_info("Email: Sender '%s' (UID %u) untrusted: no dmarc=pass "
                       "from authserv-id '%s'", from, uid,
                       self->trusted_authserv_id != NULL
                           ? self->trusted_authserv_id : "(none configured)");

            /* The whole field, folded or not, in readable characters. */
            {
                guint count = 0;
                g_autofree gchar *raw = lc_email_header_field(
                    header_text, "Subject", &count);

                if (raw != NULL)
                    subject = lc_email_decode_text(raw);
            }

            if (subject == NULL || *subject == '\0') {
                g_free(subject);
                subject = g_strdup("(no subject)");
            }

            /* Extract Message-ID for threading */
            {
                const gchar *val = find_header_value(header_text, "Message-ID");
                if (val == NULL)
                    val = find_header_value(header_text, "Message-Id");
                if (val != NULL) {
                    const gchar *hdr_end = strchr(val, '\n');
                    gchar *raw = hdr_end != NULL
                        ? g_strndup(val, hdr_end - val)
                        : g_strdup(val);
                    g_strstrip(raw);
                    /* Strip surrounding angle brackets if present */
                    if (raw[0] == '<') {
                        gchar *close = strchr(raw, '>');
                        if (close != NULL) {
                            *close = '\0';
                            message_id = g_strdup(raw + 1);
                        } else {
                            message_id = g_strdup(raw + 1);
                        }
                    } else {
                        message_id = g_strdup(raw);
                    }
                    g_free(raw);
                }
            }

            /*
             * Fetch RFC822.TEXT body so the AI sees full email content.
             * Also used for reply quoting when thread_replies is enabled.
             *
             * Not past max_email_size (VENTURE #830): libetpan holds the
             * whole literal in memory before it hands it back, so the
             * size is asked first and an oversized body is never fetched.
             */
            {
                guint32 size = 0;

                if (fetch_rfc822_size(imap, uid, &size) &&
                    self->max_email_size > 0 &&
                    (gsize)size > self->max_email_size)
                {
                    g_info("Email: UID %u is %u bytes, over max_email_size "
                           "(%" G_GSIZE_FORMAT "); body not fetched",
                           uid, size, self->max_email_size);
                    email_body = g_strdup_printf(
                        "(Body not fetched: the message is %u bytes, over "
                        "max_email_size)", size);
                    /* Fetching a body marks it read; without that this
                     * message was delivered again after every restart. */
                    mark_seen(imap, uid);
                }
            }
            if (email_body == NULL) {
                struct mailimap_set       *body_set;
                struct mailimap_fetch_att *body_att;
                struct mailimap_fetch_type *body_fetch_type;
                clist *body_result = NULL;
                int    br;

                body_set        = mailimap_set_new_single(uid);
                body_att        = mailimap_fetch_att_new(
                    MAILIMAP_FETCH_ATT_RFC822_TEXT, NULL, 0, 0, NULL);
                body_fetch_type = mailimap_fetch_type_new(
                    MAILIMAP_FETCH_TYPE_FETCH_ATT, body_att, NULL);

                br = mailimap_uid_fetch(imap, body_set, body_fetch_type,
                                        &body_result);
                mailimap_fetch_type_free(body_fetch_type);
                mailimap_set_free(body_set);

                if (br == MAILIMAP_NO_ERROR && body_result != NULL) {
                    clistiter *bfit;
                    for (bfit = clist_begin(body_result); bfit != NULL;
                         bfit = clist_next(bfit)) {
                        struct mailimap_msg_att *batt = clist_content(bfit);
                        clistiter *bait;
                        for (bait = clist_begin(batt->att_list); bait != NULL;
                             bait = clist_next(bait)) {
                            struct mailimap_msg_att_item *item =
                                clist_content(bait);
                            if (item->att_type == MAILIMAP_MSG_ATT_ITEM_STATIC
                                && item->att_data.att_static->att_type
                                       == MAILIMAP_MSG_ATT_RFC822_TEXT) {
                                const char *raw_body =
                                    item->att_data.att_static->att_data
                                        .att_rfc822_text.att_content;
                                gsize length =
                                    item->att_data.att_static->att_data
                                        .att_rfc822_text.att_length;

                                if (raw_body != NULL)
                                    email_body = read_fetched_body(
                                        self, header_text, raw_body, length,
                                        attachments);
                                break;
                            }
                        }
                        if (email_body != NULL)
                            break;
                    }
                    mailimap_fetch_list_free(body_result);
                }

                if (br != MAILIMAP_NO_ERROR &&
                    fetch_failed(state, folder, uid)) {
                    g_free(header_text);
                    break;
                }
            }   /* end RFC822.TEXT fetch */

            g_free(header_text);

            folder_read_to(state, uid);

            /* Collect result — signals and cache are the main thread's */
            {
                FetchedEmail *fe = g_slice_new0(FetchedEmail);
                fe->uid        = uid;
                fe->from       = g_steal_pointer(&from);
                fe->folder     = g_strdup(folder);
                fe->subject    = g_steal_pointer(&subject);
                fe->message_id = g_steal_pointer(&message_id);
                fe->email_body = g_steal_pointer(&email_body);
                fe->sender_trusted = sender_trusted;
                fe->attachments = g_steal_pointer(&attachments);

                if (fe->email_body != NULL && fe->email_body[0] != '\0') {
                    fe->body = g_strdup_printf(
                        "Email from %s\nSubject: %s\n\n%s",
                        fe->from, fe->subject, fe->email_body);
                } else {
                    fe->body = g_strdup_printf(
                        "Email from %s\nSubject: %s\n\n"
                        "(No body text available)",
                        fe->from, fe->subject);
                }

                g_ptr_array_add(results, fe);
                g_info("Email: Collected message from '%s' in '%s' (UID %u)",
                          fe->from, folder, uid);
            }
        }

        if (u == uids->len && state->last_uid > 0)
            state->unseen = FALSE;
    }

    lc_email_imap_close(imap);
    }   /* end inner block */

    g_info("Email: fetch_new_emails_thread() done, %u message(s) collected",
              results->len);
    g_task_return_pointer(task, results, (GDestroyNotify)g_ptr_array_unref);
}

/**
 * fetch_new_emails_done:
 * @source_obj: the LcEmailChannel
 * @res: the GAsyncResult from the thread
 * @user_data: unused
 *
 * Completion callback, runs on the GLib main context. Picks up collected
 * emails, takes over how far the folders were read, caches for thread replies, and emits
 * "message-received" signals — all safely on the main thread.
 */
static void
fetch_new_emails_done(GObject      *source_obj,
                      GAsyncResult *res,
                      gpointer      user_data)
{
    LcEmailChannel *self = LC_EMAIL_CHANNEL(source_obj);
    GError         *error = NULL;
    GPtrArray      *fetched;
    PollJob        *job;
    guint           i;

    (void)user_data;

    self->is_polling = FALSE;

    job = g_task_get_task_data(G_TASK(res));
    fetched = g_task_propagate_pointer(G_TASK(res), &error);
    if (error != NULL) {
        poll_failed(self, error);
        g_error_free(error);
        return;
    }

    if (fetched == NULL) {
        g_info("Email: poll thread returned NULL results");
        return;
    }

    /* Again: a poll that logged in before a disconnect may be the one a
     * connect since then waits for. */
    poll_succeeded(self);

    g_info("Email: fetch_new_emails_done(), processing %u message(s)",
              fetched->len);

    /* One poll at a time, so nothing changed these meanwhile. */
    g_hash_table_unref(self->folder_states);
    self->folder_states = g_hash_table_ref(job->folders);

    for (i = 0; i < fetched->len; i++)
        deliver_fetched(self, g_ptr_array_index(fetched, i));

    g_ptr_array_unref(fetched);
}

/*
 * deliver_fetched:
 *
 * Hands one fetched email on (main thread only): caches it for thread
 * replies and emits ::message-received, with the sender trusted only
 * as the poll thread found (#714).
 */
static void
deliver_fetched(
    LcEmailChannel *self,
    FetchedEmail   *fe
){
    g_autoptr(LcInboundMessage) msg = NULL;
    guint i;

    /* Cache for thread reply quoting (main thread only) */
    if (self->thread_replies && fe->message_id != NULL)
        email_cache_put(self, fe->message_id, fe->subject, fe->email_body);

    msg = lc_inbound_message_new(
        "email",        /* channel_id */
        fe->from,       /* sender_id */
        fe->from,       /* sender_name */
        fe->folder,     /* room_id */
        fe->message_id, /* thread_id — Message-ID for reply threading */
        fe->body,       /* body */
        0               /* timestamp - use current */
    );

    for (i = 0; fe->attachments != NULL && i < fe->attachments->len; i++)
        lc_inbound_message_add_attachment(
            msg, g_ptr_array_index(fe->attachments, i));

    /* No commands, $OVERRIDE or guardian allowlist without it (#589). */
    lc_inbound_message_set_sender_trusted(msg, fe->sender_trusted);

    g_signal_emit_by_name(LC_CHANNEL(self), "message-received", msg);
    g_info("Email: Emitted message-received for '%s' in '%s' (UID %u)",
              fe->from, fe->folder, fe->uid);
}

/*
 * lc_email_channel_test_deliver:
 *
 * See lc-email-channel-private.h.
 */
void
lc_email_channel_test_deliver(
    LcEmailChannel *self,
    const gchar    *folder,
    const gchar    *headers,
    const gchar    *body
){
    FetchedEmail *fe;

    g_return_if_fail(LC_IS_EMAIL_CHANNEL(self));

    fe = g_slice_new0(FetchedEmail);
    fe->from = from_address_of(headers);
    if (fe->from == NULL) {
        /* As the poll does: no readable author, no delivery (#745). */
        fetched_email_free(fe);
        return;
    }
    fe->folder = g_strdup(folder);
    fe->subject = g_strdup("(no subject)");
    fe->body = g_strdup(body);
    fe->uid = 1;
    fe->sender_trusted = lc_email_channel_sender_trusted(self, headers,
                                                         fe->from);
    deliver_fetched(self, fe);
    fetched_email_free(fe);
}

/**
 * dispatch_email_poll:
 * @self: the email channel
 *
 * Called on the main thread. Snapshots
 * folder_states, and dispatches fetch_new_emails_thread to a GLib
 * thread-pool thread via GTask. Sets is_polling to prevent re-entrancy.
 */
static void
dispatch_email_poll(LcEmailChannel *self)
{
    PollJob         *job;
    GTask           *task;

    if (self->is_polling) {
        g_info("Email: Poll skipped — previous poll still in flight");
        return;
    }

    if (self->imap_host == NULL)
        return;

    /* The poll works on a copy of its own. */
    job = g_new0(PollJob, 1);
    job->check_smtp = self->state != LC_CHANNEL_STATE_CONNECTED;
    job->folders = folder_states_copy(self->folder_states);

    self->is_polling = TRUE;

    task = g_task_new(self, NULL, fetch_new_emails_done, NULL);
    g_task_set_task_data(task, job, poll_job_free);
    g_task_run_in_thread(task, fetch_new_emails_thread);
    g_object_unref(task);

    g_info("Email: Dispatched email poll to background thread");
}

/**
 * email_poll_callback:
 * @user_data: the LcEmailChannel pointer
 *
 * Timer callback for periodic email polling. Calls dispatch_email_poll and
 * returns TRUE to reschedule.
 *
 * Returns: %TRUE to reschedule, %FALSE to stop
 */
static gboolean
email_poll_callback(gpointer user_data)
{
    LcEmailChannel *self = user_data;
    dispatch_email_poll(self);
    return G_SOURCE_CONTINUE;
}

/**
 * start_poll:
 * @self: the email channel
 *
 * Starts polling for new emails at the configured interval.
 * The initial poll is dispatched asynchronously so it doesn't block startup.
 */
static void
start_poll(LcEmailChannel *self)
{
    /* Already polling, and not logged in: try again now. */
    if (self->poll_timer_id > 0) {
        dispatch_email_poll(self);
        return;
    }

    g_info("Email: Starting poll timer (interval=%u seconds)",
              self->poll_interval > 0 ? self->poll_interval : DEFAULT_POLL_INTERVAL);
    self->poll_timer_id = lc_timeout_add_seconds(
        self->poll_interval > 0 ? self->poll_interval : DEFAULT_POLL_INTERVAL,
        email_poll_callback, self);

    /* Kick off first poll asynchronously — does not block the main loop */
    g_info("Email: Dispatching initial fetch...");
    dispatch_email_poll(self);
}

/**
 * stop_poll:
 * @self: the email channel
 *
 * Stops polling for new emails.
 */
static void
stop_poll(LcEmailChannel *self)
{
    if (self->poll_timer_id > 0) {
        lc_source_remove(self->poll_timer_id);
        self->poll_timer_id = 0;
    }
}

/* ========================================================================= */
/* SMTP Implementation                                                     */
/* ========================================================================= */

/* One outgoing message: everything its worker needs, so that the worker
 * reads nothing of the channel. */
typedef struct {
    gchar        *host;
    guint         port;
    gchar        *credentials_file;
    GTlsDatabase *tls_database;
    gchar        *from;
    gchar        *to;
    gchar        *message;
} SendJob;

static void
send_job_free(gpointer data)
{
    SendJob *job = data;

    g_free(job->host);
    g_free(job->credentials_file);
    g_clear_object(&job->tls_database);
    g_free(job->from);
    g_free(job->to);
    g_free(job->message);
    g_free(job);
}

/*
 * send_job_new:
 * @self: the email channel
 * @to: recipient email address
 * @subject: email subject
 * @body: plain text body
 * @html_body: (nullable): HTML body
 * @in_reply_to: (nullable): the Message-ID answered
 *
 * Returns: (transfer full): the message to send, built
 */
static SendJob *
send_job_new(
    LcEmailChannel *self,
    const gchar    *to,
    const gchar    *subject,
    const gchar    *body,
    const gchar    *html_body,
    const gchar    *in_reply_to
){
    SendJob *job = g_new0(SendJob, 1);

    job->host = g_strdup(self->smtp_host);
    job->port = self->smtp_port;
    job->credentials_file = g_strdup(self->smtp_credentials_file);
    job->tls_database = self->tls_database != NULL
        ? g_object_ref(self->tls_database) : NULL;
    job->from = g_strdup(self->from_address);
    job->to = g_strdup(to);
    job->message = lc_email_compose(self->from_address, to, subject,
                                    in_reply_to, body, html_body);
    return job;
}

/* Sends one message, blocking.  @task_data is the queued GTask. */
static void
send_thread(
    GTask        *task,
    gpointer      source_obj,
    gpointer      task_data,
    GCancellable *cancellable
){
    const SendJob *job = g_task_get_task_data(G_TASK(task_data));
    g_autofree gchar *username = NULL;
    g_autofree gchar *password = NULL;
    GError *error = NULL;

    (void)source_obj;
    (void)cancellable;

    if (!read_credentials_file(job->credentials_file, &username, &password,
                               &error)) {
        g_prefix_error(&error, "smtp_credentials_file: ");
        g_task_return_error(task, error);
        return;
    }
    if (!lc_email_smtp_send(job->host, job->port, username, password,
                            job->tls_database, job->from, job->to,
                            job->message, &error)) {
        g_task_return_error(task, error);
        return;
    }
    g_task_return_boolean(task, TRUE);
}

static void send_next(LcEmailChannel *self);

static void
on_sent(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    LcEmailChannel *self = LC_EMAIL_CHANNEL(source);
    g_autoptr(GTask) queued = G_TASK(user_data);
    GError *error = NULL;
    GTask *waiting;

    self->sending = FALSE;
    if (g_task_propagate_boolean(G_TASK(result), &error)) {
        g_info("Email: sent");
        g_task_return_boolean(queued, TRUE);
    } else {
        g_info("Email: send failed: %s", error->message);
        g_task_return_error(queued, error);
    }

    send_next(self);
    while (!self->sending &&
           (waiting = g_queue_pop_head(&self->disconnects)) != NULL) {
        g_task_return_boolean(waiting, TRUE);
        g_object_unref(waiting);
    }
}

/*
 * send_next:
 *
 * Starts the oldest queued message on a worker, unless one is being
 * sent.  One at a time keeps a reply sent in parts in order.  An SMTP
 * exchange waits on the server at every step, and used to do it here on
 * the loop, with every other channel and turn waiting behind it.
 */
static void
send_next(LcEmailChannel *self)
{
    g_autoptr(GTask) worker = NULL;
    GTask *queued;

    if (self->sending)
        return;
    queued = g_queue_pop_head(&self->sends);
    if (queued == NULL)
        return;
    self->sending = TRUE;
    worker = g_task_new(self, NULL, on_sent, queued);
    g_task_set_task_data(worker, g_object_ref(queued), g_object_unref);
    g_task_run_in_thread(worker, send_thread);
}

/* ========================================================================= */
/* LcChannel Interface Implementation                                      */
/* ========================================================================= */

static const gchar *
lc_email_channel_get_id(LcChannel *self)
{
    return "email";
}

static const gchar *
lc_email_channel_get_display_name(LcChannel *self)
{
    return "Email";
}

static gboolean
lc_email_channel_is_connected(LcChannel *self)
{
    LcEmailChannel *email = LC_EMAIL_CHANNEL(self);
    return email->state == LC_CHANNEL_STATE_CONNECTED;
}

static void
lc_email_channel_connect_async(
    LcChannel          *self,
    GCancellable       *cancellable,
    GAsyncReadyCallback cb,
    gpointer           data
){
    LcEmailChannel *email = LC_EMAIL_CHANNEL(self);
    GTask *task;

    task = g_task_new(self, cancellable, cb, data);
    g_task_set_source_tag(task, lc_email_channel_connect_async);

    /* Check allowed_senders is configured */
    if (email->allowed_senders == NULL || email->allowed_senders[0] == NULL) {
        g_info("Email: connect_async FAILED - allowed_senders not configured");
        g_task_return_new_error(task, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                                "Email channel requires allowed_senders to be configured");
        g_object_unref(task);
        return;
    }

    g_info("Email: connect_async - allowed_senders OK, starting poll...");

    /* Why every sender is untrusted, said once (#714). */
    if (email->require_dmarc && email->trusted_authserv_id == NULL &&
        !email->dmarc_warned)
    {
        email->dmarc_warned = TRUE;
        g_message("Email: channels.email.require_dmarc is on and "
                  "channels.email.trusted_authserv_id is not set, so no "
                  "email sender is trusted: allowed senders are answered, "
                  "but get no commands, no $OVERRIDE and no guardian "
                  "allowlist.  Set trusted_authserv_id to the authserv-id "
                  "your own MTA writes in Authentication-Results, or "
                  "require_dmarc: false for the old behaviour.");
    }

    /* Nothing to read, nothing to log in to: a channel that only sends. */
    if (email->imap_host == NULL ||
        email->state == LC_CHANNEL_STATE_CONNECTED) {
        gboolean changed = email->state != LC_CHANNEL_STATE_CONNECTED;

        email->state = LC_CHANNEL_STATE_CONNECTED;
        if (changed)
            g_signal_emit_by_name(self, "connection-changed", TRUE);
        g_task_return_boolean(task, TRUE);
        g_object_unref(task);
        return;
    }
    if (email->connect_task != NULL) {
        g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_PENDING,
                                "The email channel is already connecting");
        g_object_unref(task);
        return;
    }

    /*
     * Connected is what the first login finds, and this completes with
     * it (poll_succeeded(), poll_failed()).  It used to be claimed here,
     * before anything was tried, so a wrong password was a channel that
     * reported itself healthy and read no mail.
     */
    email->state = LC_CHANNEL_STATE_CONNECTING;
    email->connect_task = task;
    start_poll(email);
}

static gboolean
lc_email_channel_connect_finish(
    LcChannel    *self,
    GAsyncResult *res,
    GError     **error
){
    g_return_val_if_fail(g_task_is_valid(res, self), FALSE);
    return g_task_propagate_boolean(G_TASK(res), error);
}

static void
lc_email_channel_disconnect_async(
    LcChannel          *self,
    GCancellable       *cancellable,
    GAsyncReadyCallback cb,
    gpointer           data
){
    LcEmailChannel *email = LC_EMAIL_CHANNEL(self);
    g_autoptr(GTask) connect = NULL;
    GTask *task;

    task = g_task_new(self, cancellable, cb, data);
    g_task_set_source_tag(task, lc_email_channel_disconnect_async);

    stop_poll(email);
    email->state = LC_CHANNEL_STATE_DISCONNECTED;
    g_clear_pointer(&email->last_failure, g_free);
    connect = g_steal_pointer(&email->connect_task);

    g_signal_emit_by_name(self, "connection-changed", FALSE);
    if (connect != NULL)
        g_task_return_new_error(connect, G_IO_ERROR, G_IO_ERROR_CANCELLED,
                                "Disconnected before the first login");

    /* What was handed over to be sent is sent first: the caller may exit
     * once this completes. */
    if (email->sending) {
        g_queue_push_tail(&email->disconnects, task);
        return;
    }
    g_task_return_boolean(task, TRUE);
    g_object_unref(task);
}

static gboolean
lc_email_channel_disconnect_finish(
    LcChannel    *self,
    GAsyncResult *res,
    GError     **error
){
    g_return_val_if_fail(g_task_is_valid(res, self), FALSE);
    return g_task_propagate_boolean(G_TASK(res), error);
}

static void
lc_email_channel_send_message_async(
    LcChannel          *self,
    LcOutboundMessage  *msg,
    GCancellable       *cancellable,
    GAsyncReadyCallback cb,
    gpointer           data
){
    LcEmailChannel    *email = LC_EMAIL_CHANNEL(self);
    GTask             *task;
    const gchar       *to;
    g_autofree gchar  *subject          = NULL;
    const gchar       *body;
    const gchar       *html_body;
    const gchar       *orig_thread_id;
    EmailCacheEntry   *cached            = NULL;
    g_autofree gchar  *reply_body        = NULL;
    const gchar       *send_body;
    const gchar       *in_reply_to       = NULL;

    task = g_task_new(self, cancellable, cb, data);
    g_task_set_source_tag(task, lc_email_channel_send_message_async);

    if (email->smtp_host == NULL || email->smtp_credentials_file == NULL ||
        email->from_address == NULL) {
        g_task_return_new_error(task, LC_ERROR, LC_ERROR_CHANNEL_SEND,
                                "SMTP not configured");
        g_object_unref(task);
        return;
    }

    /* Determine recipient based on reply mode */
    g_info("Email: send_message_async called, reply_mode=%d", email->reply_mode);
    if (email->reply_mode == LC_EMAIL_REPLY_OFF) {
        g_info("Email: reply mode is OFF, cannot send");
        g_task_return_new_error(task, LC_ERROR, LC_ERROR_CHANNEL_SEND,
                                "Email reply mode is off");
        g_object_unref(task);
        return;
    }

    if (email->reply_mode == LC_EMAIL_REPLY_FIXED_ADDRESS) {
        to = email->output_address;
        g_info("Email: using fixed output address: %s", to);
    } else {
        /* REPLY_TO_SENDER - check if we have a sender to reply to */
        to = lc_outbound_message_get_target_user(msg);
        g_info("Email: reply-to-sender mode, target_user=%s", to);
        if (to == NULL || *to == '\0') {
            g_info("Email: target_user is NULL/empty, cannot send");
            g_task_return_new_error(task, LC_ERROR, LC_ERROR_CHANNEL_SEND,
                                    "No recipient specified and reply mode is not fixed-address");
            g_object_unref(task);
            return;
        }

        /* Verify sender is in allowlist */
        if (!check_sender_allowed(email, to)) {
            g_info("Email: sender %s not in allowlist", to);
            g_task_return_new_error(task, LC_ERROR, LC_ERROR_CHANNEL_SEND,
                                    "Cannot reply to sender not in allowlist");
            g_object_unref(task);
            return;
        }
    }

    if (to == NULL || *to == '\0') {
        g_info("Email: recipient is NULL/empty after determination");
        g_task_return_new_error(task, LC_ERROR, LC_ERROR_CHANNEL_SEND,
                                "No recipient address available");
        g_object_unref(task);
        return;
    }

    g_info("Email: sending response to %s", to);

    body      = lc_outbound_message_get_body(msg);
    html_body = lc_outbound_message_get_html_body(msg);
    g_info("Email: body length=%zu, html_body=%s",
           body ? strlen(body) : 0, html_body ? "yes" : "no");

    /* Look up original email from cache when thread_replies is enabled */
    orig_thread_id = lc_outbound_message_get_thread_id(msg);
    if (email->thread_replies && orig_thread_id != NULL) {
        cached = (EmailCacheEntry *)g_hash_table_lookup(
            email->email_cache, orig_thread_id);
        if (cached != NULL)
            g_info("Email: thread cache hit for Message-ID '%s'", orig_thread_id);
        else
            g_info("Email: thread cache miss for Message-ID '%s'", orig_thread_id);
    }

    /* Build subject:
     *  - thread_replies + cache hit → "Re: <original subject>" (avoid "Re: Re:")
     *  - otherwise → first line of AI response, truncated to 60 chars */
    if (email->thread_replies && cached != NULL) {
        const gchar *orig_subj = cached->subject;
        if (g_ascii_strncasecmp(orig_subj, "Re: ", 4) == 0)
            subject = g_strdup(orig_subj);
        else
            subject = g_strdup_printf("Re: %s", orig_subj);
        in_reply_to = cached->message_id;
    } else {
        gchar *first_line;
        gchar *newline = strchr(body, '\n');
        if (newline != NULL) {
            first_line = g_strndup(body, newline - body);
        } else {
            first_line = g_strdup(body);
        }
        g_strstrip(first_line);

        if (strlen(first_line) > 60) {
            const gchar *cut = first_line + 60;

            /* Not inside a character. */
            while (cut > first_line && ((guchar)*cut & 0xC0) == 0x80)
                cut--;
            subject = g_strndup(first_line, (gsize)(cut - first_line));
            {
                gchar *space = strrchr(subject, ' ');
                if (space != NULL && space > subject)
                    *space = '\0';
            }
        } else {
            subject = g_strdup(first_line);
        }
        g_free(first_line);
    }
    g_info("Email: created subject: '%s'", subject);

    /* Build body: when thread_replies + cache hit, append quoted original */
    if (email->thread_replies && cached != NULL
        && cached->body != NULL && cached->body[0] != '\0') {
        reply_body = g_strdup_printf(
            "%s\n\n"
            "--- Original Message ---\n"
            "%s",
            body, cached->body);
        send_body = reply_body;
    } else {
        send_body = body;
    }

    g_task_set_task_data(task,
                         send_job_new(email, to, subject, send_body,
                                      html_body, in_reply_to),
                         send_job_free);
    g_queue_push_tail(&email->sends, task);
    send_next(email);
}

static gboolean
lc_email_channel_send_message_finish(
    LcChannel    *self,
    GAsyncResult *res,
    GError     **error
){
    g_return_val_if_fail(g_task_is_valid(res, self), FALSE);
    return g_task_propagate_boolean(G_TASK(res), error);
}

static LcChannelCapability
lc_email_channel_get_capabilities(LcChannel *self)
{
    return LC_CHANNEL_CAPABILITY_RICH_TEXT |
           LC_CHANNEL_CAPABILITY_ATTACHMENTS |
           LC_CHANNEL_CAPABILITY_THREADING |
           LC_CHANNEL_CAPABILITY_SEND_TEXT |
           LC_CHANNEL_CAPABILITY_SEND_HTML;
}

static void
lc_email_channel_iface_init(LcChannelInterface *iface)
{
    iface->get_id = lc_email_channel_get_id;
    iface->get_display_name = lc_email_channel_get_display_name;
    iface->is_connected = lc_email_channel_is_connected;
    iface->connect_async = lc_email_channel_connect_async;
    iface->connect_finish = lc_email_channel_connect_finish;
    iface->disconnect_async = lc_email_channel_disconnect_async;
    iface->disconnect_finish = lc_email_channel_disconnect_finish;
    iface->send_message_async = lc_email_channel_send_message_async;
    iface->send_message_finish = lc_email_channel_send_message_finish;
    iface->get_capabilities = lc_email_channel_get_capabilities;
}

/* ========================================================================= */
/* GObject Methods                                                         */
/* ========================================================================= */

static void
lc_email_channel_finalize(GObject *object)
{
    LcEmailChannel *self = LC_EMAIL_CHANNEL(object);

    stop_poll(self);

    g_free(self->imap_host);
    g_free(self->imap_credentials_file);
    g_free(self->smtp_host);
    g_free(self->smtp_credentials_file);
    g_free(self->last_failure);
    g_clear_object(&self->tls_database);
    g_free(self->from_address);
    g_strfreev(self->folders);
    g_strfreev(self->allowed_senders);
    g_free(self->output_address);
    g_free(self->attachment_dir);
    g_free(self->html_converter_command);
    g_free(self->trusted_authserv_id);

    if (self->folder_states != NULL)
        g_hash_table_unref(self->folder_states);

    if (self->email_cache != NULL)
        g_hash_table_unref(self->email_cache);

    G_OBJECT_CLASS(lc_email_channel_parent_class)->finalize(object);
}

static void
lc_email_channel_class_init(LcEmailChannelClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);

    object_class->finalize = lc_email_channel_finalize;
}

static void
lc_email_channel_init(LcEmailChannel *self)
{
    self->imap_port = 993;
    self->smtp_port = 587;
    self->poll_interval = DEFAULT_POLL_INTERVAL;
    self->max_email_size = DEFAULT_MAX_EMAIL_SIZE;
    self->converter_timeout_ms = DEFAULT_CONVERTER_TIMEOUT_MS;
    self->html_handling = LC_EMAIL_HTML_RAW_TEXT;
    self->reply_mode = LC_EMAIL_REPLY_TO_SENDER;
    self->attachment_dir = g_strdup(ATTACHMENT_DIR_DEFAULT);
    self->require_dmarc = TRUE;
    self->state = LC_CHANNEL_STATE_DISCONNECTED;
    self->folder_states = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                  g_free, g_free);
    self->thread_replies  = FALSE;
    self->email_cache     = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                  g_free,
                                                  email_cache_entry_free);
}

/* ========================================================================= */
/* Public API                                                              */
/* ========================================================================= */

/*
 * lc_email_channel_new:
 * @imap_host: the IMAP server hostname
 * @imap_port: the IMAP server port
 * @smtp_host: the SMTP server hostname
 * @smtp_port: the SMTP server port
 * @from_address: the email address to send from
 *
 * Creates a new #LcEmailChannel.
 *
 * Returns: (transfer full): a new #LcEmailChannel
 */
LcEmailChannel *
lc_email_channel_new(
    const gchar *imap_host,
    guint        imap_port,
    const gchar *smtp_host,
    guint        smtp_port,
    const gchar *from_address
){
    LcEmailChannel *email;

    email = g_object_new(LC_TYPE_EMAIL_CHANNEL, NULL);

    email->imap_host = g_strdup(imap_host);
    email->imap_port = imap_port;
    email->smtp_host = g_strdup(smtp_host);
    email->smtp_port = smtp_port;
    email->from_address = g_strdup(from_address);

    return email;
}

/*
 * lc_email_channel_set_credentials_files:
 * @self: an #LcEmailChannel
 * @imap_credentials_file: path to JSON file with imap username/password
 * @smtp_credentials_file: path to JSON file with smtp username/password
 */
void
lc_email_channel_set_credentials_files(
    LcEmailChannel *self,
    const gchar    *imap_credentials_file,
    const gchar    *smtp_credentials_file
){
    g_return_if_fail(LC_IS_EMAIL_CHANNEL(self));

    g_free(self->imap_credentials_file);
    if (imap_credentials_file != NULL && imap_credentials_file[0] == '~')
        self->imap_credentials_file = g_build_filename(g_get_home_dir(),
                                                       imap_credentials_file + 1,
                                                       NULL);
    else
        self->imap_credentials_file = g_strdup(imap_credentials_file);

    g_free(self->smtp_credentials_file);
    if (smtp_credentials_file != NULL && smtp_credentials_file[0] == '~')
        self->smtp_credentials_file = g_build_filename(g_get_home_dir(),
                                                       smtp_credentials_file + 1,
                                                       NULL);
    else
        self->smtp_credentials_file = g_strdup(smtp_credentials_file);
}

/*
 * lc_email_channel_set_folders:
 * @self: an #LcEmailChannel
 * @folders: a %NULL-terminated array of folder names
 */
void
lc_email_channel_set_folders(
    LcEmailChannel    *self,
    const gchar *const *folders
){
    g_return_if_fail(LC_IS_EMAIL_CHANNEL(self));

    g_strfreev(self->folders);
    self->folders = g_strdupv((gchar **)folders);
}

/*
 * lc_email_channel_set_poll_interval:
 * @self: an #LcEmailChannel
 * @interval_seconds: the polling interval in seconds
 */
void
lc_email_channel_set_poll_interval(
    LcEmailChannel *self,
    guint           interval_seconds
){
    g_return_if_fail(LC_IS_EMAIL_CHANNEL(self));

    self->poll_interval = interval_seconds;
}

/*
 * lc_email_channel_set_allowed_senders:
 * @self: an #LcEmailChannel
 * @senders: a %NULL-terminated array of allowed sender patterns
 */
void
lc_email_channel_set_allowed_senders(
    LcEmailChannel    *self,
    const gchar *const *senders
){
    g_return_if_fail(LC_IS_EMAIL_CHANNEL(self));

    g_strfreev(self->allowed_senders);
    self->allowed_senders = g_strdupv((gchar **)senders);
}

/*
 * lc_email_channel_set_reply_mode:
 * @self: an #LcEmailChannel
 * @mode: the reply mode
 */
void
lc_email_channel_set_reply_mode(
    LcEmailChannel    *self,
    LcEmailReplyMode  mode
){
    g_return_if_fail(LC_IS_EMAIL_CHANNEL(self));

    self->reply_mode = mode;
}

/*
 * lc_email_channel_set_output_address:
 * @self: an #LcEmailChannel
 * @address: the fixed output email address
 */
void
lc_email_channel_set_output_address(
    LcEmailChannel *self,
    const gchar    *address
){
    g_return_if_fail(LC_IS_EMAIL_CHANNEL(self));

    g_free(self->output_address);
    self->output_address = g_strdup(address);
}

/*
 * lc_email_channel_set_attachment_dir:
 * @self: an #LcEmailChannel
 * @dir: the directory path to save attachments
 */
void
lc_email_channel_set_attachment_dir(
    LcEmailChannel *self,
    const gchar    *dir
){
    g_return_if_fail(LC_IS_EMAIL_CHANNEL(self));

    g_free(self->attachment_dir);
    self->attachment_dir = g_strdup(dir);
}

/*
 * lc_email_channel_set_max_email_size:
 * @self: an #LcEmailChannel
 * @size: maximum email size in bytes
 */
void
lc_email_channel_set_max_email_size(
    LcEmailChannel *self,
    gsize           size
){
    g_return_if_fail(LC_IS_EMAIL_CHANNEL(self));

    self->max_email_size = size;
}

/*
 * lc_email_channel_set_html_handling:
 * @self: an #LcEmailChannel
 * @handling: how to handle HTML emails
 */
void
lc_email_channel_set_html_handling(
    LcEmailChannel       *self,
    LcEmailHtmlHandling  handling
){
    g_return_if_fail(LC_IS_EMAIL_CHANNEL(self));

    self->html_handling = handling;
}

/*
 * lc_email_channel_set_html_converter_command:
 * @self: an #LcEmailChannel
 * @command: the command to convert HTML to plain text
 */
void
lc_email_channel_set_html_converter_command(
    LcEmailChannel *self,
    const gchar    *command
){
    g_return_if_fail(LC_IS_EMAIL_CHANNEL(self));

    g_free(self->html_converter_command);
    self->html_converter_command = g_strdup(command);
}

gchar *
lc_email_channel_html_to_text(
    LcEmailChannel *self,
    const gchar    *html
){
    g_return_val_if_fail(LC_IS_EMAIL_CHANNEL(self), NULL);

    if (html == NULL)
        return NULL;

    return convert_html_to_text(self, html);
}

/*
 * lc_email_channel_set_thread_replies:
 * @self: an #LcEmailChannel
 * @enabled: %TRUE to enable thread reply mode
 *
 * When enabled, outgoing replies will:
 *   - Use "Re: {original subject}" as the email subject
 *   - Append the original email body below the AI response
 *   - Set In-Reply-To and References headers so mail clients thread correctly
 *
 * The original email subject and body are cached when the email is
 * received. If the cache has no entry for the outbound thread_id the
 * channel falls back to the default subject-generation behavior.
 *
 * Defaults to %FALSE (current behavior).
 */
void
lc_email_channel_set_thread_replies(
    LcEmailChannel *self,
    gboolean        enabled
){
    g_return_if_fail(LC_IS_EMAIL_CHANNEL(self));
    self->thread_replies = enabled;
}

void
lc_email_channel_set_require_dmarc(
    LcEmailChannel *self,
    gboolean        require
){
    g_return_if_fail(LC_IS_EMAIL_CHANNEL(self));
    self->require_dmarc = require;
}

void
lc_email_channel_set_trusted_authserv_id(
    LcEmailChannel *self,
    const gchar    *authserv_id
){
    g_return_if_fail(LC_IS_EMAIL_CHANNEL(self));
    g_free(self->trusted_authserv_id);
    self->trusted_authserv_id = (authserv_id != NULL && authserv_id[0] != '\0')
        ? g_strstrip(g_strdup(authserv_id)) : NULL;
}

/*
 * lc_email_channel_get_imap_host:
 * @self: an #LcEmailChannel
 *
 * Returns: (transfer none): the IMAP host
 */
const gchar *
lc_email_channel_get_imap_host(LcEmailChannel *self)
{
    g_return_val_if_fail(LC_IS_EMAIL_CHANNEL(self), NULL);
    return self->imap_host;
}

/*
 * lc_email_channel_get_smtp_host:
 * @self: an #LcEmailChannel
 *
 * Returns: (transfer none): the SMTP host
 */
const gchar *
lc_email_channel_get_smtp_host(LcEmailChannel *self)
{
    g_return_val_if_fail(LC_IS_EMAIL_CHANNEL(self), NULL);
    return self->smtp_host;
}

/*
 * lc_email_channel_get_from_address:
 * @self: an #LcEmailChannel
 *
 * Returns: (transfer none): the from address
 */
const gchar *
lc_email_channel_get_from_address(LcEmailChannel *self)
{
    g_return_val_if_fail(LC_IS_EMAIL_CHANNEL(self), NULL);
    return self->from_address;
}

/*
 * lc_email_channel_set_converter_timeout_ms:
 *
 * See lc-email-channel-private.h.
 */
void
lc_email_channel_set_converter_timeout_ms(
    LcEmailChannel *self,
    guint           timeout_ms
){
    g_return_if_fail(LC_IS_EMAIL_CHANNEL(self));
    self->converter_timeout_ms = timeout_ms;
}

/*
 * lc_email_channel_set_tls_database:
 *
 * See lc-email-channel-private.h.
 */
void
lc_email_channel_set_tls_database(
    LcEmailChannel *self,
    GTlsDatabase   *database
){
    g_return_if_fail(LC_IS_EMAIL_CHANNEL(self));
    g_set_object(&self->tls_database, database);
}
