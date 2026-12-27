/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-session-deltas.c - A turn as a voice call needs it (VENTURE #1047)
 *
 * The reply as it is written, the pictures of a message, and the CLI's
 * process kept for the next turn, against a stand-in for claude that
 * answers the Nth turn with what the test wrote for it.  A streamed
 * prompt may be one line of JSON on a stdin that stays open; then it takes
 * the next one too, so a process that is kept answers two turns.  Any
 * other prompt is all of stdin.
 */

#include "libreclaw.h"
#include <ai-glib.h>
#include <glib/gstdio.h>
#include <string.h>

#define FAKE_CLAUDE \
	"#!/bin/sh\n" \
	"d='%s'\n" \
	"echo run >> \"$d/runs\"\n" \
	"printf '%%s\\n' \"$*\" >> \"$d/argv\"\n" \
	"answer() {\n" \
	"	echo turn >> \"$d/turns\"\n" \
	"	n=$(wc -l < \"$d/turns\" | tr -d ' ')\n" \
	"	while IFS= read -r out; do\n" \
	"		if [ \"$out\" = HOLD ]; then\n" \
	"			while [ ! -e \"$d/go\" ]; do sleep 0.02; done\n" \
	"		else\n" \
	"			printf '%%s\\n' \"$out\"\n" \
	"		fi\n" \
	"	done < \"$d/turn.$n\"\n" \
	"}\n" \
	"case \"$*\" in *--replay-user-messages*) ;;\n" \
	"*) cat >> \"$d/stdin\"; answer; exit 0 ;; esac\n" \
	"while IFS= read -r line; do\n" \
	"	printf '%%s\\n' \"$line\" >> \"$d/stdin\"\n" \
	"	uuid=$(printf '%%s' \"$line\" |" \
	" sed -n 's/.*\"uuid\":\"\\([^\"]*\\)\".*/\\1/p')\n" \
	"	printf '{\"type\":\"user\",\"isReplay\":true,\"uuid\":\"%%s\"," \
	"\"message\":{\"role\":\"user\",\"content\":[]}}\\n' \"$uuid\"\n" \
	"	answer\n" \
	"done\n"

/* The lines of a turn */
#define INIT "{\"type\":\"system\",\"subtype\":\"init\",\"session_id\":\"s-1\"}\n"
#define PART(text) \
	"{\"type\":\"stream_event\",\"event\":{\"type\":\"content_block_delta\"," \
	"\"index\":0,\"delta\":{\"type\":\"text_delta\",\"text\":\"" text "\"}}}\n"
#define TEXT(id, text) \
	"{\"type\":\"assistant\",\"message\":{\"id\":\"" id "\",\"content\":" \
	"[{\"type\":\"text\",\"text\":\"" text "\"}]}}\n"
#define TOOL(id, tool, name) \
	"{\"type\":\"assistant\",\"message\":{\"id\":\"" id "\",\"content\":" \
	"[{\"type\":\"tool_use\",\"id\":\"" tool "\",\"name\":\"" name "\"," \
	"\"input\":{}}]}}\n"
#define TOOL_DONE(tool) \
	"{\"type\":\"user\",\"message\":{\"role\":\"user\",\"content\":" \
	"[{\"type\":\"tool_result\",\"tool_use_id\":\"" tool "\"," \
	"\"content\":\"ok\"}]}}\n"
#define TOOL_FAILED(tool, said) \
	"{\"type\":\"user\",\"message\":{\"role\":\"user\",\"content\":" \
	"[{\"type\":\"tool_result\",\"tool_use_id\":\"" tool "\"," \
	"\"is_error\":true,\"content\":\"" said "\"}]}}\n"
#define REFUSED \
	"{\"type\":\"user\",\"message\":{\"role\":\"user\",\"content\":" \
	"[{\"type\":\"text\",\"text\":\"Stop hook feedback:\\ngate: no\"}]}}\n"
#define RESULT(text) \
	"{\"type\":\"result\",\"subtype\":\"success\",\"is_error\":false," \
	"\"result\":\"" text "\",\"session_id\":\"s-1\"," \
	"\"usage\":{\"input_tokens\":1,\"output_tokens\":1}}\n"

typedef struct {
	gchar     *dir;
	gchar     *old_path;
	LcSession *session;
	GPtrArray *deltas;          /* LcReplyDelta */
	guint      steps;
	GString   *failures;        /* "tool: text" of each failed call */
	gboolean   done;
	guint      deltas_at_done;  /* how many had come when the reply did */
	gchar     *reply;           /* the reply's text, or NULL */
	GError    *error;
} Fixture;

static void
on_delta(LcSession *session, LcReplyDelta *delta, gpointer data)
{
	Fixture *fx = data;

	g_assert_true(session == fx->session);
	g_ptr_array_add(fx->deltas, lc_reply_delta_copy(delta));
}

static void
on_step(LcSession *session, LcTurnStep *step, gpointer data)
{
	Fixture *fx = data;

	(void)session;
	fx->steps++;
	if (lc_turn_step_get_failed(step))
		g_string_append_printf(fx->failures, "%s: %s\n",
			lc_turn_step_get_tool_name(step),
			lc_turn_step_get_text(step));
}

static void
on_finish(GObject *source, GAsyncResult *result, gpointer data)
{
	Fixture *fx = data;
	g_autoptr(LcOutboundMessage) out = lc_session_process_message_finish(
		LC_SESSION(source), result, &fx->error);

	if (out != NULL)
		fx->reply = g_strdup(lc_outbound_message_get_body(out));
	fx->deltas_at_done = fx->deltas->len;
	fx->done = TRUE;
}

static void
put(Fixture *fx, const gchar *name, const gchar *text)
{
	g_autofree gchar *path = g_build_filename(fx->dir, name, NULL);

	g_assert_true(g_file_set_contents(path, text, -1, NULL));
}

static gchar *
get(Fixture *fx, const gchar *name)
{
	g_autofree gchar *path = g_build_filename(fx->dir, name, NULL);
	gchar *text = NULL;

	return g_file_get_contents(path, &text, NULL, NULL) ? text : g_strdup("");
}

static guint
lines(Fixture *fx, const gchar *name)
{
	g_autofree gchar *text = get(fx, name);
	guint n = 0;
	const gchar *p;

	for (p = text; *p != '\0'; p++)
		n += (*p == '\n');
	return n;
}

static void
fixture_setup(Fixture *fx, gconstpointer data)
{
	g_autofree gchar *cli = NULL;
	g_autofree gchar *script = NULL;

	(void)data;
	fx->dir = g_dir_make_tmp("lc-deltas-XXXXXX", NULL);
	cli = g_build_filename(fx->dir, "claude", NULL);
	script = g_strdup_printf(FAKE_CLAUDE, fx->dir);
	g_assert_true(g_file_set_contents(cli, script, -1, NULL));
	g_assert_cmpint(g_chmod(cli, 0700), ==, 0);
	fx->old_path = g_strdup(g_getenv("CLAUDE_CODE_PATH"));
	g_setenv("CLAUDE_CODE_PATH", cli, TRUE);

	fx->failures = g_string_new(NULL);
	fx->deltas = g_ptr_array_new_with_free_func(
		(GDestroyNotify)lc_reply_delta_free);
	fx->session = lc_session_new("clawtilla:call:user", "sonnet", "sys",
	                             fx->dir);
	g_signal_connect(fx->session, "reply-delta", G_CALLBACK(on_delta), fx);
	g_signal_connect(fx->session, "turn-step", G_CALLBACK(on_step), fx);
	ai_cli_client_set_process_timeout_ms(
		lc_session_get_ai_client(fx->session), 15000);
}

static void
fixture_teardown(Fixture *fx, gconstpointer data)
{
	g_autofree gchar *cmd = g_strdup_printf("rm -rf '%s'", fx->dir);

	(void)data;
	g_clear_object(&fx->session);
	while (g_main_context_iteration(NULL, FALSE))
		;
	g_ptr_array_unref(fx->deltas);
	g_string_free(fx->failures, TRUE);
	g_clear_error(&fx->error);
	g_free(fx->reply);
	if (fx->old_path != NULL)
		g_setenv("CLAUDE_CODE_PATH", fx->old_path, TRUE);
	else
		g_unsetenv("CLAUDE_CODE_PATH");
	g_free(fx->old_path);
	g_assert_cmpint(system(cmd), ==, 0);
	g_free(fx->dir);
}

static void
start(Fixture *fx, LcInboundMessage *msg)
{
	fx->done = FALSE;
	g_clear_pointer(&fx->reply, g_free);
	g_clear_error(&fx->error);
	g_ptr_array_set_size(fx->deltas, 0);
	lc_session_process_message_async(fx->session, msg, NULL, on_finish, fx);
}

static void
wait_for(Fixture *fx, gboolean *flag, guint deltas)
{
	gint64 end = g_get_monotonic_time() + 15 * G_USEC_PER_SEC;

	while (!(flag != NULL ? *flag : fx->deltas->len >= deltas) &&
	       g_get_monotonic_time() < end) {
		g_main_context_iteration(NULL, FALSE);
		g_usleep(1000);
	}
	g_assert_true(flag != NULL ? *flag : fx->deltas->len >= deltas);
}

static LcInboundMessage *
message(gboolean deltas)
{
	LcInboundMessage *msg = lc_inbound_message_new("clawtilla", "user",
		"User", "call", NULL, "hello", 0);

	lc_inbound_message_set_message_id(msg, "m-1");
	lc_inbound_message_set_deltas(msg, deltas);
	return msg;
}

/* One turn, asked for its deltas, to its end */
static void
turn(Fixture *fx)
{
	g_autoptr(LcInboundMessage) msg = message(TRUE);

	start(fx, msg);
	wait_for(fx, &fx->done, 0);
	g_assert_no_error(fx->error);
	/* All of them before the reply, in order, none missing. */
	g_assert_cmpuint(fx->deltas_at_done, ==, fx->deltas->len);
}

/*
 * What a listener that follows the rules holds at the end: the blocks that
 * were not taken back, trimmed, a line each.
 */
static gchar *
put_together(Fixture *fx)
{
	g_autoptr(GPtrArray) blocks = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GPtrArray) said = g_ptr_array_new();
	guint i;

	for (i = 0; i < fx->deltas->len; i++) {
		LcReplyDelta *delta = g_ptr_array_index(fx->deltas, i);
		guint block = lc_reply_delta_get_block(delta);

		g_assert_cmpuint(lc_reply_delta_get_seq(delta), ==, i + 1);
		switch (lc_reply_delta_get_kind(delta)) {
		case LC_REPLY_DELTA_TEXT: {
			gchar **at;

			g_assert_cmpuint(block, >=, MAX(blocks->len, 1));
			while (blocks->len < block)
				g_ptr_array_add(blocks, g_strdup(""));
			at = (gchar **)&g_ptr_array_index(blocks, block - 1);
			{
				g_autofree gchar *old = *at;

				*at = g_strconcat(old, lc_reply_delta_get_text(delta),
				                  NULL);
			}
			break;
		}
		case LC_REPLY_DELTA_RETRACT:
			g_assert_cmpuint(block, >=, 1);
			for (; block <= blocks->len; block++)
				*(gchar *)g_ptr_array_index(blocks, block - 1) = '\0';
			break;
		case LC_REPLY_DELTA_TOOL:
		case LC_REPLY_DELTA_TOOL_END:
			g_assert_cmpuint(block, ==, 0);
			break;
		}
	}

	for (i = 0; i < blocks->len; i++) {
		gchar *text = g_strstrip(g_ptr_array_index(blocks, i));

		if (*text != '\0')
			g_ptr_array_add(said, text);
	}
	g_ptr_array_add(said, NULL);
	return g_strjoinv("\n", (gchar **)said->pdata);
}

static void
assert_adds_up(Fixture *fx)
{
	g_autofree gchar *whole = put_together(fx);

	g_assert_cmpstr(whole, ==, fx->reply);
}

/* "text:1:Hello.|tool:0:Bash|..." */
static gchar *
spell(Fixture *fx)
{
	GString *out = g_string_new(NULL);
	guint i;

	for (i = 0; i < fx->deltas->len; i++) {
		LcReplyDelta *delta = g_ptr_array_index(fx->deltas, i);
		const gchar *text = lc_reply_delta_get_text(delta);

		g_string_append_printf(out, "%s%s:%u:%s", i > 0 ? "|" : "",
			lc_reply_delta_kind_to_string(lc_reply_delta_get_kind(delta)),
			lc_reply_delta_get_block(delta), text != NULL ? text : "");
	}
	return g_string_free(out, FALSE);
}

#define assert_deltas(fx, expected) \
	do { \
		g_autofree gchar *spelled = spell(fx); \
		g_assert_cmpstr(spelled, ==, expected); \
	} while (0)

#define TOOL_TURN \
	INIT \
	PART("Let me ") PART("check.") TEXT("a1", "Let me check.") \
	TOOL("a1", "t1", "Bash") TOOL("a1", "t1", "Bash") TOOL_DONE("t1") \
	PART("It is ") PART("noon.") TEXT("a2", "It is noon.") \
	RESULT("It is noon.")

/*
 * The first words arrive while the CLI is still writing the rest, and all
 * the pieces together are the reply.  The whole messages that repeat the
 * partial ones, and the tool named twice, add nothing.
 */
static void
test_pieces_add_up(Fixture *fx, gconstpointer data)
{
	g_autoptr(LcInboundMessage) msg = message(TRUE);
	g_autofree gchar *argv = NULL;

	(void)data;
	put(fx, "turn.1", INIT PART("Hello ") PART("there.") "HOLD\n"
	    PART(" How ") PART("are you?") TEXT("a", "Hello there. How are you?")
	    RESULT("Hello there. How are you?"));
	start(fx, msg);
	wait_for(fx, NULL, 1);
	g_assert_false(fx->done);
	g_assert_true(g_str_has_prefix(
		lc_reply_delta_get_text(g_ptr_array_index(fx->deltas, 0)), "Hello"));
	put(fx, "go", "");
	wait_for(fx, &fx->done, 0);
	g_assert_no_error(fx->error);
	g_assert_cmpstr(fx->reply, ==, "Hello there. How are you?");
	assert_adds_up(fx);
	g_assert_cmpuint(fx->steps, ==, 0);
	argv = get(fx, "argv");
	g_assert_nonnull(strstr(argv, "--include-partial-messages"));

	put(fx, "turn.2", TOOL_TURN);
	turn(fx);
	assert_adds_up(fx);
	{
		g_autofree gchar *spelled = spell(fx);

		g_assert_nonnull(strstr(spelled, "|tool:0:Bash|tool_end:0:"));
		g_assert_true(strstr(spelled, "tool:0:") ==
		              g_strrstr(spelled, "tool:0:"));
	}
}

/* Nobody asked: no pieces, though the turn is streamed for its steps, and
 * the turn after one that asked is an ordinary one again. */
static void
test_only_when_asked(Fixture *fx, gconstpointer data)
{
	g_autoptr(LcInboundMessage) msg = message(FALSE);
	g_autofree gchar *argv = NULL;

	(void)data;
	put(fx, "turn.1", TOOL_TURN);
	turn(fx);
	g_assert_cmpuint(fx->deltas->len, >, 0);

	put(fx, "turn.2", INIT TEXT("a1", "Let me check.")
	    TOOL("a1", "t1", "Bash") TOOL_DONE("t1") TEXT("a2", "It is noon.")
	    RESULT("It is noon."));
	lc_session_set_steps_enabled(fx->session, TRUE);
	start(fx, msg);
	wait_for(fx, &fx->done, 0);
	g_assert_no_error(fx->error);
	g_assert_nonnull(fx->reply);
	g_assert_cmpuint(fx->deltas->len, ==, 0);
	g_assert_cmpuint(fx->steps, >, 0);
	argv = get(fx, "argv");
	g_assert_null(strstr(strchr(argv, '\n'), "--include-partial-messages"));
}

typedef struct {
	const gchar *path;
	const gchar *turn;
	const gchar *deltas;   /* or NULL: only that they add up */
	gboolean     drop;     /* refused drafts are dropped */
} Shape;

static const Shape shapes[] = {
	/* A draft its Stop hook refused takes all the turn has written with it,
	 * as it does in the reply */
	{ "refused-draft",
	  INIT TEXT("a1", "Looking.") TOOL("a1", "t1", "Bash") TOOL_DONE("t1")
	  TEXT("a2", "Draft.") REFUSED TEXT("a3", "The answer.")
	  RESULT("The answer."),
	  "text:1:Looking.|tool:0:Bash|tool_end:0:|text:2:Draft.|retract:1:"
	  "|text:3:The answer.", TRUE },
	/* and stays when refused drafts are kept */
	{ "kept-draft",
	  INIT TEXT("a1", "Yellow.") REFUSED TEXT("a2", "ok") RESULT("ok"),
	  NULL, FALSE },
	/* The words the reply will not have are not sent to be spoken */
	{ "non-answer",
	  INIT TEXT("a1", "All done.") TOOL("a1", "t1", "Bash") TOOL_DONE("t1")
	  PART("No res") PART("ponse requested") PART(".")
	  TEXT("a2", "No response requested.") RESULT("No response requested."),
	  "text:1:All done.|tool:0:Bash|tool_end:0:", FALSE },
	{ "quoted-non-answer",
	  INIT TEXT("a1", "All done.") TOOL("a1", "t1", "Bash") TOOL_DONE("t1")
	  PART("\\\"No res") PART("ponse needed.\\\"")
	  TEXT("a2", "\\\"No response needed.\\\"")
	  RESULT("\\\"No response needed.\\\""),
	  "text:1:All done.|tool:0:Bash|tool_end:0:", FALSE },
	/* and ones that only begin like them are, whole */
	{ "begins-like-one",
	  INIT PART("No") PART(" res") PART("ponse needed from") PART(" you.")
	  TEXT("a1", "No response needed from you.")
	  RESULT("No response needed from you."),
	  NULL, FALSE },
	{ "short-no",
	  INIT PART("No") TEXT("a1", "No") RESULT("No"), "text:1:No", FALSE },
};

static void
test_shape(Fixture *fx, gconstpointer data)
{
	const Shape *shape = data;

	if (shape->drop)
		g_object_set(lc_session_get_ai_client(fx->session),
		             "drop-refused-drafts", TRUE, NULL);
	put(fx, "turn.1", shape->turn);
	turn(fx);
	if (shape->deltas != NULL)
		assert_deltas(fx, shape->deltas);
	g_assert_cmpuint(fx->deltas->len, >, 0);
	assert_adds_up(fx);
}

/* A whole reply of nothing is asked again, and nothing of it was sent. */
static void
test_non_answer_is_asked_again(Fixture *fx, gconstpointer data)
{
	GLogLevelFlags fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK);

	(void)data;
	put(fx, "turn.1", INIT TEXT("a1", "No response requested.")
	    RESULT("No response requested."));
	put(fx, "turn.2", INIT TEXT("a2", "Sorry, here it is.")
	    RESULT("Sorry, here it is."));
	turn(fx);
	g_log_set_always_fatal(fatal);
	assert_deltas(fx, "text:2:Sorry, here it is.");
	g_assert_cmpstr(fx->reply, ==, "Sorry, here it is.");
	g_assert_cmpuint(lines(fx, "runs"), ==, 2);
}

/* A model that fails halfway through and the next one of the chain */
static void
test_next_model_takes_back(Fixture *fx, gconstpointer data)
{
	static const gchar * const chain[] = { "sonnet", "haiku", NULL };
	GLogLevelFlags fatal;

	(void)data;
	lc_session_set_model_chain(fx->session, (gchar **)chain);
	put(fx, "turn.1", INIT TEXT("a1", "Half an ans")
	    TOOL("a1", "t1", "Bash") "HOLD\n");
	put(fx, "turn.2", INIT TEXT("a2", "The answer.") RESULT("The answer."));
	ai_cli_client_set_process_timeout_ms(
		lc_session_get_ai_client(fx->session), 1500);
	/* It warns about the model that failed. */
	fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK);
	turn(fx);
	g_log_set_always_fatal(fatal);
	assert_deltas(fx, "text:1:Half an ans|tool:0:Bash|retract:1:"
	              "|text:2:The answer.");
	assert_adds_up(fx);
}

/* Two turns that ask for it are one process; one that does not ends it. */
static void
test_process_is_kept(Fixture *fx, gconstpointer data)
{
	g_autoptr(LcInboundMessage) msg = message(TRUE);
	g_autoptr(LcInboundMessage) last = message(TRUE);

	(void)data;
	put(fx, "turn.1", INIT PART("One.") TEXT("a", "One.") RESULT("One."));
	put(fx, "turn.2", INIT PART("Two.") TEXT("b", "Two.") RESULT("Two."));
	put(fx, "turn.3", INIT PART("Three.") TEXT("c", "Three.")
	    RESULT("Three."));
	lc_inbound_message_set_keep_process(msg, TRUE);

	start(fx, msg);
	wait_for(fx, &fx->done, 0);
	g_assert_cmpstr(fx->reply, ==, "One.");
	g_assert_true(ai_claude_code_client_has_kept_process(
		AI_CLAUDE_CODE_CLIENT(lc_session_get_ai_client(fx->session))));
	start(fx, msg);
	wait_for(fx, &fx->done, 0);
	g_assert_cmpstr(fx->reply, ==, "Two.");
	assert_deltas(fx, "text:1:Two.");
	g_assert_cmpuint(lines(fx, "runs"), ==, 1);

	start(fx, last);
	wait_for(fx, &fx->done, 0);
	g_assert_cmpstr(fx->reply, ==, "Three.");
	g_assert_cmpuint(lines(fx, "runs"), ==, 2);
	g_assert_false(ai_claude_code_client_has_kept_process(
		AI_CLAUDE_CODE_CLIENT(lc_session_get_ai_client(fx->session))));
}

/* A 1 by 1 picture of each kind */
static const guint8 png[] = {
	0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n', 0, 0, 0, 13, 'I', 'H', 'D',
	'R', 0, 0, 0, 1, 0, 0, 0, 1, 8, 6, 0, 0, 0
};

static void
attach(Fixture *fx, LcInboundMessage *msg, const gchar *name,
       const gchar *mime, const guint8 *bytes, gsize length)
{
	g_autofree gchar *path = g_build_filename(fx->dir, name, NULL);
	g_autoptr(LcAttachment) att = lc_attachment_new(
		LC_ATTACHMENT_KIND_IMAGE, name, mime, NULL, path, (gint64)length);

	g_assert_true(g_file_set_contents(path, (const gchar *)bytes,
	                                  (gssize)length, NULL));
	lc_inbound_message_add_attachment(msg, att);
}

/*
 * Claude Code is shown the picture and told where it is.  A file that only
 * says it is one is not put in the message: the provider would refuse the
 * whole of it, and every later turn of the conversation.
 */
static void
test_picture_is_shown(Fixture *fx, gconstpointer data)
{
	g_autoptr(LcInboundMessage) msg = message(TRUE);
	g_autofree gchar *sent = NULL;
	g_autofree gchar *base64 = g_base64_encode(png, sizeof png);

	(void)data;
	put(fx, "turn.1", INIT TEXT("a", "A dot.") RESULT("A dot."));
	attach(fx, msg, "dot.png", "image/jpeg", png, sizeof png);
	attach(fx, msg, "fake.png", "image/png", (const guint8 *)"not a picture",
	       13);
	start(fx, msg);
	wait_for(fx, &fx->done, 0);
	g_assert_no_error(fx->error);

	sent = get(fx, "stdin");
	g_assert_nonnull(strstr(sent, base64));
	/* What it is, not what it was called */
	g_assert_nonnull(strstr(sent, "\"image/png\""));
	g_assert_null(strstr(sent, "\"media_type\":\"image/jpeg\""));
	g_assert_true(strstr(sent, "\"type\":\"image\"") ==
	              g_strrstr(sent, "\"type\":\"image\""));
	g_assert_nonnull(strstr(sent, "dot.png"));
	g_assert_nonnull(strstr(sent, "fake.png"));
	g_assert_true(strstr(sent, "shown: yes") ==
	              g_strrstr(sent, "shown: yes"));
	g_assert_true(strstr(sent, "shown: yes") < strstr(sent, "fake.png"));
}

/* Only so many of them: the rest are there by path. */
static void
test_pictures_are_capped(Fixture *fx, gconstpointer data)
{
	g_autoptr(LcInboundMessage) msg = message(TRUE);
	g_autofree gchar *sent = NULL;
	const gchar *p;
	guint shown = 0;
	guint i;

	(void)data;
	put(fx, "turn.1", INIT TEXT("a", "Dots.") RESULT("Dots."));
	for (i = 0; i < 10; i++) {
		g_autofree gchar *name = g_strdup_printf("dot-%u.png", i);

		attach(fx, msg, name, "image/png", png, sizeof png);
	}
	start(fx, msg);
	wait_for(fx, &fx->done, 0);
	g_assert_no_error(fx->error);
	sent = get(fx, "stdin");
	for (p = sent; (p = strstr(p, "\"type\":\"image\"")) != NULL; p++)
		shown++;
	g_assert_cmpuint(shown, ==, 8);
	g_assert_nonnull(strstr(sent, "dot-9.png"));
}

/* A CLI that takes none is told the path and nothing more. */
static void
test_picture_by_path(Fixture *fx, gconstpointer data)
{
	g_autoptr(LcInboundMessage) msg = message(FALSE);
	g_autofree gchar *cli = g_build_filename(fx->dir, "grok", NULL);
	g_autofree gchar *script = g_strdup_printf(
		"#!/bin/sh\nd='%s'\nprintf '%%s\\n' \"$*\" >> \"$d/grok-in\"\n"
		"cat >> \"$d/grok-in\"\n"
		"echo '{\"text\":\"ok\",\"sessionId\":\"g\","
		"\"stopReason\":\"end_turn\"}'\n", fx->dir);
	g_autofree gchar *sent = NULL;

	(void)data;
	g_assert_true(g_file_set_contents(cli, script, -1, NULL));
	g_assert_cmpint(g_chmod(cli, 0700), ==, 0);
	g_setenv("GROK_PATH", cli, TRUE);
	lc_session_swap_cli_client(fx->session, "grok-4.7", "grok-build");

	attach(fx, msg, "dot.png", "image/png", png, sizeof png);
	start(fx, msg);
	wait_for(fx, &fx->done, 0);
	g_unsetenv("GROK_PATH");
	g_assert_no_error(fx->error);
	sent = get(fx, "grok-in");
	g_assert_nonnull(strstr(sent, "dot.png"));
	g_assert_null(strstr(sent, "shown: yes"));
	g_assert_null(strstr(sent, "[image"));
}

/*
 * A failed call's step says which tool it was and what it said.  Claude
 * Code names a result by the call's id alone, so two different failures
 * were the same nameless one (VENTURE #1036).
 */
static void
test_failures_are_told_apart(Fixture *fx, gconstpointer data)
{
	g_autoptr(LcInboundMessage) msg = message(FALSE);

	(void)data;
	put(fx, "turn.1", INIT TOOL("a1", "t1", "Read") TOOL("a1", "t2", "Bash")
	    TOOL_FAILED("t2", "make: *** [all]\\nError 2")
	    TOOL_FAILED("t1", "No such file") TEXT("a2", "Neither worked.")
	    RESULT("Neither worked."));
	lc_session_set_steps_enabled(fx->session, TRUE);
	start(fx, msg);
	wait_for(fx, &fx->done, 0);
	g_assert_no_error(fx->error);
	g_assert_cmpstr(fx->failures->str, ==,
	                "Bash: make: *** [all] Error 2\n"
	                "Read: No such file\n");
}

int
main(int argc, char *argv[])
{
	guint i;

	g_test_init(&argc, &argv, NULL);

#define ADD(path, fn) \
	g_test_add("/session/deltas/" path, Fixture, NULL, fixture_setup, fn, \
	           fixture_teardown)
	ADD("add-up", test_pieces_add_up);
	ADD("only-when-asked", test_only_when_asked);
	ADD("failures-are-told-apart", test_failures_are_told_apart);
	ADD("non-answer-asked-again", test_non_answer_is_asked_again);
	ADD("next-model-takes-back", test_next_model_takes_back);
	ADD("process-is-kept", test_process_is_kept);
	ADD("picture/shown", test_picture_is_shown);
	ADD("picture/capped", test_pictures_are_capped);
	ADD("picture/by-path", test_picture_by_path);
	for (i = 0; i < G_N_ELEMENTS(shapes); i++) {
		g_autofree gchar *path = g_strconcat("/session/deltas/shape/",
		                                     shapes[i].path, NULL);

		g_test_add(path, Fixture, &shapes[i], fixture_setup, test_shape,
		           fixture_teardown);
	}

	return g_test_run();
}
