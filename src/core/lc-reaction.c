/*
 * lc-reaction.c - The inbound reaction boxed type
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"

struct _LcInboundReaction
{
    gchar    *channel_id;
    gchar    *sender_id;
    gchar    *sender_name;
    gchar    *room_id;
    gchar    *message_id;  /* the reacted-to message, in the channel's ids */
    gchar    *key;         /* the emoji */
    gboolean  added;       /* FALSE: the sender took it back */
    gint64    timestamp;
    gboolean  to_own;      /* the message is one this host sent */
    gchar    *excerpt;     /* the start of that message, when known */
    gboolean  untrusted;   /* the sender id is only claimed (Since 0.41.0) */
};

G_DEFINE_BOXED_TYPE(LcInboundReaction, lc_inbound_reaction,
                    lc_inbound_reaction_copy, lc_inbound_reaction_free)

/**
 * lc_inbound_reaction_new:
 * @channel_id: the channel it arrived on
 * @sender_id: who reacted, in the channel's ids
 * @room_id: (nullable): the room the message is in
 * @message_id: the message reacted to, as the channel identifies it
 *   (a Matrix event id; the id the clawtilla daemon gave the message)
 * @key: the reaction, normally one emoji
 * @added: %TRUE when the reaction was put on, %FALSE when it was removed
 *
 * Creates a reaction event.  The timestamp is now; a channel that knows
 * when it happened sets it with lc_inbound_reaction_set_timestamp().
 *
 * Returns: (transfer full): a new #LcInboundReaction
 *
 * Since: 0.32.0
 */
LcInboundReaction *
lc_inbound_reaction_new(
    const gchar *channel_id,
    const gchar *sender_id,
    const gchar *room_id,
    const gchar *message_id,
    const gchar *key,
    gboolean     added
){
    LcInboundReaction *r;

    g_return_val_if_fail(channel_id != NULL, NULL);
    g_return_val_if_fail(sender_id != NULL, NULL);
    g_return_val_if_fail(message_id != NULL, NULL);
    g_return_val_if_fail(key != NULL, NULL);

    r = g_new0(LcInboundReaction, 1);
    r->channel_id = g_strdup(channel_id);
    r->sender_id  = g_strdup(sender_id);
    r->room_id    = g_strdup(room_id);
    r->message_id = g_strdup(message_id);
    r->key        = g_strdup(key);
    r->added      = added;
    r->timestamp  = g_get_real_time() / G_USEC_PER_SEC;
    return r;
}

/**
 * lc_inbound_reaction_copy:
 * @reaction: an #LcInboundReaction
 *
 * Returns: (transfer full): a deep copy
 *
 * Since: 0.32.0
 */
LcInboundReaction *
lc_inbound_reaction_copy(const LcInboundReaction *reaction)
{
    LcInboundReaction *copy;

    g_return_val_if_fail(reaction != NULL, NULL);

    copy = lc_inbound_reaction_new(reaction->channel_id, reaction->sender_id,
                                   reaction->room_id, reaction->message_id,
                                   reaction->key, reaction->added);
    copy->sender_name = g_strdup(reaction->sender_name);
    copy->timestamp = reaction->timestamp;
    copy->to_own = reaction->to_own;
    copy->excerpt = g_strdup(reaction->excerpt);
    copy->untrusted = reaction->untrusted;
    return copy;
}

/*
 * lc_inbound_reaction_set_sender_trusted:
 *
 * See the header.  Stored inverted: a new reaction is trusted.
 */
void
lc_inbound_reaction_set_sender_trusted(LcInboundReaction *reaction,
                                       gboolean           trusted)
{
    g_return_if_fail(reaction != NULL);
    reaction->untrusted = !trusted;
}

gboolean
lc_inbound_reaction_get_sender_trusted(const LcInboundReaction *reaction)
{
    g_return_val_if_fail(reaction != NULL, FALSE);
    return !reaction->untrusted;
}

/**
 * lc_inbound_reaction_free:
 * @reaction: (nullable): an #LcInboundReaction
 *
 * Since: 0.32.0
 */
void
lc_inbound_reaction_free(LcInboundReaction *reaction)
{
    if (reaction == NULL)
        return;

    g_free(reaction->channel_id);
    g_free(reaction->sender_id);
    g_free(reaction->sender_name);
    g_free(reaction->room_id);
    g_free(reaction->message_id);
    g_free(reaction->key);
    g_free(reaction->excerpt);
    g_free(reaction);
}

/**
 * lc_inbound_reaction_get_channel_id:
 * @reaction: an #LcInboundReaction
 * Returns: (transfer none): the channel it arrived on
 * Since: 0.32.0
 */
const gchar *
lc_inbound_reaction_get_channel_id(const LcInboundReaction *reaction)
{
    g_return_val_if_fail(reaction != NULL, NULL);
    return reaction->channel_id;
}

/**
 * lc_inbound_reaction_get_sender_id:
 * @reaction: an #LcInboundReaction
 * Returns: (transfer none): who reacted
 * Since: 0.32.0
 */
const gchar *
lc_inbound_reaction_get_sender_id(const LcInboundReaction *reaction)
{
    g_return_val_if_fail(reaction != NULL, NULL);
    return reaction->sender_id;
}

/**
 * lc_inbound_reaction_get_sender_name:
 * @reaction: an #LcInboundReaction
 * Returns: (transfer none) (nullable): who reacted, as displayed
 * Since: 0.32.0
 */
const gchar *
lc_inbound_reaction_get_sender_name(const LcInboundReaction *reaction)
{
    g_return_val_if_fail(reaction != NULL, NULL);
    return reaction->sender_name;
}

/**
 * lc_inbound_reaction_get_room_id:
 * @reaction: an #LcInboundReaction
 * Returns: (transfer none) (nullable): the room
 * Since: 0.32.0
 */
const gchar *
lc_inbound_reaction_get_room_id(const LcInboundReaction *reaction)
{
    g_return_val_if_fail(reaction != NULL, NULL);
    return reaction->room_id;
}

/**
 * lc_inbound_reaction_get_message_id:
 * @reaction: an #LcInboundReaction
 * Returns: (transfer none): the message reacted to
 * Since: 0.32.0
 */
const gchar *
lc_inbound_reaction_get_message_id(const LcInboundReaction *reaction)
{
    g_return_val_if_fail(reaction != NULL, NULL);
    return reaction->message_id;
}

/**
 * lc_inbound_reaction_get_key:
 * @reaction: an #LcInboundReaction
 * Returns: (transfer none): the reaction, normally one emoji
 * Since: 0.32.0
 */
const gchar *
lc_inbound_reaction_get_key(const LcInboundReaction *reaction)
{
    g_return_val_if_fail(reaction != NULL, NULL);
    return reaction->key;
}

/**
 * lc_inbound_reaction_get_added:
 * @reaction: an #LcInboundReaction
 * Returns: %TRUE when put on, %FALSE when taken back
 * Since: 0.32.0
 */
gboolean
lc_inbound_reaction_get_added(const LcInboundReaction *reaction)
{
    g_return_val_if_fail(reaction != NULL, FALSE);
    return reaction->added;
}

/**
 * lc_inbound_reaction_get_timestamp:
 * @reaction: an #LcInboundReaction
 * Returns: when it happened, in unix seconds
 * Since: 0.32.0
 */
gint64
lc_inbound_reaction_get_timestamp(const LcInboundReaction *reaction)
{
    g_return_val_if_fail(reaction != NULL, 0);
    return reaction->timestamp;
}

/**
 * lc_inbound_reaction_set_sender_name:
 * @reaction: an #LcInboundReaction
 * @sender_name: (nullable): the sender's display name
 * Since: 0.32.0
 */
void
lc_inbound_reaction_set_sender_name(
    LcInboundReaction *reaction,
    const gchar       *sender_name
){
    g_return_if_fail(reaction != NULL);
    g_free(reaction->sender_name);
    reaction->sender_name = g_strdup(sender_name);
}

/**
 * lc_inbound_reaction_set_timestamp:
 * @reaction: an #LcInboundReaction
 * @timestamp: unix seconds; 0 leaves it as it was
 * Since: 0.32.0
 */
void
lc_inbound_reaction_set_timestamp(
    LcInboundReaction *reaction,
    gint64             timestamp
){
    g_return_if_fail(reaction != NULL);
    if (timestamp > 0)
        reaction->timestamp = timestamp;
}

/**
 * lc_inbound_reaction_set_target:
 * @reaction: an #LcInboundReaction
 * @own: whether the reacted-to message is one this host sent
 * @excerpt: (nullable): the start of that message, for a reader who
 *   needs to know what was reacted to
 *
 * Set by the channel when it knows whose message was reacted to.  A
 * reaction on the agent's own message is what may wake it (see
 * docs/channels.org, "Reactions").
 *
 * Since: 0.32.0
 */
void
lc_inbound_reaction_set_target(
    LcInboundReaction *reaction,
    gboolean           own,
    const gchar       *excerpt
){
    g_return_if_fail(reaction != NULL);
    reaction->to_own = own;
    g_free(reaction->excerpt);
    reaction->excerpt = g_strdup(excerpt);
}

/**
 * lc_inbound_reaction_get_target_is_own:
 * @reaction: an #LcInboundReaction
 * Returns: %TRUE when the reacted-to message is one this host sent
 * Since: 0.32.0
 */
gboolean
lc_inbound_reaction_get_target_is_own(const LcInboundReaction *reaction)
{
    g_return_val_if_fail(reaction != NULL, FALSE);
    return reaction->to_own;
}

/**
 * lc_inbound_reaction_get_target_excerpt:
 * @reaction: an #LcInboundReaction
 * Returns: (transfer none) (nullable): the start of the reacted-to
 *   message, when the channel knows it
 * Since: 0.32.0
 */
const gchar *
lc_inbound_reaction_get_target_excerpt(const LcInboundReaction *reaction)
{
    g_return_val_if_fail(reaction != NULL, NULL);
    return reaction->excerpt;
}

/**
 * lc_reaction_keys_for_reply:
 * @channel: (nullable): the channel the reply goes out on
 * @inbound: (nullable): the message being answered
 * @outbound: the reply
 *
 * The emoji-only rule.  The reply to @inbound is posted as reactions
 * instead of a message when all of these hold:
 *
 * - @inbound is marked (lc_inbound_message_get_reactions()): a person's
 *   message on a channel with reactions switched on, with a message id;
 * - @channel is not the clawtilla channel, whose daemon applies its own
 *   rule (it can tell a delegated task from a person);
 * - the reply carries no attachment;
 * - its whole body is one to %LC_EMOJI_REACTION_MAX emoji.
 *
 * Returns: (transfer full) (array zero-terminated=1) (nullable): the
 *   reaction keys to put on @inbound's message id, or %NULL when the
 *   reply is to be sent as a message
 *
 * Since: 0.32.0
 */
gchar **
lc_reaction_keys_for_reply(
    LcChannel               *channel,
    const LcInboundMessage  *inbound,
    const LcOutboundMessage *outbound
){
    GPtrArray *files;

    g_return_val_if_fail(outbound != NULL, NULL);

    if (inbound == NULL || channel == NULL ||
        LC_IS_CLAWTILLA_CHANNEL(channel) ||
        !lc_inbound_message_get_reactions(inbound) ||
        lc_inbound_message_get_message_id(inbound) == NULL)
        return NULL;

    files = lc_outbound_message_get_attachments((LcOutboundMessage *)outbound);
    if (files != NULL && files->len > 0)
        return NULL;

    return lc_emoji_split_reaction(
        lc_outbound_message_get_body((LcOutboundMessage *)outbound));
}

/**
 * lc_reaction_wake_body:
 * @reaction: a reaction put on the agent's own message
 *
 * The words a reaction wakes the agent with: who reacted, with what
 * (the emoji and its name), and to which of its messages, e.g.
 * "[Zach reacted 👍 (thumbs up) to your message: “Deployed.”]".
 *
 * Returns: (transfer full): the message body
 *
 * Since: 0.32.0
 */
gchar *
lc_reaction_wake_body(const LcInboundReaction *reaction)
{
    const gchar *who;
    const gchar *excerpt;
    g_autofree gchar *names = NULL;
    GString *out;

    g_return_val_if_fail(reaction != NULL, NULL);

    who = reaction->sender_name != NULL ? reaction->sender_name
                                        : reaction->sender_id;
    names = lc_emoji_describe(reaction->key);
    excerpt = reaction->excerpt;

    out = g_string_new("[");
    g_string_append_printf(out, "%s reacted %s", who, reaction->key);
    if (names != NULL)
        g_string_append_printf(out, " (%s)", names);
    g_string_append(out, " to your message");
    if (excerpt != NULL && *excerpt != '\0')
        g_string_append_printf(out, ": \342\200\234%s\342\200\235", excerpt);
    g_string_append_c(out, ']');
    return g_string_free(out, FALSE);
}
