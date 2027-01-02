/*
 * lc-message.c - Inbound and outbound message boxed types
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"
#include "lc-message-private.h"
#include <string.h>

/* ========================================================================= */
/* LcInboundMessage                                                          */
/* ========================================================================= */

struct _LcInboundMessage
{
    gchar     *channel_id;
    gchar     *sender_id;
    gchar     *sender_name;
    gchar     *room_id;
    gchar     *thread_id;
    gchar     *body;
    gchar     *session_peer;
    gchar     *session_key; /* the daemon's explicit key (Since 0.30.18) */
    gchar     *model;
    gboolean   overrides_refused;
    gboolean   sender_untrusted; /* see set_sender_trusted (Since 0.41.0) */
    /* The channel's reply-quote prefix, by length (VENTURE #707):
     * reply_context_set says the channel stated it, 0 meaning none. */
    gboolean   reply_context_set;
    gsize      reply_context_len;
    gchar     *message_id;  /* the sender's own id for it (Since 0.30.0) */
    gboolean   steer;       /* fold into a running turn if one can take it */
    gboolean   reactions;   /* the reply may be a reaction (Since 0.32.0) */
    gboolean   relayed;     /* put here by the daemon (Since 0.51.0) */
    gboolean   deltas;      /* send the reply as it is written (0.49.0) */
    gint       reply_parts; /* LcReplyParts for this turn (0.53.0) */
    gboolean   keep_process; /* another turn follows soon (0.49.0) */
    gchar     *effort;      /* for this turn only (0.49.0) */
    gchar     *task_id;
    gchar     *task_cgroup;
    gchar     *session_dir; /* the room's own directory (Since 0.34.0) */
    gchar     *session_room; /* the room the session is keyed by (Since 0.43.0) */
    gchar     *thread_root;  /* the Matrix thread's root event (Since 0.44.0) */
    gchar     *tracked_id;   /* in-flight tracker id, when one (Since 0.52.0) */
    gboolean   restored;     /* rebuilt from the tracker (Since 0.53.0) */
    gint64     timestamp;
    GPtrArray *attachments;
    LcMessageHold *hold;     /* see lc-message-private.h, or NULL */
    gint       ref_count;
};

G_DEFINE_BOXED_TYPE(LcInboundMessage, lc_inbound_message,
                    lc_inbound_message_copy, lc_inbound_message_free)

LcInboundMessage *
lc_inbound_message_new(
    const gchar *channel_id,
    const gchar *sender_id,
    const gchar *sender_name,
    const gchar *room_id,
    const gchar *thread_id,
    const gchar *body,
    gint64       timestamp
){
    LcInboundMessage *msg;

    g_return_val_if_fail(channel_id != NULL, NULL);
    g_return_val_if_fail(sender_id != NULL, NULL);
    g_return_val_if_fail(body != NULL, NULL);

    msg = g_new0(LcInboundMessage, 1);
    msg->channel_id  = g_strdup(channel_id);
    msg->sender_id   = g_strdup(sender_id);
    msg->sender_name = g_strdup(sender_name);
    msg->room_id     = g_strdup(room_id);
    msg->thread_id   = g_strdup(thread_id);
    msg->body        = g_strdup(body);
    msg->timestamp   = timestamp ? timestamp : g_get_real_time() / G_USEC_PER_SEC;
    msg->attachments = g_ptr_array_new_with_free_func(
                           (GDestroyNotify)lc_attachment_free);
    msg->ref_count   = 1;

    return msg;
}

LcInboundMessage *
lc_inbound_message_copy(const LcInboundMessage *msg)
{
    LcInboundMessage *copy;
    guint i;

    g_return_val_if_fail(msg != NULL, NULL);

    copy = lc_inbound_message_new(
        msg->channel_id, msg->sender_id, msg->sender_name,
        msg->room_id, msg->thread_id, msg->body, msg->timestamp
    );

    for (i = 0; i < msg->attachments->len; i++) {
        g_ptr_array_add(copy->attachments,
                        lc_attachment_copy(g_ptr_array_index(msg->attachments, i)));
    }

    copy->session_peer = g_strdup(msg->session_peer);
    copy->session_key = g_strdup(msg->session_key);
    copy->model = g_strdup(msg->model);
    copy->overrides_refused = msg->overrides_refused;
    copy->sender_untrusted = msg->sender_untrusted;
    copy->reply_context_set = msg->reply_context_set;
    copy->reply_context_len = msg->reply_context_len;
    copy->message_id = g_strdup(msg->message_id);
    copy->steer = msg->steer;
    copy->reactions = msg->reactions;
    copy->relayed = msg->relayed;
    copy->deltas = msg->deltas;
    copy->reply_parts = msg->reply_parts;
    copy->keep_process = msg->keep_process;
    copy->effort = g_strdup(msg->effort);
    copy->task_id = g_strdup(msg->task_id);
    copy->task_cgroup = g_strdup(msg->task_cgroup);
    copy->session_dir = g_strdup(msg->session_dir);
    copy->session_room = g_strdup(msg->session_room);
    copy->thread_root = g_strdup(msg->thread_root);
    copy->tracked_id = g_strdup(msg->tracked_id);
    copy->restored = msg->restored;
    lc_inbound_message_set_hold(copy, msg->hold);

    return copy;
}

void
lc_inbound_message_free(LcInboundMessage *msg)
{
    if (msg == NULL)
        return;

    g_free(msg->channel_id);
    g_free(msg->sender_id);
    g_free(msg->sender_name);
    g_free(msg->room_id);
    g_free(msg->thread_id);
    g_free(msg->body);
    g_free(msg->session_peer);
    g_free(msg->session_key);
    g_free(msg->model);
        g_free(msg->effort);
    g_free(msg->message_id);
    g_free(msg->task_id);
    g_free(msg->task_cgroup);
    g_free(msg->session_dir);
    g_free(msg->session_room);
    g_free(msg->thread_root);
    g_free(msg->tracked_id);
    g_ptr_array_unref(msg->attachments);
    g_clear_pointer(&msg->hold, lc_message_hold_unref);
    g_free(msg);
}

void
lc_inbound_message_set_tracked_id(LcInboundMessage *msg, const gchar *id)
{
    g_return_if_fail(msg != NULL);

    g_free(msg->tracked_id);
    msg->tracked_id = g_strdup(id);
}

const gchar *
lc_inbound_message_get_tracked_id(const LcInboundMessage *msg)
{
    if (msg == NULL)
        return NULL;

    return msg->tracked_id;
}

struct _LcMessageHold
{
    gchar          *id;
    GMainContext   *context;
    GDestroyNotify  released;
    gpointer        data;
    gint            ref_count;  /* atomic */
};

LcMessageHold *
lc_message_hold_new(
    const gchar    *id,
    GDestroyNotify  released,
    gpointer        data
){
    LcMessageHold *hold;

    g_return_val_if_fail(id != NULL, NULL);
    g_return_val_if_fail(released != NULL, NULL);

    hold = g_new0(LcMessageHold, 1);
    hold->id        = g_strdup(id);
    hold->context   = g_main_context_ref_thread_default();
    hold->released  = released;
    hold->data      = data;
    hold->ref_count = 1;

    return hold;
}

LcMessageHold *
lc_message_hold_ref(LcMessageHold *hold)
{
    g_return_val_if_fail(hold != NULL, NULL);

    g_atomic_int_inc(&hold->ref_count);
    return hold;
}

/* A source's callback; what it is for is done by its destroy notify, so
 * that it is done too when the context goes before the source runs. */
static gboolean
message_hold_idle(gpointer user_data)
{
    (void)user_data;
    return G_SOURCE_REMOVE;
}

void
lc_message_hold_unref(LcMessageHold *hold)
{
    g_return_if_fail(hold != NULL);

    if (!g_atomic_int_dec_and_test(&hold->ref_count))
        return;

    /*
     * On the loop it was made on, and not merely with its context
     * acquired: g_main_context_invoke() would run it right here on a
     * worker that found the context free for a moment.
     */
    if (g_main_context_is_owner(hold->context)) {
        hold->released(hold->data);
    } else {
        g_autoptr(GSource) source = g_idle_source_new();

        g_source_set_priority(source, G_PRIORITY_DEFAULT);
        g_source_set_callback(source, message_hold_idle, hold->data,
                              hold->released);
        g_source_attach(source, hold->context);
    }

    g_main_context_unref(hold->context);
    g_free(hold->id);
    g_free(hold);
}

const gchar *
lc_message_hold_get_id(const LcMessageHold *hold)
{
    g_return_val_if_fail(hold != NULL, NULL);
    return hold->id;
}

void
lc_inbound_message_set_hold(
    LcInboundMessage *msg,
    LcMessageHold    *hold
){
    g_return_if_fail(msg != NULL);

    if (hold != NULL)
        lc_message_hold_ref(hold);
    g_clear_pointer(&msg->hold, lc_message_hold_unref);
    msg->hold = hold;
}

LcMessageHold *
lc_inbound_message_get_hold(const LcInboundMessage *msg)
{
    g_return_val_if_fail(msg != NULL, NULL);
    return msg->hold;
}

const gchar *
lc_inbound_message_get_channel_id(const LcInboundMessage *msg)
{
    g_return_val_if_fail(msg != NULL, NULL);
    return msg->channel_id;
}

const gchar *
lc_inbound_message_get_sender_id(const LcInboundMessage *msg)
{
    g_return_val_if_fail(msg != NULL, NULL);
    return msg->sender_id;
}

const gchar *
lc_inbound_message_get_sender_name(const LcInboundMessage *msg)
{
    g_return_val_if_fail(msg != NULL, NULL);
    return msg->sender_name;
}

const gchar *
lc_inbound_message_get_room_id(const LcInboundMessage *msg)
{
    g_return_val_if_fail(msg != NULL, NULL);
    return msg->room_id;
}

const gchar *
lc_inbound_message_get_thread_id(const LcInboundMessage *msg)
{
    g_return_val_if_fail(msg != NULL, NULL);
    return msg->thread_id;
}

const gchar *
lc_inbound_message_get_body(const LcInboundMessage *msg)
{
    g_return_val_if_fail(msg != NULL, NULL);
    return msg->body;
}

gint64
lc_inbound_message_get_timestamp(const LcInboundMessage *msg)
{
    g_return_val_if_fail(msg != NULL, 0);
    return msg->timestamp;
}

void
lc_inbound_message_add_attachment(LcInboundMessage   *msg,
                                  const LcAttachment *attachment)
{
    g_return_if_fail(msg != NULL);
    g_return_if_fail(attachment != NULL);

    g_ptr_array_add(msg->attachments, lc_attachment_copy(attachment));
}

GPtrArray *
lc_inbound_message_get_attachments(const LcInboundMessage *msg)
{
    g_return_val_if_fail(msg != NULL, NULL);
    return msg->attachments;
}

LcInboundMessage *
lc_inbound_message_with_body(const LcInboundMessage *msg,
                             const gchar            *body)
{
    LcInboundMessage *derived;

    g_return_val_if_fail(msg != NULL, NULL);
    g_return_val_if_fail(body != NULL, NULL);

    derived = lc_inbound_message_copy(msg);

    g_free(derived->body);
    derived->body = g_strdup(body);

    /*
     * Where the sender's own text starts must survive a rewrite (#711):
     * a rewrite never turns quote bytes into the sender's bytes.  The
     * body is never searched for where a quote might end (#707); only
     * these anchored cases are recognised:
     *
     * 1. The new body is something prepended to the whole old body (a
     *    pre_receive or post_receive hook, a skill, the guardian's
     *    context): the head grows by what was prepended, which is not
     *    the sender's text either.  Checked first, so a prefix that
     *    happens to start like the old head is never read as case 2.
     * 2. The new body starts with the very same head bytes: the head
     *    keeps its length (a hook that appended, the $OVERRIDE strip
     *    that rebuilds head + the sender's text).
     * 3. Anything else, with a quote in the old head: where the sender's
     *    text is cannot be told, so none of the new body counts as the
     *    sender's (the head is the whole body).  Without a quote (length
     *    0) the new body is the sender's, as before.
     *
     * A message whose channel stated nothing (-1) is left unstated.
     */
    if (derived->reply_context_set) {
        gsize new_len = strlen(body);
        gsize old_len = strlen(msg->body);
        gsize head = derived->reply_context_len;

        if (new_len >= old_len &&
            memcmp(body + (new_len - old_len), msg->body, old_len) == 0) {
            /* 1: prepended */
            derived->reply_context_len = (new_len - old_len) + head;
        } else if (head <= new_len && memcmp(body, msg->body, head) == 0) {
            /* 2: unchanged head */
        } else if (head > 0) {
            derived->reply_context_len = new_len;
        } else {
            derived->reply_context_len = 0;
        }
    }

    return derived;
}

void
lc_inbound_message_set_reply_context_length(LcInboundMessage *msg,
                                            gsize             length)
{
    g_return_if_fail(msg != NULL);
    g_return_if_fail(length <= strlen(msg->body));

    msg->reply_context_set = TRUE;
    msg->reply_context_len = length;
}

gssize
lc_inbound_message_get_reply_context_length(const LcInboundMessage *msg)
{
    g_return_val_if_fail(msg != NULL, -1);

    if (!msg->reply_context_set)
        return -1;
    return (gssize)msg->reply_context_len;
}

/*
 * reply_quote_append:
 *
 * Appends @text with what could end or break out of a quote replaced:
 * '[' and ']' become '(' and ')', and every line break (CR, LF, and the
 * Unicode line and paragraph separators) a space.  A quote is one line
 * of words, never structure.
 */
static void
reply_quote_append(
    GString     *out,
    const gchar *text
){
    const gchar *p;

    for (p = text; *p != '\0'; p = g_utf8_next_char(p)) {
        gunichar c = g_utf8_get_char(p);

        if (c == '[')
            g_string_append_c(out, '(');
        else if (c == ']')
            g_string_append_c(out, ')');
        else if (c == '\n' || c == '\r' || c == 0x2028 || c == 0x2029 ||
                 c == 0x85)
            g_string_append_c(out, ' ');
        else
            g_string_append_unichar(out, c);
    }
}

gchar *
lc_reply_context_format(
    const gchar *name,
    const gchar *body,
    gboolean     truncated
){
    GString *out;

    g_return_val_if_fail(body != NULL, NULL);

    /* Valid UTF-8 only: what is not is cut at its first bad byte. */
    out = g_string_new("[reply to ");
    {
        g_autofree gchar *n = g_utf8_make_valid(name != NULL ? name
                                                             : "unknown", -1);
        g_autofree gchar *b = g_utf8_make_valid(body, -1);

        reply_quote_append(out, n);
        g_string_append(out, ": ");
        reply_quote_append(out, b);
    }
    if (truncated)
        g_string_append(out, "...");
    g_string_append(out, "]\n\n");
    return g_string_free(out, FALSE);
}

void
lc_inbound_message_set_session_peer(LcInboundMessage *msg,
                                    const gchar      *session_peer)
{
    g_return_if_fail(msg != NULL);

    g_free(msg->session_peer);
    msg->session_peer = g_strdup(session_peer);
}

const gchar *
lc_inbound_message_get_session_peer(const LcInboundMessage *msg)
{
    g_return_val_if_fail(msg != NULL, NULL);
    return msg->session_peer;
}

/*
 * lc_inbound_message_set_session_room:
 * @msg: an #LcInboundMessage
 * @session_room: (nullable): the room id the session is keyed by
 *
 * See the header.  Stored as given; an empty string is %NULL.
 */
void
lc_inbound_message_set_session_room(LcInboundMessage *msg,
                                    const gchar      *session_room)
{
    g_return_if_fail(msg != NULL);

    g_free(msg->session_room);
    msg->session_room = (session_room != NULL && session_room[0] != '\0')
        ? g_strdup(session_room) : NULL;
}

const gchar *
lc_inbound_message_get_session_room(const LcInboundMessage *msg)
{
    g_return_val_if_fail(msg != NULL, NULL);
    return msg->session_room;
}

/*
 * lc_inbound_message_set_thread_root:
 * @msg: an #LcInboundMessage
 * @thread_root: (nullable): the thread's root event id
 *
 * See the header.  Stored as given; an empty string is %NULL.
 */
void
lc_inbound_message_set_thread_root(LcInboundMessage *msg,
                                   const gchar      *thread_root)
{
    g_return_if_fail(msg != NULL);

    g_free(msg->thread_root);
    msg->thread_root = (thread_root != NULL && thread_root[0] != '\0')
        ? g_strdup(thread_root) : NULL;
}

const gchar *
lc_inbound_message_get_thread_root(const LcInboundMessage *msg)
{
    g_return_val_if_fail(msg != NULL, NULL);
    return msg->thread_root;
}

/*
 * lc_inbound_message_set_session_key:
 * @msg: an #LcInboundMessage
 * @session_key: (nullable): the session the message belongs to, or %NULL
 *   to let the router derive one
 *
 * See the header.  Stored as given; lc_router_resolve_session_key() is
 * what checks it, so a bad key is reported once, where it would be used.
 *
 * Since: 0.30.18
 */
void
lc_inbound_message_set_session_key(LcInboundMessage *msg,
                                   const gchar      *session_key)
{
    g_return_if_fail(msg != NULL);

    g_free(msg->session_key);
    msg->session_key = g_strdup(session_key);
}

/*
 * lc_inbound_message_get_session_key:
 * @msg: an #LcInboundMessage
 *
 * Returns: (transfer none) (nullable): the explicit session key, or %NULL
 *
 * Since: 0.30.18
 */
const gchar *
lc_inbound_message_get_session_key(const LcInboundMessage *msg)
{
    g_return_val_if_fail(msg != NULL, NULL);
    return msg->session_key;
}

void
lc_inbound_message_set_model(LcInboundMessage *msg,
                             const gchar      *model)
{
    g_return_if_fail(msg != NULL);

    g_free(msg->model);
    msg->model = (model != NULL && *model != '\0') ? g_strdup(model) : NULL;
}

const gchar *
lc_inbound_message_get_model(const LcInboundMessage *msg)
{
    g_return_val_if_fail(msg != NULL, NULL);
    return msg->model;
}

void
lc_inbound_message_set_overrides_allowed(LcInboundMessage *msg,
                                         gboolean          allowed)
{
    g_return_if_fail(msg != NULL);

    msg->overrides_refused = !allowed;
}

gboolean
lc_inbound_message_get_overrides_allowed(const LcInboundMessage *msg)
{
    g_return_val_if_fail(msg != NULL, FALSE);
    return !msg->overrides_refused;
}

/*
 * lc_inbound_message_set_sender_trusted:
 *
 * See the header.  Stored inverted, so a message made by
 * lc_inbound_message_new() (zeroed) is trusted, as every channel was
 * before 0.41.0.
 */
void
lc_inbound_message_set_sender_trusted(LcInboundMessage *msg,
                                      gboolean          trusted)
{
    g_return_if_fail(msg != NULL);

    msg->sender_untrusted = !trusted;
}

gboolean
lc_inbound_message_get_sender_trusted(const LcInboundMessage *msg)
{
    g_return_val_if_fail(msg != NULL, FALSE);
    return !msg->sender_untrusted;
}

void
lc_inbound_message_set_message_id(LcInboundMessage *msg,
                                  const gchar      *message_id)
{
    g_return_if_fail(msg != NULL);

    g_free(msg->message_id);
    msg->message_id = (message_id != NULL && *message_id != '\0')
        ? g_strdup(message_id) : NULL;
}

const gchar *
lc_inbound_message_get_message_id(const LcInboundMessage *msg)
{
    g_return_val_if_fail(msg != NULL, NULL);
    return msg->message_id;
}

void
lc_inbound_message_set_steer(LcInboundMessage *msg,
                             gboolean          steer)
{
    g_return_if_fail(msg != NULL);

    msg->steer = steer;
}

gboolean
lc_inbound_message_get_steer(const LcInboundMessage *msg)
{
    g_return_val_if_fail(msg != NULL, FALSE);
    return msg->steer;
}

void
lc_inbound_message_set_reactions(LcInboundMessage *msg,
                                 gboolean          reactions)
{
    g_return_if_fail(msg != NULL);
    msg->reactions = reactions;
}

gboolean
lc_inbound_message_get_reactions(const LcInboundMessage *msg)
{
    g_return_val_if_fail(msg != NULL, FALSE);
    return msg->reactions;
}

void
lc_inbound_message_set_relayed(LcInboundMessage *msg,
                               gboolean          relayed)
{
    g_return_if_fail(msg != NULL);
    msg->relayed = relayed;
}

gboolean
lc_inbound_message_get_relayed(const LcInboundMessage *msg)
{
    g_return_val_if_fail(msg != NULL, FALSE);
    return msg->relayed;
}

void
lc_inbound_message_set_deltas(LcInboundMessage *msg, gboolean deltas)
{
    g_return_if_fail(msg != NULL);
    msg->deltas = !!deltas;
}

gboolean
lc_inbound_message_get_deltas(const LcInboundMessage *msg)
{
    g_return_val_if_fail(msg != NULL, FALSE);
    return msg->deltas;
}

void
lc_inbound_message_set_reply_parts(LcInboundMessage *msg, LcReplyParts parts)
{
    g_return_if_fail(msg != NULL);
    msg->reply_parts = (gint)parts;
}

LcReplyParts
lc_inbound_message_get_reply_parts(const LcInboundMessage *msg)
{
    g_return_val_if_fail(msg != NULL, LC_REPLY_PARTS_END);
    return (LcReplyParts)msg->reply_parts;
}

void
lc_inbound_message_set_keep_process(LcInboundMessage *msg, gboolean keep)
{
    g_return_if_fail(msg != NULL);
    msg->keep_process = !!keep;
}

gboolean
lc_inbound_message_get_keep_process(const LcInboundMessage *msg)
{
    g_return_val_if_fail(msg != NULL, FALSE);
    return msg->keep_process;
}

void
lc_inbound_message_set_effort(LcInboundMessage *msg, const gchar *effort)
{
    g_return_if_fail(msg != NULL);
    g_free(msg->effort);
    msg->effort = (effort != NULL && *effort != '\0') ? g_strdup(effort)
                                                     : NULL;
}

const gchar *
lc_inbound_message_get_effort(const LcInboundMessage *msg)
{
    g_return_val_if_fail(msg != NULL, NULL);
    return msg->effort;
}

void
lc_inbound_message_set_task(LcInboundMessage *msg,
                            const gchar      *task_id,
                            const gchar      *cgroup_dir)
{
    g_return_if_fail(msg != NULL);

    g_clear_pointer(&msg->task_id, g_free);
    g_clear_pointer(&msg->task_cgroup, g_free);
    if (task_id == NULL || *task_id == '\0')
        return;

    msg->task_id = g_strdup(task_id);
    if (cgroup_dir != NULL && *cgroup_dir != '\0')
        msg->task_cgroup = g_strdup(cgroup_dir);
}

const gchar *
lc_inbound_message_get_task_id(const LcInboundMessage *msg)
{
    g_return_val_if_fail(msg != NULL, NULL);
    return msg->task_id;
}

const gchar *
lc_inbound_message_get_task_cgroup(const LcInboundMessage *msg)
{
    g_return_val_if_fail(msg != NULL, NULL);
    return msg->task_cgroup;
}

void
lc_inbound_message_set_session_dir(LcInboundMessage *msg,
                                   const gchar      *session_dir)
{
    g_return_if_fail(msg != NULL);

    g_clear_pointer(&msg->session_dir, g_free);
    if (session_dir != NULL && *session_dir != '\0')
        msg->session_dir = g_strdup(session_dir);
}

const gchar *
lc_inbound_message_get_session_dir(const LcInboundMessage *msg)
{
    g_return_val_if_fail(msg != NULL, NULL);
    return msg->session_dir;
}

void
lc_inbound_message_set_restored(LcInboundMessage *msg,
                               gboolean          restored)
{
    g_return_if_fail(msg != NULL);

    msg->restored = restored;
}

gboolean
lc_inbound_message_get_restored(const LcInboundMessage *msg)
{
    g_return_val_if_fail(msg != NULL, FALSE);

    return msg->restored;
}

/* ========================================================================= */
/* LcOutboundMessage                                                         */
/* ========================================================================= */

struct _LcOutboundMessage
{
    gchar     *channel_id;
    gchar     *target_room;
    gchar     *target_user;
    gchar     *body;
    gchar     *html_body;
    gchar     *thread_id;
    GPtrArray *mentions;
    GPtrArray *attachments;

    /*
     * The parts this reply is made of, when the model wrote more than
     * one thing in a turn.
     *
     * `body` stays the whole reply joined, so everything that reads it
     * -- the audit log, the API's HTTP response, the dashboard, the byte
     * counts -- is unchanged and a caller that knows nothing about this
     * still behaves exactly as before.  A channel, where a reply is a
     * *message*, sends one per part.
     *
     * NULL when there is only one part, which is the ordinary case.
     */
    GPtrArray *segments;   /* gchar*, plain bodies */
    GPtrArray *segments_html;

    /*
     * Set when the turn behind this reply failed -- the CLI ended it with
     * an error (an expired login, an API or rate-limit error, a crash),
     * or processing failed outright -- and the text is the account of
     * that failure rather than an answer.  NULL for an ordinary reply.
     */
    gchar     *failure;

    /*
     * Set on one part of a reply sent in parts: which part this is,
     * counting from 1, and how many there are.  Both 0 for a message
     * that is the whole reply.
     */
    guint      segment_index;
    guint      segment_count;

    /*
     * The segments are the parts of the last live run, in order, and
     * the body is those parts joined with one newline.  The lane drops
     * a prefix by count only when this is set.  A filter that builds a
     * new message leaves it unset and the reply goes out whole.
     */
    gboolean   run_parts;

    gint       ref_count;
};

G_DEFINE_BOXED_TYPE(LcOutboundMessage, lc_outbound_message,
                    lc_outbound_message_copy, lc_outbound_message_free)

LcOutboundMessage *
lc_outbound_message_new(
    const gchar *channel_id,
    const gchar *target_room,
    const gchar *target_user,
    const gchar *body,
    const gchar *html_body,
    const gchar *thread_id
){
    LcOutboundMessage *msg;

    g_return_val_if_fail(channel_id != NULL, NULL);
    g_return_val_if_fail(body != NULL, NULL);

    msg = g_new0(LcOutboundMessage, 1);
    msg->channel_id  = g_strdup(channel_id);
    msg->target_room = g_strdup(target_room);
    msg->target_user = g_strdup(target_user);
    msg->body        = g_strdup(body);
    msg->html_body   = g_strdup(html_body);
    msg->thread_id   = g_strdup(thread_id);
    msg->mentions    = g_ptr_array_new_with_free_func(g_free);
    msg->attachments = g_ptr_array_new_with_free_func(
                           (GDestroyNotify)lc_attachment_free);
    msg->ref_count   = 1;

    return msg;
}

LcOutboundMessage *
lc_outbound_message_copy(const LcOutboundMessage *msg)
{
    LcOutboundMessage *copy;
    guint i;

    g_return_val_if_fail(msg != NULL, NULL);

    copy = lc_outbound_message_new(
        msg->channel_id, msg->target_room, msg->target_user,
        msg->body, msg->html_body, msg->thread_id
    );

    /* Copy mentions */
    for (i = 0; i < msg->mentions->len; i++) {
        g_ptr_array_add(copy->mentions,
                        g_strdup(g_ptr_array_index(msg->mentions, i)));
    }

    /* Copy attachments */
    for (i = 0; i < msg->attachments->len; i++) {
        g_ptr_array_add(copy->attachments,
                        lc_attachment_copy(g_ptr_array_index(msg->attachments, i)));
    }

    /* And the parts, if this reply has any. */
    for (i = 0; msg->segments != NULL && i < msg->segments->len; i++) {
        lc_outbound_message_add_segment(
            copy,
            g_ptr_array_index(msg->segments, i),
            (msg->segments_html != NULL && i < msg->segments_html->len)
                ? g_ptr_array_index(msg->segments_html, i) : NULL);
    }

    copy->failure = g_strdup(msg->failure);
    copy->segment_index = msg->segment_index;
    copy->segment_count = msg->segment_count;
    copy->run_parts = msg->run_parts;

    return copy;
}

void
lc_outbound_message_set_body(
    LcOutboundMessage *msg,
    const gchar       *body,
    const gchar       *html_body
){
    g_return_if_fail(msg != NULL);
    g_return_if_fail(body != NULL);

    g_free(msg->body);
    g_free(msg->html_body);
    msg->body = g_strdup(body);
    msg->html_body = g_strdup(html_body);
}

void
lc_outbound_message_take_html(LcOutboundMessage *msg, gchar *html)
{
    g_return_if_fail(msg != NULL);

    g_free(msg->html_body);
    msg->html_body = html;
}

void
lc_outbound_message_clear_segments(LcOutboundMessage *msg)
{
    g_return_if_fail(msg != NULL);

    g_clear_pointer(&msg->segments, g_ptr_array_unref);
    g_clear_pointer(&msg->segments_html, g_ptr_array_unref);
    msg->segment_index = 0;
    msg->segment_count = 0;
    msg->run_parts = FALSE;
}

void
lc_outbound_message_set_run_parts(LcOutboundMessage *msg, gboolean run_parts)
{
    g_return_if_fail(msg != NULL);

    msg->run_parts = run_parts;
}

gboolean
lc_outbound_message_get_run_parts(const LcOutboundMessage *msg)
{
    g_return_val_if_fail(msg != NULL, FALSE);

    return msg->run_parts;
}

void
lc_outbound_message_set_segment_position(
    LcOutboundMessage *msg,
    guint              segment,
    guint              segments
){
    g_return_if_fail(msg != NULL);
    g_return_if_fail(segment <= segments);
    g_return_if_fail((segment == 0) == (segments == 0));

    msg->segment_index = segment;
    msg->segment_count = segments;
}

guint
lc_outbound_message_get_segment_index(const LcOutboundMessage *msg)
{
    g_return_val_if_fail(msg != NULL, 0);

    return msg->segment_index;
}

guint
lc_outbound_message_get_segment_count(const LcOutboundMessage *msg)
{
    g_return_val_if_fail(msg != NULL, 0);

    return msg->segment_count;
}

/*
 * lc_failure_reason_cut:
 *
 * See lc-message-private.h.  The first line only, then at most
 * LC_FAILURE_REASON_MAX_CHARS whole characters; invalid UTF-8 ends it.
 */
gchar *
lc_failure_reason_cut(const gchar *text)
{
    const gchar *end;
    const gchar *valid_end;
    const gchar *p;
    glong n;

    if (text == NULL)
        return NULL;

    /* The first line only. */
    end = strchr(text, '\n');
    if (end == NULL)
        end = text + strlen(text);

    /* Never past invalid UTF-8. */
    if (!g_utf8_validate(text, end - text, &valid_end))
        end = valid_end;

    /* At most LC_FAILURE_REASON_MAX_CHARS whole characters. */
    p = text;
    for (n = 0; n < LC_FAILURE_REASON_MAX_CHARS && p < end; n++)
        p = g_utf8_next_char(p);
    if (p < end)
        end = p;

    /* A CRLF line ending leaves its CR behind. */
    if (end > text && end[-1] == '\r')
        end--;

    return g_strndup(text, end - text);
}

/* ── What others have named, in a prompt (VENTURE #1163) ─────────── */

/* Whether @c breaks a line, or changes how others are shown. */
static gboolean
is_control(gunichar c)
{
    switch (g_unichar_type(c)) {
    case G_UNICODE_CONTROL:
    case G_UNICODE_LINE_SEPARATOR:
    case G_UNICODE_PARAGRAPH_SEPARATOR:
        return TRUE;
    case G_UNICODE_FORMAT:
        return c != 0x200c && c != 0x200d;
    default:
        return FALSE;
    }
}

gchar *
lc_clean_label(const gchar *text)
{
    g_autofree gchar *valid = NULL;
    GString *clean;
    const gchar *p;

    if (text == NULL)
        return NULL;

    valid = g_utf8_make_valid(text, -1);
    clean = g_string_sized_new(strlen(valid));
    for (p = valid; *p != '\0'; p = g_utf8_next_char(p)) {
        gunichar c = g_utf8_get_char(p);

        /* The last four are the same brackets in their wide form. */
        if (is_control(c) || c == '[' || c == ']' || c == '(' || c == ')' ||
            c == 0xff3b || c == 0xff3d || c == 0xff08 || c == 0xff09)
            g_string_append_c(clean, '_');
        else
            g_string_append_unichar(clean, c);
    }
    return g_string_free(clean, FALSE);
}

gboolean
lc_path_is_one_line(const gchar *path)
{
    const gchar *p;

    if (!g_utf8_validate(path, -1, NULL))
        return FALSE;
    for (p = path; *p != '\0'; p = g_utf8_next_char(p))
        if (is_control(g_utf8_get_char(p)))
            return FALSE;
    return TRUE;
}

gboolean
lc_attachment_is_told(const LcAttachment *attachment)
{
    const gchar *path = lc_attachment_get_file_path(attachment);

    return path != NULL && *path != '\0';
}

gchar *
lc_attachment_dup_label(const LcAttachment *attachment)
{
    const gchar *name = lc_attachment_get_filename(attachment);

    return name != NULL && *name != '\0' ? lc_clean_label(name)
                                         : g_strdup("(unknown)");
}

gchar *
lc_attachment_dup_type_label(const LcAttachment *attachment)
{
    const gchar *mime = lc_attachment_get_mime_type(attachment);

    return lc_clean_label(mime != NULL && *mime != '\0'
                              ? mime : "application/octet-stream");
}

void
lc_outbound_message_set_failure(LcOutboundMessage *msg,
                                const gchar       *failure)
{
    g_return_if_fail(msg != NULL);

    g_free(msg->failure);
    msg->failure = lc_failure_reason_cut(failure);
}

const gchar *
lc_outbound_message_get_failure(const LcOutboundMessage *msg)
{
    g_return_val_if_fail(msg != NULL, NULL);

    return msg->failure;
}

void
lc_outbound_message_free(LcOutboundMessage *msg)
{
    if (msg == NULL)
        return;

    g_free(msg->channel_id);
    g_free(msg->target_room);
    g_free(msg->target_user);
    g_free(msg->body);
    g_free(msg->html_body);
    g_free(msg->thread_id);
    g_ptr_array_unref(msg->mentions);
    g_ptr_array_unref(msg->attachments);
    g_clear_pointer(&msg->segments, g_ptr_array_unref);
    g_clear_pointer(&msg->segments_html, g_ptr_array_unref);
    g_free(msg->failure);
    g_free(msg);
}

void
lc_outbound_message_add_segment(
    LcOutboundMessage *msg,
    const gchar       *body,
    const gchar       *html_body
){
    g_return_if_fail(msg != NULL);
    g_return_if_fail(body != NULL);

    if (msg->segments == NULL) {
        msg->segments = g_ptr_array_new_with_free_func(g_free);
        msg->segments_html = g_ptr_array_new_with_free_func(g_free);
    }

    g_ptr_array_add(msg->segments, g_strdup(body));

    /*
     * The HTML array is kept the same length as the plain one, with
     * empty strings standing in for "no HTML", so the two can be indexed
     * together.  A NULL in a GPtrArray with a free func is legal and
     * would make the lengths agree while the indices did not.
     */
    g_ptr_array_add(msg->segments_html,
                    g_strdup(html_body != NULL ? html_body : ""));
}

GPtrArray *
lc_outbound_message_get_segments(const LcOutboundMessage *msg)
{
    g_return_val_if_fail(msg != NULL, NULL);

    return msg->segments;
}

const gchar *
lc_outbound_message_get_segment_html(
    const LcOutboundMessage *msg,
    guint                    index
){
    const gchar *html;

    g_return_val_if_fail(msg != NULL, NULL);

    if (msg->segments_html == NULL || index >= msg->segments_html->len)
        return NULL;

    html = g_ptr_array_index(msg->segments_html, index);

    return (html != NULL && *html != '\0') ? html : NULL;
}

const gchar *
lc_outbound_message_get_channel_id(const LcOutboundMessage *msg)
{
    g_return_val_if_fail(msg != NULL, NULL);
    return msg->channel_id;
}

const gchar *
lc_outbound_message_get_target_room(const LcOutboundMessage *msg)
{
    g_return_val_if_fail(msg != NULL, NULL);
    return msg->target_room;
}

const gchar *
lc_outbound_message_get_target_user(const LcOutboundMessage *msg)
{
    g_return_val_if_fail(msg != NULL, NULL);
    return msg->target_user;
}

const gchar *
lc_outbound_message_get_body(const LcOutboundMessage *msg)
{
    g_return_val_if_fail(msg != NULL, NULL);
    return msg->body;
}

const gchar *
lc_outbound_message_get_html_body(const LcOutboundMessage *msg)
{
    g_return_val_if_fail(msg != NULL, NULL);
    return msg->html_body;
}

const gchar *
lc_outbound_message_get_thread_id(const LcOutboundMessage *msg)
{
    g_return_val_if_fail(msg != NULL, NULL);
    return msg->thread_id;
}

void
lc_outbound_message_add_mention(LcOutboundMessage *msg, const gchar *user_id)
{
    g_return_if_fail(msg != NULL);
    g_return_if_fail(user_id != NULL);

    g_ptr_array_add(msg->mentions, g_strdup(user_id));
}

GPtrArray *
lc_outbound_message_get_mentions(const LcOutboundMessage *msg)
{
    g_return_val_if_fail(msg != NULL, NULL);
    return msg->mentions;
}

void
lc_outbound_message_add_attachment(LcOutboundMessage  *msg,
                                   const LcAttachment *attachment)
{
    g_return_if_fail(msg != NULL);
    g_return_if_fail(attachment != NULL);

    g_ptr_array_add(msg->attachments, lc_attachment_copy(attachment));
}

GPtrArray *
lc_outbound_message_get_attachments(const LcOutboundMessage *msg)
{
    g_return_val_if_fail(msg != NULL, NULL);
    return msg->attachments;
}

void
lc_outbound_message_mark_tts_failed(LcOutboundMessage *msg,
                                    const gchar       *reason)
{
    gchar *new_body;
    gchar *new_html;

    g_return_if_fail(msg != NULL);

    /* Plain-body notice — two newlines for a clean separator, italics
     * in markdown so chat clients render it dimmed. */
    if (reason != NULL && reason[0] != '\0') {
        new_body = g_strdup_printf("%s\n\n_⚠️ TTS generation failed: %s_",
                                   msg->body != NULL ? msg->body : "",
                                   reason);
    } else {
        new_body = g_strdup_printf("%s\n\n_⚠️ TTS generation failed_",
                                   msg->body != NULL ? msg->body : "");
    }
    g_free(msg->body);
    msg->body = new_body;

    /* Only annotate HTML if the channel set one — leaving NULL means
     * the channel will derive HTML from the plain body. */
    if (msg->html_body != NULL) {
        if (reason != NULL && reason[0] != '\0') {
            /* The reason is a provider/GError string that can contain
             * '<', '&', '>' (e.g. an error quoting a tag or URL params).
             * Escape it before splicing into HTML so it can't break the
             * markup or inject elements. */
            g_autofree gchar *escaped = g_markup_escape_text(reason, -1);
            new_html = g_strdup_printf(
                "%s<br/><br/><em>\xe2\x9a\xa0\xef\xb8\x8f "
                "TTS generation failed: %s</em>",
                msg->html_body, escaped);
        } else {
            new_html = g_strdup_printf(
                "%s<br/><br/><em>\xe2\x9a\xa0\xef\xb8\x8f "
                "TTS generation failed</em>",
                msg->html_body);
        }
        g_free(msg->html_body);
        msg->html_body = new_html;
    }
}
