/*
 * lc-guardian-result.h - Boxed type for guardian evaluation results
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

G_BEGIN_DECLS

#define LC_TYPE_GUARDIAN_RESULT (lc_guardian_result_get_type())

GType lc_guardian_result_get_type(void) G_GNUC_CONST;

/**
 * lc_guardian_result_new:
 * @verdict: the guardian verdict
 * @guardian_name: name identifying the guardian that produced this result
 * @confidence: confidence score from 0.0 to 1.0
 *
 * Creates a new #LcGuardianResult with an empty violations list.
 *
 * Returns: (transfer full): a new #LcGuardianResult
 */
LcGuardianResult *
lc_guardian_result_new(
    LcGuardianVerdict  verdict,
    const gchar       *guardian_name,
    gdouble            confidence
);

/**
 * lc_guardian_result_copy:
 * @result: an #LcGuardianResult
 *
 * Creates a deep copy of @result including all violations.
 *
 * Returns: (transfer full): a copy of @result
 */
LcGuardianResult *
lc_guardian_result_copy(const LcGuardianResult *result);

/**
 * lc_guardian_result_free:
 * @result: (nullable): an #LcGuardianResult, or %NULL
 *
 * Frees memory associated with @result. Safe to call with %NULL.
 */
void
lc_guardian_result_free(LcGuardianResult *result);

/**
 * lc_guardian_result_get_verdict:
 * @result: an #LcGuardianResult
 *
 * Returns: the verdict
 */
LcGuardianVerdict
lc_guardian_result_get_verdict(const LcGuardianResult *result);

/**
 * lc_guardian_result_get_guardian_name:
 * @result: an #LcGuardianResult
 *
 * Returns: (transfer none): the guardian name
 */
const gchar *
lc_guardian_result_get_guardian_name(const LcGuardianResult *result);

/**
 * lc_guardian_result_get_confidence:
 * @result: an #LcGuardianResult
 *
 * Returns: the confidence score (0.0 to 1.0)
 */
gdouble
lc_guardian_result_get_confidence(const LcGuardianResult *result);

/**
 * lc_guardian_result_get_violations:
 * @result: an #LcGuardianResult
 *
 * Returns: (transfer none) (element-type utf8): the violations array
 */
GPtrArray *
lc_guardian_result_get_violations(const LcGuardianResult *result);

/**
 * lc_guardian_result_add_violation:
 * @result: an #LcGuardianResult
 * @violation: human-readable description of the violation
 *
 * Appends a violation to the result.
 */
void
lc_guardian_result_add_violation(
    LcGuardianResult *result,
    const gchar      *violation
);

/**
 * lc_guardian_result_merge:
 * @a: (nullable): first result
 * @b: (nullable): second result
 *
 * Merges two results into a new result with the worst (highest)
 * verdict and combined violations from both. If one is %NULL,
 * returns a copy of the other.
 *
 * Returns: (transfer full) (nullable): merged result, or %NULL if both are %NULL
 */
LcGuardianResult *
lc_guardian_result_merge(
    const LcGuardianResult *a,
    const LcGuardianResult *b
);

/**
 * lc_guardian_result_format_context:
 * @result: an #LcGuardianResult
 *
 * Formats the result as advisory text suitable for injection into
 * an AI system prompt. Only useful for WARN verdicts.
 *
 * Returns: (transfer full): formatted context string
 */
gchar *
lc_guardian_result_format_context(const LcGuardianResult *result);

/**
 * lc_guardian_result_format_block_reason:
 * @result: an #LcGuardianResult
 *
 * Formats a human-readable explanation of why a message was blocked.
 * For the log and the audit log: it may quote the message, so it is not
 * for the room.
 *
 * Returns: (transfer full): formatted block reason
 */
gchar *
lc_guardian_result_format_block_reason(const LcGuardianResult *result);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(LcGuardianResult, lc_guardian_result_free)

G_END_DECLS
