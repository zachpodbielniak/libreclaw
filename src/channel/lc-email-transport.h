/*
 * lc-email-transport.h - The email channel's IMAP and SMTP connections.
 *
 * Not installed and not part of the GIR.  Everything here blocks and is
 * called on a worker thread; nothing touches an LcEmailChannel.
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LC_EMAIL_TRANSPORT_H
#define LC_EMAIL_TRANSPORT_H

#include <gio/gio.h>
#include <libetpan/libetpan.h>

G_BEGIN_DECLS

#ifndef __GI_SCANNER__

/* Seconds one connect, read or write may take. */
#define LC_EMAIL_TIMEOUT_SECONDS 30

/*
 * lc_email_imap_open:
 * @host: the server
 * @port: its port; 993 is TLS from the first byte, any other STARTTLS
 * @username: the account
 * @password: its password
 * @database: (nullable): what a certificate is checked against, or %NULL
 *   for the system's trust store
 * @error: return location for a #GError
 *
 * Connects and logs in.  The password goes only over TLS to a server
 * whose certificate is valid for @host: a server that has no TLS, or
 * whose certificate does not check, is refused before LOGIN.  The
 * exception is a loopback @host ("localhost" or a loopback address),
 * whose certificate is not checked and which needs no TLS on a port
 * other than 993 and 143: the connection does not leave the machine.
 *
 * Returns: (transfer full) (nullable): a session to close with
 *   lc_email_imap_close(), or %NULL
 */
G_GNUC_INTERNAL mailimap *lc_email_imap_open(const gchar   *host,
                                             guint          port,
                                             const gchar   *username,
                                             const gchar   *password,
                                             GTlsDatabase  *database,
                                             GError       **error);

/* Logs out of @imap and frees it. */
G_GNUC_INTERNAL void lc_email_imap_close(mailimap *imap);

/*
 * lc_email_smtp_send:
 * @host: the server
 * @port: its port; 465 is TLS from the first byte, any other STARTTLS
 * @username: the account
 * @password: its password
 * @database: (nullable): as lc_email_imap_open()
 * @from: the envelope sender
 * @to: the recipient
 * @message: the whole RFC 5322 message
 * @error: return location for a #GError
 *
 * Sends one message, under the same rule about TLS as
 * lc_email_imap_open() (loopback is exempt on ports other than 465 and
 * 587).
 *
 * Returns: %TRUE when the server took the message
 */
G_GNUC_INTERNAL gboolean lc_email_smtp_send(const gchar   *host,
                                            guint          port,
                                            const gchar   *username,
                                            const gchar   *password,
                                            GTlsDatabase  *database,
                                            const gchar   *from,
                                            const gchar   *to,
                                            const gchar   *message,
                                            GError       **error);

#endif /* __GI_SCANNER__ */

G_END_DECLS

#endif /* LC_EMAIL_TRANSPORT_H */
