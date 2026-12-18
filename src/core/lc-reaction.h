/*
 * lc-reaction.h - Emoji reactions: the inbound event and the turn hint
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * A reaction is an emoji one participant puts on another's message.  A
 * channel that has them (%LC_CHANNEL_CAPABILITY_REACTIONS) reports one
 * with the "reaction-received" signal, as an #LcInboundReaction, and is
 * asked to make one with lc_channel_react().
 */

#pragma once

#if !defined(LC_INSIDE) && !defined(LC_COMPILATION)
#error "Only <libreclaw.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

/**
 * LC_REACTION_TURN_SUFFIX:
 *
 * The per-turn instruction (an #AiCliClient:turn-suffix) used for a
 * turn whose reply may be a reaction: a person's message on a channel
 * that shows reactions.  It keeps the default's demand for a real
 * answer after work, and says that an emoji-only reply becomes a
 * reaction on the message being answered.  Every other turn keeps
 * ai-glib's default.
 *
 * Since: 0.32.0
 */
#define LC_REACTION_TURN_SUFFIX \
    "\n\nIMPORTANT: Always end your turn with a reply; never end it on " \
    "tool calls alone, and when you did work, summarise it in plain " \
    "text. This chat shows reactions: a reply of only one to three " \
    "emoji and nothing else (for example \360\237\221\215) is posted as a " \
    "reaction on the message you are answering. Use that only when a " \
    "reaction says everything needed, such as an acknowledgement or " \
    "thanks."

#define LC_TYPE_INBOUND_REACTION (lc_inbound_reaction_get_type())

GType lc_inbound_reaction_get_type(void) G_GNUC_CONST;

LcInboundReaction *
lc_inbound_reaction_new(
    const gchar *channel_id,
    const gchar *sender_id,
    const gchar *room_id,
    const gchar *message_id,
    const gchar *key,
    gboolean     added
);

LcInboundReaction * lc_inbound_reaction_copy(const LcInboundReaction *reaction);
void                lc_inbound_reaction_free(LcInboundReaction *reaction);

const gchar * lc_inbound_reaction_get_channel_id(const LcInboundReaction *reaction);
const gchar * lc_inbound_reaction_get_sender_id(const LcInboundReaction *reaction);
const gchar * lc_inbound_reaction_get_sender_name(const LcInboundReaction *reaction);
const gchar * lc_inbound_reaction_get_room_id(const LcInboundReaction *reaction);
const gchar * lc_inbound_reaction_get_message_id(const LcInboundReaction *reaction);
const gchar * lc_inbound_reaction_get_key(const LcInboundReaction *reaction);
gboolean      lc_inbound_reaction_get_added(const LcInboundReaction *reaction);
gint64        lc_inbound_reaction_get_timestamp(const LcInboundReaction *reaction);

void lc_inbound_reaction_set_sender_name(LcInboundReaction *reaction,
                                         const gchar       *sender_name);
void lc_inbound_reaction_set_timestamp(LcInboundReaction *reaction,
                                       gint64             timestamp);

void          lc_inbound_reaction_set_target(LcInboundReaction *reaction,
                                             gboolean           own,
                                             const gchar       *excerpt);
gboolean      lc_inbound_reaction_get_target_is_own(const LcInboundReaction *reaction);
const gchar * lc_inbound_reaction_get_target_excerpt(const LcInboundReaction *reaction);

/**
 * lc_inbound_reaction_set_sender_trusted:
 * @reaction: an #LcInboundReaction
 * @trusted: whether the channel vouches for the sender id
 *
 * The reaction's counterpart of lc_inbound_message_set_sender_trusted():
 * trusted by default; the matrix-glib channel clears it for a reaction
 * in an encrypted room that did not come from a verified device, and
 * for a removal there (who took it back cannot be told).  A wake made
 * from an untrusted reaction is an untrusted message.
 *
 * Since: 0.41.0
 */
void          lc_inbound_reaction_set_sender_trusted(LcInboundReaction *reaction,
                                                     gboolean           trusted);

/**
 * lc_inbound_reaction_get_sender_trusted:
 * @reaction: an #LcInboundReaction
 *
 * Returns: whether the sender id may be believed for authority
 *
 * Since: 0.41.0
 */
gboolean      lc_inbound_reaction_get_sender_trusted(const LcInboundReaction *reaction);

gchar *
lc_reaction_wake_body(const LcInboundReaction *reaction);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(LcInboundReaction, lc_inbound_reaction_free)

G_END_DECLS
