#!/bin/bash
# test-version-header.sh - the generated version header tracks config.mk
#
# Copyright (C) 2026
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Regression test.  lc-version.h used to depend only on lc-version.h.in, so
# bumping VERSION_MINOR in config.mk relinked the library under the new
# soname while leaving the header reporting the old numbers.  Nothing
# failed; LC_CHECK_VERSION simply returned FALSE for a version the library
# genuinely was, and kept doing so across rebuilds until someone touched
# the template or ran clean.

set -uo pipefail

PASS=0
FAIL=0

check () {
    if [[ $# -ne 2 ]]
    then
        # shellcheck disable=SC2016  # backticks are literal text
        echo '`check()` requires 2 positional arguments'
        echo 'check <description> <condition-result>'
        exit 1
    fi

    local description="${1}"
    local result="${2}"

    if [[ "${result}" == "0" ]]
    then
        printf '\033[32mok\033[0m %s\n' "${description}"
        PASS=$((PASS + 1))
    else
        printf '\033[31mnot ok\033[0m %s\n' "${description}"
        FAIL=$((FAIL + 1))
    fi
}

main () {
    local repo_root
    local makefile

    # CDPATH= is load-bearing.  With CDPATH set -- and it is set in any
    # shell config that offers bare `cd projectname` -- `cd` echoes the
    # directory it resolved to, so the command substitution captures that
    # line as well as pwd's and repo_root ends up holding two paths.
    repo_root="$(CDPATH='' cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
    makefile="${repo_root}/Makefile"

    printf '\033[33m========================================\033[0m\n'
    printf '\033[33mVersion header regeneration\033[0m\n'
    printf '\033[33m========================================\033[0m\n'

    # The rule must name config.mk as a prerequisite.  Asserting on the rule
    # rather than running a full build keeps this test fast enough to belong
    # in the default suite -- a real rebuild of libreclaw takes minutes.
    grep -qE '^\$\(OUTDIR\)/lc-version\.h:.*config\.mk' "${makefile}"
    check "lc-version.h depends on config.mk" "$?"

    # And the version actually shipped must match what config.mk declares.
    #
    # `make test` names its own tree in LC_BUILD_DIR, and only that tree is
    # checked.  `make clean` removes one build type, so after a debug or
    # ASan build a version bump followed by `make clean all test` left
    # build/debug holding the previous version's header, and this test
    # failed a release gate over a tree the gate had not built -- reading
    # exactly like the regression it exists to catch.  A stale header in
    # the tree under test still fails.  Run by hand with no LC_BUILD_DIR,
    # every tree that exists is checked, as before.
    local cfg_major cfg_minor cfg_micro
    cfg_major="$(grep -E '^VERSION_MAJOR' "${repo_root}/config.mk" | awk '{print $3}')"
    cfg_minor="$(grep -E '^VERSION_MINOR' "${repo_root}/config.mk" | awk '{print $3}')"
    cfg_micro="$(grep -E '^VERSION_MICRO' "${repo_root}/config.mk" | awk '{print $3}')"

    local -a trees=()
    if [[ -n "${LC_BUILD_DIR:-}" ]]
    then
        trees=("${LC_BUILD_DIR}")
    else
        trees=("${repo_root}/build/release" "${repo_root}/build/debug")
    fi

    local checked=0
    local tree
    for tree in "${trees[@]}"
    do
        local header="${tree}/lc-version.h"
        if [[ ! -f "${header}" ]]
        then
            # A tree `make test` just built always has its header.
            if [[ -n "${LC_BUILD_DIR:-}" ]]
            then
                check "${tree} has lc-version.h" 1
            fi
            continue
        fi
        checked=1

        local h_major h_minor h_micro
        h_major="$(grep -E '^#define LC_VERSION_MAJOR' "${header}" | awk '{print $3}')"
        h_minor="$(grep -E '^#define LC_VERSION_MINOR' "${header}" | awk '{print $3}')"
        h_micro="$(grep -E '^#define LC_VERSION_MICRO' "${header}" | awk '{print $3}')"

        [[ "${h_major}.${h_minor}.${h_micro}" == "${cfg_major}.${cfg_minor}.${cfg_micro}" ]]
        check "${tree#"${repo_root}/"} header reports ${cfg_major}.${cfg_minor}.${cfg_micro} (got ${h_major}.${h_minor}.${h_micro})" "$?"
    done

    if [[ "${checked}" == "0" ]]
    then
        printf '\033[33mskip\033[0m no build tree present; rule check only\n'
    fi

    echo ''
    if [[ "${FAIL}" -eq 0 ]]
    then
        printf '\033[32mAll %d tests passed.\033[0m\n' "${PASS}"
        exit 0
    else
        printf '\033[31m%d of %d tests failed.\033[0m\n' "${FAIL}" "$((PASS + FAIL))"
        exit 1
    fi
}

main "$@"
