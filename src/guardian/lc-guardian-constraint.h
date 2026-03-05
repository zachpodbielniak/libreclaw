/*
 * lc-guardian-constraint.h - Boxed type for a single regex constraint rule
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

#define LC_TYPE_GUARDIAN_CONSTRAINT (lc_guardian_constraint_get_type())

GType lc_guardian_constraint_get_type(void) G_GNUC_CONST;

/**
 * lc_guardian_constraint_new:
 * @name: short identifier for the constraint
 * @pattern: regex pattern string (compiled internally)
 * @severity: verdict to assign when the pattern matches
 * @priority: higher = checked first
 * @description: human-readable description of what this detects
 * @error: (out) (optional): return location for regex compilation error
 *
 * Creates a new constraint. Returns %NULL if @pattern fails to compile.
 *
 * Returns: (transfer full) (nullable): a new #LcGuardianConstraint
 */
LcGuardianConstraint *
lc_guardian_constraint_new(
    const gchar       *name,
    const gchar       *pattern,
    LcGuardianVerdict  severity,
    gint               priority,
    const gchar       *description,
    GError           **error
);

/**
 * lc_guardian_constraint_copy:
 * @constraint: an #LcGuardianConstraint
 *
 * Returns: (transfer full): a deep copy
 */
LcGuardianConstraint *
lc_guardian_constraint_copy(const LcGuardianConstraint *constraint);

/**
 * lc_guardian_constraint_free:
 * @constraint: (nullable): an #LcGuardianConstraint, or %NULL
 */
void
lc_guardian_constraint_free(LcGuardianConstraint *constraint);

/**
 * lc_guardian_constraint_matches:
 * @constraint: an #LcGuardianConstraint
 * @text: the text to test against the regex
 *
 * Returns: %TRUE if @text matches the constraint's pattern
 */
gboolean
lc_guardian_constraint_matches(
    const LcGuardianConstraint *constraint,
    const gchar                *text
);

const gchar *
lc_guardian_constraint_get_name(const LcGuardianConstraint *constraint);

LcGuardianVerdict
lc_guardian_constraint_get_severity(const LcGuardianConstraint *constraint);

gint
lc_guardian_constraint_get_priority(const LcGuardianConstraint *constraint);

const gchar *
lc_guardian_constraint_get_description(const LcGuardianConstraint *constraint);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(LcGuardianConstraint, lc_guardian_constraint_free)

G_END_DECLS
