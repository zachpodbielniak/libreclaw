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

#include <gio/gio.h>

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

/*
 * lc_channel_get_sends_in_flight:
 * @self: an object implementing #LcChannel
 *
 * How many reported sends the channel has not answered yet.  A stop waits
 * for them before it disconnects: a process that exits first loses an
 * answer that was already on its way (VENTURE #1030).
 */
G_GNUC_INTERNAL guint lc_channel_get_sends_in_flight(LcChannel *self);

/*
 * lc_channel_manager_close_all_async:
 * @self: an #LcChannelManager
 * @latest: when a channel is disconnected whatever it is sending, on the
 *   monotonic clock; 0 for now
 * @end: until when sends that outlived the disconnecting are waited for
 * @callback: called when every channel is disconnected and has nothing in
 *   flight
 *
 * Disconnects each channel as soon as it has no send in flight:
 * disconnecting ends a channel's requests, and one that has nothing to
 * send need not wait for one that has.  A channel that never answers its
 * disconnect is never done; the caller has its own limit.  On the
 * thread-default main context, one at a time.  Finish with
 * lc_channel_manager_disconnect_all_finish().
 */
G_GNUC_INTERNAL void lc_channel_manager_close_all_async(
    LcChannelManager    *self,
    gint64               latest,
    gint64               end,
    GAsyncReadyCallback  callback,
    gpointer             user_data);

/* Has a lc_channel_manager_close_all_async() that is under way wait for no
 * send any more. */
G_GNUC_INTERNAL void lc_channel_manager_close_now(LcChannelManager *self);

#endif /* __GI_SCANNER__ */

G_END_DECLS

#endif /* LC_CHANNEL_PRIVATE_H */
