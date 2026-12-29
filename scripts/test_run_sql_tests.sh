#!/usr/bin/env bash
# Regression tests for run_sql_tests.sh's own failure modes: a runner that reports green
# without having run the tests is worse than no runner. No SAP system needed.
set -uo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
RUNNER="$HERE/run_sql_tests.sh"
# Run the runner with the bash running these checks: on macOS the bash on PATH may be 3.2.
RUN=("$BASH" "$RUNNER")
fails=0
check() { # check <description> <expected: zero|nonzero> <output-must-contain> -- <cmd...>
	local desc="$1" want="$2" needle="$3"; shift 4
	local out rc; out="$("$@" 2>&1)"; rc=$?
	if { [[ $want == zero && $rc -ne 0 ]] || [[ $want == nonzero && $rc -eq 0 ]]; } || [[ "$out" != *"$needle"* ]]; then
		echo "FAIL: $desc (rc=$rc)"; echo "$out" | tail -5 | sed 's/^/      /'; fails=$((fails + 1))
	else
		echo "ok:   $desc"
	fi
}

# Real runs on the linked build, with no SAP environment: every SAP test then skips through
# require-env, so these exercise the runner itself in seconds.
NOSAP=(env -u ERPL_SAP_ASHOST -u ERPL_SAP_USER -u ERPL_SAP_PASSWORD)

check "a --known-failures file that does not exist is an error, not an empty list" nonzero "known-failures file not found" \
	-- "${NOSAP[@]}" "${RUN[@]}" rfc --backend linked --known-failures /nonexistent/known.txt --test-file sap_rfc_backend_linked.test

check "a relative --known-failures path is resolved from the caller, not the suite dir" zero "known-failures: 0 entries" \
	-- "$BASH" -c "cd '$HERE/..' && ${NOSAP[*]} '$BASH' '$RUNNER' rfc --backend linked --known-failures rfc/test/proto_known_failures.txt --test-file sap_rfc_backend_linked.test"

check "a run reports how many test files it ran" zero "ran 1 of 1 test files" \
	-- "${NOSAP[@]}" "${RUN[@]}" rfc --backend linked --test-file sap_rfc_backend_linked.test

# Synthetic repo check: works with no DuckDB build or SAP system, and proves an nwrfc exit
# abort ("pure virtual method called", erpl#112) is reported as a failure, never masked.
fake_root="$(mktemp -d "${TMPDIR:-/home/jr/Projects/.agy-cache}/run_sql_tests_check.XXXXXX")"
trap 'rm -rf "$fake_root"' EXIT
mkdir -p "$fake_root/scripts" "$fake_root/build/debug/test" "$fake_root/rfc/test/sql"
cp "$RUNNER" "$fake_root/scripts/run_sql_tests.sh"
cat > "$fake_root/build/debug/test/unittest" <<'FAKE'
#!/usr/bin/env bash
echo "All tests passed"
echo "pure virtual method called" >&2
exit 134
FAKE
chmod +x "$fake_root/build/debug/test/unittest"
touch "$fake_root/rfc/test/sql/fake_abort.test"
check "an nwrfc exit abort after 'All tests passed' fails loudly (erpl#112)" nonzero "NOT masking failure" \
	-- "${NOSAP[@]}" "$BASH" "$fake_root/scripts/run_sql_tests.sh" rfc --backend nwrfc --test-file fake_abort.test

[[ $fails -eq 0 ]] && echo "all runner checks passed" || { echo "$fails runner check(s) failed"; exit 1; }
