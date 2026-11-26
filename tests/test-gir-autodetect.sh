#!/bin/bash
#
# test-gir-autodetect.sh - Verify GIR auto-detect logic in config.mk
#
# Copyright (C) 2026
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Since 0.19.4, libreclaw's Makefile / config.mk auto-detects
# g-ir-scanner in PATH.  If absent, GIR is silently disabled so
# builds succeed on hosts lacking gobject-introspection; if present,
# GIR is enabled and .gir/.typelib are generated.  Explicit GIR=0 /
# GIR=1 on the command line always override the auto-detection.
#
# This script uses `make -B -n` (always-make + dry-run) to inspect
# what the build WOULD do from a clean state without actually
# compiling, and asserts the four relevant scenarios.  -B is required
# so the assertions still fire after a prior real build has already
# produced an up-to-date .gir/.typelib (otherwise dry-run would
# truthfully report "Nothing to be done" and elide the recipe we are
# trying to inspect).

set -euo pipefail

# Find project root.  Walk up from the script location until we find
# config.mk — this is more robust than `cd "${script_dir}/.."` which
# can break when the script is invoked via a rewritten path (e.g.
# distrobox-enter with host-mounted home directories).
find_project_root () {
	local dir
	dir="$(dirname -- "${BASH_SOURCE[0]}")"
	# Make absolute without relying on `pwd` (which can produce odd
	# results under distrobox's path translation).
	case "${dir}" in
		/*) ;;
		*)  dir="${PWD}/${dir}" ;;
	esac
	# Walk up at most 8 levels looking for config.mk.
	for _ in 1 2 3 4 5 6 7 8; do
		if [[ -f "${dir}/config.mk" ]]; then
			printf '%s\n' "${dir}"
			return 0
		fi
		dir="${dir}/.."
	done
	return 1
}

PROJECT_ROOT="$(find_project_root)"
if [[ -z "${PROJECT_ROOT}" || ! -d "${PROJECT_ROOT}" ]]; then
	printf 'FATAL: cannot locate project root (config.mk not found)\n' >&2
	exit 2
fi
cd "${PROJECT_ROOT}"

# Colored output when stdout is a tty; plain otherwise.
if [[ -t 1 ]]; then
	RED=$'\033[31m'
	GREEN=$'\033[32m'
	YELLOW=$'\033[33m'
	RESET=$'\033[0m'
else
	RED=''; GREEN=''; YELLOW=''; RESET=''
fi

pass_count=0
fail_count=0

# haystack_contains <haystack> <needle>
#
# Literal substring test, done entirely in bash.
#
# This used to be `printf '%s' "${haystack}" | grep -q -F -- "${needle}"`,
# which is broken under the `set -o pipefail` above.  `grep -q` exits the
# moment it matches; the haystacks here are whole `make -n` transcripts,
# several hundred KB, so `printf` is usually still writing when the pipe
# closes under it.  It dies of SIGPIPE, the pipeline takes its status
# (141) rather than grep's 0, and a MATCH is read as a failure.
#
# It is a race against the pipe buffer, so it fired on a different subset
# of assertions each run and looked like flakiness in the build rather
# than a bug in this script.  The direction it fails in is what makes it
# worth spelling out: assert_contains merely cried wolf, but the same
# 141 in assert_not_contains took the "else" branch and printed *ok* for
# a needle that was present -- so that half was silently unable to fail.
#
# A herestring would also fix it (test-submodule-check.sh uses one).
# Bash's own pattern match is simpler still: no pipe, no subprocess, and
# no exit status to misread.  Quoting the needle inside the pattern is
# what keeps it literal -- the `-F` in the old grep.
haystack_contains () {
	[[ "$1" == *"$2"* ]]
}

# assert_contains <label> <haystack> <needle>
assert_contains () {
	local label="$1"
	local haystack="$2"
	local needle="$3"
	if haystack_contains "${haystack}" "${needle}"; then
		printf '%sok%s %s\n' "${GREEN}" "${RESET}" "${label}"
		pass_count=$((pass_count + 1))
	else
		printf '%snot ok%s %s\n' "${RED}" "${RESET}" "${label}"
		printf '  expected to contain: %s\n' "${needle}"
		printf '  actual output:\n'
		printf '%s\n' "${haystack}" | sed 's/^/    /'
		fail_count=$((fail_count + 1))
	fi
}

# assert_not_contains <label> <haystack> <needle>
assert_not_contains () {
	local label="$1"
	local haystack="$2"
	local needle="$3"
	if haystack_contains "${haystack}" "${needle}"; then
		printf '%snot ok%s %s\n' "${RED}" "${RESET}" "${label}"
		printf '  expected NOT to contain: %s\n' "${needle}"
		fail_count=$((fail_count + 1))
	else
		printf '%sok%s %s\n' "${GREEN}" "${RESET}" "${label}"
		pass_count=$((pass_count + 1))
	fi
}

# Self-check the matcher before trusting it to judge the build.
#
# The bug it replaces only showed up on haystacks big enough to fill a
# pipe buffer, so a small fixture would have missed it entirely: this one
# is deliberately ~512 KB with the needle at the very front, which is the
# worst case for an early-exiting reader.  Both directions are checked,
# because the dangerous failure was the one that silently answered "no".
self_check_matcher () {
	local big
	big="$(printf 'NEEDLE%*s' 524288 '')"

	if ! haystack_contains "${big}" "NEEDLE"; then
		printf '%sFATAL%s: matcher misses a needle in a large haystack.\n' \
			"${RED}" "${RESET}" >&2
		exit 2
	fi

	if haystack_contains "${big}" "ABSENT-NEEDLE"; then
		printf '%sFATAL%s: matcher reports a needle that is not there.\n' \
			"${RED}" "${RESET}" >&2
		exit 2
	fi
}
self_check_matcher

# Locate essential tools that the sub-make needs.  We build a
# synthetic PATH containing ONLY these (plus a controlled g-ir-scanner
# position) so the auto-detection fires on this test's terms, not on
# whatever g-ir-scanner happens to live in the caller's PATH.
MAKE_BIN="$(command -v make)"
if [[ -z "${MAKE_BIN}" ]]; then
	printf '%sFATAL%s: make not found in PATH; cannot run tests.\n' \
		"${RED}" "${RESET}" >&2
	exit 2
fi
MAKE_DIR="$(dirname "${MAKE_BIN}")"

# Minimum viable PATH for running the sub-make: dir containing make,
# plus /usr/bin and /bin for shell builtins, sed, etc.  Explicitly
# omits dirs where g-ir-scanner lives (/usr/sbin, /usr/local/sbin).
ESSENTIAL_PATH="${MAKE_DIR}:/usr/bin:/bin"

# Build a PATH that guarantees g-ir-scanner is NOT reachable.  If the
# essential PATH happens to contain a real g-ir-scanner we skip that
# scenario rather than producing a false pass.
if PATH="${ESSENTIAL_PATH}" command -v g-ir-scanner >/dev/null 2>&1; then
	printf '%sSKIP%s: g-ir-scanner is reachable via essential PATH; ' \
		"${YELLOW}" "${RESET}"
	printf 'cannot isolate "tool absent" scenario on this host.\n'
	SKIP_ABSENT=1
else
	SKIP_ABSENT=0
fi
PATH_NO_GIR="${ESSENTIAL_PATH}"

# Build a PATH that includes a fake g-ir-scanner in a temp dir.
FAKE_DIR="$(mktemp -d)"
trap 'rm -rf "${FAKE_DIR}"' EXIT
cat > "${FAKE_DIR}/g-ir-scanner" <<'EOF'
#!/bin/sh
exit 0
EOF
cat > "${FAKE_DIR}/g-ir-compiler" <<'EOF'
#!/bin/sh
exit 0
EOF
chmod +x "${FAKE_DIR}/g-ir-scanner" "${FAKE_DIR}/g-ir-compiler"
PATH_WITH_GIR="${FAKE_DIR}:${ESSENTIAL_PATH}"

printf '%s========================================%s\n' "${YELLOW}" "${RESET}"
printf '%sGIR auto-detect tests (config.mk logic)%s\n' "${YELLOW}" "${RESET}"
printf '%s========================================%s\n' "${YELLOW}" "${RESET}"

# Sanitizer settings are an INPUT to GIR auto-detection (ASAN=1 turns GIR
# off), and `make ASAN=1 test` would otherwise leak that into the
# sub-makes below and quietly invert the scenarios that are not about
# sanitizers at all.  Pin it off for those, and pass it explicitly where
# it is the thing under test.
NOSAN=(ASAN=0 UBSAN=0)

# -------------------------------------------------------------------
# Scenario 1: auto-detect OFF (tool missing, no explicit GIR)
# Expected: the auto-disabled message appears when invoking gir target.
# -------------------------------------------------------------------
if [[ ${SKIP_ABSENT} -eq 0 ]]; then
	out="$(PATH="${PATH_NO_GIR}" make -B -n gir "${NOSAN[@]}" 2>&1 || true)"
	assert_contains \
		"auto-detect disables GIR when g-ir-scanner is absent" \
		"${out}" \
		"GIR auto-disabled: g-ir-scanner not found on PATH."

	assert_not_contains \
		"auto-disabled path does not invoke g-ir-scanner" \
		"${out}" \
		"Generating GIR file"
else
	printf '%s# skip%s auto-detect disables GIR when g-ir-scanner is absent\n' \
		"${YELLOW}" "${RESET}"
	printf '%s# skip%s auto-disabled path does not invoke g-ir-scanner\n' \
		"${YELLOW}" "${RESET}"
fi

# -------------------------------------------------------------------
# Scenario 2: auto-detect ON (tool present, no explicit GIR)
# Expected: dry-run shows g-ir-scanner invocation.
# -------------------------------------------------------------------
out="$(PATH="${PATH_WITH_GIR}" make -B -n gir "${NOSAN[@]}" 2>&1 || true)"
assert_contains \
	"auto-detect enables GIR when g-ir-scanner is present" \
	"${out}" \
	"Generating GIR file..."

assert_not_contains \
	"auto-enabled path does not print auto-disabled message" \
	"${out}" \
	"GIR auto-disabled"

# -------------------------------------------------------------------
# Isolate libreclaw's scanner: a bundled namespace having --warn-error
# must not satisfy the policy for the Lc namespace itself.
lc_scanner_options () {
	local line
	local scanning=0
	while IFS= read -r line
	do
		if [[ "${line}" == *--namespace=Lc* ]]
		then
			scanning=1
			line="${line#*--namespace=Lc}"
		fi
		if [[ ${scanning} -eq 1 ]]
		then
			printf '%s\n' "${line}"
			[[ "${line}" != *--output=* ]] || scanning=0
		fi
	done <<< "$1"
}
assert_contains "GIR scanner names the Lc namespace" "${out}" "--namespace=Lc"
assert_contains "GIR warnings fail the build" "$(lc_scanner_options "${out}")" "--warn-error"
assert_not_contains "dependency flags cannot satisfy Lc warning policy" \
	"$(lc_scanner_options 'dependency --warn-error --namespace=Lc --warn-all --output=Lc.gir')" \
	"--warn-error"

# Scenario 3: explicit GIR=0 (override — tool present)
# Expected: "GIR disabled (GIR=0)" message, NOT the auto-disabled one.
# The explicit override must be distinguishable from auto-disable.
# -------------------------------------------------------------------
out="$(PATH="${PATH_WITH_GIR}" make -B -n gir GIR=0 "${NOSAN[@]}" 2>&1 || true)"
assert_contains \
	"explicit GIR=0 produces the explicit-disable message" \
	"${out}" \
	"GIR disabled (GIR=0)"

assert_not_contains \
	"explicit GIR=0 is not mistaken for auto-disable" \
	"${out}" \
	"GIR auto-disabled"

# -------------------------------------------------------------------
# Scenario 4: explicit GIR=1 (override — even when tool missing)
# Expected: dry-run shows g-ir-scanner invocation (will fail at real
# run if tool is missing — that is the correct hard-fail behavior).
# Uses PATH_NO_GIR if possible to confirm the explicit override wins
# even without the tool on PATH; otherwise falls back to the with-GIR
# PATH (still demonstrates the override path).
# -------------------------------------------------------------------
if [[ ${SKIP_ABSENT} -eq 0 ]]; then
	out="$(PATH="${PATH_NO_GIR}" make -B -n gir GIR=1 "${NOSAN[@]}" 2>&1 || true)"
else
	out="$(PATH="${PATH_WITH_GIR}" make -B -n gir GIR=1 "${NOSAN[@]}" 2>&1 || true)"
fi
assert_contains \
	"explicit GIR=1 forces GIR build regardless of detection" \
	"${out}" \
	"Generating GIR file..."

assert_not_contains \
	"explicit GIR=1 does not silently skip" \
	"${out}" \
	"GIR auto-disabled"

# -------------------------------------------------------------------
# Scenario 5: sanitizer build with no explicit GIR
#
# g-ir-scanner builds a dump binary against the freshly built library
# and RUNS it.  With ASAN compiled in and its runtime not preloaded that
# binary aborts, so `make ASAN=1` failed at the .gir step -- for a reason
# with nothing to do with whatever the sanitizer was reaching for.  The
# service generator used to emit ASAN=1, which made that every restart.
#
# Expected: GIR turns itself off, and says why.
# -------------------------------------------------------------------
out="$(PATH="${PATH_WITH_GIR}" make -B -n gir ASAN=1 2>&1 || true)"
assert_contains \
	"ASAN=1 auto-disables GIR" \
	"${out}" \
	"GIR auto-disabled: sanitizer build"

assert_not_contains \
	"ASAN=1 does not invoke g-ir-scanner" \
	"${out}" \
	"Generating GIR file"

out="$(PATH="${PATH_WITH_GIR}" make -B -n gir UBSAN=1 2>&1 || true)"
assert_contains \
	"UBSAN=1 auto-disables GIR too" \
	"${out}" \
	"GIR auto-disabled: sanitizer build"

# The sanitizer reason must be distinguishable from "tool not installed"
# -- they call for completely different actions from whoever reads it.
assert_not_contains \
	"sanitizer disable is not reported as a missing scanner" \
	"${out}" \
	"g-ir-scanner not found"

# -------------------------------------------------------------------
# Scenario 6: sanitizer build with an explicit GIR=1
#
# Asking for both is honoured rather than refused: the scanner runs with
# the sanitizer runtime preloaded and leak detection off, so the dump
# binary neither aborts nor fails the build over its own allocations.
# -------------------------------------------------------------------
out="$(PATH="${PATH_WITH_GIR}" make -B -n gir ASAN=1 GIR=1 2>&1 || true)"
assert_contains \
	"explicit GIR=1 still builds GIR under ASAN" \
	"${out}" \
	"Generating GIR file..."

# The preload is only written when the ASan runtime is installed:
# config.mk asks `$(CC) -print-file-name=libasan.so.8` and keeps the
# answer only if that file exists.  Without it (Fedora: package libasan)
# leaving the preload out is the build doing the right thing, so the two
# assertions below would fail on a correct build.  Ask the same question
# the same way -- config.mk pins CC = gcc -- and skip them, naming the
# package, rather than report a failure that is about the host.
san_rt="$(gcc -print-file-name=libasan.so.8 2>/dev/null || true)"
if [[ -n "${san_rt}" && -f "${san_rt}" ]]; then
	assert_contains \
		"scanner preloads the sanitizer runtime" \
		"${out}" \
		"LD_PRELOAD="

	assert_contains \
		"scanner runs with leak detection off" \
		"${out}" \
		"detect_leaks=0"
else
	printf '%s# skip%s scanner preloads the sanitizer runtime (needs libasan.so.8: package libasan)\n' \
		"${YELLOW}" "${RESET}"
	printf '%s# skip%s scanner runs with leak detection off (needs libasan.so.8: package libasan)\n' \
		"${YELLOW}" "${RESET}"
fi

# -------------------------------------------------------------------
# Summary
# -------------------------------------------------------------------
total=$((pass_count + fail_count))
printf '\n'
if [[ ${fail_count} -eq 0 ]]; then
	printf '%sAll %d tests passed.%s\n' "${GREEN}" "${total}" "${RESET}"
	exit 0
else
	printf '%s%d/%d tests failed.%s\n' "${RED}" "${fail_count}" "${total}" "${RESET}"
	exit 1
fi
