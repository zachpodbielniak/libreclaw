/*
 * lc-skill.h - Skill definition loaded from a markdown file
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * An LcSkill represents a single skill file: a markdown document with
 * YAML frontmatter defining the skill's name, description, and trigger
 * keywords. When an inbound message matches any trigger, the skill's
 * content is prepended to the AI prompt as contextual knowledge.
 */

#pragma once

#if !defined(LC_INSIDE) && !defined(LC_COMPILATION)
#error "Only <libreclaw.h> can be included directly."
#endif

#include <glib.h>

G_BEGIN_DECLS

/**
 * LcSkill:
 *
 * A boxed type representing a single skill definition.
 * Create with lc_skill_new_from_file(), free with lc_skill_free().
 */
typedef struct _LcSkill LcSkill;

/**
 * lc_skill_new_from_file:
 * @filepath: path to the skill file (.md or .org)
 * @error: (nullable): return location for a #GError
 *
 * Parses a skill file with YAML frontmatter. The frontmatter must
 * contain at minimum a "name" field. The "triggers" field is a list
 * of keywords used for matching.
 *
 * Returns: (transfer full) (nullable): a new #LcSkill, or %NULL on error
 */
LcSkill *
lc_skill_new_from_file(const gchar *filepath, GError **error);

/**
 * lc_skill_new_from_string:
 * @content: the full skill file content (frontmatter + body)
 * @filepath: (nullable): a filepath for logging purposes
 * @error: (nullable): return location for a #GError
 *
 * Parses a skill from an in-memory string.
 *
 * Returns: (transfer full) (nullable): a new #LcSkill, or %NULL on error
 */
LcSkill *
lc_skill_new_from_string(const gchar *content, const gchar *filepath,
                          GError **error);

void          lc_skill_free             (LcSkill *skill);
LcSkill *     lc_skill_copy             (const LcSkill *skill);

const gchar * lc_skill_get_name         (const LcSkill *skill);
const gchar * lc_skill_get_description  (const LcSkill *skill);
GStrv         lc_skill_get_triggers     (const LcSkill *skill);
const gchar * lc_skill_get_content      (const LcSkill *skill);
const gchar * lc_skill_get_filepath     (const LcSkill *skill);

/**
 * lc_skill_matches_message:
 * @skill: an #LcSkill
 * @body: the message body to check
 *
 * Checks if any of the skill's trigger keywords appear as a
 * case-insensitive substring of @body.
 *
 * Returns: %TRUE if matched
 */
gboolean
lc_skill_matches_message(const LcSkill *skill, const gchar *body);

GType lc_skill_get_type(void) G_GNUC_CONST;
#define LC_TYPE_SKILL (lc_skill_get_type())

G_END_DECLS
