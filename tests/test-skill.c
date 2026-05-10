/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-skill.c - Unit tests for LcSkill and LcSkillManager
 */

#include "libreclaw.h"
#include <glib/gstdio.h>
#include <string.h>

/* ================================================================= */
/* Test fixtures                                                      */
/* ================================================================= */

static const gchar *VALID_SKILL =
    "---\n"
    "name: git-workflow\n"
    "description: Git branching best practices\n"
    "triggers:\n"
    "  - git\n"
    "  - branch\n"
    "  - merge\n"
    "---\n"
    "# Git Workflow\n"
    "Always use feature branches.\n";

static const gchar *SKILL_NO_TRIGGERS =
    "---\n"
    "name: style-guide\n"
    "description: Code style guide\n"
    "---\n"
    "Use 4-space indentation.\n";

static const gchar *SKILL_QUOTED_TRIGGERS =
    "---\n"
    "name: deploy\n"
    "triggers:\n"
    "  - \"deploy\"\n"
    "  - 'release'\n"
    "---\n"
    "Deploy content.\n";

static const gchar *SKILL_MISSING_FRONTMATTER =
    "# No Frontmatter\n"
    "This file has no YAML frontmatter.\n";

static const gchar *SKILL_MISSING_NAME =
    "---\n"
    "description: Has no name field\n"
    "triggers:\n"
    "  - test\n"
    "---\n"
    "Content here.\n";

/* ================================================================= */
/* Tests: LcSkill parsing                                             */
/* ================================================================= */

static void
test_skill_parse_valid(void)
{
    LcSkill *skill;
    GError  *error = NULL;
    GStrv    triggers;

    skill = lc_skill_new_from_string(VALID_SKILL, "test.md", &error);
    g_assert_no_error(error);
    g_assert_nonnull(skill);

    g_assert_cmpstr(lc_skill_get_name(skill), ==, "git-workflow");
    g_assert_cmpstr(lc_skill_get_description(skill), ==,
                    "Git branching best practices");

    triggers = lc_skill_get_triggers(skill);
    g_assert_nonnull(triggers);
    g_assert_cmpstr(triggers[0], ==, "git");
    g_assert_cmpstr(triggers[1], ==, "branch");
    g_assert_cmpstr(triggers[2], ==, "merge");
    g_assert_null(triggers[3]);

    g_assert_nonnull(lc_skill_get_content(skill));
    g_assert_true(strstr(lc_skill_get_content(skill),
                         "feature branches") != NULL);

    g_assert_cmpstr(lc_skill_get_filepath(skill), ==, "test.md");

    lc_skill_free(skill);
}

static void
test_skill_missing_frontmatter(void)
{
    LcSkill *skill;
    GError  *error = NULL;

    skill = lc_skill_new_from_string(SKILL_MISSING_FRONTMATTER,
                                     "bad.md", &error);
    g_assert_null(skill);
    g_assert_error(error, LC_ERROR, LC_ERROR_CONFIG_PARSE);
    g_error_free(error);
}

static void
test_skill_missing_name(void)
{
    LcSkill *skill;
    GError  *error = NULL;

    skill = lc_skill_new_from_string(SKILL_MISSING_NAME,
                                     "noname.md", &error);
    g_assert_null(skill);
    g_assert_error(error, LC_ERROR, LC_ERROR_CONFIG_PARSE);
    g_error_free(error);
}

static void
test_skill_no_triggers(void)
{
    LcSkill *skill;
    GError  *error = NULL;

    skill = lc_skill_new_from_string(SKILL_NO_TRIGGERS,
                                     "style.md", &error);
    g_assert_no_error(error);
    g_assert_nonnull(skill);

    g_assert_cmpstr(lc_skill_get_name(skill), ==, "style-guide");

    /* Should not match anything without triggers */
    g_assert_false(lc_skill_matches_message(skill, "anything"));

    lc_skill_free(skill);
}

static void
test_skill_quoted_triggers(void)
{
    LcSkill *skill;
    GError  *error = NULL;
    GStrv    triggers;

    skill = lc_skill_new_from_string(SKILL_QUOTED_TRIGGERS,
                                     "deploy.md", &error);
    g_assert_no_error(error);
    g_assert_nonnull(skill);

    triggers = lc_skill_get_triggers(skill);
    g_assert_nonnull(triggers);
    g_assert_cmpstr(triggers[0], ==, "deploy");
    g_assert_cmpstr(triggers[1], ==, "release");

    lc_skill_free(skill);
}

/* ================================================================= */
/* Tests: keyword matching                                            */
/* ================================================================= */

static void
test_skill_matches_case_insensitive(void)
{
    LcSkill *skill;
    GError  *error = NULL;

    skill = lc_skill_new_from_string(VALID_SKILL, "test.md", &error);
    g_assert_no_error(error);
    g_assert_nonnull(skill);

    /* Exact match */
    g_assert_true(lc_skill_matches_message(skill, "git push"));

    /* Case-insensitive */
    g_assert_true(lc_skill_matches_message(skill, "GIT is great"));
    g_assert_true(lc_skill_matches_message(skill, "How to MERGE?"));

    /* Substring match */
    g_assert_true(lc_skill_matches_message(
        skill, "I want to branch off main"));

    /* No match */
    g_assert_false(lc_skill_matches_message(skill, "hello world"));
    g_assert_false(lc_skill_matches_message(skill, "deploy now"));

    /* Edge cases */
    g_assert_false(lc_skill_matches_message(skill, NULL));
    g_assert_false(lc_skill_matches_message(skill, ""));
    g_assert_false(lc_skill_matches_message(NULL, "git"));

    lc_skill_free(skill);
}

/* ================================================================= */
/* Tests: LcSkill copy                                                */
/* ================================================================= */

static void
test_skill_copy(void)
{
    LcSkill *skill;
    LcSkill *copy;
    GError  *error = NULL;

    skill = lc_skill_new_from_string(VALID_SKILL, "test.md", &error);
    g_assert_no_error(error);
    g_assert_nonnull(skill);

    copy = lc_skill_copy(skill);
    g_assert_nonnull(copy);

    g_assert_cmpstr(lc_skill_get_name(copy), ==,
                    lc_skill_get_name(skill));
    g_assert_cmpstr(lc_skill_get_description(copy), ==,
                    lc_skill_get_description(skill));
    g_assert_cmpstr(lc_skill_get_content(copy), ==,
                    lc_skill_get_content(skill));
    g_assert_cmpstr(lc_skill_get_filepath(copy), ==,
                    lc_skill_get_filepath(skill));

    /* Copy should match independently */
    g_assert_true(lc_skill_matches_message(copy, "git push"));

    lc_skill_free(skill);
    lc_skill_free(copy);
}

/* ================================================================= */
/* Tests: LcSkillManager with temp directory                          */
/* ================================================================= */

static gchar *
create_temp_skills_dir(void)
{
    gchar    *dir;
    gchar    *path;
    GError   *error = NULL;

    dir = g_dir_make_tmp("test-skills-XXXXXX", &error);
    g_assert_no_error(error);
    g_assert_nonnull(dir);

    /* Write a valid skill file */
    path = g_build_filename(dir, "git-workflow.md", NULL);
    g_file_set_contents(path, VALID_SKILL, -1, &error);
    g_assert_no_error(error);
    g_free(path);

    /* Write another skill file */
    path = g_build_filename(dir, "deploy.md", NULL);
    g_file_set_contents(path, SKILL_QUOTED_TRIGGERS, -1, &error);
    g_assert_no_error(error);
    g_free(path);

    /* Write a non-.md file (should be ignored) */
    path = g_build_filename(dir, "readme.txt", NULL);
    g_file_set_contents(path, "not a skill", -1, &error);
    g_assert_no_error(error);
    g_free(path);

    return dir;
}

/*
 * create_temp_org_skills_dir:
 *
 * Like create_temp_skills_dir(), but populates the directory with
 * .org skill files instead of .md.  The file content is identical —
 * only the suffix differs — so this also exercises the assumption
 * that the YAML-frontmatter parser is format-agnostic.
 */
static gchar *
create_temp_org_skills_dir(void)
{
    gchar    *dir;
    gchar    *path;
    GError   *error = NULL;

    dir = g_dir_make_tmp("test-skills-org-XXXXXX", &error);
    g_assert_no_error(error);
    g_assert_nonnull(dir);

    /* .org skill file */
    path = g_build_filename(dir, "git-workflow.org", NULL);
    g_file_set_contents(path, VALID_SKILL, -1, &error);
    g_assert_no_error(error);
    g_free(path);

    /* Another .org skill file */
    path = g_build_filename(dir, "deploy.org", NULL);
    g_file_set_contents(path, SKILL_QUOTED_TRIGGERS, -1, &error);
    g_assert_no_error(error);
    g_free(path);

    /* A non-skill file (should be ignored) */
    path = g_build_filename(dir, "readme.txt", NULL);
    g_file_set_contents(path, "not a skill", -1, &error);
    g_assert_no_error(error);
    g_free(path);

    return dir;
}

static void
cleanup_temp_dir(const gchar *dir)
{
    GDir        *d;
    const gchar *name;

    d = g_dir_open(dir, 0, NULL);
    if (d != NULL) {
        while ((name = g_dir_read_name(d)) != NULL) {
            g_autofree gchar *path = NULL;

            path = g_build_filename(dir, name, NULL);
            if (g_file_test(path, G_FILE_TEST_IS_DIR))
                cleanup_temp_dir(path);
            else
                g_unlink(path);
        }
        g_dir_close(d);
    }
    g_rmdir(dir);
}

static void
test_skill_manager_scan(void)
{
    g_autofree gchar *dir = NULL;
    LcSkillManager   *mgr;

    dir = create_temp_skills_dir();

    mgr = lc_skill_manager_new(dir);
    g_assert_nonnull(mgr);

    /* Should have loaded 2 .md files (not the .txt) */
    g_assert_cmpuint(lc_skill_manager_get_skill_count(mgr), ==, 2);

    g_object_unref(mgr);
    cleanup_temp_dir(dir);
}

static void
test_skill_manager_match(void)
{
    g_autofree gchar *dir = NULL;
    LcSkillManager   *mgr;
    g_autofree gchar *result = NULL;

    dir = create_temp_skills_dir();
    mgr = lc_skill_manager_new(dir);

    /* Should match git-workflow skill */
    result = lc_skill_manager_match(mgr, "How do I git merge?");
    g_assert_nonnull(result);
    g_assert_true(strstr(result, "# Skill: git-workflow") != NULL);
    g_assert_true(strstr(result, "feature branches") != NULL);

    g_object_unref(mgr);
    cleanup_temp_dir(dir);
}

static void
test_skill_manager_no_match(void)
{
    g_autofree gchar *dir = NULL;
    LcSkillManager   *mgr;
    gchar            *result;

    dir = create_temp_skills_dir();
    mgr = lc_skill_manager_new(dir);

    /* Should not match anything */
    result = lc_skill_manager_match(mgr, "hello world");
    g_assert_null(result);

    g_object_unref(mgr);
    cleanup_temp_dir(dir);
}

static void
test_skill_manager_empty_dir(void)
{
    g_autofree gchar *dir = NULL;
    LcSkillManager   *mgr;
    GError           *error = NULL;

    dir = g_dir_make_tmp("test-skills-empty-XXXXXX", &error);
    g_assert_no_error(error);

    mgr = lc_skill_manager_new(dir);
    g_assert_nonnull(mgr);
    g_assert_cmpuint(lc_skill_manager_get_skill_count(mgr), ==, 0);

    g_assert_null(lc_skill_manager_match(mgr, "anything"));

    g_object_unref(mgr);
    g_rmdir(dir);
}

static void
test_skill_manager_recursive_scan(void)
{
    g_autofree gchar *dir    = NULL;
    g_autofree gchar *subdir = NULL;
    gchar            *path;
    LcSkillManager   *mgr;
    g_autofree gchar *result = NULL;
    GError           *error  = NULL;

    /* Create top-level dir with one skill */
    dir = create_temp_skills_dir();   /* 2 .md files + 1 .txt */

    /* Create a subdirectory with another skill */
    subdir = g_build_filename(dir, "advanced", NULL);
    g_mkdir_with_parents(subdir, 0755);

    path = g_build_filename(subdir, "docker.md", NULL);
    g_file_set_contents(path,
        "---\n"
        "name: docker\n"
        "triggers:\n"
        "  - docker\n"
        "  - container\n"
        "---\n"
        "# Docker\n"
        "Use multi-stage builds.\n",
        -1, &error);
    g_assert_no_error(error);
    g_free(path);

    /* Create a nested subdirectory with another skill */
    {
        g_autofree gchar *nested = NULL;

        nested = g_build_filename(subdir, "deep", NULL);
        g_mkdir_with_parents(nested, 0755);

        path = g_build_filename(nested, "k8s.md", NULL);
        g_file_set_contents(path,
            "---\n"
            "name: kubernetes\n"
            "triggers:\n"
            "  - kubernetes\n"
            "  - k8s\n"
            "---\n"
            "# Kubernetes\n"
            "Use namespaces.\n",
            -1, &error);
        g_assert_no_error(error);
        g_free(path);
    }

    mgr = lc_skill_manager_new(dir);
    g_assert_nonnull(mgr);

    /* 2 from top-level + 1 from advanced/ + 1 from advanced/deep/ */
    g_assert_cmpuint(lc_skill_manager_get_skill_count(mgr), ==, 4);

    /* Match the subdirectory skill */
    result = lc_skill_manager_match(mgr, "How do I use docker?");
    g_assert_nonnull(result);
    g_assert_true(strstr(result, "# Skill: docker") != NULL);
    g_assert_true(strstr(result, "multi-stage") != NULL);

    g_object_unref(mgr);
    cleanup_temp_dir(dir);
}

/* ================================================================= */
/* Tests: .org file support                                           */
/*                                                                    */
/* The skill manager accepts both .md and .org as valid skill         */
/* extensions.  The body parser is format-agnostic — it only consumes */
/* YAML frontmatter delimited by `---` followed by free-form          */
/* content — so an Org-mode file that follows the same convention is  */
/* handled identically to a Markdown one.                             */
/* ================================================================= */

static void
test_skill_parse_valid_org(void)
{
    LcSkill *skill;
    GError  *error = NULL;
    GStrv    triggers;

    /* Identical content, only the recorded filepath differs. */
    skill = lc_skill_new_from_string(VALID_SKILL, "test.org", &error);
    g_assert_no_error(error);
    g_assert_nonnull(skill);

    g_assert_cmpstr(lc_skill_get_name(skill), ==, "git-workflow");
    g_assert_cmpstr(lc_skill_get_filepath(skill), ==, "test.org");

    triggers = lc_skill_get_triggers(skill);
    g_assert_nonnull(triggers);
    g_assert_cmpstr(triggers[0], ==, "git");

    lc_skill_free(skill);
}

static void
test_skill_manager_scan_org_only(void)
{
    g_autofree gchar *dir = NULL;
    LcSkillManager   *mgr;

    dir = create_temp_org_skills_dir();

    mgr = lc_skill_manager_new(dir);
    g_assert_nonnull(mgr);

    /* Both .org files load; the .txt is skipped. */
    g_assert_cmpuint(lc_skill_manager_get_skill_count(mgr), ==, 2);

    g_object_unref(mgr);
    cleanup_temp_dir(dir);
}

static void
test_skill_manager_match_org(void)
{
    g_autofree gchar *dir    = NULL;
    LcSkillManager   *mgr;
    g_autofree gchar *result = NULL;

    /* Same matching semantics as .md — content is what's parsed,
     * extension just gates discovery. */
    dir = create_temp_org_skills_dir();
    mgr = lc_skill_manager_new(dir);

    result = lc_skill_manager_match(mgr, "How do I git merge?");
    g_assert_nonnull(result);
    g_assert_true(strstr(result, "# Skill: git-workflow") != NULL);
    g_assert_true(strstr(result, "feature branches") != NULL);

    g_object_unref(mgr);
    cleanup_temp_dir(dir);
}

static void
test_skill_manager_scan_mixed_md_and_org(void)
{
    g_autofree gchar *dir = NULL;
    gchar            *path;
    LcSkillManager   *mgr;
    GError           *error = NULL;

    /* Start with two .md files + one .txt (the helper's default). */
    dir = create_temp_skills_dir();

    /* Drop a .org skill into the same directory. */
    path = g_build_filename(dir, "docker.org", NULL);
    g_file_set_contents(path,
        "---\n"
        "name: docker\n"
        "triggers:\n"
        "  - docker\n"
        "---\n"
        "Use multi-stage builds.\n",
        -1, &error);
    g_assert_no_error(error);
    g_free(path);

    mgr = lc_skill_manager_new(dir);
    g_assert_nonnull(mgr);

    /* 2 .md + 1 .org = 3.  .txt remains ignored. */
    g_assert_cmpuint(lc_skill_manager_get_skill_count(mgr), ==, 3);

    g_object_unref(mgr);
    cleanup_temp_dir(dir);
}

static void
test_skill_manager_scan_recursive_org(void)
{
    g_autofree gchar *dir    = NULL;
    g_autofree gchar *subdir = NULL;
    gchar            *path;
    LcSkillManager   *mgr;
    g_autofree gchar *result = NULL;
    GError           *error  = NULL;

    /* Top-level: 2 .md skills + 1 .txt (ignored). */
    dir = create_temp_skills_dir();

    /* Nest an .org skill in a subdirectory — recursion + extension
     * handling must compose. */
    subdir = g_build_filename(dir, "advanced", NULL);
    g_mkdir_with_parents(subdir, 0755);

    path = g_build_filename(subdir, "kubernetes.org", NULL);
    g_file_set_contents(path,
        "---\n"
        "name: kubernetes\n"
        "triggers:\n"
        "  - kubernetes\n"
        "  - k8s\n"
        "---\n"
        "* Kubernetes\n"
        "Use namespaces.\n",
        -1, &error);
    g_assert_no_error(error);
    g_free(path);

    mgr = lc_skill_manager_new(dir);
    g_assert_nonnull(mgr);

    /* 2 (top, .md) + 1 (subdir, .org) = 3. */
    g_assert_cmpuint(lc_skill_manager_get_skill_count(mgr), ==, 3);

    /* Match the nested .org skill specifically. */
    result = lc_skill_manager_match(mgr, "deploy to kubernetes");
    g_assert_nonnull(result);
    g_assert_true(strstr(result, "# Skill: kubernetes") != NULL);
    g_assert_true(strstr(result, "namespaces") != NULL);

    g_object_unref(mgr);
    cleanup_temp_dir(dir);
}

static void
test_skill_manager_org_extension_case_sensitive(void)
{
    /* Edge case: the suffix check is case-sensitive (g_str_has_suffix
     * is byte-exact).  ".ORG" / ".Md" must NOT be picked up.  This
     * locks in the current behaviour so a future "make it case-
     * insensitive" change is a deliberate decision, not an accident. */
    g_autofree gchar *dir = NULL;
    gchar            *path;
    LcSkillManager   *mgr;
    GError           *error = NULL;

    dir = g_dir_make_tmp("test-skills-case-XXXXXX", &error);
    g_assert_no_error(error);

    path = g_build_filename(dir, "shouty.ORG", NULL);
    g_file_set_contents(path, VALID_SKILL, -1, &error);
    g_assert_no_error(error);
    g_free(path);

    path = g_build_filename(dir, "mixed.Md", NULL);
    g_file_set_contents(path, VALID_SKILL, -1, &error);
    g_assert_no_error(error);
    g_free(path);

    mgr = lc_skill_manager_new(dir);
    g_assert_nonnull(mgr);

    /* Neither uppercase variant qualifies. */
    g_assert_cmpuint(lc_skill_manager_get_skill_count(mgr), ==, 0);

    g_object_unref(mgr);
    cleanup_temp_dir(dir);
}

static void
test_skill_manager_org_substring_not_suffix(void)
{
    /* Edge case: filenames that *contain* ".org" or ".md" but don't
     * end with them must be rejected.  Examples: "notes.org.bak"
     * (editor backup), "myorg.txt" (".org" inside the stem). */
    g_autofree gchar *dir = NULL;
    gchar            *path;
    LcSkillManager   *mgr;
    GError           *error = NULL;

    dir = g_dir_make_tmp("test-skills-substr-XXXXXX", &error);
    g_assert_no_error(error);

    path = g_build_filename(dir, "notes.org.bak", NULL);
    g_file_set_contents(path, VALID_SKILL, -1, &error);
    g_assert_no_error(error);
    g_free(path);

    path = g_build_filename(dir, "myorg.txt", NULL);
    g_file_set_contents(path, VALID_SKILL, -1, &error);
    g_assert_no_error(error);
    g_free(path);

    path = g_build_filename(dir, "foo.md.swp", NULL);
    g_file_set_contents(path, VALID_SKILL, -1, &error);
    g_assert_no_error(error);
    g_free(path);

    mgr = lc_skill_manager_new(dir);
    g_assert_nonnull(mgr);

    /* None of the above end in exactly ".md" or ".org". */
    g_assert_cmpuint(lc_skill_manager_get_skill_count(mgr), ==, 0);

    g_object_unref(mgr);
    cleanup_temp_dir(dir);
}

static void
test_skill_manager_org_hidden_files_skipped(void)
{
    /* Hidden files (leading dot) are skipped regardless of suffix —
     * an editor swap-file like ".#foo.org" or ".bar.md.swp" must not
     * be treated as a skill candidate. */
    g_autofree gchar *dir = NULL;
    gchar            *path;
    LcSkillManager   *mgr;
    GError           *error = NULL;

    dir = g_dir_make_tmp("test-skills-hidden-XXXXXX", &error);
    g_assert_no_error(error);

    path = g_build_filename(dir, ".hidden.org", NULL);
    g_file_set_contents(path, VALID_SKILL, -1, &error);
    g_assert_no_error(error);
    g_free(path);

    path = g_build_filename(dir, ".hidden.md", NULL);
    g_file_set_contents(path, VALID_SKILL, -1, &error);
    g_assert_no_error(error);
    g_free(path);

    /* One real .org file to confirm scanning still works. */
    path = g_build_filename(dir, "real.org", NULL);
    g_file_set_contents(path, VALID_SKILL, -1, &error);
    g_assert_no_error(error);
    g_free(path);

    mgr = lc_skill_manager_new(dir);
    g_assert_nonnull(mgr);

    /* Only "real.org" should have been picked up. */
    g_assert_cmpuint(lc_skill_manager_get_skill_count(mgr), ==, 1);

    g_object_unref(mgr);
    cleanup_temp_dir(dir);
}

static void
test_skill_manager_org_empty_stem(void)
{
    /* Edge case: bare ".org" / ".md" with no stem.  These ARE
     * hidden (leading dot) so the hidden-file filter catches them
     * before the suffix check.  This test pins down the precedence —
     * if the hidden check were ever removed, the suffix check alone
     * would happily load ".org", which we'd want to know about. */
    g_autofree gchar *dir = NULL;
    gchar            *path;
    LcSkillManager   *mgr;
    GError           *error = NULL;

    dir = g_dir_make_tmp("test-skills-emptystem-XXXXXX", &error);
    g_assert_no_error(error);

    path = g_build_filename(dir, ".org", NULL);
    g_file_set_contents(path, VALID_SKILL, -1, &error);
    g_assert_no_error(error);
    g_free(path);

    path = g_build_filename(dir, ".md", NULL);
    g_file_set_contents(path, VALID_SKILL, -1, &error);
    g_assert_no_error(error);
    g_free(path);

    mgr = lc_skill_manager_new(dir);
    g_assert_nonnull(mgr);
    g_assert_cmpuint(lc_skill_manager_get_skill_count(mgr), ==, 0);

    g_object_unref(mgr);
    cleanup_temp_dir(dir);
}

static void
test_skill_manager_org_invalid_frontmatter(void)
{
    /* Edge case: an .org file without YAML frontmatter is still
     * filtered by the suffix check (so the load is attempted) but
     * then rejected by the parser.  The directory scan must survive
     * the parse failure and continue to the next file. */
    g_autofree gchar *dir = NULL;
    gchar            *path;
    LcSkillManager   *mgr;
    GError           *error = NULL;

    dir = g_dir_make_tmp("test-skills-badorg-XXXXXX", &error);
    g_assert_no_error(error);

    /* Bad: no frontmatter. */
    path = g_build_filename(dir, "broken.org", NULL);
    g_file_set_contents(path, SKILL_MISSING_FRONTMATTER, -1, &error);
    g_assert_no_error(error);
    g_free(path);

    /* Good: must still load even though a sibling failed. */
    path = g_build_filename(dir, "good.org", NULL);
    g_file_set_contents(path, VALID_SKILL, -1, &error);
    g_assert_no_error(error);
    g_free(path);

    /* The scanner emits g_warning() for the broken file.  Under
     * g_test this would otherwise abort — declare it expected so the
     * recovery behaviour can be asserted. */
    g_test_expect_message("LibreClaw", G_LOG_LEVEL_WARNING,
                          "Failed to load skill 'broken.org'*");

    mgr = lc_skill_manager_new(dir);
    g_assert_nonnull(mgr);

    g_test_assert_expected_messages();

    /* Only the well-formed file made it in. */
    g_assert_cmpuint(lc_skill_manager_get_skill_count(mgr), ==, 1);

    g_object_unref(mgr);
    cleanup_temp_dir(dir);
}

/* ================================================================= */
/* Main                                                               */
/* ================================================================= */

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    /* LcSkill parsing */
    g_test_add_func("/skill/parse-valid",
                    test_skill_parse_valid);
    g_test_add_func("/skill/missing-frontmatter",
                    test_skill_missing_frontmatter);
    g_test_add_func("/skill/missing-name",
                    test_skill_missing_name);
    g_test_add_func("/skill/no-triggers",
                    test_skill_no_triggers);
    g_test_add_func("/skill/quoted-triggers",
                    test_skill_quoted_triggers);

    /* Matching */
    g_test_add_func("/skill/matches-case-insensitive",
                    test_skill_matches_case_insensitive);
    g_test_add_func("/skill/copy",
                    test_skill_copy);

    /* LcSkillManager */
    g_test_add_func("/skill-manager/scan",
                    test_skill_manager_scan);
    g_test_add_func("/skill-manager/match",
                    test_skill_manager_match);
    g_test_add_func("/skill-manager/no-match",
                    test_skill_manager_no_match);
    g_test_add_func("/skill-manager/empty-dir",
                    test_skill_manager_empty_dir);
    g_test_add_func("/skill-manager/recursive-scan",
                    test_skill_manager_recursive_scan);

    /* .org file support */
    g_test_add_func("/skill/parse-valid-org",
                    test_skill_parse_valid_org);
    g_test_add_func("/skill-manager/scan-org-only",
                    test_skill_manager_scan_org_only);
    g_test_add_func("/skill-manager/match-org",
                    test_skill_manager_match_org);
    g_test_add_func("/skill-manager/scan-mixed-md-and-org",
                    test_skill_manager_scan_mixed_md_and_org);
    g_test_add_func("/skill-manager/recursive-scan-org",
                    test_skill_manager_scan_recursive_org);
    g_test_add_func("/skill-manager/org-extension-case-sensitive",
                    test_skill_manager_org_extension_case_sensitive);
    g_test_add_func("/skill-manager/org-substring-not-suffix",
                    test_skill_manager_org_substring_not_suffix);
    g_test_add_func("/skill-manager/org-hidden-files-skipped",
                    test_skill_manager_org_hidden_files_skipped);
    g_test_add_func("/skill-manager/org-empty-stem",
                    test_skill_manager_org_empty_stem);
    g_test_add_func("/skill-manager/org-invalid-frontmatter",
                    test_skill_manager_org_invalid_frontmatter);

    return g_test_run();
}
