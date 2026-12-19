#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# test-embedded-no-matrix-glib.sh - liblc carries no matrix-glib and no
# SQLCipher (VENTURE #472, decision 0b6f1393).
#
# liblc is what an embedding host links: clawtilla's daemon and cmacs.
# They need plain SQLite (FTS5), and SQLCipher replaces it process wide,
# so the matrix-glib channel lives only in the libreclaw executable.  A
# static link pulls an archive member in by any reference, so one call
# from liblc into matrix-glib would drag it, orm-glib, the vodozemac shim
# and SQLCipher into every host.  This fails on any such symbol, defined
# or wanted, in the static or the shared library, and on SQLCipher in the
# shared library's NEEDED list -- whether or not MATRIX_GLIB=1 was used.
#
# Environment: LC_BUILD_DIR, the build output directory (build/release).

set -euo pipefail

case "${1:-}" in
    -h|--help)
        echo 'Usage: LC_BUILD_DIR=build/release test-embedded-no-matrix-glib.sh'
        echo ''
        echo 'Fails if liblc-1.0.a or liblc-1.0.so defines or needs a'
        echo 'matrix-glib, orm-glib, vodozemac-shim or SQLCipher symbol.'
        echo ''
        echo 'Example: LC_BUILD_DIR=build/release bash tests/test-embedded-no-matrix-glib.sh'
        exit 0
        ;;
    --license)
        echo 'AGPL-3.0-or-later'
        exit 0
        ;;
esac

build_dir="${LC_BUILD_DIR:-build/release}"
static_lib="${build_dir}/liblc-1.0.a"
shared_lib=$(find "${build_dir}" -maxdepth 1 -name 'liblc-1.0.so.*.*.*' -type f 2>/dev/null | head -n 1 || true)
bad=0

# Global symbols only (defined: an upper-case type; wanted: U).  Static
# helpers that happen to start with matrix_ in the libsoup channel are
# local (t) and are not references to anything.
#
# Every lc_matrix_* symbol is liblc-matrix-1.0.a's (src/matrix/: the
# channel, the crypto state, the secret store and their helpers) except
# the families liblc itself owns: the libsoup channel
# (lc_matrix_channel_*), the backend seam (lc_matrix_backend_*) and the
# Matrix tools seam (lc_matrix_tools_*, VENTURE #735: an interface and
# file confinement, no matrix-glib in it).
forbidden='^(matrix_|lc_matrix_|orm_|mvz_|sqlite3_key|sqlite3_rekey|sqlcipher_)'
allowed='^lc_matrix_(channel|backend|tools)_'

check_symbols () {
    local file="${1}"
    local hits

    hits=$(nm -g "${file}" 2>/dev/null | awk 'NF >= 2 { print $NF }' \
           | grep -E "${forbidden}" | grep -Ev "${allowed}" | sort -u || true)
    if [[ -n "${hits}" ]]
    then
        echo "test-embedded-no-matrix-glib: FAIL: ${file} names:" >&2
        printf '%s\n' "${hits}" >&2
        bad=1
    fi
}

if [[ ! -f "${static_lib}" ]]
then
    echo "test-embedded-no-matrix-glib: ${static_lib} not built" >&2
    exit 1
fi

check_symbols "${static_lib}"

if [[ -n "${shared_lib}" ]]
then
    check_symbols "${shared_lib}"
    if readelf -d "${shared_lib}" | grep -q 'NEEDED.*libsqlcipher'
    then
        echo "test-embedded-no-matrix-glib: FAIL: ${shared_lib} needs libsqlcipher" >&2
        bad=1
    fi
fi

if [[ ${bad} -ne 0 ]]
then
    exit 1
fi

echo "test-embedded-no-matrix-glib: ok (${static_lib}${shared_lib:+, ${shared_lib}})"
