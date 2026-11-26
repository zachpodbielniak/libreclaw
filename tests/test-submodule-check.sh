#!/bin/bash
#
# test-submodule-check.sh - Verify the bundled-dependency staleness warning
#
# Copyright (C) 2026
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# `git pull` does not update submodules unless submodule.recurse is set,
# and it is not set by default.  So an ordinary pull leaves deps/ at
# whatever it was, the build links that older code without complaint, and
# the resulting binary does not behave like its source.  That has twice
# produced a bug report against a fix that was already committed.
#
# The check has to be right in three states, and only one of them warns:
#
#   at the recorded commit -> silent (the normal case)
#   AHEAD of it            -> silent (working in a dep, gitlink bumped
#                             afterwards; warning here every build would
#                             just train people to ignore it)
#   BEHIND it              -> warn loudly
#
# This drives the real `make check-submodules` against a real submodule,
# moving it between those states, because the whole value of the check is
# that it reflects git's actual view rather than a reimplementation of it.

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

RED=$'\033[31m'; GREEN=$'\033[32m'; YELLOW=$'\033[33m'; RESET=$'\033[0m'
pass_count=0
fail_count=0

ok ()   { printf '%sok%s %s\n'     "${GREEN}" "${RESET}" "$1"; pass_count=$((pass_count + 1)); }
nope () { printf '%snot ok%s %s\n' "${RED}"   "${RESET}" "$1"; fail_count=$((fail_count + 1)); }

assert_warns () {
	if grep -q "BEHIND this tree" <<<"$2"; then ok "$1"; else nope "$1"; fi
}
assert_silent () {
	if grep -q "BEHIND this tree" <<<"$2"; then nope "$1"; else ok "$1"; fi
}

printf '%s========================================%s\n' "${YELLOW}" "${RESET}"
printf '%sBundled dependency staleness check%s\n'       "${YELLOW}" "${RESET}"
printf '%s========================================%s\n' "${YELLOW}" "${RESET}"

# Not a git checkout (a release tarball, say) -- nothing to compare
# against, and refusing to build would be absurd.  Covered by the guard
# in the recipe; asserted here so it is not dropped.
if ! git rev-parse --git-dir >/dev/null 2>&1; then
	printf '%s# skip%s not a git checkout\n' "${YELLOW}" "${RESET}"
	exit 0
fi

SUB="deps/ai-glib"
if [[ ! -e "${SUB}/.git" ]]; then
	printf '%s# skip%s %s is not a populated submodule\n' \
		"${YELLOW}" "${RESET}" "${SUB}"
	exit 0
fi

# This test moves a real submodule's HEAD, so it has to put it back --
# and it has to refuse to start if there is anything there to lose.
#
# `git checkout` declines to overwrite a modified file, so a dirty
# submodule turned this into a failure that reads as staleness: the
# checkout aborts, `make check-submodules` then reports the submodule at
# the wrong commit, and the message blames the dependency rather than
# the uncommitted work.  Skipping is the honest answer; the check being
# tested still runs in CI and on a clean tree.
if [[ -n "$(git -C "${SUB}" status --porcelain 2>/dev/null)" ]]; then
	printf '%s# skip%s %s has uncommitted changes; not moving its HEAD\n' \
		"${YELLOW}" "${RESET}" "${SUB}"
	exit 0
fi

ORIG="$(git -C "${SUB}" rev-parse HEAD)"

#
# A restore that fails is the one thing here that must not be quiet: it
# leaves the submodule detached at a commit nobody asked for, and the
# next build is against the wrong sources.  This used to end in
# `|| true`.
#
restore () {
	if ! git -C "${SUB}" checkout -q "${ORIG}"; then
		printf '%sFAILED%s could not restore %s to %s -- ' \
			"${RED}" "${RESET}" "${SUB}" "${ORIG}" >&2
		printf 'run: git -C %s checkout %s\n' "${SUB}" "${ORIG}" >&2
		return 1
	fi
}
trap restore EXIT

# --- state 1: at the recorded commit -------------------------------
WANT="$(git rev-parse "HEAD:${SUB}")"
git -C "${SUB}" checkout -q "${WANT}"
out="$(make --no-print-directory check-submodules 2>&1 || true)"
assert_silent "silent when the submodule matches the recorded commit" "${out}"

# --- state 2: behind ------------------------------------------------
if git -C "${SUB}" rev-parse -q --verify "${WANT}~1" >/dev/null 2>&1; then
	git -C "${SUB}" checkout -q "${WANT}~1"
	out="$(make --no-print-directory check-submodules 2>&1 || true)"
	assert_warns "warns when the submodule is behind" "${out}"

	if grep -q "git submodule update --init" <<<"${out}"; then
		ok "the warning names the command that fixes it"
	else
		nope "the warning names the command that fixes it"
	fi

	if grep -q "${SUB}" <<<"${out}"; then
		ok "the warning names which dependency is stale"
	else
		nope "the warning names which dependency is stale"
	fi
else
	printf '%s# skip%s no parent commit to roll back to\n' \
		"${YELLOW}" "${RESET}"
fi

# --- state 3: ahead -------------------------------------------------
#
# The case that decides whether this check is usable day to day: editing
# a dependency and bumping the gitlink afterwards is the normal way to
# change one, and it must not warn for the whole time in between.
git -C "${SUB}" checkout -q "${WANT}"
#
# The commit carries its own identity.  Without one, git asks the runner's
# config for user.name/user.email, and on a machine or container that has
# none it refuses ("Author identity unknown") -- after every test binary
# has passed, so the failure reads like a build-system bug.  The commit is
# undone by the reset below and never leaves this script, so who it claims
# to be does not matter; what matters is that it never depends on, or
# reads, the person running the tests.
#
git -C "${SUB}" -c user.name=libreclaw-test -c user.email=test@localhost \
	commit -q --allow-empty -m "test: simulate local dep work"
out="$(make --no-print-directory check-submodules 2>&1 || true)"
assert_silent "silent when the submodule is ahead (dep under development)" "${out}"

#
# --soft, and this is the line that matters most in the file.
#
# It was `reset -q --hard`, which does not decline to overwrite anything:
# it discards every uncommitted change in the submodule's working tree.
# That is somebody's work, in a dependency they are very likely editing
# -- editing a dep and bumping the gitlink afterwards is the workflow
# this very assertion exists to protect, so the person most likely to
# run into it is the person it was written for.  It happened: a run of
# this file destroyed a working tree, and the reflog was the only record.
#
# The only thing that needs undoing is the empty commit above, and
# --soft moves HEAD off it without touching a single file.
#
git -C "${SUB}" reset -q --soft "${WANT}"

restore
trap - EXIT

total=$((pass_count + fail_count))
printf '\n'
if [[ ${fail_count} -eq 0 ]]; then
	printf '%sAll %d tests passed.%s\n' "${GREEN}" "${total}" "${RESET}"
	exit 0
else
	printf '%s%d/%d tests failed.%s\n' "${RED}" "${fail_count}" "${total}" "${RESET}"
	exit 1
fi
