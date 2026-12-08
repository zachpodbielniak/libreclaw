/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 * Verify boxed database rows keep every field after the query releases them. */
#include <libreclaw.h>

/* Exercise scalar values, owned strings and absent optional fields. */
static void
test_lc_db_session(void)
{
	LcDbSession *row;
	LcDbSession *copy;

	row = g_new0(LcDbSession, 1);
	row->session_key = g_strdup("session_key");
	row->ai_session_id = g_strdup("ai_session_id");
	row->sender = g_strdup("sender");
	row->channel = g_strdup("channel");
	row->room = g_strdup("room");
	row->prompt_preview = g_strdup("prompt_preview");
	row->created_at = 1;
	copy = g_boxed_copy(LC_TYPE_DB_SESSION, row);
	g_assert_true(copy != row);
	g_assert_true(copy->session_key != row->session_key);
	g_assert_true(copy->ai_session_id != row->ai_session_id);
	g_assert_true(copy->sender != row->sender);
	g_assert_true(copy->channel != row->channel);
	g_assert_true(copy->room != row->room);
	g_assert_true(copy->prompt_preview != row->prompt_preview);
	g_boxed_free(LC_TYPE_DB_SESSION, row);
	g_assert_cmpstr(copy->session_key, ==, "session_key");
	g_assert_cmpstr(copy->ai_session_id, ==, "ai_session_id");
	g_assert_cmpstr(copy->sender, ==, "sender");
	g_assert_cmpstr(copy->channel, ==, "channel");
	g_assert_cmpstr(copy->room, ==, "room");
	g_assert_cmpstr(copy->prompt_preview, ==, "prompt_preview");
	g_assert_cmpint(copy->created_at, ==, 1);
	g_boxed_free(LC_TYPE_DB_SESSION, copy);
	row = g_new0(LcDbSession, 1);
	copy = g_boxed_copy(LC_TYPE_DB_SESSION, row);
	g_boxed_free(LC_TYPE_DB_SESSION, row);
	g_assert_null(copy->session_key);
	g_assert_null(copy->ai_session_id);
	g_assert_null(copy->sender);
	g_assert_null(copy->channel);
	g_assert_null(copy->room);
	g_assert_null(copy->prompt_preview);
	g_boxed_free(LC_TYPE_DB_SESSION, copy);
}

/* Exercise scalar values, owned strings and absent optional fields. */
static void
test_lc_db_archived_session(void)
{
	LcDbArchivedSession *row;
	LcDbArchivedSession *copy;

	row = g_new0(LcDbArchivedSession, 1);
	row->key = g_strdup("key");
	row->ai_session_id = g_strdup("ai_session_id");
	row->prompt_preview = g_strdup("prompt_preview");
	row->created_at = 1;
	row->closed_at = 2;
	copy = g_boxed_copy(LC_TYPE_DB_ARCHIVED_SESSION, row);
	g_assert_true(copy != row);
	g_assert_true(copy->key != row->key);
	g_assert_true(copy->ai_session_id != row->ai_session_id);
	g_assert_true(copy->prompt_preview != row->prompt_preview);
	g_boxed_free(LC_TYPE_DB_ARCHIVED_SESSION, row);
	g_assert_cmpstr(copy->key, ==, "key");
	g_assert_cmpstr(copy->ai_session_id, ==, "ai_session_id");
	g_assert_cmpstr(copy->prompt_preview, ==, "prompt_preview");
	g_assert_cmpint(copy->created_at, ==, 1);
	g_assert_cmpint(copy->closed_at, ==, 2);
	g_boxed_free(LC_TYPE_DB_ARCHIVED_SESSION, copy);
	row = g_new0(LcDbArchivedSession, 1);
	copy = g_boxed_copy(LC_TYPE_DB_ARCHIVED_SESSION, row);
	g_boxed_free(LC_TYPE_DB_ARCHIVED_SESSION, row);
	g_assert_null(copy->key);
	g_assert_null(copy->ai_session_id);
	g_assert_null(copy->prompt_preview);
	g_boxed_free(LC_TYPE_DB_ARCHIVED_SESSION, copy);
}

/* Exercise scalar values, owned strings and absent optional fields. */
static void
test_lc_db_message(void)
{
	LcDbMessage *row;
	LcDbMessage *copy;

	row = g_new0(LcDbMessage, 1);
	row->id = g_strdup("id");
	row->session_key = g_strdup("session_key");
	row->ai_session_id = g_strdup("ai_session_id");
	row->channel = g_strdup("channel");
	row->room = g_strdup("room");
	row->sender = g_strdup("sender");
	row->body_preview = g_strdup("body_preview");
	row->received_at = 1;
	copy = g_boxed_copy(LC_TYPE_DB_MESSAGE, row);
	g_assert_true(copy != row);
	g_assert_true(copy->id != row->id);
	g_assert_true(copy->session_key != row->session_key);
	g_assert_true(copy->ai_session_id != row->ai_session_id);
	g_assert_true(copy->channel != row->channel);
	g_assert_true(copy->room != row->room);
	g_assert_true(copy->sender != row->sender);
	g_assert_true(copy->body_preview != row->body_preview);
	g_boxed_free(LC_TYPE_DB_MESSAGE, row);
	g_assert_cmpstr(copy->id, ==, "id");
	g_assert_cmpstr(copy->session_key, ==, "session_key");
	g_assert_cmpstr(copy->ai_session_id, ==, "ai_session_id");
	g_assert_cmpstr(copy->channel, ==, "channel");
	g_assert_cmpstr(copy->room, ==, "room");
	g_assert_cmpstr(copy->sender, ==, "sender");
	g_assert_cmpstr(copy->body_preview, ==, "body_preview");
	g_assert_cmpint(copy->received_at, ==, 1);
	g_boxed_free(LC_TYPE_DB_MESSAGE, copy);
	row = g_new0(LcDbMessage, 1);
	copy = g_boxed_copy(LC_TYPE_DB_MESSAGE, row);
	g_boxed_free(LC_TYPE_DB_MESSAGE, row);
	g_assert_null(copy->id);
	g_assert_null(copy->session_key);
	g_assert_null(copy->ai_session_id);
	g_assert_null(copy->channel);
	g_assert_null(copy->room);
	g_assert_null(copy->sender);
	g_assert_null(copy->body_preview);
	g_boxed_free(LC_TYPE_DB_MESSAGE, copy);
}

/* Exercise scalar values, owned strings and absent optional fields. */
static void
test_lc_db_audit_entry(void)
{
	LcDbAuditEntry *row;
	LcDbAuditEntry *copy;

	row = g_new0(LcDbAuditEntry, 1);
	row->action = g_strdup("action");
	row->channel = g_strdup("channel");
	row->room = g_strdup("room");
	row->sender = g_strdup("sender");
	row->session_key = g_strdup("session_key");
	row->detail = g_strdup("detail");
	row->id = 1;
	row->timestamp = 2;
	copy = g_boxed_copy(LC_TYPE_DB_AUDIT_ENTRY, row);
	g_assert_true(copy != row);
	g_assert_true(copy->action != row->action);
	g_assert_true(copy->channel != row->channel);
	g_assert_true(copy->room != row->room);
	g_assert_true(copy->sender != row->sender);
	g_assert_true(copy->session_key != row->session_key);
	g_assert_true(copy->detail != row->detail);
	g_boxed_free(LC_TYPE_DB_AUDIT_ENTRY, row);
	g_assert_cmpstr(copy->action, ==, "action");
	g_assert_cmpstr(copy->channel, ==, "channel");
	g_assert_cmpstr(copy->room, ==, "room");
	g_assert_cmpstr(copy->sender, ==, "sender");
	g_assert_cmpstr(copy->session_key, ==, "session_key");
	g_assert_cmpstr(copy->detail, ==, "detail");
	g_assert_cmpint(copy->id, ==, 1);
	g_assert_cmpint(copy->timestamp, ==, 2);
	g_boxed_free(LC_TYPE_DB_AUDIT_ENTRY, copy);
	row = g_new0(LcDbAuditEntry, 1);
	copy = g_boxed_copy(LC_TYPE_DB_AUDIT_ENTRY, row);
	g_boxed_free(LC_TYPE_DB_AUDIT_ENTRY, row);
	g_assert_null(copy->action);
	g_assert_null(copy->channel);
	g_assert_null(copy->room);
	g_assert_null(copy->sender);
	g_assert_null(copy->session_key);
	g_assert_null(copy->detail);
	g_boxed_free(LC_TYPE_DB_AUDIT_ENTRY, copy);
}

/* Exercise scalar values, owned strings and absent optional fields. */
static void
test_lc_db_skill_run(void)
{
	LcDbSkillRun *row;
	LcDbSkillRun *copy;

	row = g_new0(LcDbSkillRun, 1);
	row->skill_name = g_strdup("skill_name");
	row->session_key = g_strdup("session_key");
	row->channel = g_strdup("channel");
	row->room = g_strdup("room");
	row->sender = g_strdup("sender");
	row->trigger_matched = g_strdup("trigger_matched");
	row->outcome = g_strdup("outcome");
	row->detail = g_strdup("detail");
	row->id = 1;
	row->recorded_at = 2;
	copy = g_boxed_copy(LC_TYPE_DB_SKILL_RUN, row);
	g_assert_true(copy != row);
	g_assert_true(copy->skill_name != row->skill_name);
	g_assert_true(copy->session_key != row->session_key);
	g_assert_true(copy->channel != row->channel);
	g_assert_true(copy->room != row->room);
	g_assert_true(copy->sender != row->sender);
	g_assert_true(copy->trigger_matched != row->trigger_matched);
	g_assert_true(copy->outcome != row->outcome);
	g_assert_true(copy->detail != row->detail);
	g_boxed_free(LC_TYPE_DB_SKILL_RUN, row);
	g_assert_cmpstr(copy->skill_name, ==, "skill_name");
	g_assert_cmpstr(copy->session_key, ==, "session_key");
	g_assert_cmpstr(copy->channel, ==, "channel");
	g_assert_cmpstr(copy->room, ==, "room");
	g_assert_cmpstr(copy->sender, ==, "sender");
	g_assert_cmpstr(copy->trigger_matched, ==, "trigger_matched");
	g_assert_cmpstr(copy->outcome, ==, "outcome");
	g_assert_cmpstr(copy->detail, ==, "detail");
	g_assert_cmpint(copy->id, ==, 1);
	g_assert_cmpint(copy->recorded_at, ==, 2);
	g_boxed_free(LC_TYPE_DB_SKILL_RUN, copy);
	row = g_new0(LcDbSkillRun, 1);
	copy = g_boxed_copy(LC_TYPE_DB_SKILL_RUN, row);
	g_boxed_free(LC_TYPE_DB_SKILL_RUN, row);
	g_assert_null(copy->skill_name);
	g_assert_null(copy->session_key);
	g_assert_null(copy->channel);
	g_assert_null(copy->room);
	g_assert_null(copy->sender);
	g_assert_null(copy->trigger_matched);
	g_assert_null(copy->outcome);
	g_assert_null(copy->detail);
	g_boxed_free(LC_TYPE_DB_SKILL_RUN, copy);
}

/* Exercise scalar values, owned strings and absent optional fields. */
static void
test_lc_db_token_usage(void)
{
	LcDbTokenUsage *row;
	LcDbTokenUsage *copy;

	row = g_new0(LcDbTokenUsage, 1);
	row->session_key = g_strdup("session_key");
	row->channel = g_strdup("channel");
	row->room = g_strdup("room");
	row->provider = g_strdup("provider");
	row->model = g_strdup("model");
	row->id = 1;
	row->recorded_at = 2;
	row->input_tokens = 3;
	row->output_tokens = 4;
	row->cost_usd_micros = 5;
	row->provider_session = g_strdup("provider_session");
	row->provider_total_micros = 6;
	copy = g_boxed_copy(LC_TYPE_DB_TOKEN_USAGE, row);
	g_assert_true(copy->provider_session != row->provider_session);
	g_assert_true(copy != row);
	g_assert_true(copy->session_key != row->session_key);
	g_assert_true(copy->channel != row->channel);
	g_assert_true(copy->room != row->room);
	g_assert_true(copy->provider != row->provider);
	g_assert_true(copy->model != row->model);
	g_boxed_free(LC_TYPE_DB_TOKEN_USAGE, row);
	g_assert_cmpstr(copy->session_key, ==, "session_key");
	g_assert_cmpstr(copy->channel, ==, "channel");
	g_assert_cmpstr(copy->room, ==, "room");
	g_assert_cmpstr(copy->provider, ==, "provider");
	g_assert_cmpstr(copy->model, ==, "model");
	g_assert_cmpint(copy->id, ==, 1);
	g_assert_cmpint(copy->recorded_at, ==, 2);
	g_assert_cmpint(copy->input_tokens, ==, 3);
	g_assert_cmpint(copy->output_tokens, ==, 4);
	g_assert_cmpint(copy->cost_usd_micros, ==, 5);
	g_assert_cmpstr(copy->provider_session, ==, "provider_session");
	g_assert_cmpint(copy->provider_total_micros, ==, 6);
	g_boxed_free(LC_TYPE_DB_TOKEN_USAGE, copy);
	row = g_new0(LcDbTokenUsage, 1);
	copy = g_boxed_copy(LC_TYPE_DB_TOKEN_USAGE, row);
	g_boxed_free(LC_TYPE_DB_TOKEN_USAGE, row);
	g_assert_null(copy->session_key);
	g_assert_null(copy->channel);
	g_assert_null(copy->room);
	g_assert_null(copy->provider);
	g_assert_null(copy->model);
	g_assert_null(copy->provider_session);
	g_boxed_free(LC_TYPE_DB_TOKEN_USAGE, copy);
}

/* Exercise scalar values, owned strings and absent optional fields. */
static void
test_lc_db_inbox_item(void)
{
	LcDbInboxItem *row;
	LcDbInboxItem *copy;

	row = g_new0(LcDbInboxItem, 1);
	row->session_key = g_strdup("session_key");
	row->agent = g_strdup("agent");
	row->kind = g_strdup("kind");
	row->title = g_strdup("title");
	row->body = g_strdup("body");
	row->state = g_strdup("state");
	row->priority = g_strdup("priority");
	row->links = g_strdup("links");
	row->answer = g_strdup("answer");
	row->id = 1;
	row->created_at = 2;
	row->updated_at = 3;
	row->due_at = 4;
	row->answered_at = 5;
	copy = g_boxed_copy(LC_TYPE_DB_INBOX_ITEM, row);
	g_assert_true(copy != row);
	g_assert_true(copy->session_key != row->session_key);
	g_assert_true(copy->agent != row->agent);
	g_assert_true(copy->kind != row->kind);
	g_assert_true(copy->title != row->title);
	g_assert_true(copy->body != row->body);
	g_assert_true(copy->state != row->state);
	g_assert_true(copy->priority != row->priority);
	g_assert_true(copy->links != row->links);
	g_assert_true(copy->answer != row->answer);
	g_boxed_free(LC_TYPE_DB_INBOX_ITEM, row);
	g_assert_cmpstr(copy->session_key, ==, "session_key");
	g_assert_cmpstr(copy->agent, ==, "agent");
	g_assert_cmpstr(copy->kind, ==, "kind");
	g_assert_cmpstr(copy->title, ==, "title");
	g_assert_cmpstr(copy->body, ==, "body");
	g_assert_cmpstr(copy->state, ==, "state");
	g_assert_cmpstr(copy->priority, ==, "priority");
	g_assert_cmpstr(copy->links, ==, "links");
	g_assert_cmpstr(copy->answer, ==, "answer");
	g_assert_cmpint(copy->id, ==, 1);
	g_assert_cmpint(copy->created_at, ==, 2);
	g_assert_cmpint(copy->updated_at, ==, 3);
	g_assert_cmpint(copy->due_at, ==, 4);
	g_assert_cmpint(copy->answered_at, ==, 5);
	g_boxed_free(LC_TYPE_DB_INBOX_ITEM, copy);
	row = g_new0(LcDbInboxItem, 1);
	copy = g_boxed_copy(LC_TYPE_DB_INBOX_ITEM, row);
	g_boxed_free(LC_TYPE_DB_INBOX_ITEM, row);
	g_assert_null(copy->session_key);
	g_assert_null(copy->agent);
	g_assert_null(copy->kind);
	g_assert_null(copy->title);
	g_assert_null(copy->body);
	g_assert_null(copy->state);
	g_assert_null(copy->priority);
	g_assert_null(copy->links);
	g_assert_null(copy->answer);
	g_boxed_free(LC_TYPE_DB_INBOX_ITEM, copy);
}

/* Register one ownership regression for each public row type. */
int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/db/boxed/Session", test_lc_db_session);
	g_test_add_func("/db/boxed/ArchivedSession", test_lc_db_archived_session);
	g_test_add_func("/db/boxed/Message", test_lc_db_message);
	g_test_add_func("/db/boxed/AuditEntry", test_lc_db_audit_entry);
	g_test_add_func("/db/boxed/SkillRun", test_lc_db_skill_run);
	g_test_add_func("/db/boxed/TokenUsage", test_lc_db_token_usage);
	g_test_add_func("/db/boxed/InboxItem", test_lc_db_inbox_item);
	return g_test_run();
}
