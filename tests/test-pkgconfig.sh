#!/bin/bash
# test-pkgconfig.sh - the generated .pc names the prefix it is installed at
#
# Copyright (C) 2026
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Two regressions, both of which shipped a libreclaw that pkg-config
# reported on happily and gcc then failed to compile against.
#
# The first: libreclaw-1.0.pc named only its template as a prerequisite,
# so a .pc generated once at /usr/local stayed newer than that template
# for ever and `make install PREFIX=/somewhere` installed a file naming
# /usr/local.  PREFIX arrives on the command line, which changes no file,
# so no prerequisite can see it -- `install` forces the regeneration and
# this asserts that both halves are in place.
#
# The second: the .pc named none of the bundled deps whose headers an
# installed libreclaw's own headers include, so `pkg-config --cflags`
# succeeded and gcc failed on <ai-glib.h>, which is line 24 of our own
# umbrella header.  Their headers ship under our include tree now, and
# the -I entries are generated from BUNDLED_DEPS in config.mk -- this
# asserts the two cannot drift apart.

set -uo pipefail

PASS=0
FAIL=0

check () {
    if [[ $# -ne 2 ]]
    then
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
    local tmpdir

    # CDPATH= is load-bearing.  With CDPATH set -- and it is set in any
    # shell config that offers bare `cd projectname` -- `cd` echoes the
    # directory it resolved to, so the command substitution captures that
    # line as well as pwd's.
    repo_root="$(CDPATH= cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
    makefile="${repo_root}/Makefile"

    # The outer `make test` exports its jobserver into MAKEFLAGS, and a
    # sub-make started from a plain shell command cannot claim a token --
    # it warns rather than fails, but the warning reads like a fault.
    unset MAKEFLAGS MFLAGS MAKELEVEL

    printf '\033[33m========================================\033[0m\n'
    printf '\033[33mpkg-config generation\033[0m\n'
    printf '\033[33m========================================\033[0m\n'

    grep -qE '^\$\(PROJECT_NAME\)-1\.0\.pc:.*config\.mk' "${makefile}"
    check ".pc rule depends on config.mk" "$?"

    grep -qE '^\s*@\$\(MAKE\).*pkgconfig' "${makefile}"
    check "install forces a regeneration" "$?"

    tmpdir="$(mktemp -d)"

    # The regression itself: generate at one prefix, then at another, and
    # the second must win.  Without the forced regeneration the file left
    # over from the first run is newer than every prerequisite and make
    # reports it up to date.
    local pc="${repo_root}/libreclaw-1.0.pc"

    make -C "${repo_root}" --no-print-directory pkgconfig \
        PREFIX="${tmpdir}/first" >/dev/null 2>&1
    grep -q "^prefix=${tmpdir}/first\$" "${pc}"
    check "generated at ${tmpdir}/first" "$?"

    make -C "${repo_root}" --no-print-directory pkgconfig \
        PREFIX="${tmpdir}/second" >/dev/null 2>&1
    grep -q "^prefix=${tmpdir}/second\$" "${pc}"
    check "regenerated at ${tmpdir}/second (was ${tmpdir}/first)" "$?"

    # Every bundled dep config.mk declares must reach the Cflags line, and
    # nothing else may appear there under bundled/.  A dep added to
    # BUNDLED_DEPS whose -I never arrives is the original bug again.
    local cflags bundled dep rc
    cflags="$(grep '^Cflags:' "${pc}")"
    bundled="$(grep -E '^BUNDLED_DEPS' "${repo_root}/config.mk" | \
        cut -d= -f2)"

    rc=0; [[ -n "${bundled}" ]] || rc=1
    check "config.mk declares BUNDLED_DEPS (got '${bundled}')" "${rc}"

    for dep in ${bundled}
    do
        rc=0; [[ "${cflags}" == *"/bundled/${dep}-1.0"* ]] || rc=1
        check "Cflags names bundled/${dep}-1.0" "${rc}"

        rc=0; [[ -d "${repo_root}/deps/${dep}/src" ]] || rc=1
        check "deps/${dep}/src is checked out" "${rc}"
    done

    local named declared
    named="$(printf '%s\n' "${cflags}" | tr ' ' '\n' | \
        sed -n 's|.*/bundled/\(.*\)-1\.0$|\1|p' | sort | tr '\n' ' ')"
    declared="$(printf '%s\n' "${bundled}" | tr ' ' '\n' | \
        sed '/^$/d' | sort | tr '\n' ' ')"
    rc=0; [[ "${named}" == "${declared}" ]] || rc=1
    check "Cflags names exactly BUNDLED_DEPS (got '${named}')" "${rc}"

    # Leave the tree's .pc at the prefix a plain build would produce.
    make -C "${repo_root}" --no-print-directory pkgconfig >/dev/null 2>&1
    rm -rf "${tmpdir}"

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
