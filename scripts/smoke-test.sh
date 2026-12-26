#!/usr/bin/env bash
# Post-build ERPL smoke test for Linux (glibc) and macOS.
# Downloads the official DuckDB CLI for the exact version the extension was built against,
# installs the extension, loads it, and verifies SAP functions are registered.
# No SAP connection required.
#
# Usage:
#   ./scripts/smoke-test.sh [/path/to/erpl.duckdb_extension]
#
# Environment variables (all optional):
#   DUCKDB_GIT_VERSION   e.g. "v1.5.1" — overrides submodule auto-detection
#   EXTENSION_PATH       path to erpl.duckdb_extension — overrides positional arg
#   DUCKDB_CLI_CACHE_DIR directory to cache downloaded CLI binaries (default: /tmp/duckdb-cli-cache)
#   OSX_BUILD_ARCH       set to "x86_64" on macOS to run the osx_amd64 extension slice via Rosetta
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJ_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"

# ── 1. Resolve extension path ────────────────────────────────────────────────
EXTENSION_PATH="${EXTENSION_PATH:-${1:-}}"
if [[ -z "$EXTENSION_PATH" ]]; then
    EXTENSION_PATH="$PROJ_DIR/build/release/extension/erpl/erpl.duckdb_extension"
fi
EXTENSION_PATH="$(realpath "$EXTENSION_PATH")"

if [[ ! -f "$EXTENSION_PATH" ]]; then
    echo "ERROR: Extension not found: $EXTENSION_PATH" >&2
    exit 1
fi

# ── 2. Detect DuckDB version ─────────────────────────────────────────────────
if [[ -z "${DUCKDB_GIT_VERSION:-}" ]]; then
    DUCKDB_GIT_VERSION="$(git -C "$PROJ_DIR/duckdb" describe --tags --exact-match 2>/dev/null || true)"
fi
if [[ -z "${DUCKDB_GIT_VERSION:-}" ]]; then
    echo "ERROR: Cannot determine DuckDB version." >&2
    echo "       Set DUCKDB_GIT_VERSION (e.g. v1.5.1) or ensure duckdb/ submodule is on a tagged commit." >&2
    exit 1
fi
DUCKDB_VERSION_TAG="$DUCKDB_GIT_VERSION"  # e.g. "v1.5.1"

# ── 3. Detect platform ───────────────────────────────────────────────────────
OS="$(uname -s)"
ARCH="$(uname -m)"
case "$OS" in
    Linux)
        case "$ARCH" in
            x86_64)  CLI_SLUG="linux-amd64" ;;
            aarch64) CLI_SLUG="linux-aarch64" ;;
            *)       echo "ERROR: Unsupported Linux arch: $ARCH" >&2; exit 1 ;;
        esac ;;
    Darwin)
        CLI_SLUG="osx-universal" ;;
    *)
        echo "ERROR: Unsupported OS: $OS. Use scripts/smoke-test.ps1 for Windows." >&2
        exit 1 ;;
esac

# ── 4. Download and cache DuckDB CLI ─────────────────────────────────────────
CACHE_DIR="${DUCKDB_CLI_CACHE_DIR:-/tmp/duckdb-cli-cache}"
CLI_DIR="$CACHE_DIR/duckdb-${DUCKDB_VERSION_TAG}-${CLI_SLUG}"
DUCK="$CLI_DIR/duckdb"

if [[ "$DUCKDB_VERSION_TAG" =~ ^[0-9a-f]{40}$ ]]; then
    # A source commit has no release download. The build workflow just built
    # this exact DuckDB CLI together with the extension.
    DUCK="$PROJ_DIR/build/release/duckdb"
    if [[ ! -x "$DUCK" ]]; then
        echo "ERROR: Source-commit smoke test needs the built CLI at $DUCK" >&2
        exit 1
    fi
elif [[ ! -f "$DUCK" ]]; then
    mkdir -p "$CLI_DIR"
    # DuckDB 2.0.1 renamed its CLI assets: `duckdb_cli-<slug>.zip` up to 1.5.x
    # (and 2.0.0), `duckdb-cli-<slug>.tar.gz` from 2.0.1. Try both, oldest first.
    BASE="https://github.com/duckdb/duckdb/releases/download/${DUCKDB_VERSION_TAG}"
    echo "[smoke-test] Downloading DuckDB ${DUCKDB_VERSION_TAG} CLI for ${CLI_SLUG} ..."
    TMP_ARCHIVE="$(mktemp /tmp/duckdb-cli-XXXXXX)"
    fetch() {
        if command -v curl &>/dev/null; then
            curl -fsSL --retry 3 -o "$TMP_ARCHIVE" "$1"
        else
            wget -q --tries=3 -O "$TMP_ARCHIVE" "$1"
        fi
    }
    if fetch "$BASE/duckdb_cli-${CLI_SLUG}.zip"; then
        unzip -q "$TMP_ARCHIVE" -d "$CLI_DIR"
    elif fetch "$BASE/duckdb-cli-${CLI_SLUG}.tar.gz"; then
        tar -xzf "$TMP_ARCHIVE" -C "$CLI_DIR"
    else
        echo "ERROR: no DuckDB ${DUCKDB_VERSION_TAG} CLI for ${CLI_SLUG} under either asset name" >&2
        rm -f "$TMP_ARCHIVE"
        exit 1
    fi
    chmod +x "$DUCK"
    rm -f "$TMP_ARCHIVE"
else
    echo "[smoke-test] Using cached CLI: $DUCK"
fi

# macOS: remove quarantine attribute so the downloaded CLI can run
if [[ "$OS" == "Darwin" ]]; then
    xattr -d com.apple.quarantine "$DUCK" 2>/dev/null || true
fi

# ── 5. Isolated HOME so extension installs go to a temp dir, not ~/.duckdb ──
SMOKE_HOME="$(mktemp -d /tmp/erpl-smoke-home-XXXXXX)"
trap 'rm -rf "$SMOKE_HOME"' EXIT INT TERM

# ── 6. Build CLI invocation (Rosetta for osx_amd64 on arm64 runner) ─────────
RUN_CLI=("$DUCK" -unsigned)
CHECK_CLI="$(printf '%q' "$DUCK")"   # step 7; shell-quoted for the checker, which adds -unsigned itself
if [[ "$OS" == "Darwin" && "${OSX_BUILD_ARCH:-}" == "x86_64" ]]; then
    echo "[smoke-test] osx_amd64 extension — using Rosetta (arch -x86_64)"
    RUN_CLI=(arch -x86_64 "$DUCK" -unsigned)
    CHECK_CLI="arch -x86_64 $(printf '%q' "$DUCK")"
fi

echo ""
echo "=== ERPL Smoke Test ==="
echo "Extension: $EXTENSION_PATH"
echo "DuckDB:    ${DUCKDB_VERSION_TAG} (${CLI_SLUG})"
echo ""

# Helper: run one duckdb step, print output immediately (not buffered), and return its exit code.
# Each step is a separate process so stdout is always flushed on exit (even on crash).
run_step() {
    local step="$1"
    local sql="$2"
    local step_out
    step_out="$(mktemp /tmp/erpl-smoke-step-XXXXXX.txt)"
    echo "[smoke-test] $step"
    # Use a temp file AND tee so the output is both shown and captured for validation.
    HOME="$SMOKE_HOME" "${RUN_CLI[@]}" -c "$sql" 2>&1 | tee "$step_out"
    local rc="${PIPESTATUS[0]}"
    # Return the captured output path via a global so callers can read it.
    STEP_OUTPUT="$step_out"
    return "$rc"
}

# ── 7. Step 1: Install extension ─────────────────────────────────────────────
run_step "Step 1/7: Installing extension..." \
    "INSTALL '${EXTENSION_PATH}';"
rm -f "$STEP_OUTPUT"

# Installation alone must not register the bundled function family.
run_step "Checking sap_read_table is absent before LOAD..." \
    "SELECT count(*) = 0 AS absent_before_load FROM duckdb_functions() WHERE function_name = 'sap_read_table';"
if ! grep -q 'true' "$STEP_OUTPUT"; then
    echo "ERROR: sap_read_table was registered before LOAD erpl" >&2
    rm -f "$STEP_OUTPUT"
    exit 1
fi
rm -f "$STEP_OUTPUT"

# ── 8. Step 2: Load and check duckdb_extensions() ────────────────────────────
run_step "Step 2/7: Loading extension and checking duckdb_extensions()..." \
    "LOAD erpl;
SELECT extension_name, loaded
  FROM duckdb_extensions()
  WHERE extension_name LIKE 'erpl%'
  ORDER BY extension_name;"
EXT_OUTPUT="$STEP_OUTPUT"

if ! grep -q "erpl.*true" "$EXT_OUTPUT"; then
    echo "ERROR: erpl extension is not showing as loaded in duckdb_extensions()" >&2
    rm -f "$EXT_OUTPUT"
    exit 1
fi
rm -f "$EXT_OUTPUT"

# ── 9. Step 3: Count sap_* functions via duckdb_functions() ──────────────────
run_step "Step 3/7: Counting sap_* functions in duckdb_functions()..." \
    "LOAD erpl;
SELECT count(*) AS sap_function_count
  FROM duckdb_functions()
  WHERE function_name LIKE 'sap_%';"
rm -f "$STEP_OUTPUT"

# ── 10. Step 4: Verify specific function names ────────────────────────────────
# One function per bundled sub-extension, not three from the same one. The failure
# this catches is a sub-extension dropping out of the trampoline bundle: it builds,
# it is never embedded, and `LOAD erpl` succeeds with its functions simply absent.
# That is exactly how erpl_ape went unshipped, and only a per-extension assertion
# notices it.
run_step "Step 4/7: Verifying specific SAP function names..." \
    "LOAD erpl;
SELECT function_name
  FROM duckdb_functions()
  WHERE function_name IN ('sap_read_table', 'sap_rfc_invoke', 'sap_show_tables',
                          'sap_bics_begin', 'sap_odp_show', 'sap_ape_show')
  ORDER BY function_name;"
FUNC_OUTPUT="$STEP_OUTPUT"

for FUNC in sap_read_table sap_rfc_invoke sap_show_tables sap_bics_begin sap_odp_show sap_ape_show; do
    if ! grep -q "$FUNC" "$FUNC_OUTPUT"; then
        echo "ERROR: Expected function '$FUNC' not found in duckdb_functions()" >&2
        rm -f "$FUNC_OUTPUT"
        exit 1
    fi
done
rm -f "$FUNC_OUTPUT"

# ── 11. Step 5: SAP_* environment variables must not break LOAD ───────────────
# Having SAP_PASSWORD exported once crashed extension load outright with
# "INTERNAL Error: Unrecognized option sap_password": a credentials provider set six
# extension options that were never registered and never read. Nothing else can catch
# a regression here -- the SQL suites use ERPL_SAP_* names and the ape harness
# explicitly runs `env -u SAP_PASSWORD` -- and it needs no SAP system, so it belongs
# in the smoke test.
echo "[smoke-test] Step 5/7: LOAD with SAP_* in the environment..."
SAP_ENV_OUT="$(mktemp /tmp/erpl-smoke-sapenv-XXXXXX.txt)"
if HOME="$SMOKE_HOME" SAP_ASHOST=nosuchhost SAP_SYSNR=00 SAP_CLIENT=001        SAP_USER=nobody SAP_PASSWORD=not-a-real-password SAP_LANG=EN        "${RUN_CLI[@]}" -c "LOAD erpl; SELECT 42 AS answer;" >"$SAP_ENV_OUT" 2>&1; then
    if grep -q "42" "$SAP_ENV_OUT"; then
        echo "[smoke-test] OK: extension loads with SAP_* set"
    else
        echo "ERROR: LOAD with SAP_* set produced no result:" >&2
        cat "$SAP_ENV_OUT" >&2
        rm -f "$SAP_ENV_OUT"
        exit 1
    fi
else
    echo "ERROR: LOAD failed with SAP_* environment variables set:" >&2
    cat "$SAP_ENV_OUT" >&2
    rm -f "$SAP_ENV_OUT"
    exit 1
fi
rm -f "$SAP_ENV_OUT"

# ── 12. Step 6: Double-connection regression test (issue #52) ─────────────────
echo "[smoke-test] Step 6/7: Double-connection load regression test (issue #52)..."
DUCKDB_PY_VERSION="${DUCKDB_VERSION_TAG#v}"   # strip leading 'v' for pip
PY_PKG_DIR="$(mktemp -d /tmp/erpl-duckdb-py-XXXXXX)"
trap 'rm -rf "$SMOKE_HOME" "$PY_PKG_DIR"' EXIT INT TERM
if [[ "$OS" == "Darwin" && "${OSX_BUILD_ARCH:-}" == "x86_64" ]]; then
    # The extension was built for osx_amd64 but the runner is arm64. The native
    # Python duckdb wheel is arm64 and cannot install an osx_amd64 extension.
    echo "[smoke-test] WARNING: skipping Step 6 on osx_amd64 cross-build (runner arch is arm64, Python duckdb is arm64)"
elif command -v python3 &>/dev/null && python3 -m pip install --quiet --only-binary=:all: \
        --target "$PY_PKG_DIR" "duckdb==${DUCKDB_PY_VERSION}" 2>/dev/null; then
    # PYTHONPATH points at the --target dir so the same Python that ran pip finds duckdb,
    # regardless of whether HOME was changed (pip --user would install under $HOME/.local).
    PYTHONPATH="$PY_PKG_DIR" HOME="$SMOKE_HOME" \
        python3 "$PROJ_DIR/trampoline/test/python/test_double_load.py" "$EXTENSION_PATH"
    PYTHONPATH="$PY_PKG_DIR" HOME="$SMOKE_HOME" \
        python3 "$PROJ_DIR/trampoline/test/python/test_two_processes.py" "$EXTENSION_PATH"
else
    echo "[smoke-test] WARNING: duckdb Python wheel not available for ${DUCKDB_PY_VERSION} — skipping Step 6"
fi

# ── 13. Step 7: Claude Code plugin names (plugins/erpl/) ──────────────────────
# The plugin's skills teach an assistant the SQL surface; a name this build does not
# register would have it write SQL that fails. Offline: checks names, sap_rfc secret
# fields and `-- check:offline` fences against the extension just installed.
echo "[smoke-test] Step 7/7: Checking the Claude Code plugin against the registered surface..."
if command -v python3 &>/dev/null; then
    python3 "$PROJ_DIR/scripts/check_md_links.py"
    python3 "$PROJ_DIR/scripts/check_skill_docs.py" --names \
        --duckdb "$CHECK_CLI" --preamble "LOAD erpl;" --home "$SMOKE_HOME" \
        --out "$SMOKE_HOME/skill-docs.tsv"
elif [[ -n "${CI:-}" ]]; then
    echo "ERROR: python3 is required for Step 7 in CI" >&2
    exit 1
else
    echo "[smoke-test] WARNING: python3 not found — skipping Step 7"
fi

echo ""
echo "=== Smoke test PASSED ==="
