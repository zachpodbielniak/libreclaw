#!/bin/bash
#
# test-matrix-glib-rebuild.sh - A moved matrix-glib gitlink rebuilds its archives
#
# Copyright (C) 2026
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# VENTURE #601: the rule building deps/matrix-glib's archives had no
# prerequisites, so it ran only when an archive was missing, and `make
# clean` leaves deps/matrix-glib/build alone.  A pin bump in an existing
# tree linked the OLD matrix-glib in silence -- the first test of a
# security fix ran against the release before it.
#
# This drives the real rule (libreclaw's Makefile, MATRIX_GLIB=1) against
# a stand-in matrix-glib: a scratch git repository whose Makefile, like
# the real one's orm-glib rule, builds an archive only when it is missing
# and writes the repository's HEAD into it.  Commit, build, commit again,
# build again: the archive has to name the second commit.  And a third
# build with nothing changed must leave the archive alone, or every
# libreclaw build would relink the executable.

set -euo pipefail

find_project_root () {
	local dir
	dir="$(dirname -- "${BASH_SOURCE[0]}")"
	case "${dir}" in
		/*) ;;
		*)  dir="${PWD}/${dir}" ;;
	esac
	for _ in 1 2 3 4 5 6 7 8; do
		if [[ -f "${dir}/config.mk" ]]; then
			printf '%s\n' "${dir}"
			return 0
		fi
		dir="${dir}/.."
	done
	return 1
}

ROOT="$(find_project_root)" || { echo "cannot find project root" >&2; exit 1; }
cd "${ROOT}"

pass_count=0
fail_count=0
ok ()   { printf 'ok %s\n' "$1"; pass_count=$((pass_count + 1)); }
nope () { printf 'not ok %s\n' "$1"; fail_count=$((fail_count + 1)); }

if ! command -v git >/dev/null 2>&1; then
	echo "# skip: no git"
	exit 0
fi

WORK="$(mktemp -d "${TMPDIR:-/tmp}/lc-mgrebuild.XXXXXX")"
trap 'rm -rf -- "${WORK}"' EXIT
FAKE="${WORK}/matrix-glib"
mkdir -p "${FAKE}/deps/orm-glib"

# The stand-in.  Every archive is built only when missing, from HEAD.
cat > "${FAKE}/Makefile" <<'EOF'
HEAD_NOW = $(shell git rev-parse HEAD)
ORM = deps/orm-glib/build/release/liborm-glib-0.1.a
MVZ = build/cargo/release/libmvz.a
.PHONY: deps
deps: $(ORM) $(MVZ)
$(ORM) $(MVZ) build/release/libmatrix-glib-1.0.a build/release/libmatrix-glib-rtc-1.0.a:
	@mkdir -p $(dir $@)
	@echo $(HEAD_NOW) > $@
EOF
printf 'all:\n' > "${FAKE}/deps/orm-glib/Makefile"
printf 'VERSION_MAJOR := 0\nVERSION_MINOR := 1\n' > "${FAKE}/deps/orm-glib/config.mk"
printf 'build/\n' > "${FAKE}/.gitignore"
echo one > "${FAKE}/source.c"

g () { git -C "${FAKE}" -c user.name=t -c user.email=t@t -c commit.gpgsign=false "$@"; }
g init -q
g add -A
g commit -q -m one

ARCHIVE="${FAKE}/build/release/libmatrix-glib-1.0.a"
ORM="${FAKE}/deps/orm-glib/build/release/liborm-glib-0.1.a"
MVZ="${FAKE}/build/cargo/release/libmvz.a"

build () {
	make --no-print-directory MATRIX_GLIB=1 MATRIX_GLIB_DIR="${FAKE}" \
		"${ARCHIVE}" > "${WORK}/make.log" 2>&1 || {
		cat "${WORK}/make.log" >&2
		return 1
	}
}

build
first="$(g rev-parse HEAD)"
if [[ "$(cat "${ARCHIVE}")" == "${first}" ]]; then
	ok "first build makes the archive from HEAD"
else
	nope "first build makes the archive from HEAD"
fi

# The pin moves: a new commit in the dependency, archives still present.
echo two > "${FAKE}/source.c"
g commit -q -a -m two
second="$(g rev-parse HEAD)"
build
for f in "${ARCHIVE}" "${ORM}" "${MVZ}"; do
	if [[ "$(cat "${f}")" == "${second}" ]]; then
		ok "a moved HEAD rebuilds ${f#"${FAKE}/"}"
	else
		nope "a moved HEAD rebuilds ${f#"${FAKE}/"} (still $(cat "${f}"))"
	fi
done

# An uncommitted edit counts as well: it is what a bisect or a local fix
# in the dependency looks like.
touch -d '2000-01-01 00:00 UTC' "${ARCHIVE}"
echo three > "${FAKE}/source.c"
build
if [[ "$(stat -c %Y "${ARCHIVE}")" -ne 946684800 ]]; then
	ok "an uncommitted change rebuilds the archive"
else
	nope "an uncommitted change rebuilds the archive"
fi

# Nothing changed: nothing rebuilt, so nothing downstream relinks.
touch -d '2000-01-01 00:00 UTC' "${ARCHIVE}" "${ORM}" "${MVZ}"
touch -d '1999-01-01 00:00 UTC' "${FAKE}/build/.libreclaw-source-stamp"
build
if [[ "$(stat -c %Y "${ARCHIVE}")" -eq 946684800 ]]; then
	ok "an unchanged tree rebuilds nothing"
else
	nope "an unchanged tree rebuilds nothing"
fi

echo "${pass_count} passed, ${fail_count} failed"
[[ "${fail_count}" -eq 0 ]]
