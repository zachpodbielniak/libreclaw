/*
 * lc-device-verifier.h - Verifying a channel's device with a person:
 *                        SAS flows and cross-signing, channel-neutral
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#pragma once

#if !defined(LC_INSIDE) && !defined(LC_COMPILATION)
#error "Only <libreclaw.h> can be included directly."
#endif

#include <glib-object.h>
#include <gio/gio.h>
#include <json-glib/json-glib.h>

G_BEGIN_DECLS

/**
 * LC_VERIFICATION_SAS_EMOJI_COUNT:
 *
 * How many emoji a short authentication string shows.
 *
 * Since: 0.42.0
 */
#define LC_VERIFICATION_SAS_EMOJI_COUNT (7)

/**
 * LC_VERIFICATION_SAS_DECIMAL_COUNT:
 *
 * How many numbers the decimal form of a short authentication string has.
 *
 * Since: 0.42.0
 */
#define LC_VERIFICATION_SAS_DECIMAL_COUNT (3)

/**
 * LcVerificationState:
 * @LC_VERIFICATION_STATE_REQUESTED: a request was sent or received.  An
 *   incoming one waits for the operator's %LC_VERIFICATION_DECISION_ACCEPT
 * @LC_VERIFICATION_STATE_READY: both sides are ready; the short
 *   authentication string is being started
 * @LC_VERIFICATION_STATE_STARTED: keys are being exchanged
 * @LC_VERIFICATION_STATE_SAS: the emoji (and decimals) are known; waiting
 *   for the operator's %LC_VERIFICATION_DECISION_MATCH or
 *   %LC_VERIFICATION_DECISION_MISMATCH
 * @LC_VERIFICATION_STATE_CONFIRMED: the operator said they match; waiting
 *   for the other side
 * @LC_VERIFICATION_STATE_DONE: both sides confirmed; the other device is
 *   verified (final)
 * @LC_VERIFICATION_STATE_CANCELLED: cancelled by either side, timed out,
 *   or the emoji did not match (final)
 *
 * Where one verification flow stands, as an operator sees it.
 *
 * Since: 0.42.0
 */
typedef enum {
    LC_VERIFICATION_STATE_REQUESTED,
    LC_VERIFICATION_STATE_READY,
    LC_VERIFICATION_STATE_STARTED,
    LC_VERIFICATION_STATE_SAS,
    LC_VERIFICATION_STATE_CONFIRMED,
    LC_VERIFICATION_STATE_DONE,
    LC_VERIFICATION_STATE_CANCELLED
} LcVerificationState;

GType lc_verification_state_get_type(void) G_GNUC_CONST;
#define LC_TYPE_VERIFICATION_STATE (lc_verification_state_get_type())

/**
 * LcVerificationDecision:
 * @LC_VERIFICATION_DECISION_ACCEPT: take an incoming request
 * @LC_VERIFICATION_DECISION_MATCH: the emoji match: confirm
 * @LC_VERIFICATION_DECISION_MISMATCH: the emoji differ: cancel as
 *   mismatched, nothing is verified
 * @LC_VERIFICATION_DECISION_CANCEL: stop the flow, nothing is verified
 *
 * What the operator answers to a flow.
 *
 * Since: 0.42.0
 */
typedef enum {
    LC_VERIFICATION_DECISION_ACCEPT,
    LC_VERIFICATION_DECISION_MATCH,
    LC_VERIFICATION_DECISION_MISMATCH,
    LC_VERIFICATION_DECISION_CANCEL
} LcVerificationDecision;

GType lc_verification_decision_get_type(void) G_GNUC_CONST;
#define LC_TYPE_VERIFICATION_DECISION (lc_verification_decision_get_type())

/**
 * LC_VERIFICATION_ERROR:
 *
 * The error domain of #LcDeviceVerifier.
 *
 * Since: 0.42.0
 */
#define LC_VERIFICATION_ERROR (lc_verification_error_quark())
GQuark lc_verification_error_quark(void);

/**
 * LcVerificationError:
 * @LC_VERIFICATION_ERROR_NOT_CONNECTED: the channel is not connected, or
 *   has no encryption
 * @LC_VERIFICATION_ERROR_NOT_FOUND: no such flow, user, device or room
 * @LC_VERIFICATION_ERROR_WRONG_STATE: the flow is not in a state that
 *   takes that decision
 * @LC_VERIFICATION_ERROR_INVALID: a malformed request
 * @LC_VERIFICATION_ERROR_EXISTS: the account already has cross-signing
 *   keys, and a reset was not asked for
 * @LC_VERIFICATION_ERROR_FAILED: the homeserver or the crypto layer
 *   refused
 * @LC_VERIFICATION_ERROR_BUSY: too many flows are open, or a bootstrap
 *   is already running
 * @LC_VERIFICATION_ERROR_PLAINTEXT_REFUSED: the flow ended because the
 *   other side verified in plaintext, which the agent refuses
 *   (`encryption_verify_allow_plaintext: false`)
 *
 * Why a verification call failed.  lc_verification_error_reason() names
 * each for the wire.
 *
 * Since: 0.42.0
 */
typedef enum {
    LC_VERIFICATION_ERROR_NOT_CONNECTED,
    LC_VERIFICATION_ERROR_NOT_FOUND,
    LC_VERIFICATION_ERROR_WRONG_STATE,
    LC_VERIFICATION_ERROR_INVALID,
    LC_VERIFICATION_ERROR_EXISTS,
    LC_VERIFICATION_ERROR_FAILED,
    LC_VERIFICATION_ERROR_BUSY,
    LC_VERIFICATION_ERROR_PLAINTEXT_REFUSED
} LcVerificationError;

/**
 * lc_verification_state_to_string:
 * @state: a state
 *
 * The state's wire name: `requested`, `ready`, `started`, `sas`,
 * `confirmed`, `done` or `cancelled`.
 *
 * Returns: (transfer none): the name, `unknown` out of range
 *
 * Since: 0.42.0
 */
const gchar *
lc_verification_state_to_string(LcVerificationState state);

/**
 * lc_verification_decision_from_string:
 * @name: (nullable): `accept`, `match`, `mismatch` or `cancel`
 * @decision: (out): the decision
 *
 * Parses a decision's wire name.
 *
 * Returns: %TRUE when @name is one of the four
 *
 * Since: 0.42.0
 */
gboolean
lc_verification_decision_from_string(
    const gchar            *name,
    LcVerificationDecision *decision
);

/**
 * lc_verification_error_reason:
 * @error: (nullable): an error
 *
 * The wire name of @error: `not_connected`, `not_found`, `wrong_state`,
 * `invalid`, `exists`, `busy`, `plaintext_refused` or `failed` (also for
 * any error outside
 * %LC_VERIFICATION_ERROR, and for %NULL).
 *
 * Returns: (transfer none): the reason
 *
 * Since: 0.42.0
 */
const gchar *
lc_verification_error_reason(const GError *error);

/* ========================================================================= */
/* LcVerification: one flow, as a snapshot                                   */
/* ========================================================================= */

#define LC_TYPE_VERIFICATION (lc_verification_get_type())
G_DECLARE_FINAL_TYPE(LcVerification, lc_verification, LC, VERIFICATION,
                     GObject)

/**
 * lc_verification_new:
 * @id: the flow's id, the channel's own (never the protocol's
 *   transaction id, which the other side chose)
 * @channel_id: the channel the flow runs on ("matrix")
 * @state: where it stands
 * @other_user_id: who is on the other side
 * @other_device_id: (nullable): their device, once known
 * @room_id: (nullable): the room an in-room flow runs in
 * @we_started: whether this side asked
 *
 * A snapshot of one flow, for implementations of #LcDeviceVerifier.  The
 * short authentication string and a cancellation are added with
 * lc_verification_set_sas() and lc_verification_set_cancelled() before
 * it is handed out; after that it does not change.
 *
 * Returns: (transfer full): a new snapshot
 *
 * Since: 0.42.0
 */
LcVerification *
lc_verification_new(
    const gchar         *id,
    const gchar         *channel_id,
    LcVerificationState  state,
    const gchar         *other_user_id,
    const gchar         *other_device_id,
    const gchar         *room_id,
    gboolean             we_started
);

/**
 * lc_verification_set_sas:
 * @self: a snapshot not handed out yet
 * @symbols: (array zero-terminated=1): the seven emoji
 * @names: (array zero-terminated=1): their names, in the same order
 * @decimals: (array fixed-size=3) (nullable): the three numbers
 *
 * Records what the short authentication string shows.  Anything other
 * than exactly seven symbols and seven names is ignored with a critical.
 *
 * Since: 0.42.0
 */
void
lc_verification_set_sas(
    LcVerification     *self,
    const gchar *const *symbols,
    const gchar *const *names,
    const guint16      *decimals
);

/**
 * lc_verification_set_cancelled:
 * @self: a snapshot not handed out yet
 * @code: (nullable): the cancellation code (`m.user`, `m.mismatched_sas`,
 *   `m.timeout`, ...)
 * @reason: (nullable): the cancellation's words
 *
 * Records why the flow ended.
 *
 * Since: 0.42.0
 */
void
lc_verification_set_cancelled(
    LcVerification *self,
    const gchar    *code,
    const gchar    *reason
);

const gchar *lc_verification_get_id(LcVerification *self);
const gchar *lc_verification_get_channel_id(LcVerification *self);
LcVerificationState lc_verification_get_state(LcVerification *self);
const gchar *lc_verification_get_other_user_id(LcVerification *self);
const gchar *lc_verification_get_other_device_id(LcVerification *self);
const gchar *lc_verification_get_room_id(LcVerification *self);
gboolean lc_verification_get_we_started(LcVerification *self);
const gchar *lc_verification_get_cancel_code(LcVerification *self);
const gchar *lc_verification_get_cancel_reason(LcVerification *self);

/**
 * lc_verification_set_hint:
 * @self: a snapshot not handed out yet
 * @hint: (nullable): one line for the operator, escaped as it is stored
 *
 * Something the operator should know about the flow -- that the other
 * side verifies in plaintext, which the agent refuses.
 *
 * Since: 0.42.0
 */
void
lc_verification_set_hint(
    LcVerification *self,
    const gchar    *hint
);

/**
 * lc_verification_get_hint:
 * @self: a snapshot
 *
 * Returns: (transfer none) (nullable): the hint, or %NULL
 *
 * Since: 0.42.0
 */
const gchar *
lc_verification_get_hint(LcVerification *self);

/**
 * lc_verification_get_sas_symbols:
 * @self: a snapshot
 *
 * The seven emoji, when the state is %LC_VERIFICATION_STATE_SAS or
 * %LC_VERIFICATION_STATE_CONFIRMED.
 *
 * Returns: (transfer none) (array zero-terminated=1) (nullable): the
 *   emoji, or %NULL before they are known
 *
 * Since: 0.42.0
 */
const gchar *const *
lc_verification_get_sas_symbols(LcVerification *self);

/**
 * lc_verification_get_sas_names:
 * @self: a snapshot
 *
 * The emoji's English names, in the same order.
 *
 * Returns: (transfer none) (array zero-terminated=1) (nullable): the
 *   names, or %NULL before they are known
 *
 * Since: 0.42.0
 */
const gchar *const *
lc_verification_get_sas_names(LcVerification *self);

/**
 * lc_verification_get_sas_decimals:
 * @self: a snapshot
 * @decimals: (out caller-allocates) (array fixed-size=3): the numbers
 *
 * Returns: %TRUE when the decimals are known
 *
 * Since: 0.42.0
 */
gboolean
lc_verification_get_sas_decimals(
    LcVerification *self,
    guint16        *decimals
);

/**
 * lc_verification_is_final:
 * @self: a snapshot
 *
 * Returns: %TRUE for %LC_VERIFICATION_STATE_DONE and
 *   %LC_VERIFICATION_STATE_CANCELLED
 *
 * Since: 0.42.0
 */
gboolean
lc_verification_is_final(LcVerification *self);

/**
 * lc_verification_to_json:
 * @self: a snapshot
 *
 * The snapshot as the clawtilla link carries it (docs/bridge.org,
 * `matrix.verification`): `id`, `channel`, `state`, `other_user`,
 * `other_device`, `room_id`, `we_started`, `emoji` (an array of seven
 * `{symbol, name}`), `decimals` (three numbers), `cancel_code`,
 * `cancel_reason` and `hint`; absent members are unknown.  Nothing in it is key
 * material: only what the short authentication string shows.
 *
 * Returns: (transfer full): a new object
 *
 * Since: 0.42.0
 */
JsonObject *
lc_verification_to_json(LcVerification *self);

/* ========================================================================= */
/* LcDeviceVerifier                                                          */
/* ========================================================================= */

#define LC_TYPE_DEVICE_VERIFIER (lc_device_verifier_get_type())
G_DECLARE_INTERFACE(LcDeviceVerifier, lc_device_verifier, LC, DEVICE_VERIFIER,
                    GObject)

/**
 * LcDeviceVerifierInterface:
 * @parent_iface: the parent interface
 * @list_verifications: the flows still open
 * @start_verification_async: asks another user (or one of their devices)
 *   to verify
 * @start_verification_finish: finishes @start_verification_async
 * @decide_verification: applies the operator's answer to a flow
 * @bootstrap_cross_signing_async: makes the account's cross-signing keys
 *   and its recovery key
 * @bootstrap_cross_signing_finish: finishes @bootstrap_cross_signing_async
 * @has_cross_signing: whether this device holds the account's
 *   cross-signing keys
 *
 * A channel whose device people verify: today the matrix-glib channel,
 * which only the libreclaw executable links (VENTURE #595).  LcApp
 * re-emits ::verification-changed as #LcApp::verification-changed and
 * carries it, and the operator's answers, over the clawtilla link.
 *
 * Every function runs on the channel's own main context and returns at
 * once; nothing here blocks on a file, a socket or a database.  No key
 * material ever leaves through this interface: a flow shows only what
 * its short authentication string shows, and the one secret it hands
 * out -- the recovery key, once, from @bootstrap_cross_signing_finish --
 * is the operator's to keep.
 *
 * Since: 0.42.0
 */
struct _LcDeviceVerifierInterface {
    GTypeInterface parent_iface;

    GPtrArray *      (*list_verifications)            (LcDeviceVerifier *self);
    void             (*start_verification_async)      (LcDeviceVerifier   *self,
                                                       const gchar        *user_id,
                                                       const gchar        *device_id,
                                                       GCancellable       *cancellable,
                                                       GAsyncReadyCallback callback,
                                                       gpointer            user_data);
    LcVerification * (*start_verification_finish)     (LcDeviceVerifier *self,
                                                       GAsyncResult     *result,
                                                       GError          **error);
    gboolean         (*decide_verification)           (LcDeviceVerifier       *self,
                                                       const gchar            *id,
                                                       LcVerificationDecision  decision,
                                                       GError                **error);
    void             (*bootstrap_cross_signing_async) (LcDeviceVerifier   *self,
                                                       const gchar        *password,
                                                       gboolean            reset,
                                                       GCancellable       *cancellable,
                                                       GAsyncReadyCallback callback,
                                                       gpointer            user_data);
    gchar *          (*bootstrap_cross_signing_finish)(LcDeviceVerifier *self,
                                                       GAsyncResult     *result,
                                                       gchar           **recovery_key_path,
                                                       GError          **error);
    gboolean         (*has_cross_signing)             (LcDeviceVerifier *self);

    /*< private >*/
    gpointer _reserved[8];
};

/**
 * lc_device_verifier_list_verifications:
 * @self: a verifier
 *
 * The flows that have not ended, oldest first.
 *
 * Returns: (transfer container) (element-type LcVerification): snapshots
 *
 * Since: 0.42.0
 */
GPtrArray *
lc_device_verifier_list_verifications(LcDeviceVerifier *self);

/**
 * lc_device_verifier_start_verification_async:
 * @self: a verifier
 * @user_id: whom to verify
 * @device_id: (nullable): which of their devices; %NULL asks in an
 *   encrypted room shared with them, where any of their devices may answer
 * @cancellable: (nullable): a #GCancellable
 * @callback: called with the result
 * @user_data: data for @callback
 *
 * Asks the other side to verify.  The flow's progress is reported through
 * ::verification-changed like an incoming one's; once both sides are
 * ready the short authentication string starts by itself.
 *
 * Since: 0.42.0
 */
void
lc_device_verifier_start_verification_async(
    LcDeviceVerifier   *self,
    const gchar        *user_id,
    const gchar        *device_id,
    GCancellable       *cancellable,
    GAsyncReadyCallback callback,
    gpointer            user_data
);

/**
 * lc_device_verifier_start_verification_finish:
 * @self: a verifier
 * @result: the result
 * @error: return location for an error (%LC_VERIFICATION_ERROR)
 *
 * Returns: (transfer full) (nullable): the new flow, or %NULL with @error
 *
 * Since: 0.42.0
 */
LcVerification *
lc_device_verifier_start_verification_finish(
    LcDeviceVerifier *self,
    GAsyncResult     *result,
    GError          **error
);

/**
 * lc_device_verifier_decide_verification:
 * @self: a verifier
 * @id: the flow's id
 * @decision: the operator's answer
 * @error: return location for an error (%LC_VERIFICATION_ERROR)
 *
 * Applies @decision: %LC_VERIFICATION_DECISION_ACCEPT to an incoming
 * request, %LC_VERIFICATION_DECISION_MATCH or
 * %LC_VERIFICATION_DECISION_MISMATCH to a flow showing its emoji,
 * %LC_VERIFICATION_DECISION_CANCEL to any flow that has not ended.
 * Nothing is verified until both sides confirmed.
 *
 * Returns: %TRUE when the decision was taken
 *
 * Since: 0.42.0
 */
gboolean
lc_device_verifier_decide_verification(
    LcDeviceVerifier       *self,
    const gchar            *id,
    LcVerificationDecision  decision,
    GError                **error
);

/**
 * lc_device_verifier_bootstrap_cross_signing_async:
 * @self: a verifier
 * @password: the account's password, for the homeserver's interactive
 *   authentication.  Used for this call only and never stored; the
 *   implementation wipes its copy
 * @reset: replace cross-signing keys the account already has (everyone
 *   who verified it then sees an identity reset)
 * @cancellable: (nullable): a #GCancellable
 * @callback: called with the result
 * @user_data: data for @callback
 *
 * Creates the account's cross-signing keys (master, self-signing,
 * user-signing), signs this device with them, and creates secret storage
 * holding them; its recovery key is written, readable by the owner only,
 * under the agent's state directory.
 *
 * Since: 0.42.0
 */
void
lc_device_verifier_bootstrap_cross_signing_async(
    LcDeviceVerifier   *self,
    const gchar        *password,
    gboolean            reset,
    GCancellable       *cancellable,
    GAsyncReadyCallback callback,
    gpointer            user_data
);

/**
 * lc_device_verifier_bootstrap_cross_signing_finish:
 * @self: a verifier
 * @result: the result
 * @recovery_key_path: (out) (optional) (transfer full): where the
 *   recovery key was written
 * @error: return location for an error (%LC_VERIFICATION_ERROR)
 *
 * The recovery key is a secret: show it to the operator once, then
 * release it with lc_verification_secret_free().
 *
 * Returns: (transfer full) (nullable): the recovery key, or %NULL with
 *   @error
 *
 * Since: 0.42.0
 */
gchar *
lc_device_verifier_bootstrap_cross_signing_finish(
    LcDeviceVerifier *self,
    GAsyncResult     *result,
    gchar           **recovery_key_path,
    GError          **error
);

/**
 * lc_device_verifier_has_cross_signing:
 * @self: a verifier
 *
 * Returns: %TRUE when this device holds the account's cross-signing keys
 *
 * Since: 0.42.0
 */
gboolean
lc_device_verifier_has_cross_signing(LcDeviceVerifier *self);

/**
 * lc_verification_escape:
 * @text: (nullable): text another party chose: a user id, a device id, a
 *   display name, a cancellation reason
 *
 * Makes @text safe to show: on a terminal, in a decision card, in a log
 * or in the audit log.  Control characters (C0, DEL, C1 -- ESC and CR
 * among them) and bytes that are not UTF-8 become `\xNN`; characters
 * that reorder or hide text (bidirectional overrides and isolates,
 * zero-width characters, U+FEFF) become `\u{NNNN}`; a backslash
 * becomes `\\`, so an escape cannot be faked.  Anything else, emoji
 * included, is kept.  An ordinary Matrix id comes back unchanged.
 *
 * Returns: (transfer full) (nullable): the escaped text, or %NULL for
 *   %NULL
 *
 * Since: 0.42.0
 */
gchar *
lc_verification_escape(const gchar *text);

/**
 * lc_verification_secret_free:
 * @secret: (nullable) (transfer full): a secret string
 *
 * Overwrites @secret with zeros, in a way the compiler may not drop,
 * then frees it.
 *
 * Since: 0.42.0
 */
void
lc_verification_secret_free(gchar *secret);

G_END_DECLS
