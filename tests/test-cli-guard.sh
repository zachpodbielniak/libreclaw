#!/usr/bin/env bash
#
# test-cli-guard.sh - no test reaches a real AI CLI (VENTURE #733)
#
# Copyright (C) 2026
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# test-sender-trust's fixture is configured for grok-build, and a turn
# it started ran whatever `grok` was on PATH.  On a machine with grok
# installed that took seconds and failed with a "not signed in" warning
# in a later test, with warnings fatal; elsewhere it failed at once.  So
# `make test` runs every test binary through tests/cli-guard.sh, which
# puts a stand-in for every AI CLI first on PATH.  This checks:
#
#   1. the guard's list covers every *_PATH variable ai-glib's providers
#      read to find their CLI, so a new provider cannot slip past it;
#   2. the guard catches a CLI looked up on PATH and one named by an
#      override variable the operator exported, and the "real" CLI -- a
#      fake grok behind the guard that leaves a marker -- never runs;
#   3. test-sender-trust, with that fake grok on PATH, never runs it and
#      reaches no stand-in either (LC_BUILD_DIR names the tree; skipped
#      when run by hand without one).

set -u

here="$(CDPATH='' cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
root="$(CDPATH='' cd -- "${here}/.." && pwd)"
guard="${here}/cli-guard.sh"
fail=0

work="$(mktemp -d "${TMPDIR:-/tmp}/lc-test-cli-guard-XXXXXX")" || exit 1
trap 'rm -rf -- "${work}"' EXIT

problem () {
	echo "test-cli-guard: $*" >&2
	fail=1
}

# A fake `grok` that leaves a marker when it runs.
mkdir -p "${work}/real"
cat > "${work}/real/grok" <<EOS
#!/bin/sh
touch "${work}/real-grok-ran"
echo '{"text":"real","stopReason":"end_turn","sessionId":"s"}'
EOS
chmod 0755 "${work}/real/grok"

# 1. Every override variable ai-glib's providers read is listed.
providers="${root}/deps/ai-glib/src/providers"
if [[ -d "${providers}" ]]
then
	listed="$(bash "${guard}" variables | sort -u)"
	while read -r var
	do
		[[ -z "${var}" ]] && continue
		if ! grep -qx -- "${var}" <<< "${listed}"
		then
			problem "ai-glib reads ${var} to find a CLI; add it (and the CLI) to tests/cli-guard.list"
		fi
	done < <(grep -rhoE '"[A-Z][A-Z_]*_PATH"' "${providers}" | tr -d '"' | sort -u)
else
	problem "no ${providers}: run git submodule update --init --recursive"
fi

# 2a. A CLI looked up on PATH reaches the stand-in, not the fake behind it.
out="$(PATH="${work}/real:${PATH}" bash "${guard}" run "${work}/guard" \
	sh -c 'grok --version' 2>&1)"
rc=$?
[[ ${rc} -eq 0 ]] && problem "a run that reached grok on PATH passed"
grep -q "reached a real AI CLI" <<< "${out}" || problem "no report naming the CLI: ${out}"
grep -q "grok --version" <<< "${out}" || problem "the report does not say what ran: ${out}"
[[ -e "${work}/real-grok-ran" ]] && problem "the fake grok behind the guard ran"

# 2b. An override variable the operator exported is unset.
rm -f "${work}/real-grok-ran"
out="$(GROK_PATH="${work}/real/grok" bash "${guard}" run "${work}/guard" \
	sh -c '"${GROK_PATH:-grok}" --version' 2>&1)"
rc=$?
[[ ${rc} -eq 0 ]] && problem "a run through an exported GROK_PATH passed"
[[ -e "${work}/real-grok-ran" ]] && problem "an exported GROK_PATH reached the fake grok"

# 2c. A test that reaches nothing passes, with its own exit status.
bash "${guard}" run "${work}/guard" true || problem "a clean run failed"
bash "${guard}" run "${work}/guard" false 2> /dev/null && problem "a failing run passed"

# 3. test-sender-trust never runs grok, real or stand-in.
if [[ -n "${LC_BUILD_DIR:-}" ]]
then
	bin="${LC_BUILD_DIR}/tests/test-sender-trust"
	rm -f "${work}/real-grok-ran"
	if [[ ! -x "${bin}" ]]
	then
		problem "${bin} is not built"
	elif ! PATH="${work}/real:${PATH}" bash "${guard}" run "${work}/guard" \
		"${bin}" > "${work}/sender-trust.log" 2>&1
	then
		problem "test-sender-trust failed under the guard:"
		grep -E 'cli-guard|not ok|ERROR' "${work}/sender-trust.log" >&2
	fi
	[[ -e "${work}/real-grok-ran" ]] && problem "test-sender-trust ran the grok on PATH"
else
	echo "test-cli-guard: LC_BUILD_DIR unset; test-sender-trust not run"
fi

if [[ ${fail} -ne 0 ]]
then
	exit 1
fi
echo "test-cli-guard: ok ($(bash "${guard}" names | wc -l) CLIs guarded)"
