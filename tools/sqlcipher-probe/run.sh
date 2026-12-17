#!/usr/bin/env bash
# run.sh - Build sqlite-probe under several link orders and run each
#
# Copyright (C) 2026
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# This file is part of libreclaw.  VENTURE #474: which SQLite wins when
# plain libsqlite3 and SQLCipher share a process.

set -euo pipefail

usage () {
    cat <<'USAGE'
Usage: run.sh [-h|--help] [--license] [OUTDIR]

Builds tools/sqlcipher-probe/sqlite-probe.c once per link order and runs
each build, printing which shared object every sqlite3_* reference bound
to and what that SQLite can do.  OUTDIR (default: a fresh mktemp -d) gets
the binaries, the scratch databases and one log per variant.

Needs: gcc, pkg-config, sqlite-devel, sqlcipher-devel, libsoup3-devel.

Examples:
  tools/sqlcipher-probe/run.sh
  tools/sqlcipher-probe/run.sh /tmp/probe
USAGE
}

license () {
    echo 'run.sh is part of libreclaw, licensed AGPL-3.0-or-later.'
    echo 'See LICENSE in the repository root.'
}

case "${1:-}" in
    -h|--help) usage; exit 0 ;;
    --license) license; exit 0 ;;
esac

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
out="${1:-$(mktemp -d)}"
mkdir -p "${out}"

plain_cflags="$(pkg-config --cflags sqlite3)"
cipher_cflags="$(pkg-config --cflags sqlcipher)"
soup_libs="$(pkg-config --libs libsoup-3.0)"
warn=(-std=gnu89 -Wall -Wextra -Wformat=2 -Wshadow -Werror)

# variant NAME HEADER(plain|cipher) LINK-ARGS...
variant () {
    local name="${1}"
    local header="${2}"
    shift 2
    local -a cflags
    local bin="${out}/probe-${name}"
    local scratch="${out}/db-${name}"

    if [[ "${header}" == cipher ]]
    then
        read -r -a cflags <<< "${cipher_cflags} -DSQLITE_HAS_CODEC -DPROBE_HAS_KEY"
    else
        read -r -a cflags <<< "${plain_cflags}"
    fi
    mkdir -p "${scratch}"
    gcc "${warn[@]}" "${cflags[@]}" "${here}/sqlite-probe.c" -o "${bin}" "$@" -ldl
    {
        echo "=== ${name}: header=${header} link: $*"
        echo "NEEDED: $(readelf -d "${bin}" | sed -n 's/.*Shared library: \[\(.*\)\]/\1/p' | tr '\n' ' ')"
        "${bin}" "${scratch}" || echo "probe exited $?"
        echo
    } | tee "${out}/${name}.log"
}

read -r -a soup <<< "${soup_libs}"

# What each library is on its own.
variant plain-only       plain  -lsqlite3
variant cipher-only      cipher -lsqlcipher

# Today's clawtilla/libreclaw order (libsoup, then -lsqlite3 from
# PKG_DEPS) with matrix-glib's -lsqlcipher appended after it, as a
# static libmatrix-glib's Requires.private would land.
variant today-plus-matrix cipher "${soup[@]}" -lsqlite3 -lsqlcipher

# Option 1 as written: -lsqlcipher deliberately ahead of everything that
# brings libsqlite3, plain -lsqlite3 still on the line.
variant option1-first    cipher -lsqlcipher "${soup[@]}" -lsqlite3

# Option 1 without plain -lsqlite3 on the line at all: libsqlite3 only
# arrives indirectly through libsoup, so it is searched after every
# library the executable names itself.
variant option1-replace  cipher "${soup[@]}" -lsqlcipher

# The same, but with libreclaw/clawtilla objects still compiled against
# the system sqlite3.h (3.51) and running on SQLCipher's 3.39.2.
variant option1-plainhdr plain  "${soup[@]}" -lsqlcipher

# --as-needed with both named, SQLCipher first: plain libsqlite3 is
# dropped from NEEDED when nothing binds to it.
variant asneeded         cipher -Wl,--as-needed -lsqlcipher -lsqlite3 "${soup[@]}"

echo "logs: ${out}"
