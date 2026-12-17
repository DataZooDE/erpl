PROJ_DIR := $(dir $(abspath $(lastword $(MAKEFILE_LIST))))

EXT_CONFIG=${PROJ_DIR}extension_config.cmake

.PHONY: all clean format debug debug_tests proto_only_release proto_only_tests cpp_tests_rfc cpp_tests_bics cpp_tests_odp cpp_tests_ape release pull update wasm_mvp wasm_eh wasm_threads sql_tests_rfc sql_tests_bics sql_tests_odp sql_tests_ape sql_tests_rfc_proto sql_tests_bics_proto sql_tests_odp_proto sql_tests_ape_proto sql_tests_all_backends delta_fixtures_odp delta_tests_odp ape_fixtures ape_delta_tests smoke_test smoke_test_musl check_skill_names check_skills examples_live

# Test file argument - if provided, run only that specific test
TEST_FILE ?=

all: release

TEST_PATH="/test/unittest"
DUCKDB_PATH="/duckdb"

# For non-MinGW windows the path is slightly different
ifeq ($(OS),Windows_NT)
ifneq ($(CXX),g++)
	TEST_PATH="/test/Release/unittest.exe"
	DUCKDB_PATH="/Release/duckdb.exe"
endif
endif

#### OSX config
OSX_BUILD_FLAG=
ifneq (${OSX_BUILD_ARCH}, "")
	OSX_BUILD_FLAG=-DOSX_BUILD_ARCH=${OSX_BUILD_ARCH}
endif

#### VCPKG config
VCPKG_TOOLCHAIN_PATH?=$(VCPKG_ROOT)/scripts/buildsystems/vcpkg.cmake
ifneq ("${VCPKG_TOOLCHAIN_PATH}", "")
	TOOLCHAIN_FLAGS:=${TOOLCHAIN_FLAGS} -DVCPKG_MANIFEST_DIR='${PROJ_DIR}rfc' -DVCPKG_BUILD=1 -DCMAKE_TOOLCHAIN_FILE='${VCPKG_TOOLCHAIN_PATH}'
endif
ifneq ("${VCPKG_TARGET_TRIPLET}", "")
	TOOLCHAIN_FLAGS:=${TOOLCHAIN_FLAGS} -DVCPKG_TARGET_TRIPLET='${VCPKG_TARGET_TRIPLET}' -DVCPKG_HOST_TRIPLET='${VCPKG_TARGET_TRIPLET}'
endif

#### Enable Ninja as generator
ifeq ($(GEN),ninja)
	GENERATOR=-G "Ninja" -DFORCE_COLORED_OUTPUT=1
endif

#### Configuration for the extensions
EXTENSION_FLAGS=-DDUCKDB_EXTENSION_CONFIGS='${EXT_CONFIG}'
BUILD_FLAGS=-DEXTENSION_STATIC_BUILD=1 $(EXTENSION_FLAGS) ${EXT_FLAGS} $(OSX_BUILD_FLAG) $(TOOLCHAIN_FLAGS) -DDUCKDB_EXPLICIT_PLATFORM='${DUCKDB_PLATFORM}'

#### Windows-specific optimizations
ifeq ($(OS),Windows_NT)
	# Reduce parallelism to avoid memory issues on Windows
	CMAKE_BUILD_PARALLEL_LEVEL ?= 2
	# Add Windows-specific build flags
	BUILD_FLAGS += -DCMAKE_BUILD_PARALLEL_LEVEL=$(CMAKE_BUILD_PARALLEL_LEVEL)
	BUILD_FLAGS += -DCMAKE_GENERATOR_PLATFORM=x64
endif

#### Main build
debug:
ifeq ($(OS),Windows_NT)
	powershell.exe -Command "if (!(Test-Path -Path ./build/debug/)) { New-Item -ItemType Directory -Path ./build/debug/ }"
else
	mkdir -p ./build/debug/
endif
	cmake $(GENERATOR) $(BUILD_FLAGS) -DBUILD_UNITTESTS=ON -DCMAKE_BUILD_TYPE=Debug -S ./duckdb/ -B ./build/debug/
	cmake --build ./build/debug/ --config Debug

release:
ifeq ($(OS),Windows_NT)
	powershell.exe -Command "if (!(Test-Path -Path ./build/release/)) { New-Item -ItemType Directory -Path ./build/release/$(EXTENSION_NAME) }"
else
	mkdir -p ./build/release/
endif
	cmake $(GENERATOR) $(BUILD_FLAGS) -DBUILD_UNITTESTS=OFF -DCMAKE_BUILD_TYPE=Release -S ./duckdb/ -B ./build/release/
	cmake --build ./build/release/ --config Release

clean:
ifeq ($(OS),Windows_NT)
	powershell.exe -Command "if (Test-Path -Path ./build) { Remove-Item -Recurse -Force ./build }"
	powershell.exe -Command "if (Test-Path -Path ./testext) { Remove-Item -Recurse -Force ./testext }"
	powershell.exe -Command "if (Test-Path -Path ./duckdb/build) { Remove-Item -Recurse -Force ./duckdb/build }"
else
	rm -rf ./build
	rm -rf ./testext
	cd ./duckdb && make clean
endif

configure_ci:
	@echo "configure_ci step is skipped for this extension build..."

#### Build target for the SQL suites
# Builds only the unittest binary (and, through it, the extensions and the erpl-proto
# shim).  The full `debug` target additionally links tools/plan_serializer, which fails
# under GNU ld for reasons unrelated to erpl -- depending on it would make every SQL
# suite unrunnable.
debug_tests:
	mkdir -p ./build/debug/
	cmake $(GENERATOR) $(BUILD_FLAGS) -DBUILD_UNITTESTS=ON -DCMAKE_BUILD_TYPE=Debug -S ./duckdb/ -B ./build/debug/
	cmake --build ./build/debug/ --config Debug --target unittest

#### C++ unit tests of the sub-extensions (no SAP system needed)
# Each sub-extension has its own Catch2 binary; `test/unittest` does not contain them.
# They run from the repository root: the fixture loader resolves paths under `bics/`.
cpp_tests_rfc cpp_tests_bics cpp_tests_odp cpp_tests_ape: cpp_tests_%: debug_tests
	cmake --build ./build/debug/ --config Debug --target erpl_$*_tests
	LD_LIBRARY_PATH=$${LD_LIBRARY_PATH}:./nwrfcsdk/linux/lib ASAN_OPTIONS=detect_odr_violation=0 \
		LSAN_OPTIONS=suppressions=$(PROJ_DIR)scripts/lsan_suppress_cpp.txt \
		./build/debug/extension/erpl_$*/test/cpp/erpl_$*_tests $(TEST_FILTER)

#### SQL Test Configuration
# Common environment variables for all test targets
COMMON_TEST_ENV = RFC_TRACE=0 \
                  LSAN_OPTIONS=suppressions=../scripts/lsan_suppress.txt \
                  ASAN_OPTIONS=detect_odr_violation=0 \
                  LD_LIBRARY_PATH=$${LD_LIBRARY_PATH}:../nwrfcsdk/linux/lib

# Common SAP connection variables
SAP_PASSWORD = ABAPtr2025\#SP00
SAP_COMMON_VARS = ERPL_SAP_ASHOST=localhost \
                  ERPL_SAP_SYSNR=00 \
                  ERPL_SAP_CLIENT=001 \
                  ERPL_SAP_LANG=EN \
                  ERPL_SAP_USER=DEVELOPER \
                  ERPL_SAP_PASSWORD=$(SAP_PASSWORD)

#### RFC backend selection
# The suites run twice: once on SAP's SDK, once on the pure-Rust erpl-proto shim.  nwrfc
# is the default and needs no variables at all -- the proto legs point the extension at
# the library the build staged.  See docs/dev/ERPL_PROTO_INTEGRATION_PLAN.md.
PROTO_BACKEND_VARS = ERPL_RFC_BACKEND=proto \
                     ERPL_RFC_BACKEND_PATH=$(PROJ_DIR)build/debug/liberpl_proto_nwrfc.so

# Tests known to fail on the proto backend.  A listed test that fails is reported as a
# known gap; a listed test that PASSES fails the run, so the list cannot silently rot.
# Override with ALLOW_UNEXPECTED_PASS=1 while working through the list.
ALLOW_UNEXPECTED_PASS ?= 0


# Common test execution logic lives in scripts/run_sql_tests.sh -- it grew past what is
# readable inlined in a make recipe once it had to handle two backends and per-backend
# expected failures.  See that script for the rules it applies.
# The recipe lines that carry $(SAP_COMMON_VARS) start with @: make would otherwise echo the password.
define RUN_SQL_TESTS
	@ALLOW_UNEXPECTED_PASS=$(ALLOW_UNEXPECTED_PASS) $(COMMON_TEST_ENV) $(2) $(3) \
		$(PROJ_DIR)scripts/run_sql_tests.sh $(1) \
		$(if $(4),--backend $(4)) \
		$(if $(5),--known-failures $(PROJ_DIR)$(5)) \
		$(if $(TEST_FILE),--test-file $(TEST_FILE))
endef

#### SQL Test targets
#
# Each suite runs on both RFC backends.  The bare targets are the nwrfc (SAP SDK) legs and
# keep their previous meaning; the _proto targets run the same files against erpl-proto.

sql_tests_rfc: debug_tests
	$(call RUN_SQL_TESTS,rfc,$(SAP_COMMON_VARS),,nwrfc,)

sql_tests_bics: debug_tests
	$(call RUN_SQL_TESTS,bics,$(SAP_COMMON_VARS),,nwrfc,)

sql_tests_odp: debug_tests
	$(call RUN_SQL_TESTS,odp,$(SAP_COMMON_VARS),,nwrfc,)

sql_tests_ape: debug_tests
	$(call RUN_SQL_TESTS,ape,$(SAP_COMMON_VARS),,nwrfc,)

sql_tests_rfc_proto: debug_tests
	$(call RUN_SQL_TESTS,rfc,$(SAP_COMMON_VARS),$(PROTO_BACKEND_VARS),proto,rfc/test/proto_known_failures.txt)

sql_tests_bics_proto: debug_tests
	$(call RUN_SQL_TESTS,bics,$(SAP_COMMON_VARS),$(PROTO_BACKEND_VARS),proto,bics/test/proto_known_failures.txt)

sql_tests_odp_proto: debug_tests
	$(call RUN_SQL_TESTS,odp,$(SAP_COMMON_VARS),$(PROTO_BACKEND_VARS),proto,odp/test/proto_known_failures.txt)

#### Linked leg: erpl-proto statically linked, no SAP SDK anywhere in the build
# A separate tree (build/linked) built with ERPL_RFC_PROTO_LINKED=ON. It compiles against
# erpl-proto's own sapnwrfc.h and links its staticlib, so there is no library to dlopen and
# no SDK to download. This is the configuration erpl-gateway embeds.
linked_tests:
	mkdir -p ./build/linked/
	cmake $(GENERATOR) $(BUILD_FLAGS) -DERPL_RFC_PROTO_LINKED=ON -DBUILD_UNITTESTS=ON -DCMAKE_BUILD_TYPE=Debug \
		-S ./duckdb/ -B ./build/linked/
	cmake --build ./build/linked/ --config Debug --target unittest

sql_tests_rfc_linked: linked_tests
	$(call RUN_SQL_TESTS,rfc,$(SAP_COMMON_VARS),,linked,rfc/test/proto_known_failures.txt)

sql_tests_bics_linked: linked_tests
	$(call RUN_SQL_TESTS,bics,$(SAP_COMMON_VARS),,linked,bics/test/proto_known_failures.txt)

sql_tests_odp_linked: linked_tests
	$(call RUN_SQL_TESTS,odp,$(SAP_COMMON_VARS),,linked,odp/test/proto_known_failures.txt)

#### Proto-only leg: loadable extensions, erpl-proto shim as a shared library, no SAP SDK
# A separate tree (build/proto-only) built with ERPL_RFC_PROTO_ONLY=ON: release loadables of
# the four sub-extensions compiled against erpl-proto's own sapnwrfc.h, with the shim staged
# next to them as liberpl_proto_nwrfc. Loaded into a stock DuckDB, the host selects the shim
# with erpl_rfc_backend_path. This is the configuration erpl-gateway ships as loadables.
proto_only_release:
	mkdir -p ./build/proto-only/
	cmake -G Ninja $(BUILD_FLAGS) -DERPL_RFC_PROTO_ONLY=ON -DBUILD_UNITTESTS=OFF -DCMAKE_BUILD_TYPE=Release \
		-S ./duckdb/ -B ./build/proto-only/
	cmake --build ./build/proto-only/ --config Release --target erpl_rfc_loadable_extension \
		erpl_bics_loadable_extension erpl_odp_loadable_extension erpl_ape_loadable_extension

proto_only_tests: proto_only_release
	@$(SAP_COMMON_VARS) ./scripts/tests/test_proto_only_loadable.sh ./build/proto-only

sql_tests_ape_proto: debug_tests
	$(call RUN_SQL_TESTS,ape,$(SAP_COMMON_VARS),$(PROTO_BACKEND_VARS),proto,ape/test/proto_known_failures.txt)

# Real-change delta tests.  Both harnesses below are deliberately NOT part of their
# sql_tests_* suite, for the same two reasons: the suite fixtures are static, so the
# SQL tests can only ever assert "a second call returns nothing"; and these harnesses
# MUTATE the SAP system, writing rows through a CDS view, so they cannot run unattended
# alongside other suites on a shared trial.  Run the fixtures target once per fresh
# system, then the tests target as often as needed.

# erpl_ape: proves the pipeline streams inserts, updates and deletes, that a resumed
# subscription is found rather than re-registered, and that an interrupted read replays
# from erpl_ape.delta_spill with SAP unreachable.
ape_fixtures:
	@SAP_PASSWORD=$(SAP_PASSWORD) ./ape/test/harness/setup.sh

ape_delta_tests: debug_tests
	@SAP_PASSWORD=$(SAP_PASSWORD) ./ape/test/harness/run_delta_tests.sh

# erpl_odp: the only thing in the repo that proves the ODP protocol streams actual
# inserts, updates and deletes.  Asserts real values (VAL, REV, ODQ_CHANGEMODE) rather
# than row counts, because odp/test/sql runs against 0D_FC_C01$F, a static fact cube.
delta_fixtures_odp:
	./odp/test/harness/setup.sh

delta_tests_odp: debug_tests
	./odp/test/harness/run_delta_tests.sh

# Every suite on every backend.  Serial on purpose: the suites share one SAP system and
# one unittest binary, and running them concurrently corrupts both.
sql_tests_all_backends:
	$(MAKE) sql_tests_rfc
	$(MAKE) sql_tests_bics
	$(MAKE) sql_tests_odp
	$(MAKE) sql_tests_ape
	$(MAKE) sql_tests_rfc_proto
	$(MAKE) sql_tests_bics_proto
	$(MAKE) sql_tests_odp_proto
	$(MAKE) sql_tests_ape_proto


# Usage examples:
#   make sql_tests_bics                    # Run all BICS tests
#   make sql_tests_bics TEST_FILE=sap_bics_hierarchy.test  # Run only hierarchy test
#   make sql_tests_rfc TEST_FILE=sap_rfc_invoke.test       # Run only RFC invoke test
#   make sql_tests_odp TEST_FILE=sap_odp_describe.test     # Run only ODP describe test
#   make sql_tests_ape                     # Run all APE tests
#   make sql_tests_ape TEST_FILE=sap_ape_read_delta.test   # Run only APE delta test
#   make sql_tests_rfc_proto               # Same RFC files, on the erpl-proto backend
#   make sql_tests_all_backends            # Every suite on both backends
#   make ape_fixtures && make ape_delta_tests   # APE real-change delta harness (mutates SAP)

#### Smoke test — verifies the release extension installs and loads correctly
# Downloads the official DuckDB CLI for the built version; no SAP connection required.
# Usage:
#   make smoke_test                         # Linux (glibc) or macOS
#   make smoke_test_musl                    # linux_amd64_musl (requires Docker)
#   DUCKDB_GIT_VERSION=v1.5.1 make smoke_test  # Override version if not on a tagged commit

SMOKE_EXT ?= build/release/extension/erpl/erpl.duckdb_extension

smoke_test: release
ifeq ($(OS),Windows_NT)
	powershell.exe -ExecutionPolicy Bypass -File scripts\smoke-test.ps1 -ExtensionPath "$(PROJ_DIR)$(SMOKE_EXT)"
else
	./scripts/smoke-test.sh "$(PROJ_DIR)$(SMOKE_EXT)"
endif

smoke_test_musl: release
	./scripts/smoke-test-musl.sh "$(PROJ_DIR)$(SMOKE_EXT)"

#### Claude Code plugin checks (plugins/erpl/) — see scripts/check_skill_docs.py
# check_skill_names: offline. Every relative link and #anchor in the tracked Markdown must resolve
#   (scripts/check_md_links.py). Every sap_*/erpl_* name the plugin, README.md, API_REFERENCE.md,
#   TROUBLESHOOTING.md and examples/ use must be registered, every sap_rfc secret in their SQL must be
#   accepted, every `-- check:offline` fence must run, and the plugin version must be the newest
#   CHANGELOG release. Uses the debug build (no SAP needed); CI runs the same checks against the
#   release artifact inside scripts/smoke-test.sh.
# check_skills: runs the SQL fences of the plugin, README.md and examples/ against the a4h trial
#   (same credentials as the SQL suites). Part of the release checklist. Do not run it while a SQL
#   suite runs.
check_skill_names:
	python3 scripts/check_md_links.py
	python3 scripts/check_skill_docs.py --names

check_skills:
	@$(SAP_COMMON_VARS) python3 scripts/check_skill_docs.py --live

#### Examples (examples/) — runnable, self-checking; see examples/README.md
# examples_live: runs every examples/*/*.sql against the a4h trial through the debug build, as
#   check_skills does, and prints their output; then examples/06_python with the duckdb package and
#   the erpl release from get.erpl.io (installed under build/examples-extensions). A failed assertion
#   stops with an error. Do not run it while a SQL suite runs.
EXAMPLES_PY_DUCKDB ?= 1.5.6
examples_live:
	@$(SAP_COMMON_VARS) python3 scripts/check_skill_docs.py --live --print-output \
		--out $(PROJ_DIR)build/examples.tsv $(sort $(wildcard examples/*/*.sql))
	@cd examples/06_python && $(SAP_COMMON_VARS) DATAZOO_DISABLE_TELEMETRY=1 \
		DUCKDB_EXTENSION_DIRECTORY=$(PROJ_DIR)build/examples-extensions \
		uv run --no-project --with duckdb==$(EXAMPLES_PY_DUCKDB) python flights.py
