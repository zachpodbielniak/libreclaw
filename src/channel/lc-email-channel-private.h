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

#include <glib.h>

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
 * address from @headers, the sender's trust from
 * lc_email_channel_sender_trusted() on the same headers, then the same
 * delivery the poll's completion runs.  The allowlist is not consulted
 * (the poll drops a disallowed sender before this point).  Main thread
 * only.
 */
void lc_email_channel_test_deliver(LcEmailChannel *self,
                                   const gchar    *folder,
                                   const gchar    *headers,
                                   const gchar    *body);

#endif /* __GI_SCANNER__ */

G_END_DECLS

#endif /* LC_EMAIL_CHANNEL_PRIVATE_H */
