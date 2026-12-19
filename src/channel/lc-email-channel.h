/*
 * lc-email-channel.h - Email messaging channel via IMAP/SMTP
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#pragma once

#if !defined(LC_INSIDE) && !defined(LC_COMPILATION)
#error "Only <libreclaw.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

#define LC_TYPE_EMAIL_CHANNEL (lc_email_channel_get_type())
G_DECLARE_FINAL_TYPE(LcEmailChannel, lc_email_channel, LC, EMAIL_CHANNEL, GObject)

/**
 * lc_email_channel_new:
 * @imap_host: the IMAP server hostname (e.g. "imap.gmail.com")
 * @imap_port: the IMAP server port (e.g. 993)
 * @smtp_host: the SMTP server hostname (e.g. "smtp.gmail.com")
 * @smtp_port: the SMTP server port (e.g. 587)
 * @from_address: the email address to send from (e.g. "bot@example.com")
 *
 * Creates a new #LcEmailChannel that implements the #LcChannel interface.
 * The channel uses libetpan for both IMAP (receiving emails) and
 * SMTP (sending AI responses).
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
);

/**
 * lc_email_channel_set_credentials_files:
 * @self: an #LcEmailChannel
 * @imap_credentials_file: path to JSON file with imap username/password
 * @smtp_credentials_file: path to JSON file with smtp username/password
 *
 * Sets the credentials files for IMAP and SMTP authentication.
 * The files should be JSON with "username" and "password" fields.
 */
void
lc_email_channel_set_credentials_files(
    LcEmailChannel *self,
    const gchar    *imap_credentials_file,
    const gchar    *smtp_credentials_file
);

/**
 * lc_email_channel_set_folders:
 * @self: an #LcEmailChannel
 * @folders: (array zero-terminated=1): a %NULL-terminated array of
 *   IMAP folder names to monitor (e.g. {"INBOX", "Sent"})
 *
 * Sets the list of IMAP folders this channel should monitor for new emails.
 * Only emails from these folders will be processed.
 */
void
lc_email_channel_set_folders(
    LcEmailChannel    *self,
    const gchar *const *folders
);

/**
 * lc_email_channel_set_poll_interval:
 * @self: an #LcEmailChannel
 * @interval_seconds: the polling interval in seconds
 *
 * Sets how often to poll for new emails when IDLE is not available.
 * Default is 30 seconds.
 */
void
lc_email_channel_set_poll_interval(
    LcEmailChannel *self,
    guint           interval_seconds
);

/**
 * lc_email_channel_set_allowed_senders:
 * @self: an #LcEmailChannel
 * @senders: (array zero-terminated=1): a %NULL-terminated array of
 *   allowed sender patterns (e.g. {"@company.com", "alerts@github.com"})
 *
 * Sets the list of allowed sender patterns. Only emails from senders
 * matching these patterns will be processed. This is a REQUIRED setting
 * for security - without it, no emails will be processed.
 *
 * Patterns can be:
 * - Full email addresses: "user@example.com"
 * - Domain prefixes: "@example.com" (matches anyone@example.com)
 */
void
lc_email_channel_set_allowed_senders(
    LcEmailChannel    *self,
    const gchar *const *senders
);

/**
 * lc_email_channel_set_reply_mode:
 * @self: an #LcEmailChannel
 * @mode: the reply mode (#LcEmailReplyMode)
 *
 * Sets how the channel routes AI responses for incoming emails.
 * See #LcEmailReplyMode for available modes.
 */
void
lc_email_channel_set_reply_mode(
    LcEmailChannel    *self,
    LcEmailReplyMode  mode
);

/**
 * lc_email_channel_set_output_address:
 * @self: an #LcEmailChannel
 * @address: the fixed output email address
 *
 * Sets the fixed email address to send AI responses to.
 * Only used when reply_mode is LC_EMAIL_REPLY_FIXED_ADDRESS.
 */
void
lc_email_channel_set_output_address(
    LcEmailChannel *self,
    const gchar    *address
);

/**
 * lc_email_channel_set_attachment_dir:
 * @self: an #LcEmailChannel
 * @dir: the directory path to save attachments
 *
 * Sets the directory where email attachments are saved.
 * Can be relative to the agent workspace or an absolute path.
 * Default is "attachments" in the workspace.
 */
void
lc_email_channel_set_attachment_dir(
    LcEmailChannel *self,
    const gchar    *dir
);

/**
 * lc_email_channel_set_max_email_size:
 * @self: an #LcEmailChannel
 * @size: maximum email size in bytes
 *
 * Sets the maximum size for incoming emails. Emails larger than this
 * will be skipped. Default is 10MB (10485760 bytes).
 */
void
lc_email_channel_set_max_email_size(
    LcEmailChannel *self,
    gsize           size
);

/**
 * lc_email_channel_set_html_handling:
 * @self: an #LcEmailChannel
 * @handling: how to handle HTML emails (#LcEmailHtmlHandling)
 *
 * Sets how the channel handles HTML emails.
 */
void
lc_email_channel_set_html_handling(
    LcEmailChannel       *self,
    LcEmailHtmlHandling  handling
);

/**
 * lc_email_channel_set_html_converter_command:
 * @self: an #LcEmailChannel
 * @command: the command to convert HTML to plain text
 *
 * Sets the command to use for converting HTML to plain text.
 * The HTML content will be piped to stdin, plain text expected on stdout.
 * Example: "w3m -T text/html"
 *
 * Only used when html_handling is LC_EMAIL_HTML_CONVERT.
 * If not set or the command fails, falls back to raw-text stripping.
 */
void
lc_email_channel_set_html_converter_command(
    LcEmailChannel *self,
    const gchar    *command
);

/**
 * lc_email_channel_html_to_text:
 * @self: an #LcEmailChannel
 * @html: (nullable): HTML content
 *
 * The plain text this channel would deliver for @html, given its
 * `html_handling` and `html_converter_command`.
 *
 * This is what an inbound `text/html` message goes through, exposed so
 * the configuration can be observed: `html_handling: convert` had no
 * effect on the live fetch path for a long time and nothing said so,
 * because the only caller of the conversion was a function marked
 * `__attribute__((unused))` with no callers of its own.
 *
 * A converter that cannot be started, or that fails, falls back to
 * stripping tags and warns.  It never returns @html unconverted while
 * reporting success.
 *
 * Returns: (transfer full) (nullable): the plain text, or %NULL if
 *   @html was %NULL
 */
gchar *
lc_email_channel_html_to_text(
    LcEmailChannel *self,
    const gchar    *html
);

/**
 * lc_email_channel_set_require_dmarc:
 * @self: an #LcEmailChannel
 * @require: %TRUE to trust a sender only after a DMARC pass
 *
 * `channels.email.require_dmarc` (VENTURE #714).  The allowlist matches
 * the From header, which anybody can write.  On (the default), an
 * allowed sender is answered but trusted -- commands, `$OVERRIDE`, the
 * guardian allowlist -- only when lc_email_channel_sender_trusted() finds
 * a DMARC pass stamped by `trusted_authserv_id`; with no authserv-id
 * configured, nobody is.  Off, every allowed sender is trusted, as
 * before 0.44.0.  Set before connecting.
 *
 * Since: 0.44.0
 */
void
lc_email_channel_set_require_dmarc(
    LcEmailChannel *self,
    gboolean        require
);

/**
 * lc_email_channel_set_trusted_authserv_id:
 * @self: an #LcEmailChannel
 * @authserv_id: (nullable): the authserv-id your own MTA writes at the
 *   start of its Authentication-Results header, or %NULL for none
 *
 * `channels.email.trusted_authserv_id` (VENTURE #714).  Only an
 * Authentication-Results header naming this authserv-id is read; one
 * naming any other, or written below the topmost one naming it, came
 * from upstream and could be the sender's own.  Compared without regard
 * to case.  Set before connecting.
 *
 * Since: 0.44.0
 */
void
lc_email_channel_set_trusted_authserv_id(
    LcEmailChannel *self,
    const gchar    *authserv_id
);

/**
 * lc_email_channel_sender_trusted:
 * @self: an #LcEmailChannel
 * @headers: (nullable): the message's raw header block (RFC 5322)
 * @from_address: (nullable): the address its From header names
 *
 * Whether the sender of a message may be trusted (VENTURE #714): %TRUE
 * when `require_dmarc` is off; otherwise only when the topmost
 * Authentication-Results field whose authserv-id is `trusted_authserv_id`
 * reports `dmarc=pass` with `header.from` equal to the domain of
 * @from_address.  A DMARC result in that field about the same domain
 * that is not a pass refuses, and so does any missing piece: no
 * authserv-id configured, no headers, no such field, no `header.from`.
 * Fields from another authserv-id, and lower fields naming ours, are
 * ignored -- they were written upstream.  Pure: reads only @headers and
 * the two settings, so the poll thread may call it.
 *
 * Returns: %TRUE if the sender may be trusted
 *
 * Since: 0.44.0
 */
gboolean
lc_email_channel_sender_trusted(
    LcEmailChannel *self,
    const gchar    *headers,
    const gchar    *from_address
);

/**
 * lc_email_channel_set_thread_replies:
 * @self: an #LcEmailChannel
 * @enabled: %TRUE to enable email thread reply mode
 *
 * When enabled, outgoing replies prepend "Re: " to the original
 * subject, quote the original email body below the AI response, and
 * add In-Reply-To / References headers so mail clients group
 * messages into threads. Defaults to %FALSE (current behavior).
 */
void
lc_email_channel_set_thread_replies(
    LcEmailChannel *self,
    gboolean        enabled
);

/**
 * lc_email_channel_get_imap_host:
 * @self: an #LcEmailChannel
 *
 * Returns the configured IMAP server hostname.
 *
 * Returns: (transfer none): the IMAP host
 */
const gchar *
lc_email_channel_get_imap_host(LcEmailChannel *self);

/**
 * lc_email_channel_get_smtp_host:
 * @self: an #LcEmailChannel
 *
 * Returns the configured SMTP server hostname.
 *
 * Returns: (transfer none): the SMTP host
 */
const gchar *
lc_email_channel_get_smtp_host(LcEmailChannel *self);

/**
 * lc_email_channel_get_from_address:
 * @self: an #LcEmailChannel
 *
 * Returns the configured from email address.
 *
 * Returns: (transfer none): the from address
 */
const gchar *
lc_email_channel_get_from_address(LcEmailChannel *self);

G_END_DECLS
