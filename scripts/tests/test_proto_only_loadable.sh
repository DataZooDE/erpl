#!/usr/bin/env bash
#
# End-to-end check of an ERPL_RFC_PROTO_ONLY=ON release build (make proto_only_tests):
# the four sub-extensions as LOADABLE extensions, served by erpl-proto's nwrfc shim as a
# separate shared library, with SAP's NetWeaver RFC SDK nowhere in the build.
#
#   1. no SDK header was compiled      (ninja -t deps lists erpl-proto's sapnwrfc.h, no nwrfcsdk/)
#   2. no SDK library is shipped       (next to the extensions only liberpl_proto_nwrfc; no
#                                       DT_NEEDED on sapnwrfc/sapucum/ICU)
#   3. a stock DuckDB LOADs erpl_rfc.duckdb_extension, selects the staged shim with
#      erpl_rfc_backend='proto' + erpl_rfc_backend_path, and talks to SAP
#      (PRAGMA sap_rfc_ping, sap_read_table('T000'))
#   4. SET erpl_rfc_backend='nwrfc' is refused
#
# Usage: test_proto_only_loadable.sh <build-dir>
#   DUCKDB        stock duckdb CLI of the submodule's version (default: the official release
#                 binary, downloaded once into <build-dir>/stock-duckdb/)
#   ERPL_SAP_ASHOST, ERPL_SAP_SYSNR, ERPL_SAP_CLIENT, ERPL_SAP_USER, ERPL_SAP_PASSWORD,
#   ERPL_SAP_LANG  the SAP system for step 3 (as for the SQL suites; see the Makefile)

set -uo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_DIR="$(cd "$SCRIPT_DIR/../.." && pwd)"
BUILD_DIR="$(cd "${1:?usage: test_proto_only_loadable.sh <build-dir>}" && pwd)" || exit 2

case "$(uname -s)" in
	Darwin) SHIM_NAME=liberpl_proto_nwrfc.dylib ;;
	MINGW*|MSYS*|CYGWIN*) SHIM_NAME=erpl_proto_nwrfc.dll ;;
	*) SHIM_NAME=liberpl_proto_nwrfc.so ;;
esac
SHIM="$BUILD_DIR/$SHIM_NAME"
EXT_DIRS=("$BUILD_DIR"/extension/erpl_rfc "$BUILD_DIR"/extension/erpl_bics "$BUILD_DIR"/extension/erpl_odp
	"$BUILD_DIR"/extension/erpl_ape)

fails=0
ok()   { echo "ok:   $*"; }
fail() { echo "FAIL: $*"; fails=$((fails + 1)); }

# --- 0. the build is the one under test ------------------------------------------------------
if grep -q '^ERPL_RFC_PROTO_ONLY:BOOL=ON' "$BUILD_DIR/CMakeCache.txt" 2>/dev/null; then
	ok "build tree is configured with ERPL_RFC_PROTO_ONLY=ON"
else
	fail "build tree $BUILD_DIR is not configured with ERPL_RFC_PROTO_ONLY=ON"
fi
for d in "${EXT_DIRS[@]}"; do
	ext="$d/$(basename "$d").duckdb_extension"
	[[ -f "$ext" ]] && ok "built $(basename "$ext")" || fail "missing loadable extension $ext"
done
[[ -f "$SHIM" ]] && ok "proto shim staged at $SHIM" || fail "proto shim not staged at $SHIM"

# --- 1. no SDK header compiled ---------------------------------------------------------------
deps="$(ninja -C "$BUILD_DIR" -t deps 2>/dev/null)"
if [[ "$deps" != *"proto/crates/erpl-proto-nwrfc/include/sapnwrfc.h"* ]]; then
	fail "ninja -t deps does not list erpl-proto's sapnwrfc.h (not a ninja build, or nothing compiled against it)"
elif grep -qi 'nwrfcsdk' <<< "$deps"; then
	fail "an SAP SDK header was compiled: $(grep -i nwrfcsdk <<< "$deps" | sort -u | head -3 | tr -d ' ')"
else
	ok "compiled against erpl-proto's sapnwrfc.h only; no nwrfcsdk/ header in ninja -t deps"
fi

# --- 2. no SDK library in the output ---------------------------------------------------------
sdk_files="$(find "$BUILD_DIR" "${EXT_DIRS[@]}" -maxdepth 1 \
	\( -iname 'libsapnwrfc*' -o -iname 'sapnwrfc*.dll' -o -iname 'libsapucum*' -o -iname 'libicu*' \
	   -o -iname 'icu*.dll' \) -print 2>/dev/null)"
if [[ -n "$sdk_files" ]]; then
	fail "SAP SDK / ICU files next to the extensions: $(tr '\n' ' ' <<< "$sdk_files")"
else
	ok "no libsapnwrfc / libsapucum / sapnwrfc.dll / ICU next to the extensions"
fi
if command -v readelf > /dev/null && [[ "$(uname -s)" == Linux ]]; then
	for d in "${EXT_DIRS[@]}"; do
		ext="$d/$(basename "$d").duckdb_extension"
		[[ -f "$ext" ]] || continue
		needed="$(readelf -d "$ext" 2>/dev/null | grep NEEDED | grep -Ei 'sapnwrfc|sapucum|icu' || true)"
		[[ -z "$needed" ]] && ok "$(basename "$ext") has no DT_NEEDED on the SDK" \
			|| fail "$(basename "$ext") links the SDK: $needed"
	done
fi

# --- 3./4. a stock DuckDB loads the extension and reaches SAP through the shim -------------
if [[ -z "${DUCKDB:-}" ]]; then
	version="$(git -C "$REPO_DIR/duckdb" describe --tags --exact-match 2>/dev/null)"
	DUCKDB="$BUILD_DIR/stock-duckdb/duckdb"
	if [[ ! -x "$DUCKDB" && -n "$version" && "$(uname -s)-$(uname -m)" == Linux-x86_64 ]]; then
		mkdir -p "$BUILD_DIR/stock-duckdb"
		curl -sSfL -o "$BUILD_DIR/stock-duckdb/cli.zip" \
			"https://github.com/duckdb/duckdb/releases/download/$version/duckdb_cli-linux-amd64.zip" \
			&& unzip -o -q "$BUILD_DIR/stock-duckdb/cli.zip" -d "$BUILD_DIR/stock-duckdb"
	fi
fi
if [[ ! -x "$DUCKDB" ]]; then
	fail "no stock duckdb CLI (set DUCKDB=...)"
else
	ok "stock duckdb: $("$DUCKDB" --version)"
	RFC_EXT="$BUILD_DIR/extension/erpl_rfc/erpl_rfc.duckdb_extension"
	# Fresh process per scenario: the backend is frozen once resolved. No environment
	# selection may leak in -- the settings alone must do it.
	run_sql() { env -u ERPL_RFC_BACKEND -u ERPL_RFC_BACKEND_PATH "$DUCKDB" -unsigned -csv -noheader 2>&1; }

	out="$(printf "LOAD '%s';\nSELECT current_setting('erpl_rfc_backend');\nSET erpl_rfc_backend = 'nwrfc';\n" \
		"$RFC_EXT" | run_sql)"
	if grep -q "^proto$" <<< "$out"; then
		ok "erpl_rfc_backend defaults to 'proto'"
	else
		fail "erpl_rfc_backend does not default to 'proto': $(head -c 400 <<< "$out")"
	fi
	if grep -q "not part of this build" <<< "$out"; then
		ok "SET erpl_rfc_backend = 'nwrfc' is refused"
	else
		fail "SET erpl_rfc_backend = 'nwrfc' was not refused: $(head -c 400 <<< "$out")"
	fi

	if [[ -z "${ERPL_SAP_ASHOST:-}" || -z "${ERPL_SAP_USER:-}" || -z "${ERPL_SAP_PASSWORD:-}" ]]; then
		fail "ERPL_SAP_ASHOST / ERPL_SAP_USER / ERPL_SAP_PASSWORD not set; cannot reach SAP"
	else
		# The password goes in on stdin (printf is a builtin), never on a command line.
		out="$(printf "%s\n" \
			"LOAD '$RFC_EXT';" \
			"SET erpl_rfc_backend = 'proto';" \
			"SET erpl_rfc_backend_path = '$SHIM';" \
			"CREATE SECRET abap_trial (TYPE sap_rfc, ASHOST '$ERPL_SAP_ASHOST', SYSNR '${ERPL_SAP_SYSNR:-00}', CLIENT '${ERPL_SAP_CLIENT:-001}', USER '$ERPL_SAP_USER', PASSWD '$ERPL_SAP_PASSWORD', LANG '${ERPL_SAP_LANG:-EN}');" \
			"PRAGMA sap_rfc_ping;" \
			"SELECT 'backend=' || sap_rfc_backend();" \
			"SELECT 't000=' || count(*) FROM sap_read_table('T000') WHERE MANDT = '001';" \
			| run_sql)"
		out="${out//$ERPL_SAP_PASSWORD/***}"
		grep -q '^PONG$' <<< "$out" && ok "PRAGMA sap_rfc_ping = PONG" \
			|| fail "PRAGMA sap_rfc_ping: $(head -c 600 <<< "$out")"
		grep -q '^backend=proto$' <<< "$out" && ok "sap_rfc_backend() = proto" \
			|| fail "sap_rfc_backend() is not proto: $(head -c 600 <<< "$out")"
		grep -q '^t000=1$' <<< "$out" && ok "sap_read_table('T000') WHERE MANDT = '001' -> 1 row" \
			|| fail "sap_read_table('T000'): $(head -c 600 <<< "$out")"
	fi
fi

echo
[[ $fails -eq 0 ]] && echo "proto-only loadable build: all checks passed" \
	|| { echo "proto-only loadable build: $fails check(s) failed"; exit 1; }
