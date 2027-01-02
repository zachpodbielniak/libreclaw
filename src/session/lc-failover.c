/*
 * lc-failover.c - Limit failover: an ordered list of backends to continue on
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"
#include "session/lc-failover.h"
#include "config/lc-provider-resolve.h"

#include <string.h>

/*
 * Backoffs for a hold whose reset nobody named, in seconds.  Each is the
 * first wait; a refusal in a row doubles it, up to HOLD_CAP_SECONDS.
 *
 * A usage limit with no stated reset is held for an hour because that is
 * the shortest window any subscription resets on, and probing sooner
 * spends a turn per probe learning nothing.  A rate limit is the
 * opposite case -- it clears in seconds to minutes -- and a sign-out
 * clears when somebody logs in, which nobody can predict, so it is
 * probed on a middling interval that backs off while nobody does.
 */
#define HOLD_USAGE_SECONDS        3600
#define HOLD_RATE_SECONDS           60
#define HOLD_SIGNED_OUT_SECONDS    300
#define HOLD_UNAVAILABLE_SECONDS   120
#define HOLD_CAP_SECONDS         14400

/*
 * The longest a stated reset is believed, per reason (VENTURE #890).
 * The reset is read from the refusal's text, and for a CLI that text
 * can carry the end of the model's own output -- a quoted page, a
 * prompt-injected "try again in 3000 days" -- so believing it whole
 * held the primary for years and sent every turn to the fallback.  A
 * usage limit can honestly be a week away (subscriptions reset weekly),
 * so it gets a week and a day; nothing else is ever longer than the
 * backoff cap.  Past the cap the entry is probed again, as a backoff
 * would be, and a real limit simply holds it again.
 */
#define HOLD_STATED_USAGE_MAX_SECONDS  (8 * 24 * 3600)

/* Durations are read saturating at this: ten years is "for ever". */
#define DURATION_MAX_SECONDS  ((gint64)10 * 365 * 24 * 3600)

/* ------------------------------------------------------------------ */
/* Reasons                                                             */
/* ------------------------------------------------------------------ */

const gchar *
lc_failover_reason_to_string(LcFailoverReason reason)
{
    switch (reason) {
    case LC_FAILOVER_REASON_NONE:
        return "none";
    case LC_FAILOVER_REASON_USAGE_LIMIT:
        return "usage-limit";
    case LC_FAILOVER_REASON_RATE_LIMIT:
        return "rate-limit";
    case LC_FAILOVER_REASON_SIGNED_OUT:
        return "signed-out";
    case LC_FAILOVER_REASON_UNAVAILABLE:
        return "unavailable";
    }

    return "none";
}

const gchar *
lc_failover_reason_describe(LcFailoverReason reason)
{
    switch (reason) {
    case LC_FAILOVER_REASON_NONE:
        return "failed";
    case LC_FAILOVER_REASON_USAGE_LIMIT:
        return "hit its usage limit";
    case LC_FAILOVER_REASON_RATE_LIMIT:
        return "is rate limited";
    case LC_FAILOVER_REASON_SIGNED_OUT:
        return "is signed out";
    case LC_FAILOVER_REASON_UNAVAILABLE:
        return "is unavailable";
    }

    return "failed";
}

/*
 * A standalone number: "429" in "HTTP 429" or "(429)" but not in
 * "14290 tokens".  A status code in a CLI's error text has no fixed
 * punctuation around it, and a bare substring match on three digits
 * would classify half the token counts a CLI ever reports.
 */
static gboolean
has_status(const gchar *lower, const gchar *code)
{
    const gchar *at = lower;
    gsize len = strlen(code);

    while ((at = strstr(at, code)) != NULL) {
        gboolean before = (at == lower) || !g_ascii_isdigit(at[-1]);
        gboolean after = !g_ascii_isdigit(at[len]);

        if (before && after)
            return TRUE;

        at += len;
    }

    return FALSE;
}

static gboolean
has_any(const gchar *lower, const gchar * const *needles)
{
    guint i;

    for (i = 0; needles[i] != NULL; i++)
        if (strstr(lower, needles[i]) != NULL)
            return TRUE;

    return FALSE;
}

static const gchar * const USAGE_WORDS[] = {
    "usage limit", "session limit", "weekly limit", "monthly limit",
    "daily limit", "hit your limit", "reached your limit",
    "limit reached", "limit has been reached", "out of credits",
    "credit balance", "insufficient_quota", "insufficient quota",
    "exceeded your current quota", "quota exceeded", "plan limit",
    NULL
};

static const gchar * const RATE_WORDS[] = {
    "rate limit", "rate_limit", "ratelimit", "rate-limit",
    "too many requests", NULL
};

static const gchar * const SIGNED_OUT_WORDS[] = {
    "not logged in", "not signed in", "please log in", "please login",
    "/login", "login required", "log in again", "sign in again",
    "unauthorized", "unauthenticated", "not authenticated",
    "authentication failed", "authentication_error", "invalid api key",
    "invalid_api_key", "invalid x-api-key", "token has expired",
    "token expired", NULL
};

static const gchar * const UNAVAILABLE_WORDS[] = {
    "overloaded", "service unavailable", "temporarily unavailable",
    "server is busy", NULL
};

/*
 * The text, for the CLIs that report every refusal as an execution
 * failure.  Ordered from the most specific to the least: a usage-limit
 * message usually says "limit" and often "rate" too, and a 429 that
 * says "quota" is a usage limit wearing a rate limit's status.
 */
static LcFailoverReason
classify_text(const gchar *lower)
{
    if (has_any(lower, USAGE_WORDS))
        return LC_FAILOVER_REASON_USAGE_LIMIT;

    if (has_any(lower, RATE_WORDS) || has_status(lower, "429"))
        return LC_FAILOVER_REASON_RATE_LIMIT;

    if (has_any(lower, SIGNED_OUT_WORDS) || has_status(lower, "401"))
        return LC_FAILOVER_REASON_SIGNED_OUT;

    if (has_any(lower, UNAVAILABLE_WORDS) || has_status(lower, "503") ||
        has_status(lower, "529"))
        return LC_FAILOVER_REASON_UNAVAILABLE;

    return LC_FAILOVER_REASON_NONE;
}

LcFailoverReason
lc_failover_classify(const GError *error,
                     gint64        now,
                     gint64       *reset_out)
{
    g_autofree gchar *lower = NULL;
    LcFailoverReason reason = LC_FAILOVER_REASON_NONE;
    gint64 reset = 0;

    if (reset_out != NULL)
        *reset_out = 0;

    if (error == NULL || error->domain != AI_ERROR)
        return LC_FAILOVER_REASON_NONE;

    lower = g_ascii_strdown(error->message != NULL ? error->message : "", -1);

    switch ((AiError)error->code) {
    case AI_ERROR_SESSION_LIMIT:
    case AI_ERROR_INSUFFICIENT_QUOTA:
        reason = LC_FAILOVER_REASON_USAGE_LIMIT;
        break;

    case AI_ERROR_RATE_LIMITED:
        /*
         * ai-glib's own answer first.  Since v0.11.0 every CLI wrapper
         * classifies its limits itself (ai_cli_limit_classify()) and
         * already chose between a usage limit, a quota and a throttle
         * from the CLI's words -- which it then quotes, so its rate
         * limit can carry "quota" or "usage" in the quoted text and
         * the word test below would overrule it.  Its errors read
         * "<cli> is rate limited"; trust those.
         *
         * Anything else is an HTTP 429, where the status picked the
         * code and the body did not: a 429 that names a quota is a
         * usage limit, not a throttle.
         */
        if (strstr(lower, " is rate limited") != NULL)
            reason = LC_FAILOVER_REASON_RATE_LIMIT;
        else
            reason = has_any(lower, USAGE_WORDS)
                ? LC_FAILOVER_REASON_USAGE_LIMIT
                : LC_FAILOVER_REASON_RATE_LIMIT;
        break;

    case AI_ERROR_INVALID_API_KEY:
        reason = LC_FAILOVER_REASON_SIGNED_OUT;
        break;

    case AI_ERROR_SERVICE_UNAVAILABLE:
    case AI_ERROR_CLI_NOT_FOUND:
        reason = LC_FAILOVER_REASON_UNAVAILABLE;
        break;

    case AI_ERROR_CLI_EXECUTION:
    case AI_ERROR_CLI_PARSE_ERROR:
    case AI_ERROR_PERMISSION_DENIED:
    case AI_ERROR_SERVER_ERROR:
    case AI_ERROR_INVALID_RESPONSE:
    case AI_ERROR_UNKNOWN:
        /*
         * A 5xx only counts when its text says overloaded or
         * unavailable; a plain server error is transient and stays with
         * the model chain.  classify_text() never answers a bare 500.
         */
        reason = classify_text(lower);
        break;

    case AI_ERROR_NETWORK_ERROR:
    case AI_ERROR_TIMEOUT:
    case AI_ERROR_INVALID_REQUEST:
    case AI_ERROR_MODEL_NOT_FOUND:
    case AI_ERROR_CONTEXT_LENGTH_EXCEEDED:
    case AI_ERROR_CONTENT_FILTERED:
    case AI_ERROR_CANCELLED:
    case AI_ERROR_NOT_SUPPORTED:
    case AI_ERROR_CONFIGURATION_ERROR:
    case AI_ERROR_SERIALIZATION_ERROR:
    case AI_ERROR_STREAMING_ERROR:
    case AI_ERROR_TOOL_ERROR:
    /* About one answer, not the login or the service behind it. */
    case AI_ERROR_RESPONSE_TOO_LARGE:
    /* About one conversation, not the login: LcSession starts another. */
    case AI_ERROR_SESSION_NOT_FOUND:
        reason = LC_FAILOVER_REASON_NONE;
        break;
    }

    if (reason != LC_FAILOVER_REASON_NONE &&
        lc_failover_parse_reset(error->message, now, &reset) &&
        reset_out != NULL)
        *reset_out = reset;

    return reason;
}

/*
 * Seconds in a unit word, or 0 for a word that is not one.
 */
static gint64
unit_seconds(const gchar *word, gsize len)
{
    static const struct {
        const gchar *name;
        gint64       seconds;
    } units[] = {
        { "s", 1 }, { "sec", 1 }, { "secs", 1 }, { "second", 1 },
        { "seconds", 1 },
        { "m", 60 }, { "min", 60 }, { "mins", 60 }, { "minute", 60 },
        { "minutes", 60 },
        { "h", 3600 }, { "hr", 3600 }, { "hrs", 3600 }, { "hour", 3600 },
        { "hours", 3600 },
        { "d", 86400 }, { "day", 86400 }, { "days", 86400 },
    };
    guint i;

    for (i = 0; i < G_N_ELEMENTS(units); i++)
        if (strlen(units[i].name) == len &&
            g_ascii_strncasecmp(word, units[i].name, len) == 0)
            return units[i].seconds;

    return 0;
}

/*
 * "3h 20m", "45 seconds", "1 hour and 5 minutes", or a bare number,
 * which is seconds (an HTTP Retry-After).  Stops at the first word that
 * is neither a number nor a unit.
 */
static gint64
parse_duration(const gchar *at)
{
    gint64 total = 0;
    gboolean any = FALSE;

    for (;;) {
        gchar *end = NULL;
        guint64 value;
        const gchar *word;
        gsize len = 0;
        gint64 unit;

        while (*at == ' ' || *at == ',' || *at == ':')
            at++;

        if (g_ascii_strncasecmp(at, "and ", 4) == 0) {
            at += 4;
            continue;
        }

        if (!g_ascii_isdigit(*at))
            break;

        value = g_ascii_strtoull(at, &end, 10);
        at = end;

        /* saturate: value * unit and the running total must not wrap */
        if (value > (guint64)DURATION_MAX_SECONDS)
            value = (guint64)DURATION_MAX_SECONDS;

        /* A fraction is dropped rather than misread as a second number. */
        if (*at == '.') {
            at++;
            while (g_ascii_isdigit(*at))
                at++;
        }

        while (*at == ' ')
            at++;

        word = at;
        while (g_ascii_isalpha(at[len]))
            len++;

        unit = unit_seconds(word, len);
        if (unit == 0) {
            /* A bare number is seconds, but only as the whole answer. */
            if (!any)
                return (gint64)value;
            break;
        }

        if ((gint64)value > DURATION_MAX_SECONDS / unit)
            total = DURATION_MAX_SECONDS;
        else
            total += (gint64)value * unit;
        if (total > DURATION_MAX_SECONDS)
            total = DURATION_MAX_SECONDS;
        any = TRUE;
        at = word + len;
    }

    return total;
}

gboolean
lc_failover_parse_reset(const gchar *text,
                        gint64       now,
                        gint64      *reset_out)
{
    static const gchar * const relative[] = {
        "try again in", "retry after", "retry-after", "retry in",
        "resets in", "reset in", "available again in", "available in",
        NULL
    };
    g_autofree gchar *lower = NULL;
    gint64 reset = 0;
    guint i;

    if (text == NULL)
        return FALSE;

    /* ai-glib's own notice first: it is exact, the rest are prose. */
    if (ai_session_limit_notice_parse(text, &reset) && reset > now)
        goto found;

    if (ai_session_limit_parse_reset(text, now, &reset) && reset > now)
        goto found;

    lower = g_ascii_strdown(text, -1);

    for (i = 0; relative[i] != NULL; i++) {
        const gchar *at = strstr(lower, relative[i]);
        gint64 seconds;

        if (at == NULL)
            continue;

        seconds = parse_duration(at + strlen(relative[i]));
        if (seconds > 0) {
            reset = now + seconds;
            goto found;
        }
    }

    return FALSE;

found:
    if (reset_out != NULL)
        *reset_out = reset;

    return TRUE;
}

/* ------------------------------------------------------------------ */
/* LcFailoverEntry                                                     */
/* ------------------------------------------------------------------ */

struct _LcFailoverEntry {
    gchar    *provider;      /* normalised CLI type */
    gchar    *model;
    gchar    *config_dir;
    gboolean  pay_per_use;
};

G_DEFINE_BOXED_TYPE(LcFailoverEntry, lc_failover_entry,
                    lc_failover_entry_copy, lc_failover_entry_free)

LcFailoverEntry *
lc_failover_entry_new(const gchar *provider,
                      const gchar *model,
                      const gchar *config_dir,
                      gboolean     pay_per_use)
{
    LcFailoverEntry *entry = g_new0(LcFailoverEntry, 1);

    entry->provider = g_strdup(lc_provider_type_normalize(provider,
                                                          "fallback"));
    entry->model = (model != NULL && *model != '\0') ? g_strdup(model) : NULL;
    entry->config_dir = (config_dir != NULL && *config_dir != '\0')
        ? g_strdup(config_dir) : NULL;
    entry->pay_per_use = pay_per_use;

    return entry;
}

LcFailoverEntry *
lc_failover_entry_copy(const LcFailoverEntry *entry)
{
    LcFailoverEntry *copy;

    g_return_val_if_fail(entry != NULL, NULL);

    copy = g_new0(LcFailoverEntry, 1);
    copy->provider = g_strdup(entry->provider);
    copy->model = g_strdup(entry->model);
    copy->config_dir = g_strdup(entry->config_dir);
    copy->pay_per_use = entry->pay_per_use;

    return copy;
}

void
lc_failover_entry_free(LcFailoverEntry *entry)
{
    if (entry == NULL)
        return;

    g_free(entry->provider);
    g_free(entry->model);
    g_free(entry->config_dir);
    g_free(entry);
}

const gchar *
lc_failover_entry_get_provider(const LcFailoverEntry *entry)
{
    g_return_val_if_fail(entry != NULL, NULL);
    return entry->provider;
}

const gchar *
lc_failover_entry_get_model(const LcFailoverEntry *entry)
{
    g_return_val_if_fail(entry != NULL, NULL);
    return entry->model;
}

const gchar *
lc_failover_entry_get_config_dir(const LcFailoverEntry *entry)
{
    g_return_val_if_fail(entry != NULL, NULL);
    return entry->config_dir;
}

gboolean
lc_failover_entry_get_pay_per_use(const LcFailoverEntry *entry)
{
    g_return_val_if_fail(entry != NULL, FALSE);
    return entry->pay_per_use;
}

gchar *
lc_failover_entry_label(const LcFailoverEntry *entry)
{
    g_return_val_if_fail(entry != NULL, NULL);

    if (entry->model == NULL)
        return g_strdup(entry->provider);

    return g_strdup_printf("%s (%s)", entry->provider, entry->model);
}

/*
 * Which subscription a CLI draws on.  claude-code and claude-tmux are two
 * ways of driving one `claude` binary against one login, so for the
 * question "is this another sign-in to the same subscription" they are
 * the same thing; every other CLI is its own.
 */
static const gchar *
subscription_family(const gchar *provider)
{
    if (g_strcmp0(provider, "claude-code") == 0 ||
        g_strcmp0(provider, "claude-tmux") == 0)
        return "claude";

    return provider;
}

gboolean
lc_failover_entry_same_login(const LcFailoverEntry *a,
                             const LcFailoverEntry *b)
{
    g_return_val_if_fail(a != NULL && b != NULL, FALSE);

    return g_strcmp0(subscription_family(a->provider),
                     subscription_family(b->provider)) == 0 &&
           g_strcmp0(a->config_dir, b->config_dir) == 0;
}

gboolean
lc_failover_entry_same_cli(const LcFailoverEntry *a,
                           const LcFailoverEntry *b)
{
    g_return_val_if_fail(a != NULL && b != NULL, FALSE);

    return g_strcmp0(a->provider, b->provider) == 0 &&
           g_strcmp0(a->config_dir, b->config_dir) == 0;
}

gboolean
lc_failover_entry_rotates_subscription(const LcFailoverEntry *from,
                                       const LcFailoverEntry *to)
{
    g_return_val_if_fail(from != NULL && to != NULL, FALSE);

    if (g_strcmp0(subscription_family(from->provider),
                  subscription_family(to->provider)) != 0)
        return FALSE;

    /* The same login is not a rotation: it is the same account. */
    if (g_strcmp0(from->config_dir, to->config_dir) == 0)
        return FALSE;

    /*
     * Rotation is between two *subscriptions*.  A login that bills each
     * use is not drawing on a plan's limit at either end of the move, so
     * neither moving onto one nor moving off one gets anybody past one.
     */
    return !from->pay_per_use && !to->pay_per_use;
}

/* ------------------------------------------------------------------ */
/* LcFailover                                                          */
/* ------------------------------------------------------------------ */

typedef struct {
    LcFailoverEntry  *entry;
    gint64            held_until;   /* 0 = not held */
    gint64            reset;        /* the provider's own, 0 = unknown */
    LcFailoverReason  reason;       /* the last refusal's */
    guint             refusals;     /* in a row, for the backoff */
} Slot;

struct _LcFailover {
    GObject    parent_instance;

    GArray    *slots;               /* Slot */
    guint      active;
    GObject   *client_config;       /* nullable, owned */
};

enum {
    SIGNAL_CHANGED,
    N_SIGNALS
};

static guint signals[N_SIGNALS];

G_DEFINE_FINAL_TYPE(LcFailover, lc_failover, G_TYPE_OBJECT)

static void
slot_clear(gpointer data)
{
    Slot *slot = data;

    g_clear_pointer(&slot->entry, lc_failover_entry_free);
}

static void
lc_failover_finalize(GObject *object)
{
    LcFailover *self = LC_FAILOVER(object);

    g_clear_pointer(&self->slots, g_array_unref);
    g_clear_object(&self->client_config);

    G_OBJECT_CLASS(lc_failover_parent_class)->finalize(object);
}

static void
lc_failover_class_init(LcFailoverClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);

    object_class->finalize = lc_failover_finalize;

    /**
     * LcFailover::changed:
     * @self: the #LcFailover
     *
     * The active entry changed -- a turn started on a fallback, or the
     * primary answered again -- or the primary's hold moved while a
     * fallback is active.  Emitted on the main thread; read the state
     * with lc_failover_to_json().
     *
     * Since: 0.29.0
     */
    signals[SIGNAL_CHANGED] = g_signal_new("changed",
                                           G_TYPE_FROM_CLASS(klass),
                                           G_SIGNAL_RUN_LAST,
                                           0, NULL, NULL, NULL,
                                           G_TYPE_NONE, 0);
}

static void
lc_failover_init(LcFailover *self)
{
    self->slots = g_array_new(FALSE, TRUE, sizeof(Slot));
    g_array_set_clear_func(self->slots, slot_clear);
}

LcFailover *
lc_failover_new(const LcFailoverEntry *primary)
{
    LcFailover *self;
    Slot slot = { NULL, 0, 0, LC_FAILOVER_REASON_NONE, 0 };

    g_return_val_if_fail(primary != NULL, NULL);

    self = g_object_new(LC_TYPE_FAILOVER, NULL);
    slot.entry = lc_failover_entry_copy(primary);
    g_array_append_val(self->slots, slot);

    return self;
}

static Slot *
slot_at(LcFailover *self, guint index)
{
    if (index >= self->slots->len)
        return NULL;

    return &g_array_index(self->slots, Slot, index);
}

gboolean
lc_failover_add_fallback(LcFailover            *self,
                         const LcFailoverEntry *entry,
                         GError               **error)
{
    Slot slot = { NULL, 0, 0, LC_FAILOVER_REASON_NONE, 0 };
    guint i;

    g_return_val_if_fail(LC_IS_FAILOVER(self), FALSE);
    g_return_val_if_fail(entry != NULL, FALSE);

    for (i = 0; i < self->slots->len; i++) {
        const LcFailoverEntry *earlier = slot_at(self, i)->entry;
        g_autofree gchar *label = lc_failover_entry_label(entry);
        g_autofree gchar *earlier_label = lc_failover_entry_label(earlier);

        if (lc_failover_entry_same_cli(earlier, entry) &&
            g_strcmp0(earlier->model, entry->model) == 0) {
            g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                        "fallback %s is the same CLI, login and model as "
                        "%s, so it would meet the same refusal",
                        label, earlier_label);
            return FALSE;
        }

        if (lc_failover_entry_rotates_subscription(earlier, entry)) {
            g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                        "fallback %s is another sign-in to the same %s "
                        "subscription as %s; rotating accounts to get past "
                        "a usage limit breaks the provider's terms (a "
                        "pay-per-use key is allowed: set pay_per_use)",
                        label, subscription_family(entry->provider),
                        earlier_label);
            return FALSE;
        }
    }

    slot.entry = lc_failover_entry_copy(entry);
    g_array_append_val(self->slots, slot);

    return TRUE;
}

guint
lc_failover_get_n_entries(LcFailover *self)
{
    g_return_val_if_fail(LC_IS_FAILOVER(self), 0);
    return self->slots->len;
}

const LcFailoverEntry *
lc_failover_get_entry(LcFailover *self,
                      guint       index)
{
    Slot *slot;

    g_return_val_if_fail(LC_IS_FAILOVER(self), NULL);

    slot = slot_at(self, index);
    return slot != NULL ? slot->entry : NULL;
}

gint
lc_failover_pick(LcFailover *self,
                 gint64      now)
{
    guint i;

    g_return_val_if_fail(LC_IS_FAILOVER(self), -1);

    for (i = 0; i < self->slots->len; i++) {
        Slot *slot = slot_at(self, i);

        if (slot->held_until <= now)
            return (gint)i;
    }

    return -1;
}

void
lc_failover_note_routed(LcFailover *self,
                        guint       index)
{
    g_return_if_fail(LC_IS_FAILOVER(self));

    if (index == 0 || index >= self->slots->len || index == self->active)
        return;

    self->active = index;
    g_signal_emit(self, signals[SIGNAL_CHANGED], 0);
}

static gint64
backoff_base(LcFailoverReason reason)
{
    switch (reason) {
    case LC_FAILOVER_REASON_NONE:
        return 0;
    case LC_FAILOVER_REASON_USAGE_LIMIT:
        return HOLD_USAGE_SECONDS;
    case LC_FAILOVER_REASON_RATE_LIMIT:
        return HOLD_RATE_SECONDS;
    case LC_FAILOVER_REASON_SIGNED_OUT:
        return HOLD_SIGNED_OUT_SECONDS;
    case LC_FAILOVER_REASON_UNAVAILABLE:
        return HOLD_UNAVAILABLE_SECONDS;
    }

    return HOLD_RATE_SECONDS;
}

void
lc_failover_note_refusal(LcFailover       *self,
                         guint             index,
                         LcFailoverReason  reason,
                         gint64            reset,
                         gint64            now)
{
    Slot *slot;
    gint64 old_until;

    g_return_if_fail(LC_IS_FAILOVER(self));

    slot = slot_at(self, index);
    if (slot == NULL || reason == LC_FAILOVER_REASON_NONE)
        return;

    old_until = slot->held_until;
    slot->reason = reason;
    slot->refusals++;

    if (reset > now) {
        /*
         * The provider said when; believe it rather than guessing --
         * up to what such a limit can honestly be.
         */
        gint64 most = reason == LC_FAILOVER_REASON_USAGE_LIMIT
            ? HOLD_STATED_USAGE_MAX_SECONDS
            : HOLD_CAP_SECONDS;

        if (reset - now > most)
            reset = now + most;

        slot->reset = reset;
        slot->held_until = reset;
    } else {
        /*
         * No reset, or one already past (a stale message, a skewed
         * clock): the refusal still holds the entry, so the next turn
         * does not walk straight back into it.
         */
        gint64 wait = backoff_base(reason);
        guint doublings = slot->refusals > 1 ? slot->refusals - 1 : 0;

        while (doublings-- > 0 && wait < HOLD_CAP_SECONDS)
            wait *= 2;

        if (wait > HOLD_CAP_SECONDS)
            wait = HOLD_CAP_SECONDS;

        slot->reset = 0;
        slot->held_until = now + wait;
    }

    /*
     * The primary refusing again while a fallback is active moves the
     * time the agent comes back, and that time is part of what the
     * operator was told.  Anything else that refuses is reported when
     * the next turn is routed somewhere new.
     */
    if (index == 0 && self->active != 0 && slot->held_until != old_until)
        g_signal_emit(self, signals[SIGNAL_CHANGED], 0);
}

void
lc_failover_note_success(LcFailover *self,
                         guint       index)
{
    Slot *slot;

    g_return_if_fail(LC_IS_FAILOVER(self));

    slot = slot_at(self, index);
    if (slot == NULL)
        return;

    slot->held_until = 0;
    slot->reset = 0;
    slot->refusals = 0;

    if (index == 0 && self->active != 0) {
        self->active = 0;
        slot->reason = LC_FAILOVER_REASON_NONE;
        g_signal_emit(self, signals[SIGNAL_CHANGED], 0);
    }
}

guint
lc_failover_get_active(LcFailover *self)
{
    g_return_val_if_fail(LC_IS_FAILOVER(self), 0);
    return self->active;
}

gint64
lc_failover_get_held_until(LcFailover *self,
                           guint       index)
{
    Slot *slot;

    g_return_val_if_fail(LC_IS_FAILOVER(self), 0);

    slot = slot_at(self, index);
    return slot != NULL ? slot->held_until : 0;
}

gint64
lc_failover_get_reset(LcFailover *self,
                      guint       index)
{
    Slot *slot;

    g_return_val_if_fail(LC_IS_FAILOVER(self), 0);

    slot = slot_at(self, index);
    return slot != NULL ? slot->reset : 0;
}

LcFailoverReason
lc_failover_get_reason(LcFailover *self,
                       guint       index)
{
    Slot *slot;

    g_return_val_if_fail(LC_IS_FAILOVER(self), LC_FAILOVER_REASON_NONE);

    slot = slot_at(self, index);
    return slot != NULL ? slot->reason : LC_FAILOVER_REASON_NONE;
}

static JsonObject *
entry_to_json(const LcFailoverEntry *entry)
{
    JsonObject *object = json_object_new();

    json_object_set_string_member(object, "provider", entry->provider);
    if (entry->model != NULL)
        json_object_set_string_member(object, "model", entry->model);

    return object;
}

static gchar *
format_clock(gint64 when)
{
    g_autoptr(GDateTime) local = NULL;

    if (when <= 0)
        return NULL;

    local = g_date_time_new_from_unix_local(when);
    if (local == NULL)
        return NULL;

    return g_date_time_format(local, "%H:%M on %a %-d %b");
}

gchar *
lc_failover_describe(LcFailover *self)
{
    Slot *primary;
    Slot *active;
    g_autofree gchar *primary_label = NULL;
    g_autofree gchar *active_label = NULL;
    g_autofree gchar *back = NULL;
    GString *out;

    g_return_val_if_fail(LC_IS_FAILOVER(self), NULL);

    primary = slot_at(self, 0);
    active = slot_at(self, self->active);
    primary_label = lc_failover_entry_label(primary->entry);

    if (self->active == 0)
        return g_strdup_printf("running on its primary, %s", primary_label);

    active_label = lc_failover_entry_label(active->entry);
    out = g_string_new(NULL);

    g_string_append_printf(out, "%s %s, so %s took over", primary_label,
                           lc_failover_reason_describe(primary->reason),
                           active_label);

    if (!lc_failover_entry_same_cli(primary->entry, active->entry))
        g_string_append(out, " -- a different CLI or login, so the "
                             "conversation's context did not come along");

    back = format_clock(primary->held_until);
    if (back != NULL)
        g_string_append_printf(out, "; %s is tried again at %s%s",
                               primary->entry->provider, back,
                               primary->reset > 0 ? ", when its limit resets"
                                                  : "");

    return g_string_free(out, FALSE);
}

JsonObject *
lc_failover_to_json(LcFailover *self)
{
    JsonObject *object;
    JsonObject *active_object;
    Slot *primary;
    Slot *active;
    g_autofree gchar *message = NULL;

    g_return_val_if_fail(LC_IS_FAILOVER(self), NULL);

    primary = slot_at(self, 0);
    active = slot_at(self, self->active);
    object = json_object_new();

    json_object_set_string_member(object, "state",
                                  self->active == 0 ? "primary" : "fallback");
    json_object_set_object_member(object, "primary",
                                  entry_to_json(primary->entry));

    active_object = entry_to_json(active->entry);
    json_object_set_int_member(active_object, "index", (gint64)self->active);
    json_object_set_object_member(object, "active", active_object);

    json_object_set_string_member(object, "reason",
        lc_failover_reason_to_string(self->active == 0
                                         ? LC_FAILOVER_REASON_NONE
                                         : primary->reason));
    json_object_set_int_member(object, "reset_at",
                               self->active == 0 ? 0 : primary->reset);
    json_object_set_int_member(object, "retry_at",
                               self->active == 0 ? 0 : primary->held_until);
    json_object_set_boolean_member(object, "context_lost",
        self->active != 0 &&
        !lc_failover_entry_same_cli(primary->entry, active->entry));

    message = lc_failover_describe(self);
    json_object_set_string_member(object, "message", message);

    return object;
}

JsonObject *
lc_failover_held_to_json(LcFailoverReason  reason,
                         gint64            reset_at,
                         const gchar      *message)
{
    JsonObject *object = json_object_new();
    gboolean held = reason != LC_FAILOVER_REASON_NONE;
    g_autofree gchar *line = NULL;

    json_object_set_string_member(object, "state",
                                  held ? "held" : "primary");
    json_object_set_string_member(object, "reason",
                                  lc_failover_reason_to_string(reason));
    json_object_set_int_member(object, "reset_at", held ? reset_at : 0);
    json_object_set_int_member(object, "retry_at",
                               held && reset_at > 0 ? reset_at : 0);
    json_object_set_boolean_member(object, "context_lost", FALSE);

    if (!held)
        line = g_strdup("its turns are answered again");
    else if (message != NULL && *message != '\0')
        line = g_strdup_printf("every turn %s: %s",
                               lc_failover_reason_describe(reason), message);
    else
        line = g_strdup_printf("every turn %s",
                               lc_failover_reason_describe(reason));
    json_object_set_string_member(object, "message", line);

    return object;
}

void
lc_failover_set_client_config(LcFailover *self,
                              GObject    *config)
{
    g_return_if_fail(LC_IS_FAILOVER(self));

    g_set_object(&self->client_config, config);
}

GObject *
lc_failover_get_client_config(LcFailover *self)
{
    g_return_val_if_fail(LC_IS_FAILOVER(self), NULL);
    return self->client_config;
}
