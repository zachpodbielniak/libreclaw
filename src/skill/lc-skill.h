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
/**
 * lc_skill_get_triggers:
 * @skill: the instance to query
 *
 * Returns: (transfer none) (nullable): the borrowed value; valid while the instance is unchanged
 */
GStrv         lc_skill_get_triggers     (const LcSkill *skill);
const gchar * lc_skill_get_content      (const LcSkill *skill);
const gchar * lc_skill_get_filepath     (const LcSkill *skill);

/**
 * LcSkillPayloadKind:
 * @LC_SKILL_PAYLOAD_NONE: no payload; the skill only injects context
 *   (the behaviour of every skill before 0.24.0)
 * @LC_SKILL_PAYLOAD_SHELL: run a shell command
 * @LC_SKILL_PAYLOAD_AI_PROMPT: send a prompt to an AI session
 *
 * What a skill *does* when invoked, as distinct from what it injects.
 *
 * Since: 0.24.0
 */
typedef enum {
    LC_SKILL_PAYLOAD_NONE = 0,
    LC_SKILL_PAYLOAD_SHELL,
    LC_SKILL_PAYLOAD_AI_PROMPT
} LcSkillPayloadKind;

/**
 * lc_skill_get_payload_kind:
 * @skill: an #LcSkill
 *
 * Returns: the skill's payload kind, or %LC_SKILL_PAYLOAD_NONE when the
 * frontmatter declares none.
 *
 * Since: 0.24.0
 */
LcSkillPayloadKind
lc_skill_get_payload_kind(const LcSkill *skill);

/**
 * lc_skill_get_payload:
 * @skill: an #LcSkill
 *
 * Returns the command or prompt text, depending on the payload kind.
 *
 * Returns: (transfer none) (nullable): the payload, or %NULL
 *
 * Since: 0.24.0
 */
const gchar *
lc_skill_get_payload(const LcSkill *skill);

/**
 * lc_skill_is_executable:
 * @skill: an #LcSkill
 *
 * Returns: %TRUE when the skill declares a payload kind other than
 * %LC_SKILL_PAYLOAD_NONE *and* carries a non-empty payload.
 *
 * A skill being executable is necessary but not sufficient to run it —
 * see `skills.execution.enabled`, which is off by default because
 * anything dropped into the watched skills directory is loaded
 * automatically.
 *
 * Since: 0.24.0
 */
gboolean
lc_skill_is_executable(const LcSkill *skill);

/**
 * lc_skill_matched_trigger:
 * @skill: an #LcSkill
 * @body: the message body to check
 *
 * Like lc_skill_matches_message(), but reports *which* trigger matched
 * so it can be recorded against the run.
 *
 * Returns: (transfer none) (nullable): the matching trigger, or %NULL
 *
 * Since: 0.24.0
 */
const gchar *
lc_skill_matched_trigger(const LcSkill *skill, const gchar *body);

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
