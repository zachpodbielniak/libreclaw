/*
 * lc-pod-filter.c - message rules whose end is waited for
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * A message passes when every pod made from lc_event that may have a rule
 * for it has been asked, each dispatch has ended as POD_FILTER_RAN, and none
 * has blocked it.  In every other case on_unfiltered decides
 * (request_settle()), but a block that was recorded holds.
 *
 * All of this is on the engine's thread.  Rules run inside
 * pod_engine_dispatch_filter(), which may wait in a main loop of its own
 * when the engine's handlers have a timeout: @on_stack says so, and a
 * message that arrives meanwhile waits rather than being put on top.  The
 * engine's own callback may come from inside its stop, its reload or a
 * cancel, so nobody is told from there: on_pump() does it.
 */

#include "podomation/lc-pod-filter-private.h"
#include "podomation/lc-pod-module-private.h"

/*
 * Dispatches one session may have on their way, for its messages and for
 * its replies, and those of all sessions together.  The engine has 64 for
 * everybody, and what PLACES_ALL leaves is for the host's own.  Neither kind
 * can have all of ours: whoever writes to the agent, in one room or in many,
 * would keep it from answering, and slow rules on its replies would keep it
 * from listening.
 */
static const guint session_places[] = { 3, 1 };
static const guint kind_places[]    = { 40, 24 };
#define PLACES_ALL      (48)

/* Messages that wait for a place, of one session and of all: see
 * request_may_wait().  A reply is never refused: there is one for each turn,
 * and it is an answer already. */
#define WAITING_SESSION (32)
#define WAITING_ALL     (192)
#define TOO_MANY        "too many wait for their rules already"

/* Deadlines in a row before the next one is not waited for, how long that
 * stays so, and from how many sessions they come before that is so for all
 * of them. */
#define DEADLINES_MAX   (3)
#define SESSIONS_MIN    (3)
#define PAUSE_US        (60 * G_USEC_PER_SEC)

#define LOG_INTERVAL_US (60 * G_USEC_PER_SEC)

/* Counts the deadlines of one session, or of all. */
typedef struct {
	guint        strikes;
	gint64       struck_at;   /* when the last one passed */
	gint64       open_until;  /* nobody is waited for till then */
	LcPodFilter *trial;       /* of a session: the one that is waited for
	                           * after that */
	gint64       blamed_until; /* of a session: it had part in a pause for
	                            * all, and its deadlines do not count for
	                            * another till then */
} Breaker;

struct _LcPodFilters {
	guint         refs;
	PodEngine    *engine;       /* owned */
	LcPodModule  *module;       /* owned: the template */
	GMainContext *context;      /* owned */
	gboolean      stopped;
	GPtrArray    *expected[2];  /* names of pods that had a rule at start */

	GPtrArray    *active;       /* LcPodFilter*, owned: rules running */
	GQueue        waiting;      /* LcPodFilter*, owned: for a place */
	GHashTable   *n_waiting[2]; /* session -> how many of those it has */
	guint         all_waiting[2];
	GQueue        finished;     /* LcPodFilter*, owned: to be told of */
	guint         places[2];    /* dispatches the engine has of ours */
	guint         on_stack;     /* calls of the engine that have not returned */
	GSource      *pump;         /* owned */

	/* See "The deadline and the breaker", for messages and for replies */
	GHashTable   *sessions[2];  /* session -> Breaker */
	Breaker       all[2];
	gboolean      all_open[2];  /* until somebody has an answer */
	GHashTable   *causes[2];    /* sessions @all has counted one of */
	gint64        pause_us;
	gboolean      blind;        /* a deadline passed inside the engine */

	/* What the log last said */
	gint64        logged_at;
	guint         left_out;

	gint64        by_hand;      /* the time, when a test has the clock, or 0 */
};

struct _LcPodFilter {
	guint             refs;
	LcPodFilters     *set;         /* owned */
	LcPodFilterKind   kind;
	gchar            *session;
	GVariant         *fields;
	LcPodFilterRules  rules;
	LcPodFilterDone   done;        /* NULL once cancelled */
	gpointer          user_data;
	GSource          *deadline;    /* owned; NULL with the clock of a test */
	gint64            due;         /* the time it stands for */

	LcPodInterceptCtx *ctx;        /* owned: what its rules decided */
	GPtrArray        *runs;        /* PodRun*, owned */
	guint             left;        /* of them not over */
	guint             n_sources;   /* places it takes */
	PodFilterOutcome  worst;
	gboolean          dispatching; /* request_start() is on the stack */
	gboolean          at_once;     /* they began as it came */
	gint64            started_at;
	gboolean          waited;      /* its rules did not end at once */
	gboolean          looped;      /* the engine waited for one in there */
	gboolean          given_up;
	gboolean          cancelled;   /* by its owner, who says what of it */
	gboolean          ended;
	gboolean          settled;
	const gchar      *why;         /* static: why it was not filtered */

	LcPodFilterVerdict verdict;
	gchar            *body;
};

/* One pod asked about one message. */
typedef struct {
	guint         refs;
	LcPodFilters *set;      /* owned */
	LcPodFilter  *request;  /* borrowed; NULL once that is gone */
	LcPodFilterKind kind;
	GVariant     *data;     /* owned, and nobody else's: the engine finds
	                         * the handler's event by its address */
	guint         id;
	gboolean      over;
} PodRun;

static const gchar *const event_names[] = {
	LC_POD_EVENT_MESSAGE_RECEIVED,
	LC_POD_EVENT_RESPONSE_GENERATED
};

static void filters_schedule(LcPodFilters *self);
static void breaker_answer(LcPodFilter *self);
static void breaker_forget(LcPodFilter *self);

/* ── References ──────────────────────────────────────────────────── */

static LcPodFilters *
filters_ref(LcPodFilters *self)
{
	self->refs++;
	return self;
}

static void
filters_unref(LcPodFilters *self)
{
	if (--self->refs > 0)
		return;

	g_ptr_array_unref(self->active);
	g_hash_table_unref(self->n_waiting[LC_POD_FILTER_INBOUND]);
	g_hash_table_unref(self->n_waiting[LC_POD_FILTER_OUTBOUND]);
	g_hash_table_unref(self->sessions[LC_POD_FILTER_INBOUND]);
	g_hash_table_unref(self->sessions[LC_POD_FILTER_OUTBOUND]);
	g_hash_table_unref(self->causes[LC_POD_FILTER_INBOUND]);
	g_hash_table_unref(self->causes[LC_POD_FILTER_OUTBOUND]);
	g_ptr_array_unref(self->expected[LC_POD_FILTER_INBOUND]);
	g_ptr_array_unref(self->expected[LC_POD_FILTER_OUTBOUND]);
	g_object_unref(self->engine);
	g_object_unref(self->module);
	g_main_context_unref(self->context);
	g_free(self);
}

static void
run_unref(gpointer data)
{
	PodRun *run = data;

	if (--run->refs > 0)
		return;

	g_variant_unref(run->data);
	filters_unref(run->set);
	g_free(run);
}

static LcPodFilter *
request_ref(LcPodFilter *self)
{
	self->refs++;
	return self;
}

static void
request_unref(gpointer data)
{
	LcPodFilter *self = data;
	guint i;

	if (--self->refs > 0)
		return;

	/* A run the engine has not let go of yet outlives the message. */
	for (i = 0; i < self->runs->len; i++)
		((PodRun *)g_ptr_array_index(self->runs, i))->request = NULL;
	g_ptr_array_unref(self->runs);
	g_assert(self->deadline == NULL);
	g_variant_unref(self->fields);
	lc_pod_intercept_ctx_free(self->ctx);
	g_free(self->session);
	g_free(self->body);
	filters_unref(self->set);
	g_free(self);
}

/* All times in here, which are on the monotonic clock. */
static gint64
filters_now(const LcPodFilters *self)
{
	return self->by_hand != 0 ? self->by_hand : g_get_monotonic_time();
}

/* ── What waits for a place ──────────────────────────────────────── */

/* How many of @self's session wait, of its kind. */
static guint
waiting_of(const LcPodFilter *self)
{
	return GPOINTER_TO_UINT(g_hash_table_lookup(
		self->set->n_waiting[self->kind], self->session));
}

static void
waiting_push(
	LcPodFilters *self,
	LcPodFilter  *request
){
	g_hash_table_insert(self->n_waiting[request->kind],
	                    g_strdup(request->session),
	                    GUINT_TO_POINTER(waiting_of(request) + 1));
	self->all_waiting[request->kind]++;
	g_queue_push_tail(&self->waiting, request_ref(request));
}

/* Takes @request off the list, whose reference is then the caller's.
 * Returns whether it was there. */
static gboolean
waiting_remove(
	LcPodFilters *self,
	LcPodFilter  *request
){
	guint left = waiting_of(request);

	if (!g_queue_remove(&self->waiting, request))
		return FALSE;

	self->all_waiting[request->kind]--;
	if (left > 1)
		g_hash_table_insert(self->n_waiting[request->kind],
		                    g_strdup(request->session),
		                    GUINT_TO_POINTER(left - 1));
	else
		g_hash_table_remove(self->n_waiting[request->kind],
		                    request->session);
	return TRUE;
}

/* ── Its end ─────────────────────────────────────────────────────── */

/* At most one line a minute, without a word of any message. */
static void
log_unfiltered(
	LcPodFilters *self,
	LcPodFilter  *request
){
	gint64 now = filters_now(self);

	if (self->logged_at != 0 && now - self->logged_at < LOG_INTERVAL_US) {
		self->left_out++;
		return;
	}

	g_warning("LcPodomation: %s was not filtered: %s. It was %s "
	          "(podomation.message_rules.on_unfiltered). %u more like this "
	          "not logged since the last line.",
	          request->kind == LC_POD_FILTER_INBOUND
	              ? "a message" : "a reply",
	          request->why != NULL ? request->why
	              : "a rule failed, could not be run or is gone",
	          request->rules.pass ? "let through" : "held back",
	          self->left_out);
	self->logged_at = now;
	self->left_out = 0;
}

/*
 * What becomes of the message, once nothing can write to its verdict any
 * more.  A block holds whatever came after it, and a body a rule gave it is
 * kept: a redaction is not undone because a later rule was slow.  Once: one
 * that is cancelled while its rules are underneath is settled by that.
 */
static void
request_settle(LcPodFilter *self)
{
	gboolean ran = !self->given_up && self->left == 0 &&
	               self->worst == POD_FILTER_RAN;

	if (self->settled)
		return;
	self->settled = TRUE;

	if (self->ctx->verdict == LC_POD_VERDICT_BLOCK) {
		self->verdict = LC_POD_FILTER_BLOCK;
		g_info("Podomation blocked %s",
		       self->kind == LC_POD_FILTER_INBOUND
		           ? "an inbound message" : "a reply");
		/* It is the rule's to choose, and may be the message's text. */
		g_debug("Podomation: the rule's reason: %s",
		        self->ctx->block_reason != NULL
		            ? self->ctx->block_reason : "(none)");
		return;
	}

	if (!ran && !self->cancelled)
		log_unfiltered(self->set, self);
	if (!ran && !self->rules.pass) {
		self->verdict = LC_POD_FILTER_UNDECIDED;
		return;
	}

	self->verdict = LC_POD_FILTER_PASS;
	if (self->ctx->verdict == LC_POD_VERDICT_MODIFY)
		self->body = g_strdup(self->ctx->modified_body != NULL
			? self->ctx->modified_body : "");
}

/* Nothing of @self can record a verdict from here on. */
static void
request_close(LcPodFilter *self)
{
	guint i;

	for (i = 0; i < self->runs->len; i++)
		lc_pod_verdict_close(
			((PodRun *)g_ptr_array_index(self->runs, i))->data);
}

/* Decides @self and takes it off every list.  Called once. */
static void
request_end(LcPodFilter *self)
{
	LcPodFilters *set = self->set;

	g_return_if_fail(!self->ended);

	self->ended = TRUE;
	request_close(self);
	if (self->deadline != NULL) {
		g_source_destroy(self->deadline);
		g_clear_pointer(&self->deadline, g_source_unref);
	}

	/* An answer came, whatever it was.  Where the engine waits itself only a
	 * rule that ran to its end had one: a failure may be a handler's own
	 * timeout. */
	breaker_forget(self);
	if (!self->given_up &&
	    ((self->waited && self->worst != POD_FILTER_ABORTED) ||
	     (self->looped && self->worst == POD_FILTER_RAN)))
		breaker_answer(self);

	request_settle(self);
	if (self->done != NULL)
		g_queue_push_tail(&set->finished, request_ref(self));
	if (waiting_remove(set, self))
		request_unref(self);
	else
		g_ptr_array_remove(set->active, self);
	filters_schedule(set);
}

static void
run_over(
	PodRun           *run,
	PodFilterOutcome  outcome
){
	LcPodFilter *request = run->request;

	if (run->over)
		return;

	run->over = TRUE;
	lc_pod_verdict_close(run->data);
	run->set->places[run->kind]--;
	filters_schedule(run->set);
	if (request == NULL || request->ended)
		return;

	request->left--;
	/* In the enum's order, from RAN to ABORTED */
	request->worst = MAX(request->worst, outcome);
	if (request->left == 0 && !request->dispatching)
		request_end(request);
}

static void
on_run_done(
	PodEngine        *engine,
	guint             id,
	PodFilterOutcome  outcome,
	gpointer          user_data
){
	PodRun *run = user_data;

	(void)engine;
	(void)id;

	run_over(run, outcome);
	run_unref(run);
}

/*
 * Ends @self without the rules that are left.  Their verdicts are closed
 * first: what a handler still does while it is being cancelled is too late.
 * A handler that waits in a main loop is not ended by this, only told; the
 * message does not wait for it, unless it is underneath us.
 */
static void
request_give_up(
	LcPodFilter *self,
	const gchar *why
){
	guint i;

	if (self->ended || self->given_up)
		return;

	request_ref(self);
	self->given_up = TRUE;
	self->why = why;
	request_close(self);

	for (i = 0; i < self->runs->len; i++) {
		PodRun *run = g_ptr_array_index(self->runs, i);

		if (!run->over && run->id != 0)
			pod_engine_cancel_filter(self->set->engine, run->id);
	}
	if (!self->ended && !self->dispatching)
		request_end(self);
	request_unref(self);
}

/* ── The deadline and the breaker ────────────────────────────────── */

/*
 * A rule whose far end is gone would cost every message its deadline, and a
 * sender whose texts keep a good rule busy must not cost anybody else
 * theirs.  So deadlines are counted for each session, and for all of them
 * only when they came from several: three in a row, each of which began
 * after the one before it was over, with no answer in between.  Nobody is
 * waited for then until the pause is over.
 *
 * After a session's own pause one message of it is tried.  After that of all
 * one of each session is, so that whoever has a slow one first does not have
 * the only trial.  An answer to any of them ends it.  Another pause takes
 * what the first did, three in a row from several sessions: if one were
 * enough, one slow message a minute and a half would keep everybody out.
 * Only where a handler is waited for inside the engine it is enough, since
 * each holds the whole agent.  A session that had part in one pause does not
 * count for another, until it had no deadline for ten: three rooms of
 * somebody's are not to bring it about again and again, and an answer does
 * not change that, since they can have one whenever they like.  They have
 * pauses of their own.
 *
 * Messages and replies are counted apart: they have other rules.
 */

static Breaker *
breaker_of(LcPodFilter *self, gboolean create)
{
	GHashTable *table = self->set->sessions[self->kind];
	Breaker *one = g_hash_table_lookup(table, self->session);

	if (one == NULL && create) {
		one = g_new0(Breaker, 1);
		g_hash_table_insert(table, g_strdup(self->session), one);
	}
	return one;
}

/* Everybody's is closed, and its count begins again. */
static void
breaker_close_all(
	LcPodFilters    *self,
	LcPodFilterKind  kind
){
	memset(&self->all[kind], 0, sizeof self->all[kind]);
	g_hash_table_remove_all(self->causes[kind]);
}

/* How long a deadline is remembered: ten pauses. */
static gint64
breaker_memory(const LcPodFilters *self)
{
	return 10 * MAX(self->pause_us, PAUSE_US / 10);
}

/* What was counted so long ago says nothing about now. */
static gboolean
breaker_is_old(
	LcPodFilters  *self,
	const Breaker *one,
	gint64         now
){
	return one->trial == NULL && now >= one->blamed_until &&
	       now - MAX(one->struck_at, one->open_until) >
	           breaker_memory(self);
}

/* Nor does a pause of all: with nobody there to end it, it would be one
 * message of a session at a time for good. */
static void
breaker_forget_old(
	LcPodFilters    *self,
	LcPodFilterKind  kind,
	gint64           now
){
	if (!breaker_is_old(self, &self->all[kind], now))
		return;
	self->all_open[kind] = FALSE;
	breaker_close_all(self, kind);
}

/* Counts a deadline of a wait that began at @began; one that overlaps with
 * the last is the same. */
static void
breaker_strike(
	Breaker *one,
	gint64   began,
	gint64   now
){
	if (one->struck_at != 0 && began < one->struck_at)
		return;
	one->struck_at = now;
	one->strikes = MIN(one->strikes + 1, DEADLINES_MAX);
}

/* @self had its time, and its rules have not ended. */
static void
breaker_deadline(LcPodFilter *self)
{
	LcPodFilters *set = self->set;
	Breaker *all = &set->all[self->kind];
	GHashTable *causes = set->causes[self->kind];
	gint64 now = filters_now(set);
	gboolean inside = set->blind || self->dispatching;
	Breaker *own;
	GHashTableIter iter;
	gpointer name;
	gpointer value;

	g_hash_table_iter_init(&iter, set->sessions[self->kind]);
	while (g_hash_table_iter_next(&iter, NULL, &value))
		if (breaker_is_old(set, value, now))
			g_hash_table_iter_remove(&iter);

	/*
	 * The deadline runs from the message's arrival, so a rule that began
	 * late for want of a place has had less than its time, and that says
	 * nothing about it.  Unless nobody of the session has had an answer
	 * for as long as that: in a busy room all begin late.
	 */
	own = breaker_of(self, self->at_once);
	if (own == NULL ||
	    (!self->at_once && now - own->struck_at <
	                       (gint64)self->rules.deadline_ms * 1000))
		return;

	breaker_strike(own, self->started_at, now);
	if (own->strikes >= DEADLINES_MAX)
		own->open_until = now + set->pause_us;

	breaker_forget_old(set, self->kind, now);
	if (now < own->blamed_until) {
		own->blamed_until = now + breaker_memory(set);
		return;
	}

	g_hash_table_add(causes, g_strdup(self->session));
	breaker_strike(all, self->started_at, now);
	if (all->strikes < DEADLINES_MAX ||
	    g_hash_table_size(causes) < SESSIONS_MIN)
		return;

	if (!set->all_open[self->kind])
		g_message("LcPodomation: no rule on %s has finished in time "
		          "lately, for %u conversations: none is waited for "
		          "for %" G_GINT64_FORMAT " s",
		          self->kind == LC_POD_FILTER_INBOUND
		              ? "messages" : "replies",
		          g_hash_table_size(causes),
		          set->pause_us / G_USEC_PER_SEC);
	set->all_open[self->kind] = TRUE;
	all->open_until = now + set->pause_us;
	g_hash_table_iter_init(&iter, causes);
	while (g_hash_table_iter_next(&iter, &name, NULL)) {
		Breaker *one = g_hash_table_lookup(set->sessions[self->kind], name);

		if (one != NULL)
			one->blamed_until = now + breaker_memory(set);
	}
	if (inside) {
		all->strikes = DEADLINES_MAX - 1;
	} else {
		all->strikes = 0;
		g_hash_table_remove_all(causes);
	}
}

/* @self had an answer: whoever gives them is there. */
static void
breaker_answer(LcPodFilter *self)
{
	LcPodFilters *set = self->set;
	Breaker *own = breaker_of(self, FALSE);
	gint64 now = filters_now(set);

	if (own != NULL && now < own->blamed_until) {
		own->strikes = 0;
		own->open_until = 0;
		own->struck_at = now;
	} else {
		g_hash_table_remove(set->sessions[self->kind], self->session);
	}
	set->all_open[self->kind] = FALSE;
	breaker_close_all(set, self->kind);
	/* One that is waited for already says nothing against that. */
	set->all[self->kind].struck_at = now;
	set->blind = FALSE;
}

/* @self is over, however: if it was one that is tried, another may be. */
static void
breaker_forget(LcPodFilter *self)
{
	Breaker *own = breaker_of(self, FALSE);

	if (own != NULL && own->trial == self)
		own->trial = NULL;
}

static gboolean
same_queue(
	const LcPodFilter *one,
	const LcPodFilter *other
){
	return one->kind == other->kind &&
	       g_strcmp0(one->session, other->session) == 0;
}

/* Whether another one of @self's session is waited for. */
static gboolean
session_is_tried(const LcPodFilter *self)
{
	guint i;

	for (i = 0; i < self->set->active->len; i++) {
		const LcPodFilter *other =
			g_ptr_array_index(self->set->active, i);

		if (other != self && other->waited && same_queue(other, self))
			return TRUE;
	}
	return FALSE;
}

/*
 * Whether @self, whose rules wait, is waited for.  After a pause one message
 * of a session is: of the one whose pause it was, or of each.  Their number
 * is that of the places.
 */
static gboolean
breaker_admits(LcPodFilter *self)
{
	LcPodFilters *set = self->set;
	Breaker *own = breaker_of(self, FALSE);
	gint64 now = filters_now(set);
	gboolean own_open = own != NULL && own->strikes >= DEADLINES_MAX &&
		!breaker_is_old(set, own, now);

	breaker_forget_old(set, self->kind, now);
	if (own_open && (now < own->open_until ||
	                 (own->trial != NULL && own->trial != self)))
		return FALSE;
	if (set->all_open[self->kind] &&
	    (now < set->all[self->kind].open_until || session_is_tried(self)))
		return FALSE;
	if (own_open)
		own->trial = self;
	return TRUE;
}

static gboolean
on_deadline(gpointer user_data)
{
	LcPodFilter *self = user_data;

	g_clear_pointer(&self->deadline, g_source_unref);

	/* One that never got a place says nothing about its own rules. */
	if (self->waited || self->dispatching) {
		breaker_deadline(self);
		if (self->dispatching)
			self->set->blind = TRUE;
	}
	request_give_up(self, "its rules did not finish in time");
	return G_SOURCE_REMOVE;
}

static void
request_arm(LcPodFilter *self)
{
	self->due = filters_now(self->set) +
		(gint64)self->rules.deadline_ms * 1000;
	if (self->set->by_hand != 0)
		return;

	self->deadline = g_timeout_source_new(self->rules.deadline_ms);
	g_source_set_callback(self->deadline, on_deadline, request_ref(self),
	                      request_unref);
	g_source_attach(self->deadline, self->set->context);
}

/* ── Its start ───────────────────────────────────────────────────── */

/*
 * The pods made from our template that may have a rule for the event, asked
 * of the engine each time: a reload makes new ones.  @broken is set when one
 * of them has no source, so that nobody can say what it would have done, or
 * when one that had a rule at the start is not there: a host that reloads
 * its engine replaces every rule by its own, and ours are gone with that.
 */
static GPtrArray *
sources_with_rules(
	LcPodFilters    *self,
	LcPodFilterKind  kind,
	gboolean        *broken
){
	GPtrArray *sources = g_ptr_array_new_with_free_func(g_object_unref);
	GPtrArray *pods = pod_engine_get_pods(self->engine);
	guint i;

	*broken = pods == NULL;
	for (i = 0; pods != NULL && i < pods->len; i++) {
		PodPod *pod = g_ptr_array_index(pods, i);
		PodModule *source = pod_pod_get_source(pod);

		if (source == NULL) {
			if (g_strcmp0(pod_pod_get_source_module_name(pod),
			              "lc_event") == 0)
				*broken = TRUE;
			continue;
		}
		if (!LC_IS_POD_MODULE(source) ||
		    lc_pod_module_get_root(LC_POD_MODULE(source)) != self->module)
			continue;
		if (pod_engine_has_rules_for(self->engine,
		                             POD_EVENT_SOURCE(source),
		                             event_names[kind]))
			g_ptr_array_add(sources, g_object_ref(source));
	}
	for (i = 0; !*broken && i < self->expected[kind]->len; i++) {
		PodPod *pod = pod_engine_get_pod(self->engine,
			g_ptr_array_index(self->expected[kind], i));
		PodModule *source = pod != NULL ? pod_pod_get_source(pod) : NULL;

		*broken = !LC_IS_POD_MODULE(source) ||
			lc_pod_module_get_root(LC_POD_MODULE(source)) !=
				self->module;
	}
	return sources;
}

/* The same fields in a variant of its own. */
static GVariant *
fields_copy(GVariant *fields)
{
	GVariantBuilder builder;
	GVariantIter iter;
	GVariant *entry;

	g_variant_builder_init(&builder, G_VARIANT_TYPE_VARDICT);
	g_variant_iter_init(&iter, fields);
	while ((entry = g_variant_iter_next_value(&iter)) != NULL) {
		g_variant_builder_add_value(&builder, entry);
		g_variant_unref(entry);
	}
	return g_variant_ref_sink(g_variant_builder_end(&builder));
}

/* Asks one pod about @self. */
static void
request_ask(
	LcPodFilter    *self,
	PodEventSource *source
){
	PodFilterOutcome outcome = POD_FILTER_SKIPPED;
	PodRun *run = g_new0(PodRun, 1);

	/* Three: the message's, the engine's until it calls back, and ours,
	 * since the engine writes run->id while it is in there. */
	run->refs = 3;
	run->set = filters_ref(self->set);
	run->request = self;
	run->kind = self->kind;
	run->data = fields_copy(self->fields);
	g_ptr_array_add(self->runs, run);
	self->left++;
	self->set->places[self->kind]++;
	lc_pod_verdict_open(run->data, self->ctx);

	if (pod_engine_dispatch_filter(self->set->engine, source,
	                               event_names[self->kind], run->data,
	                               &run->id, &outcome, on_run_done, run)) {
		run_over(run, outcome);
		run_unref(run);
	}
	run_unref(run);
}

static gboolean
on_loop_in_there(gpointer user_data)
{
	((LcPodFilter *)user_data)->looped = TRUE;
	return G_SOURCE_REMOVE;
}

/*
 * Runs the rules for @self, which is on no list.  When this returns it has
 * ended, or it is waiting for an answer; with @no_wait, which says why it
 * cannot do that, it has ended.
 */
static void
request_start(
	LcPodFilter *self,
	const gchar *no_wait
){
	LcPodFilters *set = self->set;
	g_autoptr(GPtrArray) sources = NULL;
	g_autoptr(GSource) inside = NULL;
	gboolean broken = FALSE;
	guint i;

	request_ref(self);
	g_ptr_array_add(set->active, request_ref(self));
	sources = sources_with_rules(set, self->kind, &broken);
	if (broken)
		self->worst = POD_FILTER_SKIPPED;

	/*
	 * Where handlers are waited for inside the engine nothing can be given
	 * up at once, so while the breaker is open it is not asked at all.
	 */
	if (no_wait == NULL && set->blind && !breaker_admits(self)) {
		request_give_up(self, "its rules have not finished in time "
		                "lately");
		request_unref(self);
		return;
	}
	self->started_at = filters_now(set);

	/* Whether it is a loop of the engine's that waits in there is seen by its
	 * running this.  A message no rule waits for says nothing about them. */
	if (set->blind) {
		inside = g_idle_source_new();
		g_source_set_priority(inside, G_PRIORITY_HIGH);
		g_source_set_callback(inside, on_loop_in_there, self, NULL);
		g_source_attach(inside, set->context);
	}

	self->dispatching = TRUE;
	set->on_stack++;
	for (i = 0; i < sources->len && !self->given_up; i++)
		request_ask(self, g_ptr_array_index(sources, i));
	set->on_stack--;
	self->dispatching = FALSE;
	if (inside != NULL)
		g_source_destroy(inside);

	if (self->left == 0 || self->given_up) {
		request_end(self);
	} else if (no_wait != NULL) {
		request_give_up(self, no_wait);
	} else {
		self->waited = TRUE;
		if (!breaker_admits(self))
			request_give_up(self, "its rules have not finished in time "
			                "lately");
	}
	filters_schedule(set);
	request_unref(self);
}

/* ── Places ──────────────────────────────────────────────────────── */

/* How many places @self's session has now, for the same kind. */
static guint
session_taken(const LcPodFilter *self)
{
	guint taken = 0;
	guint i;

	for (i = 0; i < self->set->active->len; i++) {
		const LcPodFilter *other =
			g_ptr_array_index(self->set->active, i);

		if (same_queue(other, self))
			taken += other->left;
	}
	return taken;
}

/*
 * Whether @self may start: nobody waits inside the engine, there is a place,
 * and none of its session came before it.  A message that needs more places
 * than there are for it starts when none of them is taken.
 */
static gboolean
request_may_start(LcPodFilter *self)
{
	LcPodFilters *set = self->set;
	guint same = set->places[self->kind];
	guint all = set->places[LC_POD_FILTER_INBOUND] +
		set->places[LC_POD_FILTER_OUTBOUND];
	guint taken;
	GList *l;

	if (set->on_stack > 0 ||
	    (same > 0 && same + self->n_sources > kind_places[self->kind]) ||
	    (all > 0 && all + self->n_sources > PLACES_ALL))
		return FALSE;

	for (l = waiting_of(self) > 0 ? set->waiting.head : NULL;
	     l != NULL && l->data != self; l = l->next)
		if (same_queue(l->data, self))
			return FALSE;
	taken = session_taken(self);
	return taken == 0 ||
	       taken + self->n_sources <= session_places[self->kind];
}

/*
 * Whether @self may wait for a place.  When there is no room for more, the
 * session with the most in it gives up its last one for a session that will
 * still have fewer: so one that has none gets in, and nobody is kept out by
 * what a few others have sent.  Where each has one it is full for everybody
 * else.
 */
static gboolean
request_may_wait(LcPodFilter *self)
{
	LcPodFilters *set = self->set;
	guint own = waiting_of(self);
	guint most = 0;
	GHashTableIter iter;
	gpointer n;
	GList *l;

	if (self->kind == LC_POD_FILTER_OUTBOUND)
		return TRUE;

	if (own >= WAITING_SESSION)
		return FALSE;
	if (set->all_waiting[self->kind] < WAITING_ALL)
		return TRUE;

	g_hash_table_iter_init(&iter, set->n_waiting[self->kind]);
	while (g_hash_table_iter_next(&iter, NULL, &n))
		most = MAX(most, GPOINTER_TO_UINT(n));
	if (most <= own + 1)
		return FALSE;

	for (l = set->waiting.tail; l != NULL; l = l->prev) {
		LcPodFilter *last = l->data;

		if (last->kind == self->kind && waiting_of(last) == most) {
			request_give_up(last, TOO_MANY);
			break;
		}
	}
	return TRUE;
}

/* ── From the main context ───────────────────────────────────────── */

/* One thing each time: a message told of, or else one started. */
static gboolean
on_pump(gpointer user_data)
{
	LcPodFilters *self = user_data;
	LcPodFilter *request;
	GList *l;

	g_clear_pointer(&self->pump, g_source_unref);

	/* Called from a loop a handler waits in: when that is done, then. */
	if (self->on_stack > 0)
		return G_SOURCE_REMOVE;

	filters_ref(self);
	g_main_context_push_thread_default(self->context);

	request = g_queue_pop_head(&self->finished);
	if (request != NULL) {
		LcPodFilterDone done = request->done;

		request->done = NULL;
		filters_schedule(self);
		done(request->verdict, request->body, request->user_data);
		request_unref(request);
	} else {
		GList *first = NULL;

		/* One of a session that has none on its way goes before one that
		 * came earlier, of a session that has. */
		for (l = self->waiting.head; l != NULL; l = l->next) {
			if (!request_may_start(l->data))
				continue;
			if (session_taken(l->data) == 0)
				break;
			if (first == NULL)
				first = l;
		}
		if (l == NULL)
			l = first;
		if (l != NULL) {
			request = l->data;
			waiting_remove(self, request);
			request_start(request, NULL);
			request_unref(request);
			filters_schedule(self);
		}
	}

	g_main_context_pop_thread_default(self->context);
	filters_unref(self);
	return G_SOURCE_REMOVE;
}

static void
filters_schedule(LcPodFilters *self)
{
	if (self->pump != NULL || self->on_stack > 0 ||
	    (g_queue_is_empty(&self->finished) &&
	     g_queue_is_empty(&self->waiting)))
		return;

	self->pump = g_idle_source_new();
	g_source_set_priority(self->pump, G_PRIORITY_DEFAULT);
	g_source_set_callback(self->pump, on_pump, filters_ref(self),
	                      (GDestroyNotify)filters_unref);
	g_source_attach(self->pump, self->context);
}

/* ── For lc-podomation.c ─────────────────────────────────────────── */

LcPodFilters *
lc_pod_filters_new(
	PodEngine    *engine,
	LcPodModule  *module,
	GMainContext *context
){
	LcPodFilters *self = g_new0(LcPodFilters, 1);
	GPtrArray *pods = pod_engine_get_pods(engine);
	guint kind;
	guint i;

	self->refs = 1;
	self->engine = g_object_ref(engine);
	self->module = g_object_ref(module);
	self->context = g_main_context_ref(context != NULL
		? context : g_main_context_default());
	self->active = g_ptr_array_new_with_free_func(request_unref);
	g_queue_init(&self->waiting);
	g_queue_init(&self->finished);
	self->pause_us = PAUSE_US;

	for (kind = 0; kind < G_N_ELEMENTS(self->expected); kind++) {
		self->n_waiting[kind] = g_hash_table_new_full(
			g_str_hash, g_str_equal, g_free, NULL);
		self->sessions[kind] = g_hash_table_new_full(
			g_str_hash, g_str_equal, g_free, g_free);
		self->causes[kind] = g_hash_table_new_full(
			g_str_hash, g_str_equal, g_free, NULL);
		self->expected[kind] = g_ptr_array_new_with_free_func(g_free);
		for (i = 0; pods != NULL && i < pods->len; i++) {
			PodPod *pod = g_ptr_array_index(pods, i);
			PodModule *source = pod_pod_get_source(pod);

			if (LC_IS_POD_MODULE(source) &&
			    lc_pod_module_get_root(LC_POD_MODULE(source)) ==
			        module &&
			    pod_engine_has_rules_for(engine,
			                             POD_EVENT_SOURCE(source),
			                             event_names[kind]))
				g_ptr_array_add(self->expected[kind],
				                g_strdup(pod_pod_get_name(pod)));
		}
	}
	return self;
}

guint
lc_pod_filters_stop(LcPodFilters *self)
{
	g_autoptr(GPtrArray) all = g_ptr_array_new_with_free_func(
		request_unref);
	GList *l;
	guint i;
	guint n;

	self->stopped = TRUE;
	for (i = 0; i < self->active->len; i++)
		g_ptr_array_add(all,
			request_ref(g_ptr_array_index(self->active, i)));
	for (l = self->waiting.head; l != NULL; l = l->next)
		g_ptr_array_add(all, request_ref(l->data));
	for (i = 0; i < all->len; i++)
		request_give_up(g_ptr_array_index(all, i),
		                "the rules were stopped");
	n = all->len;
	filters_unref(self);
	return n;
}

void
lc_pod_filters_set_pause(
	LcPodFilters *self,
	gint64        pause_us
){
	self->pause_us = pause_us;
}

void
lc_pod_filters_advance(
	LcPodFilters *self,
	gint64        us
){
	gint64 till = filters_now(self) + us;

	self->by_hand = till - us;
	for (;;) {
		LcPodFilter *next = NULL;
		GList *l;
		guint i;

		for (i = 0; i < self->active->len; i++) {
			LcPodFilter *one = g_ptr_array_index(self->active, i);

			if (!one->given_up && (next == NULL || one->due < next->due))
				next = one;
		}
		for (l = self->waiting.head; l != NULL; l = l->next)
			if (next == NULL || ((LcPodFilter *)l->data)->due < next->due)
				next = l->data;
		if (next == NULL || next->due > till)
			break;

		self->by_hand = MAX(self->by_hand, next->due);
		request_ref(next);
		on_deadline(next);
		request_unref(next);
	}
	self->by_hand = till;
}

gboolean
lc_pod_filters_needed(
	LcPodFilters    *self,
	LcPodFilterKind  kind
){
	g_autoptr(GPtrArray) sources = NULL;
	gboolean broken;

	sources = sources_with_rules(self, kind, &broken);
	return broken || sources->len > 0;
}

gboolean
lc_pod_filters_begin(
	LcPodFilters           *self,
	LcPodFilterKind         kind,
	const gchar            *session,
	GVariant               *fields,
	const LcPodFilterRules *rules,
	LcPodFilter           **request,
	LcPodFilterVerdict     *verdict,
	gchar                 **body,
	LcPodFilterDone         done,
	gpointer                user_data
){
	g_autoptr(GVariant) sunk = g_variant_ref_sink(fields);
	g_autoptr(GPtrArray) sources = NULL;
	LcPodFilter *one;
	gboolean broken;

	*body = NULL;
	*verdict = LC_POD_FILTER_PASS;
	if (request != NULL)
		*request = NULL;
	sources = sources_with_rules(self, kind, &broken);
	if (sources->len == 0 && !broken)
		return TRUE;

	one = g_new0(LcPodFilter, 1);
	one->refs = 1;
	one->set = filters_ref(self);
	one->kind = kind;
	one->session = g_strdup(session != NULL ? session : "");
	one->fields = g_steal_pointer(&sunk);
	one->rules = *rules;
	one->user_data = user_data;
	one->ctx = lc_pod_intercept_ctx_new();
	one->runs = g_ptr_array_new_with_free_func(run_unref);
	one->n_sources = sources->len;
	one->worst = POD_FILTER_RAN;

	if (request == NULL) {
		/* One that cannot wait goes on top of nothing either. */
		if (self->stopped || self->on_stack > 0)
			one->worst = POD_FILTER_SKIPPED;
		else
			request_start(one, "a rule waits for an answer, and this "
			              "message cannot wait");
	} else if (self->stopped) {
		one->why = "the rules were stopped";
		one->worst = POD_FILTER_SKIPPED;
	} else if (!request_may_start(one) && !request_may_wait(one)) {
		/* The engine has places beside ours, and rules that end at once
		 * give theirs back at once.  Not before one that came earlier,
		 * and not where the whole agent would wait for them. */
		if (self->on_stack == 0 && !self->blind && waiting_of(one) == 0) {
			request_start(one, TOO_MANY);
		} else {
			one->why = TOO_MANY;
			one->worst = POD_FILTER_SKIPPED;
		}
	} else {
		*request = one;
		request_arm(one);
		one->at_once = request_may_start(one);
		if (one->at_once)
			request_start(one, NULL);
		else
			waiting_push(self, one);

		if (!one->ended) {
			one->done = done;
			/* The caller's until @done or a cancel: the lists' own
			 * keep it, so that is no reference of its own. */
			request_unref(one);
			return FALSE;
		}
		*request = NULL;
	}

	if (!one->ended) {
		one->ended = TRUE;
		request_settle(one);
	}
	*verdict = one->verdict;
	*body = g_steal_pointer(&one->body);
	request_unref(one);
	return TRUE;
}

void
lc_pod_filter_cancel(
	LcPodFilter         *self,
	LcPodFilterVerdict  *verdict,
	gchar              **body
){
	LcPodFilters *set = self->set;

	request_ref(self);
	self->done = NULL;
	self->cancelled = TRUE;
	if (g_queue_remove(&set->finished, self))
		request_unref(self);
	request_give_up(self, "it was given up");

	/* Underneath us it ends when the engine returns, and nothing can be
	 * added to what its rules have said. */
	if (!self->ended)
		request_settle(self);
	if (verdict != NULL)
		*verdict = self->verdict;
	if (body != NULL)
		*body = g_steal_pointer(&self->body);
	request_unref(self);
}
