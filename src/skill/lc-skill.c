/*
 * lc-skill.c - Skill definition loaded from a markdown file
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"

#include <string.h>

/* ------------------------------------------------------------------ */
/* Private structure                                                   */
/* ------------------------------------------------------------------ */

struct _LcSkill {
    gchar  *name;
    gchar  *description;
    GStrv   triggers;
    gchar  *content;
    gchar  *filepath;
};

G_DEFINE_BOXED_TYPE(LcSkill, lc_skill, lc_skill_copy, lc_skill_free)

/* ------------------------------------------------------------------ */
/* Parsing helpers                                                     */
/* ------------------------------------------------------------------ */

/**
 * find_frontmatter_end:
 * @text: full file content starting with "---\n"
 * @fm_start: (out): set to point past the opening "---\n"
 * @fm_end: (out): set to point at the closing "---\n"
 * @body_start: (out): set to point past the closing "---\n"
 *
 * Locates YAML frontmatter delimiters. The file must start with
 * "---" on the first line.
 *
 * Returns: %TRUE if valid frontmatter was found
 */
static gboolean
find_frontmatter_end(const gchar  *text,
                     const gchar **fm_start,
                     const gchar **fm_end,
                     const gchar **body_start)
{
    const gchar *second;

    if (!g_str_has_prefix(text, "---"))
        return FALSE;

    /* skip past opening "---" line */
    *fm_start = strchr(text + 3, '\n');
    if (*fm_start == NULL)
        return FALSE;
    (*fm_start)++;

    /* find closing "---" */
    second = strstr(*fm_start, "\n---");
    if (second == NULL)
        return FALSE;

    *fm_end = second;
    *body_start = second + 4;  /* past "\n---" */

    /* skip the newline after closing --- */
    if (**body_start == '\n')
        (*body_start)++;

    return TRUE;
}

/**
 * parse_triggers_from_yaml:
 * @fm_text: the YAML frontmatter text
 * @fm_len: length of @fm_text
 *
 * Very simple YAML parser for the triggers list. Looks for lines
 * matching "  - keyword" under a "triggers:" key. This avoids
 * pulling in yaml-glib for simple frontmatter parsing.
 *
 * Returns: (transfer full) (nullable): a GStrv of triggers
 */
static GStrv
parse_triggers_from_yaml(const gchar *fm_text, gsize fm_len)
{
    GPtrArray   *result;
    gchar       *copy;
    gchar       *line;
    gchar       *saveptr;
    gboolean     in_triggers = FALSE;

    result = g_ptr_array_new();
    copy = g_strndup(fm_text, fm_len);

    for (line = strtok_r(copy, "\n", &saveptr);
         line != NULL;
         line = strtok_r(NULL, "\n", &saveptr))
    {
        if (g_str_has_prefix(line, "triggers:")) {
            in_triggers = TRUE;
            continue;
        }

        if (in_triggers) {
            gchar *trimmed;

            /* Check if still in the list (starts with spaces/tabs + dash) */
            if (line[0] != ' ' && line[0] != '\t') {
                in_triggers = FALSE;
                continue;
            }

            trimmed = g_strstrip(g_strdup(line));
            if (g_str_has_prefix(trimmed, "- ")) {
                gchar *value;
                value = g_strstrip(g_strdup(trimmed + 2));
                /* Remove surrounding quotes if present */
                {
                    gsize vlen = strlen(value);
                    if (vlen >= 2 &&
                        ((value[0] == '"' && value[vlen - 1] == '"') ||
                         (value[0] == '\'' && value[vlen - 1] == '\'')))
                    {
                        memmove(value, value + 1, vlen - 2);
                        value[vlen - 2] = '\0';
                    }
                }
                g_ptr_array_add(result, value);
            }
            g_free(trimmed);
        }
    }

    g_free(copy);

    g_ptr_array_add(result, NULL);
    return (GStrv)g_ptr_array_free(result, FALSE);
}

/**
 * extract_yaml_string:
 * @fm_text: the YAML frontmatter text
 * @fm_len: length of @fm_text
 * @key: the key to find (e.g. "name")
 *
 * Simple key extraction: finds "key: value" on a line.
 *
 * Returns: (transfer full) (nullable): the value string
 */
static gchar *
extract_yaml_string(const gchar *fm_text, gsize fm_len, const gchar *key)
{
    g_autofree gchar *pattern = NULL;
    gchar            *copy;
    gchar            *line;
    gchar            *saveptr;
    gchar            *result = NULL;

    pattern = g_strdup_printf("%s:", key);
    copy = g_strndup(fm_text, fm_len);

    for (line = strtok_r(copy, "\n", &saveptr);
         line != NULL;
         line = strtok_r(NULL, "\n", &saveptr))
    {
        if (g_str_has_prefix(line, pattern)) {
            gchar *value;
            gsize  vlen;

            value = g_strstrip(g_strdup(line + strlen(pattern)));
            vlen = strlen(value);

            /* Remove surrounding quotes */
            if (vlen >= 2 &&
                ((value[0] == '"' && value[vlen - 1] == '"') ||
                 (value[0] == '\'' && value[vlen - 1] == '\'')))
            {
                memmove(value, value + 1, vlen - 2);
                value[vlen - 2] = '\0';
            }

            result = value;
            break;
        }
    }

    g_free(copy);
    return result;
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */

LcSkill *
lc_skill_new_from_string(const gchar *content, const gchar *filepath,
                          GError **error)
{
    LcSkill     *skill;
    const gchar *fm_start;
    const gchar *fm_end;
    const gchar *body_start;
    gsize        fm_len;

    g_return_val_if_fail(content != NULL, NULL);

    if (!find_frontmatter_end(content, &fm_start, &fm_end, &body_start)) {
        g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_PARSE,
                    "Skill file '%s': missing YAML frontmatter (---)",
                    filepath ? filepath : "<string>");
        return NULL;
    }

    fm_len = (gsize)(fm_end - fm_start);

    skill = g_slice_new0(LcSkill);
    skill->name        = extract_yaml_string(fm_start, fm_len, "name");
    skill->description = extract_yaml_string(fm_start, fm_len, "description");
    skill->triggers    = parse_triggers_from_yaml(fm_start, fm_len);
    skill->content     = g_strdup(body_start);
    skill->filepath    = g_strdup(filepath);

    if (skill->name == NULL || skill->name[0] == '\0') {
        g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_PARSE,
                    "Skill file '%s': missing required 'name' field",
                    filepath ? filepath : "<string>");
        lc_skill_free(skill);
        return NULL;
    }

    return skill;
}

LcSkill *
lc_skill_new_from_file(const gchar *filepath, GError **error)
{
    g_autofree gchar *contents = NULL;

    g_return_val_if_fail(filepath != NULL, NULL);

    if (!g_file_get_contents(filepath, &contents, NULL, error))
        return NULL;

    return lc_skill_new_from_string(contents, filepath, error);
}

void
lc_skill_free(LcSkill *skill)
{
    if (skill == NULL)
        return;

    g_free(skill->name);
    g_free(skill->description);
    g_strfreev(skill->triggers);
    g_free(skill->content);
    g_free(skill->filepath);
    g_slice_free(LcSkill, skill);
}

LcSkill *
lc_skill_copy(const LcSkill *skill)
{
    LcSkill *copy;

    if (skill == NULL)
        return NULL;

    copy = g_slice_new0(LcSkill);
    copy->name        = g_strdup(skill->name);
    copy->description = g_strdup(skill->description);
    copy->triggers    = g_strdupv(skill->triggers);
    copy->content     = g_strdup(skill->content);
    copy->filepath    = g_strdup(skill->filepath);

    return copy;
}

const gchar *
lc_skill_get_name(const LcSkill *skill)
{
    return skill != NULL ? skill->name : NULL;
}

const gchar *
lc_skill_get_description(const LcSkill *skill)
{
    return skill != NULL ? skill->description : NULL;
}

GStrv
lc_skill_get_triggers(const LcSkill *skill)
{
    return skill != NULL ? skill->triggers : NULL;
}

const gchar *
lc_skill_get_content(const LcSkill *skill)
{
    return skill != NULL ? skill->content : NULL;
}

const gchar *
lc_skill_get_filepath(const LcSkill *skill)
{
    return skill != NULL ? skill->filepath : NULL;
}

gboolean
lc_skill_matches_message(const LcSkill *skill, const gchar *body)
{
    g_autofree gchar *body_lower = NULL;
    guint i;

    if (skill == NULL || body == NULL)
        return FALSE;

    if (skill->triggers == NULL)
        return FALSE;

    body_lower = g_utf8_strdown(body, -1);

    for (i = 0; skill->triggers[i] != NULL; i++) {
        g_autofree gchar *trigger_lower = NULL;

        if (skill->triggers[i][0] == '\0')
            continue;

        trigger_lower = g_utf8_strdown(skill->triggers[i], -1);
        if (strstr(body_lower, trigger_lower) != NULL)
            return TRUE;
    }

    return FALSE;
}
