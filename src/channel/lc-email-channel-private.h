/*
 * lc-email-channel-private.h - Library-internal LcEmailChannel API.
 *
 * Not installed and not part of the GIR.  Holds the test seam for the
 * delivery half of a poll (VENTURE #714): a test hands the channel a
 * header block as the IMAP poll would have fetched it, and sees the
 * ::message-received the poll would have emitted, without an IMAP
 * server.  Include after libreclaw.h.
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LC_EMAIL_CHANNEL_PRIVATE_H
#define LC_EMAIL_CHANNEL_PRIVATE_H

#include <gio/gio.h>

G_BEGIN_DECLS

#ifndef __GI_SCANNER__

/*
 * lc_email_channel_test_deliver:
 * @self: an #LcEmailChannel
 * @folder: the folder the message is reported from
 * @headers: the raw header block
 * @body: the message body handed on
 *
 * Delivers one message as a poll does once it has fetched it: the From
 * address from @headers (nothing is delivered when there is not exactly
 * one readable author, as the poll skips it), the sender's trust from
 * lc_email_channel_sender_trusted() on the same headers, then the same
 * delivery the poll's completion runs.  The allowlist is not consulted
 * (the poll drops a disallowed sender before this point).  Main thread
 * only.
 */
void lc_email_channel_test_deliver(LcEmailChannel *self,
                                   const gchar    *folder,
                                   const gchar    *headers,
                                   const gchar    *body);

/*
 * lc_email_channel_sender_allowed:
 * @self: an #LcEmailChannel
 * @sender: an address
 *
 * Whether the allowlist admits @sender: an "@domain" entry admits that
 * domain and its subdomains (never a domain that merely ends in the
 * same letters, VENTURE #744), any other entry the whole address,
 * without regard to case.
 */
gboolean lc_email_channel_sender_allowed(LcEmailChannel *self,
                                         const gchar    *sender);

/*
 * lc_email_address_from_header:
 * @value: an unfolded From field value
 *
 * The author's address, read as RFC 5322 reads a mailbox (VENTURE
 * #745): quoted strings and comments are skipped as wholes, the address
 * is the angle-addr when there is one, and anything but exactly one
 * well-formed mailbox is %NULL.
 *
 * Returns: (transfer full) (nullable): the addr-spec
 */
gchar *lc_email_address_from_header(const gchar *value);

/*
 * lc_email_channel_set_converter_timeout_ms:
 * @self: an #LcEmailChannel
 * @timeout_ms: the deadline for one html_converter_command run
 *
 * How long a converter may take before it is killed and the body falls
 * back to stripped tags (VENTURE #830).  30 seconds by default; a test
 * shortens it.
 */
void lc_email_channel_set_converter_timeout_ms(LcEmailChannel *self,
                                               guint           timeout_ms);

/*
 * lc_email_channel_set_tls_database:
 * @self: an #LcEmailChannel
 * @database: (nullable): the certificates to trust
 *
 * What the IMAP and SMTP servers' certificates are checked against, in
 * place of the system's trust store.  For a test with a CA of its own;
 * set it before connecting.
 */
void lc_email_channel_set_tls_database(LcEmailChannel *self,
                                       GTlsDatabase   *database);

#endif /* __GI_SCANNER__ */

G_END_DECLS

#endif /* LC_EMAIL_CHANNEL_PRIVATE_H */
