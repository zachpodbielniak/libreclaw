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
 * its replies: four together, and one of those is never to be had by
 * whoever writes to the agent, or a room could keep it from answering.
 */
static const guint session_places[] = { 3, 1 };

/* The engine has 64 for everybody; what is left is for the host's own. */
#define PLACES          (48)

/* Messages that wait for a place, of one session and of all. */
#define WAITING_SESSION (32)
#define WAITING_ALL     (256)

/* Deadlines in a row before the next one is not waited for, and for how
 * long that stays so. */
#define DEADLINES_MAX   (3)
#define PAUSE_US        (60 * G_USEC_PER_SEC)

#define LOG_INTERVAL_US (60 * G_USEC_PER_SEC)

struct _LcPodFilters {
	guint         refs;
	PodEngine    *engine;       /* owned */
	LcPodModule  *module;       /* owned: the template */
	GMainContext *context;      /* owned */
	gboolean      stopped;
	GPtrArray    *expected[2];  /* names of pods that had a rule at start */

	GPtrArray    *active;       /* LcPodFilter*, owned: rules running */
	GQueue        waiting;      /* LcPodFilter*, owned: for a place */
	GQueue        finished;     /* LcPodFilter*, owned: to be told of */
	guint         places;       /* dispatches the engine has of ours */
	guint         on_stack;     /* calls of the engine that have not returned */
	GSource      *pump;         /* owned */

	/* The breaker: deadlines in a row of messages whose rules waited */
	guint         deadlines;
	gint64        open_until;
	gint64        pause_us;
	LcPodFilter  *trial;        /* the one message that is waited for */
	gboolean      blind;        /* a deadline passed inside the engine */

	/* What the log last said */
	gint64        logged_at;
	guint         left_out;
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
	GSource          *deadline;    /* owned */

	LcPodInterceptCtx *ctx;        /* owned: what its rules decided */
	GPtrArray        *runs;        /* PodRun*, owned */
	guint             left;        /* of them not over */
	guint             n_sources;   /* places it takes */
	PodFilterOutcome  worst;
	gboolean          dispatching; /* request_start() is on the stack */
	gboolean          waited;      /* its rules did not end at once */
	gboolean          given_up;
	gboolean          cancelled;   /* by its owner, who says what of it */
	gboolean          ended;
	const gchar      *why;         /* static: why it was not filtered */

	LcPodFilterVerdict verdict;
	gchar            *body;
};

/* One pod asked about one message. */
typedef struct {
	guint         refs;
	LcPodFilters *set;      /* owned */
	LcPodFilter  *request;  /* borrowed; NULL once that is gone */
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

/* ── Its end ─────────────────────────────────────────────────────── */

/* At most one line a minute, without a word of any message. */
static void
log_unfiltered(
	LcPodFilters *self,
	LcPodFilter  *request
){
	gint64 now = g_get_monotonic_time();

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
 * kept: a redaction is not undone because a later rule was slow.
 */
static void
request_settle(LcPodFilter *self)
{
	gboolean ran = !self->given_up && self->left == 0 &&
	               self->worst == POD_FILTER_RAN;

	if (self->ctx->verdict == LC_POD_VERDICT_BLOCK) {
		self->verdict = LC_POD_FILTER_BLOCK;
		g_info("Podomation blocked %s: %s",
		       self->kind == LC_POD_FILTER_INBOUND
		           ? "an inbound message" : "a reply",
		       self->ctx->block_reason != NULL
		           ? self->ctx->block_reason : "(no reason)");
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

	/* An answer came, whatever it was: whoever gives them is there. */
	if (self->waited && !self->given_up &&
	    self->worst != POD_FILTER_ABORTED) {
		set->deadlines = 0;
		set->blind = FALSE;
	}
	if (set->trial == self)
		set->trial = NULL;

	request_settle(self);
	if (self->done != NULL)
		g_queue_push_tail(&set->finished, request_ref(self));
	if (g_queue_remove(&set->waiting, self))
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
	run->set->places--;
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

static gboolean
breaker_is_open(LcPodFilters *self)
{
	return self->deadlines >= DEADLINES_MAX &&
	       (self->trial != NULL ||
	        g_get_monotonic_time() < self->open_until);
}

static gboolean
on_deadline(gpointer user_data)
{
	LcPodFilter *self = user_data;
	LcPodFilters *set = self->set;

	g_clear_pointer(&self->deadline, g_source_unref);

	/* One that never got a place says nothing about its own rules. */
	if (self->waited || self->dispatching) {
		if (++set->deadlines >= DEADLINES_MAX) {
			set->deadlines = DEADLINES_MAX;
			set->open_until = g_get_monotonic_time() + set->pause_us;
		}
		if (self->dispatching)
			set->blind = TRUE;
	}
	request_give_up(self, "its rules did not finish in time");
	return G_SOURCE_REMOVE;
}

static void
request_arm(LcPodFilter *self)
{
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
	run->data = fields_copy(self->fields);
	g_ptr_array_add(self->runs, run);
	self->left++;
	self->set->places++;
	lc_pod_verdict_open(run->data, self->ctx);

	if (pod_engine_dispatch_filter(self->set->engine, source,
	                               event_names[self->kind], run->data,
	                               &run->id, &outcome, on_run_done, run)) {
		run_over(run, outcome);
		run_unref(run);
	}
	run_unref(run);
}

/*
 * Runs the rules for @self, which is on no list.  When this returns it has
 * ended, or it is waiting for an answer.
 */
static void
request_start(
	LcPodFilter *self,
	gboolean     can_wait
){
	LcPodFilters *set = self->set;
	g_autoptr(GPtrArray) sources = NULL;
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
	if (can_wait && set->blind && set->deadlines >= DEADLINES_MAX) {
		if (breaker_is_open(set)) {
			request_give_up(self, "its rules have not finished in time "
			                "lately");
			request_unref(self);
			return;
		}
		set->trial = self;
	}

	self->dispatching = TRUE;
	set->on_stack++;
	for (i = 0; i < sources->len && !self->given_up; i++)
		request_ask(self, g_ptr_array_index(sources, i));
	set->on_stack--;
	self->dispatching = FALSE;

	if (self->left == 0 || self->given_up) {
		request_end(self);
	} else if (!can_wait) {
		request_give_up(self, "a rule waits for an answer, and this "
		                "message cannot wait");
	} else {
		self->waited = TRUE;
		if (breaker_is_open(set))
			request_give_up(self, "its rules have not finished in time "
			                "lately");
		else if (set->deadlines >= DEADLINES_MAX)
			set->trial = self;
	}
	filters_schedule(set);
	request_unref(self);
}

/* ── Places ──────────────────────────────────────────────────────── */

static gboolean
same_queue(
	const LcPodFilter *one,
	const LcPodFilter *other
){
	return one->kind == other->kind &&
	       g_strcmp0(one->session, other->session) == 0;
}

/*
 * Whether @self may start: nobody waits inside the engine, there is a place,
 * and none of its session came before it.  A message that needs more places
 * than its session has starts when that has none on its way.
 */
static gboolean
request_may_start(LcPodFilter *self)
{
	LcPodFilters *set = self->set;
	guint taken = 0;
	GList *l;
	guint i;

	if (set->on_stack > 0 ||
	    (set->places > 0 && set->places + self->n_sources > PLACES))
		return FALSE;

	for (l = set->waiting.head; l != NULL && l->data != self; l = l->next)
		if (same_queue(l->data, self))
			return FALSE;
	for (i = 0; i < set->active->len; i++) {
		LcPodFilter *other = g_ptr_array_index(set->active, i);

		if (same_queue(other, self))
			taken += other->left;
	}
	return taken == 0 ||
	       taken + self->n_sources <= session_places[self->kind];
}

/* Whether another message of @self's session may wait for a place. */
static gboolean
request_may_wait(LcPodFilter *self)
{
	guint n = 0;
	GList *l;

	for (l = self->set->waiting.head; l != NULL; l = l->next)
		if (same_queue(l->data, self))
			n++;
	return n < WAITING_SESSION &&
	       g_queue_get_length(&self->set->waiting) < WAITING_ALL;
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
		for (l = self->waiting.head; l != NULL; l = l->next)
			if (request_may_start(l->data))
				break;
		if (l != NULL) {
			request = l->data;
			g_queue_delete_link(&self->waiting, l);
			request_start(request, TRUE);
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
			request_start(one, FALSE);
	} else if (self->stopped) {
		one->why = "the rules were stopped";
		one->worst = POD_FILTER_SKIPPED;
	} else if (!request_may_start(one) && !request_may_wait(one)) {
		one->why = "too many wait for their rules already";
		one->worst = POD_FILTER_SKIPPED;
	} else {
		*request = one;
		request_arm(one);
		if (request_may_start(one))
			request_start(one, TRUE);
		else
			g_queue_push_tail(&self->waiting, request_ref(one));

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
