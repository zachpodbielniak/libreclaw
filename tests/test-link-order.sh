#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# test-link-order.sh - SQLCipher, not plain SQLite, in the libreclaw
# executable built with MATRIX_GLIB=1 (VENTURE #472).
#
# SQLCipher and SQLite export the same unversioned sqlite3_* symbols, and
# the executable's own NEEDED list decides which one every reference in
# the process binds to (docs/design/sqlcipher-sqlite.org).  A mixed
# binding -- sqlite3_open_v2 from SQLite, sqlite3_key from SQLCipher --
# is undefined behaviour, and orm-glib refuses to key such a handle.  So
# libsqlcipher must be in NEEDED, and no libsqlite3 may come before it.
#
# Usage: test-link-order.sh <path to the libreclaw executable>

set -euo pipefail

usage () {
    echo 'Usage: test-link-order.sh <libreclaw executable>'
    echo ''
    echo 'Fails unless libsqlcipher is in the executable'"'"'s NEEDED list'
    echo 'ahead of every plain libsqlite3.'
    echo ''
    echo 'Example: bash tests/test-link-order.sh build/release/libreclaw'
}

if [[ $# -ne 1 ]]
then
    usage >&2
    exit 2
fi

case "${1}" in
    -h|--help)
        usage
        exit 0
        ;;
    --license)
        echo 'AGPL-3.0-or-later'
        exit 0
        ;;
esac

bin="${1}"

if [[ ! -x "${bin}" ]]
then
    echo "test-link-order: ${bin} is not an executable" >&2
    exit 1
fi

mapfile -t needed < <(readelf -d "${bin}" | sed -n 's/.*(NEEDED).*\[\(.*\)\]/\1/p')

cipher_at=-1
sqlite_at=-1
for i in "${!needed[@]}"
do
    case "${needed[${i}]}" in
        libsqlcipher*)
            [[ ${cipher_at} -lt 0 ]] && cipher_at=${i}
            ;;
        libsqlite3.so*)
            [[ ${sqlite_at} -lt 0 ]] && sqlite_at=${i}
            ;;
    esac
done

if [[ ${cipher_at} -lt 0 ]]
then
    echo "test-link-order: FAIL: ${bin} does not need libsqlcipher" >&2
    printf '  NEEDED: %s\n' "${needed[@]}" >&2
    exit 1
fi

if [[ ${sqlite_at} -ge 0 && ${sqlite_at} -lt ${cipher_at} ]]
then
    echo "test-link-order: FAIL: plain libsqlite3 (NEEDED ${sqlite_at}) comes" \
         "before libsqlcipher (NEEDED ${cipher_at}) in ${bin}" >&2
    exit 1
fi

echo "test-link-order: ok (libsqlcipher is NEEDED ${cipher_at}" \
     "$([[ ${sqlite_at} -ge 0 ]] && echo "before libsqlite3 at ${sqlite_at}" || echo 'and no libsqlite3 is named'))"
