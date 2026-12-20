/*
 * lc-channel-private.h - Library-internal channel API.
 *
 * Not part of the GIR.  Include after libreclaw.h.
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LC_CHANNEL_PRIVATE_H
#define LC_CHANNEL_PRIVATE_H

#include <glib-object.h>

G_BEGIN_DECLS

#ifndef __GI_SCANNER__

/*
 * lc_channel_send_message_unreported:
 * @self: an object implementing #LcChannel
 * @msg: the message; copied by the channel, so the caller keeps it
 *
 * Sends @msg like lc_channel_send_message_async() with no callback, but
 * raises neither #LcChannel::message-sent nor ::message-failed.  Only for
 * a podomation rule's own sends (VENTURE #840): a rule answering
 * on_message_failed with a notice to a room that is down would
 * otherwise feed itself for ever.
 */
G_GNUC_INTERNAL void lc_channel_send_message_unreported(LcChannel         *self,
                                                        LcOutboundMessage *msg);

#endif /* __GI_SCANNER__ */

G_END_DECLS

#endif /* LC_CHANNEL_PRIVATE_H */
