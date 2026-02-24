/*
 * lc-email-channel.c - Email messaging channel via IMAP/SMTP
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"

#include <curl/curl.h>
#include <json-glib/json-glib.h>
#include <string.h>

#define DEFAULT_POLL_INTERVAL 30
#define DEFAULT_MAX_EMAIL_SIZE (10 * 1024 * 1024)  /* 10MB */
#define IDLE_TIMEOUT_SECONDS (29 * 60)  /* 29 minutes - server timeout */
#define ATTACHMENT_DIR_DEFAULT "attachments"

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

    /* Credentials loaded from file */
    gchar *imap_username;
    gchar *imap_password;
    gchar *smtp_username;
    gchar *smtp_password;

    /* Runtime state */
    LcChannelState state;
    CURL *curl;
    GCancellable *cancellable;
    guint poll_timer_id;

    /* Folder tracking: folder name -> last seen UID */
    GHashTable *folder_last_uid;
};

G_DEFINE_FINAL_TYPE_WITH_CODE(
    LcEmailChannel, lc_email_channel, G_TYPE_OBJECT,
    G_IMPLEMENT_INTERFACE(LC_TYPE_CHANNEL, lc_email_channel_iface_init))

/* ========================================================================= */
/* Forward declarations                                                      */
/* ========================================================================= */

static void start_poll(LcEmailChannel *self);
static void stop_poll(LcEmailChannel *self);
static gboolean check_sender_allowed(LcEmailChannel *self, const gchar *sender);
static gchar *convert_html_to_text(LcEmailChannel *self, const gchar *html);
static gboolean send_email_smtp(LcEmailChannel *self, const gchar *to,
                                const gchar *subject, const gchar *body,
                                const gchar *html_body, GError **error);

/* ========================================================================= */
/* Helpers                                                                   */
/* ========================================================================= */

/**
 * read_credentials_file:
 * @path: the file path to read
 * @username: (out): location to store username
 * @password: (out): location to store password
 * @error: return location for a #GError
 *
 * Reads a JSON credentials file and extracts username and password.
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
    g_autoptr(GFile) file = NULL;
    g_autofree gchar *contents = NULL;
    g_autoptr(JsonParser) parser = NULL;
    JsonNode *root;
    JsonObject *obj;

    if (path == NULL) {
        g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_IO,
                    "Credentials file path is NULL");
        return FALSE;
    }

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

    if (!json_object_has_member(obj, "username") ||
        !json_object_has_member(obj, "password")) {
        g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                    "Credentials file missing username or password");
        return FALSE;
    }

    *username = g_strdup(json_object_get_string_member(obj, "username"));
    *password = g_strdup(json_object_get_string_member(obj, "password"));

    return TRUE;
}

/**
 * check_sender_allowed:
 * @self: the email channel
 * @sender: the sender email address
 *
 * Checks if the sender matches any of the allowed sender patterns.
 *
 * Returns: %TRUE if the sender is allowed
 */
static gboolean
check_sender_allowed(
    LcEmailChannel *self,
    const gchar     *sender
){
    guint i;

    if (self->allowed_senders == NULL || self->allowed_senders[0] == NULL) {
        g_debug("Email: No allowed senders configured, rejecting email from %s",
                sender);
        return FALSE;
    }

    for (i = 0; self->allowed_senders[i] != NULL; i++) {
        const gchar *pattern = self->allowed_senders[i];

        if (g_str_has_prefix(pattern, "@")) {
            /* Domain match */
            const gchar *domain = pattern + 1;
            const gchar *at = strchr(sender, '@');
            if (at != NULL && g_str_has_suffix(sender, domain))
                return TRUE;
        } else {
            /* Full email match */
            if (g_strcmp0(sender, pattern) == 0)
                return TRUE;
        }
    }

    g_debug("Email: Sender %s not in allowlist, rejecting", sender);
    return FALSE;
}

/**
 * extract_email_address:
 * @header: the From header value
 *
 * Extracts the email address from a From header.
 * Handles formats like:
 *   "John Doe" <john@example.com>
 *   john@example.com
 *
 * Returns: (transfer full): the email address, or %NULL
 */
static gchar *
extract_email_address(const gchar *header)
{
    const gchar *start, *end;

    if (header == NULL)
        return NULL;

    /* Look for <email@domain> format */
    start = strchr(header, '<');
    if (start != NULL) {
        start++;
        end = strchr(start, '>');
        if (end != NULL)
            return g_strndup(start, end - start);
    }

    /* Look for bare email address */
    start = header;
    while (*start == ' ' || *start == '\t')
        start++;

    end = start;
    while (*end != '\0' && *end != ' ' && *end != '\t' && *end != '\n' && *end != '\r')
        end++;

    if (end > start)
        return g_strndup(start, end - start);

    return NULL;
}

/**
 * convert_html_to_text:
 * @self: the email channel
 * @html: the HTML content
 *
 * Converts HTML to plain text using the configured converter command.
 * Falls back to basic tag stripping if conversion fails.
 *
 * Returns: (transfer full): plain text content
 */
static gchar *
convert_html_to_text(
    LcEmailChannel *self,
    const gchar     *html
){
    if (self->html_converter_command == NULL || self->html_handling != LC_EMAIL_HTML_CONVERT) {
        /* Fall back to basic tag stripping */
        g_autoptr(GString) text = g_string_new("");
        const gchar *p = html;
        gboolean in_tag = FALSE;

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

        /* Collapse multiple whitespace */
        {
            g_autoptr(GString) collapsed = g_string_new("");
            gboolean in_whitespace = FALSE;
            guint i;
            for (i = 0; i < text->len; i++) {
                gunichar c = g_utf8_get_char_validated(text->str + i, -1);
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
            return g_string_free(collapsed, FALSE);
        }
    }

    /* Use configured converter command */
    {
        g_autoptr(GSubprocess) proc = NULL;
        g_autoptr(GError) error = NULL;
        g_autofree char *stdout_data = NULL;

        proc = g_subprocess_new(G_SUBPROCESS_FLAGS_STDIN_PIPE |
                                G_SUBPROCESS_FLAGS_STDOUT_PIPE,
                                &error,
                                "/bin/sh", "-c", self->html_converter_command,
                                NULL);

        if (proc == NULL || error != NULL) {
            g_warning("Email: Failed to start HTML converter: %s",
                      error ? error->message : "unknown error");
            return convert_html_to_text(self, html);  /* Recursive fallback */
        }

        if (!g_subprocess_communicate_utf8(proc, html, NULL, &stdout_data, NULL, &error)) {
            g_warning("Email: HTML conversion failed: %s",
                      error ? error->message : "unknown error");
            return convert_html_to_text(self, html);  /* Recursive fallback */
        }

        {
            return g_strdup(stdout_data);
        }
    }
}

/**
 * parse_email_body:
 * @self: the email channel
 * @headers: (element-type gchar*:gchar*): email headers
 * @body: the email body
 * @out_sender: (out): location to store sender email
 * @out_subject: (out): location to store subject
 * @out_body: (out): location to store processed body
 *
 * Parses an email and extracts sender, subject, and processed body.
 *
 * Returns: %TRUE if parsing succeeded
 */
static __attribute__((unused)) gboolean
parse_email_body(
    LcEmailChannel  *self,
    GHashTable     *headers,
    const gchar    *body,
    gchar         **out_sender,
    gchar         **out_subject,
    gchar         **out_body
){
    const gchar *from_header;
    const gchar *subject;
    const gchar *content_type;
    g_autofree gchar *sender = NULL;
    g_autofree gchar *text_body = NULL;
    g_autofree gchar *html_body = NULL;
    gchar *decoded_body = NULL;

    /* Get From header */
    from_header = g_hash_table_lookup(headers, "from");
    if (from_header == NULL) {
        g_warning("Email: No From header found");
        return FALSE;
    }

    sender = extract_email_address(from_header);
    if (sender == NULL) {
        g_warning("Email: Could not extract sender from header");
        return FALSE;
    }

    /* Check allowlist */
    if (!check_sender_allowed(self, sender)) {
        g_debug("Email: Sender %s not allowed", sender);
        return FALSE;
    }

    /* Get Subject */
    subject = g_hash_table_lookup(headers, "subject");
    if (subject == NULL)
        subject = "(no subject)";

    /* Get Content-Type */
    content_type = g_hash_table_lookup(headers, "content-type");
    if (content_type != NULL && strstr(content_type, "text/html") != NULL) {
        /* This is HTML - we'll process it separately */
        html_body = g_strdup(body);
    } else {
        /* Plain text */
        text_body = g_strdup(body);
    }

    /* Process body based on handling mode */
    if (html_body != NULL) {
        if (self->html_handling == LC_EMAIL_HTML_RAW_HTML) {
            decoded_body = g_strdup(html_body);
        } else {
            decoded_body = convert_html_to_text(self, html_body);
        }
    } else if (text_body != NULL) {
        decoded_body = g_strdup(text_body);
    } else {
        decoded_body = g_strdup(body);  /* Fallback */
    }

    *out_sender = g_steal_pointer(&sender);
    *out_subject = g_strdup(subject);
    *out_body = g_steal_pointer(&decoded_body);

    return TRUE;
}

/* ========================================================================= */
/* IMAP Implementation                                                      */
/* ========================================================================= */

/**
 * fetch_new_emails:
 * @self: the email channel
 *
 * Checks each configured folder for new emails and emits message-received
 * signals for any new messages.
 */
static void
fetch_new_emails(LcEmailChannel *self)
{
    CURL *curl = NULL;
    CURLcode res;
    struct curl_slist *headers = NULL;
    g_autofree gchar *username = NULL;
    g_autofree gchar *password = NULL;
    g_autoptr(GError) error = NULL;
    guint i;

    if (self->imap_host == NULL || self->imap_username == NULL) {
        g_debug("Email: IMAP not configured, skipping fetch");
        return;
    }

    /* Load credentials if not already loaded */
    if (self->imap_username == NULL && self->imap_credentials_file != NULL) {
        if (!read_credentials_file(self->imap_credentials_file,
                                   &self->imap_username,
                                   &self->imap_password,
                                   &error)) {
            g_warning("Email: Failed to load IMAP credentials: %s", error->message);
            return;
        }
    }

    curl = curl_easy_init();
    if (curl == NULL) {
        g_warning("Email: Failed to initialize curl");
        return;
    }

    /* Build IMAP URL */
    {
        g_autofree gchar *url = g_strdup_printf("imap%s://%s:%u/",
                                                self->imap_port == 993 ? "s" : "",
                                                self->imap_host,
                                                self->imap_port);
        curl_easy_setopt(curl, CURLOPT_URL, url);
    }

    /* Authentication */
    {
        g_autofree gchar *userpwd = g_strdup_printf("%s:%s",
                                                    self->imap_username,
                                                    self->imap_password);
        curl_easy_setopt(curl, CURLOPT_USERPWD, userpwd);
    }

    /* Enable SSL/TLS if using port 993 */
    if (self->imap_port == 993) {
        curl_easy_setopt(curl, CURLOPT_USE_SSL, (long)CURLUSESSL_ALL);
    }

    curl_easy_setopt(curl, CURLOPT_VERBOSE, 0L);

    /* For each folder, check for new messages */
    for (i = 0; self->folders != NULL && self->folders[i] != NULL; i++) {
        const gchar *folder = self->folders[i];
        g_autofree gchar *select_cmd = NULL;
        g_autofree gchar *fetch_cmd = NULL;
        g_autoptr(GString) response = g_string_new("");
        gchar *response_str = NULL;

        /* SELECT folder */
        select_cmd = g_strdup_printf("SELECT %s", folder);
        headers = curl_slist_append(headers, select_cmd);
        curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, select_cmd);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, response);
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, NULL);

        res = curl_easy_perform(curl);
        if (res != CURLE_OK) {
            g_warning("Email: IMAP SELECT failed for folder %s: %s",
                      folder, curl_easy_strerror(res));
            continue;
        }

        response_str = g_string_free(response, FALSE);
        g_string_append(response, response_str);

        /* TODO: Parse SELECT response to get message count and UIDs */
        /* TODO: Compare with last seen UIDs */
        /* TODO: Fetch new messages */
        /* TODO: Emit message-received signals */

        g_free(response_str);
    }

    if (headers)
        curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
}

/**
 * imap_idle_loop:
 * @self: the email channel
 *
 * Enters IDLE mode for the first configured folder.
 * Note: This is a simplified implementation - full IDLE would need
 * curl_multi and async handling.
 */
static __attribute__((unused)) void
imap_idle_loop(LcEmailChannel *self)
{
    /* TODO: Implement full IDLE with curl_multi */
    /* For now, fall back to polling */
    start_poll(self);
}

/**
 * start_poll:
 * @self: the email channel
 *
 * Starts polling for new emails at the configured interval.
 */
static void
start_poll(LcEmailChannel *self)
{
    if (self->poll_timer_id > 0)
        return;

    self->poll_timer_id = g_timeout_add_seconds(
        self->poll_interval > 0 ? self->poll_interval : DEFAULT_POLL_INTERVAL,
        (GSourceFunc)(void*)fetch_new_emails, self);

    /* Fetch immediately */
    fetch_new_emails(self);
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
        g_source_remove(self->poll_timer_id);
        self->poll_timer_id = 0;
    }
}

/* ========================================================================= */
/* SMTP Implementation                                                     */
/* ========================================================================= */

/**
 * send_email_smtp:
 * @self: the email channel
 * @to: recipient email address
 * @subject: email subject
 * @body: plain text body
 * @html_body: (nullable): HTML body
 * @error: return location for a #GError
 *
 * Sends an email via SMTP.
 *
 * Returns: %TRUE on success
 */
static gboolean
send_email_smtp(
    LcEmailChannel *self,
    const gchar    *to,
    const gchar    *subject,
    const gchar    *body,
    const gchar    *html_body,
    GError       **error
){
    CURL *curl = NULL;
    CURLcode res;
    struct curl_slist *headers = NULL;
    g_autofree gchar *username = NULL;
    g_autofree gchar *password = NULL;
    g_autoptr(GError) local_error = NULL;

    if (self->smtp_host == NULL || self->smtp_username == NULL) {
        g_set_error(error, LC_ERROR, LC_ERROR_CHANNEL_SEND,
                    "SMTP not configured");
        return FALSE;
    }

    /* Load credentials if not already loaded */
    if (self->smtp_password == NULL && self->smtp_credentials_file != NULL) {
        if (!read_credentials_file(self->smtp_credentials_file,
                                   &self->smtp_username,
                                   &self->smtp_password,
                                   &local_error)) {
            g_set_error(error, LC_ERROR, LC_ERROR_CHANNEL_SEND,
                        "Failed to load SMTP credentials: %s", local_error->message);
            return FALSE;
        }
    }

    curl = curl_easy_init();
    if (curl == NULL) {
        g_set_error(error, LC_ERROR, LC_ERROR_CHANNEL_SEND,
                    "Failed to initialize curl");
        return FALSE;
    }

    /* Build SMTP URL */
    {
        g_autofree gchar *url = g_strdup_printf("smtp%s://%s:%u/",
                                                self->smtp_port == 465 ? "s" : "",
                                                self->smtp_host,
                                                self->smtp_port);
        curl_easy_setopt(curl, CURLOPT_URL, url);
    }

    /* Authentication */
    {
        g_autofree gchar *userpwd = g_strdup_printf("%s:%s",
                                                    self->smtp_username,
                                                    self->smtp_password);
        curl_easy_setopt(curl, CURLOPT_USERPWD, userpwd);
    }

    /* Enable SSL/TLS */
    if (self->smtp_port == 465) {
        curl_easy_setopt(curl, CURLOPT_USE_SSL, (long)CURLUSESSL_ALL);
    } else if (self->smtp_port == 587) {
        /* Use STARTTLS */
        curl_easy_setopt(curl, CURLOPT_USE_SSL, (long)CURLUSESSL_TRY);
    }

    /* MAIL FROM */
    {
        g_autofree gchar *from = g_strdup_printf("<%s>", self->from_address);
        headers = curl_slist_append(headers, g_strdup_printf("MAIL FROM:%s", from));
    }

    /* RCPT TO */
    headers = curl_slist_append(headers, g_strdup_printf("RCPT TO:<%s>", to));

    /* Custom headers */
    headers = curl_slist_append(headers, "MIME-Version: 1.0");
    headers = curl_slist_append(headers, g_strdup_printf("From: %s <%s>",
                                                          self->from_address,
                                                          self->from_address));
    headers = curl_slist_append(headers, g_strdup_printf("To: %s", to));
    headers = curl_slist_append(headers, g_strdup_printf("Subject: %s", subject));

    if (html_body != NULL) {
        /* multipart/alternative */
        headers = curl_slist_append(headers,
                                    "Content-Type: multipart/alternative; boundary=boundary");
        headers = curl_slist_append(headers, "--boundary");
        headers = curl_slist_append(headers, "Content-Type: text/plain; charset=UTF-8");
        headers = curl_slist_append(headers, "");
        headers = curl_slist_append(headers, body);
        headers = curl_slist_append(headers, "--boundary");
        headers = curl_slist_append(headers, "Content-Type: text/html; charset=UTF-8");
        headers = curl_slist_append(headers, "");
        headers = curl_slist_append(headers, html_body);
        headers = curl_slist_append(headers, "--boundary--");
    } else {
        headers = curl_slist_append(headers, "Content-Type: text/plain; charset=UTF-8");
        headers = curl_slist_append(headers, "");
        headers = curl_slist_append(headers, body);
    }

    curl_easy_setopt(curl, CURLOPT_MAIL_RCPT, headers);
    curl_easy_setopt(curl, CURLOPT_VERBOSE, 0L);

    res = curl_easy_perform(curl);

    if (headers) {
        struct curl_slist *h = headers;
        while (h) {
            g_free(h->data);
            h = h->next;
        }
        curl_slist_free_all(headers);
    }
    curl_easy_cleanup(curl);

    if (res != CURLE_OK) {
        g_set_error(error, LC_ERROR, LC_ERROR_CHANNEL_SEND,
                    "SMTP send failed: %s", curl_easy_strerror(res));
        return FALSE;
    }

    return TRUE;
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

    /* Load credentials */
    if (email->imap_credentials_file != NULL && email->imap_username == NULL) {
        g_autoptr(GError) error = NULL;
        if (!read_credentials_file(email->imap_credentials_file,
                                   &email->imap_username,
                                   &email->imap_password,
                                   &error)) {
            g_task_return_error(task, error);
            g_object_unref(task);
            return;
        }
    }

    if (email->smtp_credentials_file != NULL && email->smtp_username == NULL) {
        g_autoptr(GError) error = NULL;
        if (!read_credentials_file(email->smtp_credentials_file,
                                   &email->smtp_username,
                                   &email->smtp_password,
                                   &error)) {
            g_task_return_error(task, error);
            g_object_unref(task);
            return;
        }
    }

    /* Check allowed_senders is configured */
    if (email->allowed_senders == NULL || email->allowed_senders[0] == NULL) {
        g_task_return_new_error(task, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                                "Email channel requires allowed_senders to be configured");
        g_object_unref(task);
        return;
    }

    /* Start polling for emails */
    email->state = LC_CHANNEL_STATE_CONNECTED;
    start_poll(email);

    g_signal_emit_by_name(self, "connection-changed", TRUE);
    g_task_return_boolean(task, TRUE);
    g_object_unref(task);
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
    GTask *task;

    task = g_task_new(self, cancellable, cb, data);
    g_task_set_source_tag(task, lc_email_channel_disconnect_async);

    stop_poll(email);
    email->state = LC_CHANNEL_STATE_DISCONNECTED;

    g_signal_emit_by_name(self, "connection-changed", FALSE);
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
    LcEmailChannel *email = LC_EMAIL_CHANNEL(self);
    GTask *task;
    const gchar *to;
    const gchar *subject;
    const gchar *body;
    const gchar *html_body;
    g_autoptr(GError) error = NULL;

    task = g_task_new(self, cancellable, cb, data);
    g_task_set_source_tag(task, lc_email_channel_send_message_async);

    /* Determine recipient based on reply mode */
    if (email->reply_mode == LC_EMAIL_REPLY_OFF) {
        g_task_return_new_error(task, LC_ERROR, LC_ERROR_CHANNEL_SEND,
                                "Email reply mode is off");
        g_object_unref(task);
        return;
    }

    if (email->reply_mode == LC_EMAIL_REPLY_FIXED_ADDRESS) {
        to = email->output_address;
    } else {
        /* REPLY_TO_SENDER - check if we have a sender to reply to */
        to = lc_outbound_message_get_target_user(msg);
        if (to == NULL || *to == '\0') {
            g_task_return_new_error(task, LC_ERROR, LC_ERROR_CHANNEL_SEND,
                                    "No recipient specified and reply mode is not fixed-address");
            g_object_unref(task);
            return;
        }

        /* Verify sender is in allowlist */
        if (!check_sender_allowed(email, to)) {
            g_task_return_new_error(task, LC_ERROR, LC_ERROR_CHANNEL_SEND,
                                    "Cannot reply to sender not in allowlist");
            g_object_unref(task);
            return;
        }
    }

    if (to == NULL || *to == '\0') {
        g_task_return_new_error(task, LC_ERROR, LC_ERROR_CHANNEL_SEND,
                                "No recipient address available");
        g_object_unref(task);
        return;
    }

    subject = lc_outbound_message_get_body(msg);  /* Use body as subject for now */
    body = lc_outbound_message_get_body(msg);
    html_body = lc_outbound_message_get_html_body(msg);

    if (!send_email_smtp(email, to, subject, body, html_body, &error)) {
        g_task_return_error(task, error);
        g_object_unref(task);
        return;
    }

    g_task_return_boolean(task, TRUE);
    g_object_unref(task);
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
    g_free(self->imap_username);
    g_free(self->imap_password);
    g_free(self->smtp_host);
    g_free(self->smtp_credentials_file);
    g_free(self->smtp_username);
    g_free(self->smtp_password);
    g_free(self->from_address);
    g_strfreev(self->folders);
    g_strfreev(self->allowed_senders);
    g_free(self->output_address);
    g_free(self->attachment_dir);
    g_free(self->html_converter_command);

    if (self->folder_last_uid != NULL)
        g_hash_table_unref(self->folder_last_uid);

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
    self->html_handling = LC_EMAIL_HTML_RAW_TEXT;
    self->reply_mode = LC_EMAIL_REPLY_TO_SENDER;
    self->attachment_dir = g_strdup(ATTACHMENT_DIR_DEFAULT);
    self->state = LC_CHANNEL_STATE_DISCONNECTED;
    self->folder_last_uid = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                  g_free, g_free);
}

/* ========================================================================= */
/* Public API                                                              */
/* ========================================================================= */

/**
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

/**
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
    self->imap_credentials_file = g_strdup(imap_credentials_file);

    g_free(self->smtp_credentials_file);
    self->smtp_credentials_file = g_strdup(smtp_credentials_file);
}

/**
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

/**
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

/**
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

/**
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

/**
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

/**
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

/**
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

/**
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

/**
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

/**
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

/**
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

/**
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
