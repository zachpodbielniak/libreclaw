/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-channel-reactions.c - The channel reaction API: lc_channel_react()
 * native and text-fallback paths, "reaction-received" and its
 * re-emission by LcChannelManager, LcInboundReaction, the message's
 * reactions flag, and the cmacs channel's reaction callbacks.
 */

#include "libreclaw.h"

#include <string.h>

#define THUMBS_UP "\360\237\221\215"

/* ------------------------------------------------------------------ */
/* A fake channel that records what it was asked to do                 */
/* ------------------------------------------------------------------ */

#define TEST_TYPE_FAKE_CHANNEL (test_fake_channel_get_type())
G_DECLARE_FINAL_TYPE(TestFakeChannel, test_fake_channel, TEST, FAKE_CHANNEL,
                     GObject)

struct _TestFakeChannel
{
    GObject    parent_instance;
    gboolean   reactions;     /* declare LC_CHANNEL_CAPABILITY_REACTIONS */
    GPtrArray *sent_bodies;   /* send_message_async bodies */
    GPtrArray *reactions_log; /* "room|message|key|+/-" per send_reaction */
};

static void test_fake_channel_iface_init(LcChannelInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(TestFakeChannel, test_fake_channel, G_TYPE_OBJECT,
    G_IMPLEMENT_INTERFACE(LC_TYPE_CHANNEL, test_fake_channel_iface_init))

static const gchar *
fake_get_id(LcChannel *channel)
{
    return "fake";
}

static const gchar *
fake_get_display_name(LcChannel *channel)
{
    return "Fake";
}

static gboolean
fake_is_connected(LcChannel *channel)
{
    return TRUE;
}

static void
fake_send_message_async(
    LcChannel          *channel,
    LcOutboundMessage  *msg,
    GCancellable       *cancellable,
    GAsyncReadyCallback cb,
    gpointer            data
){
    TestFakeChannel *self = TEST_FAKE_CHANNEL(channel);
    g_autoptr(GTask) task = g_task_new(self, cancellable, cb, data);

    g_ptr_array_add(self->sent_bodies,
                    g_strdup(lc_outbound_message_get_body(msg)));
    g_task_return_boolean(task, TRUE);
}

static gboolean
fake_send_message_finish(
    LcChannel    *channel,
    GAsyncResult *res,
    GError      **err
){
    return g_task_propagate_boolean(G_TASK(res), err);
}

static void
fake_send_reaction(
    LcChannel   *channel,
    const gchar *room_id,
    const gchar *message_id,
    const gchar *key,
    gboolean     add
){
    TestFakeChannel *self = TEST_FAKE_CHANNEL(channel);

    g_ptr_array_add(self->reactions_log,
                    g_strdup_printf("%s|%s|%s|%c", room_id ? room_id : "",
                                    message_id, key, add ? '+' : '-'));
}

static LcChannelCapability
fake_get_capabilities(LcChannel *channel)
{
    return TEST_FAKE_CHANNEL(channel)->reactions
        ? LC_CHANNEL_CAPABILITY_REACTIONS : LC_CHANNEL_CAPABILITY_NONE;
}

static void
test_fake_channel_iface_init(LcChannelInterface *iface)
{
    iface->get_id              = fake_get_id;
    iface->get_display_name    = fake_get_display_name;
    iface->is_connected        = fake_is_connected;
    iface->send_message_async  = fake_send_message_async;
    iface->send_message_finish = fake_send_message_finish;
    iface->send_reaction       = fake_send_reaction;
    iface->get_capabilities    = fake_get_capabilities;
}

static void
test_fake_channel_finalize(GObject *object)
{
    TestFakeChannel *self = TEST_FAKE_CHANNEL(object);

    g_ptr_array_unref(self->sent_bodies);
    g_ptr_array_unref(self->reactions_log);
    G_OBJECT_CLASS(test_fake_channel_parent_class)->finalize(object);
}

static void
test_fake_channel_class_init(TestFakeChannelClass *klass)
{
    G_OBJECT_CLASS(klass)->finalize = test_fake_channel_finalize;
}

static void
test_fake_channel_init(TestFakeChannel *self)
{
    self->sent_bodies = g_ptr_array_new_with_free_func(g_free);
    self->reactions_log = g_ptr_array_new_with_free_func(g_free);
}

/* ------------------------------------------------------------------ */
/* lc_channel_react                                                    */
/* ------------------------------------------------------------------ */

/* A channel with reactions gets a reaction, not a message. */
static void
test_react_native(void)
{
    g_autoptr(TestFakeChannel) ch = g_object_new(TEST_TYPE_FAKE_CHANNEL, NULL);

    ch->reactions = TRUE;
    g_assert_true(lc_channel_react(LC_CHANNEL(ch), "!room", "$evt",
                                   THUMBS_UP, TRUE));
    g_assert_true(lc_channel_react(LC_CHANNEL(ch), "!room", "$evt",
                                   THUMBS_UP, FALSE));

    g_assert_cmpuint(ch->reactions_log->len, ==, 2);
    g_assert_cmpstr(g_ptr_array_index(ch->reactions_log, 0), ==,
                    "!room|$evt|" THUMBS_UP "|+");
    g_assert_cmpstr(g_ptr_array_index(ch->reactions_log, 1), ==,
                    "!room|$evt|" THUMBS_UP "|-");
    g_assert_cmpuint(ch->sent_bodies->len, ==, 0);
}

/* Without the capability the emoji goes out as text, never dropped;
 * a removal has nothing to undo. */
static void
test_react_text_fallback(void)
{
    g_autoptr(TestFakeChannel) ch = g_object_new(TEST_TYPE_FAKE_CHANNEL, NULL);

    ch->reactions = FALSE;
    g_assert_false(lc_channel_react(LC_CHANNEL(ch), "room", "m1",
                                    THUMBS_UP, TRUE));
    g_assert_cmpuint(ch->sent_bodies->len, ==, 1);
    g_assert_cmpstr(g_ptr_array_index(ch->sent_bodies, 0), ==, THUMBS_UP);
    g_assert_cmpuint(ch->reactions_log->len, ==, 0);

    g_assert_false(lc_channel_react(LC_CHANNEL(ch), "room", "m1",
                                    THUMBS_UP, FALSE));
    g_assert_cmpuint(ch->sent_bodies->len, ==, 1);

    /* No message id: nothing to point at, so text even with the bit. */
    ch->reactions = TRUE;
    g_assert_false(lc_channel_react(LC_CHANNEL(ch), "room", NULL,
                                    THUMBS_UP, TRUE));
    g_assert_cmpuint(ch->sent_bodies->len, ==, 2);
}

/* ------------------------------------------------------------------ */
/* Signals                                                             */
/* ------------------------------------------------------------------ */

static void
on_channel_reaction(
    LcChannel         *channel,
    LcInboundReaction *reaction,
    gpointer           data
){
    /* A later emit replaces the copy; free the one already held. */
    g_clear_pointer((LcInboundReaction **)data, lc_inbound_reaction_free);
    *(LcInboundReaction **)data = lc_inbound_reaction_copy(reaction);
}

static void
on_manager_reaction(
    LcChannelManager  *manager,
    LcChannel         *channel,
    LcInboundReaction *reaction,
    gpointer           data
){
    /* A later emit replaces the copy; free the one already held. */
    g_clear_pointer((LcInboundReaction **)data, lc_inbound_reaction_free);
    *(LcInboundReaction **)data = lc_inbound_reaction_copy(reaction);
}

static void
test_reaction_signal_and_manager(void)
{
    g_autoptr(TestFakeChannel) ch = g_object_new(TEST_TYPE_FAKE_CHANNEL, NULL);
    g_autoptr(LcChannelManager) mgr = lc_channel_manager_new();
    g_autoptr(LcInboundReaction) r = NULL;
    g_autoptr(LcInboundReaction) from_channel = NULL;
    g_autoptr(LcInboundReaction) from_manager = NULL;

    g_assert_true(lc_channel_manager_register(mgr, LC_CHANNEL(ch)));
    g_signal_connect(ch, "reaction-received",
                     G_CALLBACK(on_channel_reaction), &from_channel);
    g_signal_connect(mgr, "reaction-received",
                     G_CALLBACK(on_manager_reaction), &from_manager);

    r = lc_inbound_reaction_new("fake", "@zach", "!room", "$evt",
                                THUMBS_UP, TRUE);
    lc_channel_emit_reaction(LC_CHANNEL(ch), r);

    g_assert_nonnull(from_channel);
    g_assert_nonnull(from_manager);
    g_assert_cmpstr(lc_inbound_reaction_get_key(from_manager), ==, THUMBS_UP);
    g_assert_cmpstr(lc_inbound_reaction_get_message_id(from_manager), ==, "$evt");

    /* Unregistered: the manager no longer hears it. */
    g_clear_pointer(&from_manager, lc_inbound_reaction_free);
    g_assert_true(lc_channel_manager_unregister(mgr, "fake"));
    lc_channel_emit_reaction(LC_CHANNEL(ch), r);
    g_assert_null(from_manager);
}

/* ------------------------------------------------------------------ */
/* The boxed type and the message flag                                 */
/* ------------------------------------------------------------------ */

static void
test_inbound_reaction_fields(void)
{
    g_autoptr(LcInboundReaction) r =
        lc_inbound_reaction_new("matrix", "@a:x", "!r:x", "$e", THUMBS_UP, FALSE);
    g_autoptr(LcInboundReaction) copy = NULL;

    lc_inbound_reaction_set_sender_name(r, "Alice");
    lc_inbound_reaction_set_timestamp(r, 1700000000);
    lc_inbound_reaction_set_target(r, TRUE, "deploy that");
    copy = lc_inbound_reaction_copy(r);

    g_assert_cmpstr(lc_inbound_reaction_get_channel_id(copy), ==, "matrix");
    g_assert_cmpstr(lc_inbound_reaction_get_sender_id(copy), ==, "@a:x");
    g_assert_cmpstr(lc_inbound_reaction_get_sender_name(copy), ==, "Alice");
    g_assert_cmpstr(lc_inbound_reaction_get_room_id(copy), ==, "!r:x");
    g_assert_cmpstr(lc_inbound_reaction_get_message_id(copy), ==, "$e");
    g_assert_cmpstr(lc_inbound_reaction_get_key(copy), ==, THUMBS_UP);
    g_assert_false(lc_inbound_reaction_get_added(copy));
    g_assert_cmpint(lc_inbound_reaction_get_timestamp(copy), ==, 1700000000);
    g_assert_true(lc_inbound_reaction_get_target_is_own(copy));
    g_assert_cmpstr(lc_inbound_reaction_get_target_excerpt(copy), ==,
                    "deploy that");
    g_assert_true(G_TYPE_IS_BOXED(LC_TYPE_INBOUND_REACTION));
}

static void
test_message_reactions_flag(void)
{
    LcInboundMessage *msg = lc_inbound_message_new("fake", "u", NULL, "r",
                                                   NULL, "hi", 0);
    LcInboundMessage *copy;
    LcInboundMessage *derived;

    g_assert_false(lc_inbound_message_get_reactions(msg));
    lc_inbound_message_set_reactions(msg, TRUE);
    copy = lc_inbound_message_copy(msg);
    derived = lc_inbound_message_with_body(msg, "other");
    g_assert_true(lc_inbound_message_get_reactions(copy));
    g_assert_true(lc_inbound_message_get_reactions(derived));

    lc_inbound_message_free(msg);
    lc_inbound_message_free(copy);
    lc_inbound_message_free(derived);
}

/* The reaction turn suffix stands apart and still demands a reply. */
static void
test_reaction_turn_suffix(void)
{
    g_assert_true(g_str_has_prefix(LC_REACTION_TURN_SUFFIX, "\n\nIMPORTANT:"));
    g_assert_nonnull(strstr(LC_REACTION_TURN_SUFFIX, "reaction"));
    g_assert_nonnull(strstr(LC_REACTION_TURN_SUFFIX, "never end it on"));
}

/* ------------------------------------------------------------------ */
/* cmacs channel                                                       */
/* ------------------------------------------------------------------ */

typedef struct {
    GPtrArray *texts;
    GPtrArray *reactions;
} CmacsLog;

static void
cmacs_response(
    LcCmacsChannel          *channel,
    const LcOutboundMessage *msg,
    gpointer                 data
){
    CmacsLog *log = data;

    g_ptr_array_add(log->texts, g_strdup(lc_outbound_message_get_body(msg)));
}

static void
cmacs_reaction(
    LcCmacsChannel *channel,
    const gchar    *room_id,
    const gchar    *message_id,
    const gchar    *key,
    gboolean        add,
    gpointer        data
){
    CmacsLog *log = data;

    g_ptr_array_add(log->reactions,
                    g_strdup_printf("%s|%s|%s|%c", room_id, message_id, key,
                                    add ? '+' : '-'));
}

static void
on_cmacs_message(
    LcChannel        *channel,
    LcInboundMessage *msg,
    gpointer          data
){
    *(gchar **)data = g_strdup(lc_inbound_message_get_message_id(msg));
}

static void
on_connected(GObject *src, GAsyncResult *res, gpointer data)
{
    g_assert_true(lc_channel_connect_finish(LC_CHANNEL(src), res, NULL));
    *(gboolean *)data = TRUE;
}

static void
test_cmacs_reactions(void)
{
    g_autoptr(LcCmacsChannel) ch = lc_cmacs_channel_new();
    CmacsLog log;
    gboolean connected = FALSE;
    g_autofree gchar *seen_id = NULL;
    g_autoptr(LcInboundReaction) got = NULL;

    log.texts = g_ptr_array_new_with_free_func(g_free);
    log.reactions = g_ptr_array_new_with_free_func(g_free);

    lc_channel_connect_async(LC_CHANNEL(ch), NULL, on_connected, &connected);
    while (!connected)
        g_main_context_iteration(NULL, TRUE);

    lc_cmacs_channel_set_response_callback(ch, cmacs_response, &log, NULL);

    /* No reaction callback: no capability, so a reaction is text. */
    g_assert_cmpuint(lc_channel_get_capabilities(LC_CHANNEL(ch)) &
                     LC_CHANNEL_CAPABILITY_REACTIONS, ==, 0);
    lc_channel_react(LC_CHANNEL(ch), "/work", "m1", THUMBS_UP, TRUE);
    while (g_main_context_iteration(NULL, FALSE))
        ;
    g_assert_cmpuint(log.texts->len, ==, 1);
    g_assert_cmpstr(g_ptr_array_index(log.texts, 0), ==, THUMBS_UP);

    /* With one: a real reaction. */
    lc_cmacs_channel_set_reaction_callback(ch, cmacs_reaction, &log, NULL);
    g_assert_cmpuint(lc_channel_get_capabilities(LC_CHANNEL(ch)) &
                     LC_CHANNEL_CAPABILITY_REACTIONS, !=, 0);
    g_assert_true(lc_channel_react(LC_CHANNEL(ch), "/work", "m1",
                                   THUMBS_UP, TRUE));
    g_assert_cmpuint(log.reactions->len, ==, 1);
    g_assert_cmpstr(g_ptr_array_index(log.reactions, 0), ==,
                    "/work|m1|" THUMBS_UP "|+");

    /* Inbound: a message with the host's id, and a reaction to it. */
    g_signal_connect(ch, "message-received", G_CALLBACK(on_cmacs_message),
                     &seen_id);
    g_signal_connect(ch, "reaction-received", G_CALLBACK(on_channel_reaction),
                     &got);
    lc_cmacs_channel_inject_message_with_id(ch, "/work", "zach", NULL, "hi",
                                            NULL, "m7");
    g_assert_cmpstr(seen_id, ==, "m7");
    lc_cmacs_channel_inject_reaction(ch, "/work", "zach", "Zach", "m7",
                                     THUMBS_UP, TRUE);
    g_assert_nonnull(got);
    g_assert_cmpstr(lc_inbound_reaction_get_channel_id(got), ==, "cmacs");
    g_assert_cmpstr(lc_inbound_reaction_get_message_id(got), ==, "m7");

    lc_cmacs_channel_set_reaction_callback(ch, NULL, NULL, NULL);
    lc_cmacs_channel_set_response_callback(ch, NULL, NULL, NULL);
    g_ptr_array_unref(log.texts);
    g_ptr_array_unref(log.reactions);
}

/* ------------------------------------------------------------------ */
/* The emoji-only rule and the wake                                    */
/* ------------------------------------------------------------------ */

static void
test_keys_for_reply(void)
{
    g_autoptr(TestFakeChannel) ch = g_object_new(TEST_TYPE_FAKE_CHANNEL, NULL);
    g_autoptr(LcClawtillaChannel) link = lc_clawtilla_channel_new("/tmp/x.sock", "a");
    LcInboundMessage *in = lc_inbound_message_new("fake", "zach", NULL, "r",
                                                  NULL, "deploy that", 0);
    LcOutboundMessage *emoji = lc_outbound_message_new("fake", "r", NULL,
        THUMBS_UP " \360\237\216\211", NULL, NULL);
    LcOutboundMessage *words = lc_outbound_message_new("fake", "r", NULL,
        THUMBS_UP " done", NULL, NULL);
    LcOutboundMessage *four = lc_outbound_message_new("fake", "r", NULL,
        THUMBS_UP THUMBS_UP "\360\237\216\211\360\237\230\202\342\235\244\357\270\217",
        NULL, NULL);
    gchar **keys;

    /* Unmarked message: always a message. */
    lc_inbound_message_set_message_id(in, "m1");
    g_assert_null(lc_reaction_keys_for_reply(LC_CHANNEL(ch), in, emoji));

    /* Marked: emoji-only becomes reactions. */
    lc_inbound_message_set_reactions(in, TRUE);
    keys = lc_reaction_keys_for_reply(LC_CHANNEL(ch), in, emoji);
    g_assert_nonnull(keys);
    g_assert_cmpuint(g_strv_length(keys), ==, 2);
    g_assert_cmpstr(keys[0], ==, THUMBS_UP);
    g_strfreev(keys);

    /* Words, or four emoji: a message. */
    g_assert_null(lc_reaction_keys_for_reply(LC_CHANNEL(ch), in, words));
    g_assert_null(lc_reaction_keys_for_reply(LC_CHANNEL(ch), in, four));

    /* The clawtilla link: the daemon decides, so never here. */
    g_assert_null(lc_reaction_keys_for_reply(LC_CHANNEL(link), in, emoji));

    /* No id to point at: a message. */
    lc_inbound_message_set_message_id(in, NULL);
    g_assert_null(lc_reaction_keys_for_reply(LC_CHANNEL(ch), in, emoji));

    /* An attachment makes it a message too. */
    lc_inbound_message_set_message_id(in, "m1");
    {
        LcAttachment *png = lc_attachment_new(LC_ATTACHMENT_KIND_IMAGE, "x.png",
                                              "image/png", NULL, "/tmp/x.png", 4);

        lc_outbound_message_add_attachment(emoji, png);
        lc_attachment_free(png);
    }
    g_assert_null(lc_reaction_keys_for_reply(LC_CHANNEL(ch), in, emoji));

    lc_inbound_message_free(in);
    lc_outbound_message_free(emoji);
    lc_outbound_message_free(words);
    lc_outbound_message_free(four);
}

static void
test_wake_body(void)
{
    g_autoptr(LcInboundReaction) r =
        lc_inbound_reaction_new("matrix", "@z:x", "!r", "$e", THUMBS_UP, TRUE);
    g_autofree gchar *bare = NULL;
    g_autofree gchar *full = NULL;

    bare = lc_reaction_wake_body(r);
    g_assert_cmpstr(bare, ==, "[@z:x reacted " THUMBS_UP " (thumbs up) to your message]");

    lc_inbound_reaction_set_sender_name(r, "Zach");
    lc_inbound_reaction_set_target(r, TRUE, "Deployed.");
    full = lc_reaction_wake_body(r);
    g_assert_cmpstr(full, ==, "[Zach reacted " THUMBS_UP " (thumbs up) to your "
                    "message: \342\200\234Deployed.\342\200\235]");
}

/*
 * The channels that cannot show a reaction say so, which is what sends
 * lc_channel_react() (and the emoji-only rule) to the text path for
 * them: the emoji is mailed or printed, never dropped.
 */
static void
test_text_only_channels(void)
{
    g_autoptr(LcLocalChannel) local = lc_local_channel_new();
    g_autoptr(LcWebhookChannel) hook = lc_webhook_channel_new(0);
    g_autoptr(LcEmailChannel) mail = lc_email_channel_new(
        "imap.example.com", 993, "smtp.example.com", 465, "bot@example.com");

    g_assert_cmpuint(lc_channel_get_capabilities(LC_CHANNEL(local)) &
                     LC_CHANNEL_CAPABILITY_REACTIONS, ==, 0);
    g_assert_cmpuint(lc_channel_get_capabilities(LC_CHANNEL(hook)) &
                     LC_CHANNEL_CAPABILITY_REACTIONS, ==, 0);
    g_assert_cmpuint(lc_channel_get_capabilities(LC_CHANNEL(mail)) &
                     LC_CHANNEL_CAPABILITY_REACTIONS, ==, 0);
}

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/channel-reactions/react/native", test_react_native);
    g_test_add_func("/channel-reactions/react/text-fallback",
                    test_react_text_fallback);
    g_test_add_func("/channel-reactions/signal-and-manager",
                    test_reaction_signal_and_manager);
    g_test_add_func("/channel-reactions/inbound-reaction",
                    test_inbound_reaction_fields);
    g_test_add_func("/channel-reactions/message-flag",
                    test_message_reactions_flag);
    g_test_add_func("/channel-reactions/turn-suffix",
                    test_reaction_turn_suffix);
    g_test_add_func("/channel-reactions/cmacs", test_cmacs_reactions);
    g_test_add_func("/channel-reactions/keys-for-reply", test_keys_for_reply);
    g_test_add_func("/channel-reactions/wake-body", test_wake_body);
    g_test_add_func("/channel-reactions/text-only-channels",
                    test_text_only_channels);

    return g_test_run();
}
