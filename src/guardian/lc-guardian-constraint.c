/*
 * lc-guardian-constraint.c - Boxed type for a single regex constraint rule
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"

struct _LcGuardianConstraint {
	gchar             *name;
	GRegex            *pattern;
	LcGuardianVerdict  severity;
	gint               priority;
	gchar             *description;
};

G_DEFINE_BOXED_TYPE(LcGuardianConstraint, lc_guardian_constraint,
                    lc_guardian_constraint_copy,
                    lc_guardian_constraint_free)

LcGuardianConstraint *
lc_guardian_constraint_new(
    const gchar       *name,
    const gchar       *pattern,
    LcGuardianVerdict  severity,
    gint               priority,
    const gchar       *description,
    GError           **error
){
	LcGuardianConstraint *c;
	GRegex               *regex;

	g_return_val_if_fail(name != NULL, NULL);
	g_return_val_if_fail(pattern != NULL, NULL);

	regex = g_regex_new(pattern,
	                    G_REGEX_CASELESS | G_REGEX_OPTIMIZE,
	                    0, error);
	if (regex == NULL)
		return NULL;

	c = g_slice_new0(LcGuardianConstraint);
	c->name        = g_strdup(name);
	c->pattern     = regex;
	c->severity    = severity;
	c->priority    = priority;
	c->description = g_strdup(description);

	return c;
}

LcGuardianConstraint *
lc_guardian_constraint_copy(const LcGuardianConstraint *constraint)
{
	LcGuardianConstraint *c;

	g_return_val_if_fail(constraint != NULL, NULL);

	c = g_slice_new0(LcGuardianConstraint);
	c->name        = g_strdup(constraint->name);
	c->pattern     = g_regex_ref(constraint->pattern);
	c->severity    = constraint->severity;
	c->priority    = constraint->priority;
	c->description = g_strdup(constraint->description);

	return c;
}

void
lc_guardian_constraint_free(LcGuardianConstraint *constraint)
{
	if (constraint == NULL)
		return;

	g_free(constraint->name);
	g_regex_unref(constraint->pattern);
	g_free(constraint->description);
	g_slice_free(LcGuardianConstraint, constraint);
}

gboolean
lc_guardian_constraint_matches(
    const LcGuardianConstraint *constraint,
    const gchar                *text
){
	g_return_val_if_fail(constraint != NULL, FALSE);
	g_return_val_if_fail(text != NULL, FALSE);

	return g_regex_match(constraint->pattern, text, 0, NULL);
}

const gchar *
lc_guardian_constraint_get_name(const LcGuardianConstraint *constraint)
{
	g_return_val_if_fail(constraint != NULL, NULL);
	return constraint->name;
}

LcGuardianVerdict
lc_guardian_constraint_get_severity(const LcGuardianConstraint *constraint)
{
	g_return_val_if_fail(constraint != NULL, LC_GUARDIAN_VERDICT_ALLOW);
	return constraint->severity;
}

gint
lc_guardian_constraint_get_priority(const LcGuardianConstraint *constraint)
{
	g_return_val_if_fail(constraint != NULL, 0);
	return constraint->priority;
}

const gchar *
lc_guardian_constraint_get_description(const LcGuardianConstraint *constraint)
{
	g_return_val_if_fail(constraint != NULL, NULL);
	return constraint->description;
}
