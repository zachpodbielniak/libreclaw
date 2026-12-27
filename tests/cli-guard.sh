#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# cli-guard.sh - run a test binary where no real AI CLI can be reached
# (VENTURE #733).
#
# A fixture configured for a CLI provider starts a turn whenever a
# message is not a command, and ai-glib then looks the CLI up on PATH.
# On a machine with that CLI installed the test ran it: slow, signed in
# or not, and failing in whichever test was running when it answered.
#
#   cli-guard.sh run GUARD_DIR TEST [ARGS...]
#       Makes GUARD_DIR hold a stand-in for every name in cli-guard.list,
#       puts it first on PATH, unsets every override variable the list
#       names, and runs TEST.  A stand-in records its name and arguments
#       in GUARD_DIR/.reached -- beside itself, not in a variable, since
#       a CLI's environment is often built from an allowlist -- and exits
#       127 without running anything.  One TEST at a time per GUARD_DIR.  Fails when TEST fails,
#       or when any stand-in ran, naming TEST and what it tried to run.
#       A test that wants a CLI points it at a fake of its own: by an
#       absolute path, an override variable it sets itself, or a
#       directory it puts ahead of GUARD_DIR.
#
#   cli-guard.sh stub NAME [ARGS...]
#       What a stand-in runs (each is a link to this script's copy).

set -u

here="$(CDPATH='' cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
list="${here}/cli-guard.list"

# Every name, one per line.
names () {
	local name rest
	while read -r name rest
	do
		[[ -z "${name}" || "${name}" == \#* ]] && continue
		printf '%s\n' "${name}"
	done < "${list}"
}

# Every override variable, one per line.
variables () {
	local name rest var
	while read -r name rest
	do
		[[ -z "${name}" || "${name}" == \#* ]] && continue
		for var in ${rest}
		do
			printf '%s\n' "${var}"
		done
	done < "${list}"
}

# The stand-ins: GUARD_DIR/NAME runs `cli-guard.sh stub NAME`.  Written
# afresh each time, so a renamed list cannot leave a stale one behind.
make_guard () {
	local dir="${1}"
	local name

	mkdir -p "${dir}" || return 1
	cp "${here}/cli-guard.sh" "${dir}/.cli-guard.sh" || return 1
	while read -r name
	do
		# $0 is the stand-in's, expanded when it runs.
		# shellcheck disable=SC2016
		printf '#!/bin/sh\nexec bash "$(dirname "$0")/.cli-guard.sh" stub %s "$@"\n' \
			"${name}" > "${dir}/${name}.tmp" || return 1
		chmod 0755 "${dir}/${name}.tmp" || return 1
		mv -f "${dir}/${name}.tmp" "${dir}/${name}" || return 1
	done < <(names)
}

run () {
	if [[ $# -lt 2 ]]
	then
		echo 'cli-guard.sh run GUARD_DIR TEST [ARGS...]' >&2
		return 2
	fi

	local dir="${1}"
	shift
	local reached
	local rc
	local tmp
	local -a unset_args=()
	local var

	make_guard "${dir}" || { echo "cli-guard: cannot write ${dir}" >&2; return 2; }
	dir="$(CDPATH='' cd -- "${dir}" && pwd)"
	reached="${dir}/.reached"
	rm -f "${reached}"

	while read -r var
	do
		unset_args+=(-u "${var}")
	done < <(variables)

	# A temporary directory of its own, gone with a test that passed: the
	# fixtures left theirs in /tmp, hundreds of them in a day.
	tmp="$(mktemp -d "${TMPDIR:-/tmp}/lct-XXXXXX")" || return 2
	env "${unset_args[@]}" PATH="${dir}:${PATH}" TMPDIR="${tmp}" "$@"
	rc=$?
	if [[ "${rc}" -eq 0 ]]
	then
		chmod -R u+rwX "${tmp}" 2>/dev/null
		rm -rf -- "${tmp}"
	else
		echo "cli-guard: ${1} failed; its files are in ${tmp}" >&2
	fi

	if [[ -s "${reached}" ]]
	then
		echo "cli-guard: ${1} reached a real AI CLI (VENTURE #733):" >&2
		sed 's/^/cli-guard:   /' "${reached}" >&2
		echo 'cli-guard: point the fixture at a fake (an absolute path or the *_PATH variable in tests/cli-guard.list)' >&2
		rm -f "${reached}"
		return 1
	fi
	return "${rc}"
}

stub () {
	local name="${1:-?}"
	shift

	printf '%s %s\n' "${name}" "$*" >> "${here}/.reached"
	echo "cli-guard: a test ran the real '${name}' CLI; it was not run" >&2
	exit 127
}

case "${1:-}" in
	run)
		shift
		run "$@"
		exit $?
		;;
	stub)
		shift
		stub "$@"
		;;
	names)
		names
		;;
	variables)
		variables
		;;
	*)
		echo 'usage: cli-guard.sh run GUARD_DIR TEST [ARGS...] | stub NAME [ARGS...] | names | variables' >&2
		exit 2
		;;
esac
