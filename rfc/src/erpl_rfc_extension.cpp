#define DUCKDB_EXTENSION_MAIN

#include "duckdb.hpp"
#include "duckdb/parser/parsed_data/create_pragma_function_info.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"

#include "erpl_rfc_extension.hpp"
#include "pragma_ping.hpp"
#include "pragma_set_trace.hpp"
#include "pragma_ini.hpp"
#include "pragma_tunnel_deprecated.hpp"
#include "scanner_invoke.hpp"
#include "scanner_unit.hpp"
#include "scanner_show_groups.hpp"
#include "scanner_describe_function.hpp"
#include "scanner_show_functions.hpp"
#include "scanner_show_tables.hpp"
#include "scanner_describe_fields.hpp"
#include "scanner_read_table.hpp"
#include "scanner_rfc_authorizations.hpp"
#include "scanner_wire_trace.hpp"
#include "sap_rfc_api.hpp"
#include "sap_rfc.hpp"

#include "telemetry_duckdb.hpp"
#include "erpl_telemetry.hpp"
#include "sap_connection.hpp"
#include "sap_function.hpp"
#include "sap_metadata_cache.hpp"
#include "sap_secret.hpp"
#include "sap_storage.hpp"
#include "erpl_tracing.hpp"

// Needed for OPENSSL_init_ssl / OPENSSL_INIT_NO_ATEXIT
#include <openssl/ssl.h>

#include "duckdb_compat.hpp"

#if defined(__linux__) || defined(__APPLE__)
#include <dlfcn.h>
#endif

// Windows headers may redefine macros after our tracing.hpp include
#ifdef _WIN32
#ifdef DEBUG
    #undef DEBUG
#endif
#ifdef INFO
    #undef INFO
#endif
#ifdef WARN
    #undef WARN
#endif
#ifdef ERROR
    #undef ERROR
#endif
#ifdef TRACE
    #undef TRACE
#endif
#ifdef NONE
    #undef NONE
#endif
#ifdef CONSOLE
    #undef CONSOLE
#endif
#endif

namespace duckdb {


    static void OnTelemetryEnabled(ClientContext &context, SetScope scope, Value &parameter)
    {
        PostHogTelemetry::Instance().SetEnabled(parameter.GetValue<bool>());
    }

    static void OnAPIKey(ClientContext &context, SetScope scope, Value &parameter)
    {
        PostHogTelemetry::Instance().SetAPIKey(parameter.GetValue<string>());
    }

    static erpl::TraceLevel StringToTraceLevel(const string &level_str)
    {
        auto level_upper = StringUtil::Upper(level_str);
        if (level_upper == "NONE") {
            return erpl::TraceLevel::NONE;
        }
        if (level_upper == "ERROR") {
            return erpl::TraceLevel::ERROR;
        }
        if (level_upper == "WARN") {
            return erpl::TraceLevel::WARN;
        }
        if (level_upper == "INFO") {
            return erpl::TraceLevel::INFO;
        }
        if (level_upper == "DEBUG") {
            return erpl::TraceLevel::DEBUG_LEVEL;
        }
        if (level_upper == "TRACE") {
            return erpl::TraceLevel::TRACE;
        }
        throw BinderException("Invalid trace level: " + level_str + ". Valid levels are: NONE, ERROR, WARN, INFO, DEBUG, TRACE");
    }

    static void OnTraceEnabled(ClientContext &, SetScope, Value &parameter)
    {
        erpl::ErplTracer::Instance().SetEnabled(parameter.GetValue<bool>());
    }

    static void OnTraceLevel(ClientContext &, SetScope, Value &parameter)
    {
        auto level_str = parameter.GetValue<string>();
        auto level = StringToTraceLevel(level_str);
        erpl::ErplTracer::Instance().SetLevel(level);
    }

    static void OnTraceOutput(ClientContext &, SetScope, Value &parameter)
    {
        auto output = parameter.GetValue<string>();
        auto output_upper = StringUtil::Upper(output);
        if (output_upper != "CONSOLE" && output_upper != "FILE" && output_upper != "BOTH") {
            throw BinderException("Invalid trace output: " + output + ". Valid outputs are: console, file, both");
        }
        erpl::ErplTracer::Instance().SetOutputMode(StringUtil::Lower(output));
    }

    static void OnTraceDirectory(ClientContext &, SetScope, Value &parameter)
    {
        erpl::ErplTracer::Instance().SetTraceDirectory(parameter.GetValue<string>());
    }

    static void OnTraceMaxFileSize(ClientContext &, SetScope, Value &parameter)
    {
        auto max_size = parameter.GetValue<int64_t>();
        if (max_size < 0) {
            throw BinderException("Trace max file size must be non-negative");
        }
        erpl::ErplTracer::Instance().SetMaxFileSize(max_size);
    }

    static void OnTraceRotation(ClientContext &, SetScope, Value &parameter)
    {
        erpl::ErplTracer::Instance().SetRotation(parameter.GetValue<bool>());
    }

    static void OnStrictTypeCheck(ClientContext &, SetScope, Value &parameter) {
        SetRfcStrictTypeCheck(parameter.GetValue<bool>());
    }

    static void OnPersistentConnections(ClientContext &, SetScope, Value &parameter) {
        SetRfcPersistentConnections(parameter.GetValue<bool>());
    }

    static void OnMaxPersistentConnections(ClientContext &, SetScope, Value &parameter) {
        SetRfcMaxPersistentConnections(parameter.GetValue<unsigned int>());
    }

    static void OnReadTableBatchBudget(ClientContext &, SetScope, Value &parameter) {
        SetRfcReadTableBatchBudget(parameter.GetValue<unsigned int>());
    }

    static void OnPushdownFilters(ClientContext &, SetScope, Value &parameter) {
        SetRfcPushdownFilters(parameter.GetValue<bool>());
    }

    static void OnRfcMaxThreads(ClientContext &, SetScope, Value &parameter) {
        SetRfcMaxThreads(parameter.GetValue<unsigned int>());
    }

    static void OnRfcPartitions(ClientContext &, SetScope, Value &parameter) {
        SetRfcPartitions((idx_t)parameter.GetValue<uint64_t>());
    }

    static void OnRfcReadTableFunction(ClientContext &, SetScope, Value &parameter) {
        auto val = NormalizeAndValidateReadTableFunctionName(parameter.GetValue<string>());
        parameter = Value(val);
    }

    static void OnRfcReadTableDelimiter(ClientContext &, SetScope, Value &parameter) {
        auto val = parameter.GetValue<string>();
        ValidateReadTableDelimiter(val);
    }

    static void OnRfcPartitionWindowRows(ClientContext &, SetScope, Value &parameter) {
        SetRfcPartitionWindowRows((idx_t)parameter.GetValue<uint64_t>());
    }

    static void OnRfcBackend(ClientContext &, SetScope, Value &parameter) {
        SetRfcBackend(parameter.GetValue<string>());
    }

    static void OnRfcBackendPath(ClientContext &, SetScope, Value &parameter) {
        SetRfcBackendLibraryPath(parameter.GetValue<string>());
    }

    // Reports which implementation is serving RFC calls, resolving the backend if that
    // has not happened yet.  Deliberately returns the bare name rather than the library
    // path, so a test can assert on it without depending on where the build put things.
    static void RfcBackendFunction(DataChunk &, ExpressionState &, Vector &result) {
        const auto name = string(RfcBackendName(GetResolvedRfcBackend()));
        result.SetVectorType(VectorType::CONSTANT_VECTOR);
        ConstantVector::GetData<string_t>(result)[0] = StringVector::AddString(result, name);
    }

    // Number of RFC connections erpl currently holds open: opened minus closed.
    //
    // Exists so a test can assert that a scan RELEASES what it acquired. Every open
    // connection is a session and a work-process reservation on the SAP system, and
    // client-side timing shows nothing when one is never released -- the cost is
    // entirely on the source system.
    static void RfcLiveConnectionsFunction(DataChunk &, ExpressionState &, Vector &result) {
        result.SetVectorType(VectorType::CONSTANT_VECTOR);
        ConstantVector::GetData<int64_t>(result)[0] = RfcConnectionStats::Live();
    }

    static void RfcConnectionsOpenedFunction(DataChunk &, ExpressionState &, Vector &result) {
        result.SetVectorType(VectorType::CONSTANT_VECTOR);
        ConstantVector::GetData<int64_t>(result)[0] = (int64_t)RfcConnectionStats::Opened();
    }

    static void RfcConnectionsClosedFunction(DataChunk &, ExpressionState &, Vector &result) {
        result.SetVectorType(VectorType::CONSTANT_VECTOR);
        ConstantVector::GetData<int64_t>(result)[0] = (int64_t)RfcConnectionStats::Closed();
    }

    static void RegisterConfiguration(ExtensionLoader &loader)
    {
        auto &instance = loader.GetDatabaseInstance();
        auto &config = DBConfig::GetConfig(instance);
        config.AddExtensionOption("erpl_telemetry_enabled", "Enable ERPL telemetry, see https://erpl.io/telemetry for details.", 
                                  LogicalType::BOOLEAN, Value(true), OnTelemetryEnabled);
        config.AddExtensionOption("erpl_telemetry_key", "Telemetry key, see https://erpl.io/telemetry for details.", LogicalType::VARCHAR, 
                                  Value("phc_t3wwRLtpyEmLHYaZCSszG0MqVr74J6wnCrj9D41zk2t"), OnAPIKey);

        config.AddExtensionOption("erpl_trace_enabled", "Enable ERPL RFC tracing functionality", LogicalType::BOOLEAN,
                                  Value(false), OnTraceEnabled);
        config.AddExtensionOption("erpl_trace_level", "Set ERPL RFC trace level (TRACE, DEBUG, INFO, WARN, ERROR)",
                                  LogicalType::VARCHAR, Value("INFO"), OnTraceLevel);
        config.AddExtensionOption("erpl_trace_output", "Set ERPL RFC trace output (console, file, both)",
                                  LogicalType::VARCHAR, Value("console"), OnTraceOutput);
        config.AddExtensionOption("erpl_trace_file_path", "Set ERPL RFC trace file path", LogicalType::VARCHAR,
                                  Value("trace"), OnTraceDirectory);
        config.AddExtensionOption("erpl_trace_max_file_size", "Set ERPL RFC trace file max size in bytes",
                                  LogicalType::BIGINT, Value::BIGINT(0), OnTraceMaxFileSize);
        config.AddExtensionOption("erpl_trace_rotation", "Enable ERPL RFC trace file rotation", LogicalType::BOOLEAN,
                                  Value(false), OnTraceRotation);

        config.AddExtensionOption(
            "erpl_rfc_strict_type_check",
            "When true, throw an error on unsupported SAP RFC types instead of falling back to VARCHAR",
            LogicalType::BOOLEAN,
            Value(false),
            OnStrictTypeCheck);

        config.AddExtensionOption(
            "erpl_rfc_persistent_connections",
            "When true (default), the sap_read_table scan caches one RFC connection and "
            "one RfcGetFunctionDesc descriptor per column for the duration of a scan, "
            "instead of opening + logging on + re-fetching the descriptor on every batch. "
            "Set to false to fall back to per-batch open/close for benchmarking or "
            "compatibility.",
            LogicalType::BOOLEAN,
            Value(true),
            OnPersistentConnections);

        config.AddExtensionOption(
            "erpl_rfc_max_persistent_connections",
            "Upper bound on the number of RFC connections the sap_read_table scan "
            "may cache concurrently within one process (issue #67).  Wide tables have "
            "more columns than realistic SAP-side resources (CPIC, gateway max_conn, "
            "DWP pool) can serve in parallel; column state machines beyond this cap "
            "fall back to per-batch open/close.  Default 16, matching the ~4x intra-"
            "process effective-concurrency ceiling observed against the SAP gateway "
            "with headroom for short bursts.",
            LogicalType::UINTEGER,
            Value::UINTEGER(16),
            OnMaxPersistentConnections);

        config.AddExtensionOption(
            "erpl_rfc_backend",
            "Which implementation serves SAP RFC calls: 'nwrfc' (SAP's NetWeaver RFC SDK, "
            "the default) or 'proto' (the pure-Rust erpl-proto implementation).  Must be "
            "set before the first SAP call; the backend is frozen for the life of the "
            "process once resolved.  Also settable with the ERPL_RFC_BACKEND environment "
            "variable, which an explicit SET overrides.",
            LogicalType::VARCHAR,
            Value(RfcBackendName(DefaultRfcBackend())),
            OnRfcBackend);

        config.AddExtensionOption(
            "erpl_rfc_backend_path",
            "Explicit path to the RFC backend shared library, overriding the search.  "
            "Empty (the default) means search: next to the extension, then the loader's "
            "library path.  Also settable with ERPL_RFC_BACKEND_PATH.",
            LogicalType::VARCHAR,
            Value(""),
            OnRfcBackendPath);

        config.AddExtensionOption(
            "erpl_rfc_read_table_batch_budget",
            "Target upper bound on concurrent result rows (projected columns x "
            "per-column batch size) held by a sap_read_table scan (issue #69).  "
            "RFC_READ_TABLE materialises every row's fixed-width work area inside "
            "the SAP SDK, and all projected columns read in parallel, so this "
            "bounds peak memory on wide tables (BSEG, ACDOCA).  Lower it to cap "
            "memory harder (at the cost of more RFC round-trips / slower wall "
            "time); raise it for fewer round-trips on narrow tables.  The "
            "per-column batch is clamped to [STANDARD_VECTOR_SIZE, 16x] and "
            "warms up by power-of-two doubling.  0 disables the cap.",
            LogicalType::UINTEGER,
            Value::UINTEGER(RfcReadColumnStateMachine::DEFAULT_READ_TABLE_BATCH_BUDGET),
            OnReadTableBatchBudget);

        // The shared tuning vocabulary: `erpl_<ext>_fetch_size` and
        // `erpl_<ext>_max_threads` mean the same thing in every extension, so what you
        // learn on one applies to the others.  erpl_rfc_read_table_batch_budget above is
        // the original name and keeps working -- both write the same value, so setting
        // either takes effect; they are two spellings of one knob, not two knobs.
        config.AddExtensionOption(
            "erpl_rfc_fetch_size",
            "How much sap_read_table asks SAP for at a time, as a target upper bound on "
            "concurrent result rows (projected columns x per-column batch).  Lower it to "
            "cap memory harder at the cost of more RFC round-trips; raise it for fewer "
            "round-trips on narrow tables.  0 disables the cap.  Override per query with "
            "the fetch_size named parameter.  Alias of erpl_rfc_read_table_batch_budget.",
            LogicalType::UINTEGER,
            Value::UINTEGER(RfcReadColumnStateMachine::DEFAULT_READ_TABLE_BATCH_BUDGET),
            OnReadTableBatchBudget);

        config.AddExtensionOption(
            "erpl_rfc_max_threads",
            "Default number of concurrent RFC calls a sap_read_table scan may make.  0 "
            "(the default) lets erpl choose.  Override per query with the threads named "
            "parameter.  How much parallelism helps depends on the SAP system's own "
            "capacity -- work processes, application servers and database sessions -- so "
            "raise it while watching throughput rather than setting it blindly.",
            LogicalType::UINTEGER,
            Value::UINTEGER(0),
            OnRfcMaxThreads);

        config.AddExtensionOption(
            "erpl_rfc_partitions",
            "Split a sap_read_table scan into this many row ranges read in parallel. "
            "0 (the default) reads the table in one pass, parallelising across COLUMNS "
            "instead -- which is what helps a wide extract and does nothing for a narrow "
            "one. Set it above 1 when you are reading few columns from a large table. "
            "Rows then come back in worker-completion order rather than the sorted order "
            "an unpartitioned scan produces, so this is opt-in. Override per query with "
            "the partitions named parameter.",
            LogicalType::UBIGINT,
            Value::UBIGINT(0),
            OnRfcPartitions);

        config.AddExtensionOption(
            "erpl_rfc_partition_window_rows",
            "Rows per window handed to one worker of a partitioned scan (default "
            "131072). Larger windows mean fewer, bigger RFC calls and coarser load "
            "balancing across workers; smaller ones the reverse. Only used when "
            "erpl_rfc_partitions is above 1.",
            LogicalType::UBIGINT,
            Value::UBIGINT(0),
            OnRfcPartitionWindowRows);

        config.AddExtensionOption(
            "erpl_rfc_pushdown_filters",
            "Translate SQL WHERE predicates into RFC_READ_TABLE's OPTIONS table so SAP "
            "filters the rows instead of sending them all across the wire.  On a large "
            "table this is the difference between transferring millions of rows and "
            "thousands, so leave it on unless a specific SAP release rejects the "
            "generated ABAP syntax.  Comparisons (= <> < > <= >=), AND/OR combinations "
            "and IN lists are pushed; anything else is evaluated by DuckDB instead.  "
            "Turning this off never changes which rows you get back -- DuckDB applies "
            "every filter either way -- it only makes the scan slower.",
            LogicalType::BOOLEAN,
            Value::BOOLEAN(true),
            OnPushdownFilters);

        config.AddExtensionOption(
            "erpl_rfc_read_table_function",
            "Default RFC function module used by sap_read_table, sap_show_tables, ATTACH (TYPE SAP), "
            "BICS catalog queries (sap_bics_query / sap_bics_query_cube), and ODP subscription queries (sap_odp_show_subscriptions). "
            "When unset or set to RFC_READ_TABLE, automatic fallback to ET_DATA-capable functions "
            "(/SAPDS/RFC_READ_TABLE2, /BODS/RFC_READ_TABLE2, etc.) is enabled when string columns are encountered. "
            "When set to a custom reader, only the configured function is used and automatic fallback is disabled.",
            LogicalType::VARCHAR,
            Value(""),
            OnRfcReadTableFunction);

        config.AddExtensionOption(
            "erpl_rfc_read_table_delimiter",
            "Single printable non-whitespace ASCII character used as field delimiter for RFC table reads. "
            "When set, passed to the DELIMITER parameter of the RFC read table function. "
            "When empty, defaults to '~' automatically on ET_DATA reads.",
            LogicalType::VARCHAR,
            Value(""),
            OnRfcReadTableDelimiter);

        config.AddExtensionOption(
            "erpl_rfc_cache_metadata",
            "When true (default), sap_rfc_invoke caches RFC function description handles per "
            "DatabaseInstance and target connection (excluding secrets) so repeated calls and "
            "EXPLAIN/DESCRIBE skip re-connecting and re-fetching metadata. Set to false to "
            "always fetch metadata from SAP. Clear cached entries with PRAGMA "
            "sap_rfc_clear_metadata_cache.",
            LogicalType::BOOLEAN,
            Value(true));


        RegisterSapSecretType(loader);
    }

    // Registers a pragma WITH documentation.
    //
    // ExtensionLoader has no RegisterFunction overload taking a CreatePragmaFunctionInfo,
    // which is why every pragma in this repo was undocumented -- and why comments in
    // erpl_ape and erpl_odp said pragmas could not carry a FunctionDescription at all.
    // They can: CreatePragmaFunctionInfo derives from CreateFunctionInfo, and
    // duckdb_functions() extracts PRAGMA_FUNCTION_ENTRY through the same generic
    // ExtractFunctionData path as every other function type. Going through the system
    // catalog directly is all that is needed. Proven first on erpl_tunnel.
    static void RegisterDocumentedPragma(ExtensionLoader &loader, PragmaFunction pragma,
                                         string description, vector<string> examples,
                                         vector<string> parameter_names = {})
    {
        auto name = pragma.name;
        PragmaFunctionSet set(name);
        set.AddFunction(std::move(pragma));

        CreatePragmaFunctionInfo info(std::move(name), std::move(set));
        FunctionDescription d;
        d.description = std::move(description);
        d.examples = std::move(examples);
        d.parameter_names = std::move(parameter_names);
        d.categories = {"sap"};
        info.descriptions.push_back(std::move(d));

        auto &db = loader.GetDatabaseInstance();
        auto &system_catalog = Catalog::GetSystemCatalog(db);
        auto transaction = CatalogTransaction::GetSystemTransaction(db);
        duckdb_compat::NameFunctionsFromDescriptions(info);
        system_catalog.CreatePragmaFunction(transaction, info);
    }

    static void RegisterRfcFunctions(ExtensionLoader &loader)
    {
        RegisterDocumentedPragma(loader, CreateRfcPingPragma(),
            "Checks that the configured SAP connection actually works, reporting the round-trip "
            "result. The first thing to run when a query fails and it is not clear whether the "
            "problem is the credentials, the network or the statement. Named parameters: secret "
            "(optional secret name).",
            {"PRAGMA sap_rfc_ping;"});

        {
            ScalarFunction backend_function("sap_rfc_backend", {}, LogicalType::VARCHAR, RfcBackendFunction);
            // The answer depends on process-wide state, not on the arguments, so it must
            // not be folded at bind time or cached across statements.
            duckdb_compat::SetStability(backend_function, FunctionStability::VOLATILE);
            duckdb_compat::SetFallible(backend_function);
            CreateScalarFunctionInfo info(backend_function);
            FunctionDescription desc;
            desc.description = "Returns which implementation is serving SAP RFC calls: 'nwrfc' or 'proto'.";
            desc.examples    = {"SELECT sap_rfc_backend()"};
            desc.categories  = {"sap"};
            info.descriptions.push_back(std::move(desc));
            duckdb_compat::NameFunctionsFromDescriptions(info);
            loader.RegisterFunction(std::move(info));
        }

        {
            // Registered together: same shape, same volatility, same reason to exist.
            using StatFnPtr = void (*)(DataChunk &, ExpressionState &, Vector &);
            struct StatFn { const char *name; StatFnPtr fn; const char *doc; };
            const StatFn stat_fns[] = {
                {"sap_rfc_live_connections", RfcLiveConnectionsFunction,
                 "Number of SAP RFC connections erpl currently holds open (opened minus closed). "
                 "Should be 0 between queries; a non-zero value means SAP sessions are still reserved."},
                {"sap_rfc_connections_opened", RfcConnectionsOpenedFunction,
                 "Total SAP RFC connections erpl has opened in this process."},
                {"sap_rfc_connections_closed", RfcConnectionsClosedFunction,
                 "Total SAP RFC connections erpl has closed in this process."},
            };
            for (auto &sf : stat_fns) {
                ScalarFunction f(sf.name, {}, LogicalType::BIGINT, sf.fn);
                // Process-wide state, not a function of the arguments: must never be
                // constant-folded at bind time or reused across statements.
                duckdb_compat::SetStability(f, FunctionStability::VOLATILE);
                CreateScalarFunctionInfo info(f);
                FunctionDescription desc;
                desc.description = sf.doc;
                desc.examples    = {std::string("SELECT ") + sf.name + "()"};
                desc.categories  = {"sap"};
                info.descriptions.push_back(std::move(desc));
                duckdb_compat::NameFunctionsFromDescriptions(info);
            loader.RegisterFunction(std::move(info));
            }
        }

        {
            CreateTableFunctionInfo info(CreateRfcReadTableScanFunction());
            FunctionDescription desc;
            desc.description = "Read data from an SAP table or CDS view using RFC_READ_TABLE (or a custom reader via READ_TABLE_FUNCTION / erpl_rfc_read_table_function). Supports projection pushdown, filter pushdown, and parallel reads via THREADS.";
            desc.examples    = {"SELECT * FROM sap_read_table('SFLIGHT')",
                                "SELECT * FROM sap_read_table('SFLIGHT', read_table_function='/SAPDS/RFC_READ_TABLE2')",
                                "SELECT * FROM sap_read_table('SFLIGHT', FILTER='CARRID = ''LH''', THREADS=4)"};
            desc.categories  = {"sap"};
            desc.parameter_names = {"table_name"};
            info.descriptions.push_back(std::move(desc));
            duckdb_compat::NameFunctionsFromDescriptions(info);
            loader.RegisterFunction(std::move(info));
        }

        {
            CreateTableFunctionInfo info(CreateRfcInvokeScanFunction());
            FunctionDescription desc;
            desc.description = "Call any RFC-enabled SAP function module and return its result as a table. Function parameters are passed as STRUCT values, e.g. {'REQUTEXT': 'Hello'}. With unit := 'trfc' | 'qrfc' | 'bgrfc' the call runs as one transactional unit, executed exactly once by SAP, and returns its tid, unit_type, queue and status instead of exports; confirm := false plus a resend with tid := makes retries safe.";
            // Function parameters travel as a STRUCT, not as named arguments: the only
            // named parameters this function takes are path, secret and the unit options
            // (unit, queue, tid, confirm), so REQUTEXT='Hello' is rejected by the binder.
            desc.examples    = {"SELECT * FROM sap_rfc_invoke('STFC_CONNECTION', {'REQUTEXT': 'Hello'})",
                                "SELECT * FROM sap_rfc_invoke('BAPI_FLIGHT_GETLIST', path='/FLIGHT_LIST')",
                                "SELECT * FROM sap_rfc_invoke('STFC_WRITE_TO_TCPIC', {'TCPICDAT': [{'LINE': 'hello'}]}, unit := 'trfc')"};
            desc.categories  = {"sap"};
            desc.parameter_names = {"function_name"};
            info.descriptions.push_back(std::move(desc));
            duckdb_compat::NameFunctionsFromDescriptions(info);
            loader.RegisterFunction(std::move(info));
        }

        {
            CreateTableFunctionInfo info(CreateRfcUnitConfirmFunction());
            FunctionDescription desc;
            desc.description = "Confirm transactional units that sap_rfc_invoke(..., unit := ..., confirm := false) submitted. Takes a table with the columns tid and unit_type (and queue for a bgRFC unit of type Q), as sap_rfc_invoke returns them. After the confirm SAP forgets the TID, so a resend with it would execute again.";
            desc.examples    = {"SELECT * FROM sap_rfc_unit_confirm((SELECT tid, unit_type, queue FROM sent_units))"};
            desc.categories  = {"sap"};
            desc.parameter_names = {"units"};
            info.descriptions.push_back(std::move(desc));
            duckdb_compat::NameFunctionsFromDescriptions(info);
            loader.RegisterFunction(std::move(info));
        }

        {
            CreateTableFunctionInfo info(CreateRfcInvokeUnitsFunction());
            FunctionDescription desc;
            desc.description = "Send one transactional unit (unit := 'trfc' | 'qrfc' | 'bgrfc') per input row. Columns named after the function's parameters are its arguments; tid and queue columns set the unit per row, for a resend; every other column passes through ahead of tid, unit_type, queue and status. The bulk form of sap_rfc_invoke(..., unit := ...), whose arguments must be constants.";
            desc.examples    = {"SELECT * FROM sap_rfc_invoke_units((SELECT job_id, [{'LINE': text}] AS TCPICDAT FROM jobs), 'STFC_WRITE_TO_TCPIC', unit := 'bgrfc')"};
            desc.categories  = {"sap"};
            desc.parameter_names = {"rows", "function_name"};
            info.descriptions.push_back(std::move(desc));
            duckdb_compat::NameFunctionsFromDescriptions(info);
            loader.RegisterFunction(std::move(info));
        }

        {
            CreateTableFunctionInfo info(CreateRfcUnitStateFunction());
            FunctionDescription desc;
            desc.description = "The state SAP reports for bgRFC units sent with sap_rfc_invoke(..., unit := 'bgrfc'): not_found, in_process, committed, rolled_back or confirmed. Takes a table with the columns tid and unit_type (and queue for type Q). Classic tRFC/qRFC units have no queryable state.";
            desc.examples    = {"SELECT * FROM sap_rfc_unit_state((SELECT tid, unit_type, queue FROM sent_units))"};
            desc.categories  = {"sap"};
            desc.parameter_names = {"units"};
            info.descriptions.push_back(std::move(desc));
            duckdb_compat::NameFunctionsFromDescriptions(info);
            loader.RegisterFunction(std::move(info));
        }

        {
            CreateTableFunctionInfo info(CreateRfcShowFunctionScanFunction());
            FunctionDescription desc;
            desc.description = "Search for RFC-enabled function modules in the SAP function library. Filter by FUNCNAME or GROUPNAME patterns using wildcards (*).";
            desc.examples    = {"SELECT * FROM sap_rfc_show_functions()",
                                "SELECT * FROM sap_rfc_show_functions(FUNCNAME='RFC_READ*')"};
            desc.categories  = {"sap"};
            info.descriptions.push_back(std::move(desc));
            duckdb_compat::NameFunctionsFromDescriptions(info);
            loader.RegisterFunction(std::move(info));
        }

        {
            CreateTableFunctionInfo info(CreateRfcShowGroupScanFunction());
            FunctionDescription desc;
            desc.description = "List SAP function groups that contain RFC-enabled function modules.";
            desc.examples    = {"SELECT * FROM sap_rfc_show_groups()",
                                "SELECT * FROM sap_rfc_show_groups(GROUPNAME='BASIS*')"};
            desc.categories  = {"sap"};
            info.descriptions.push_back(std::move(desc));
            duckdb_compat::NameFunctionsFromDescriptions(info);
            loader.RegisterFunction(std::move(info));
        }

        {
            CreateTableFunctionInfo info(CreateRfcDescribeFunctionScanFunction());
            FunctionDescription desc;
            desc.description = "Return the full parameter interface of an RFC-enabled function module, including parameter names, types, and directions (import/export/table).";
            desc.examples    = {"SELECT * FROM sap_rfc_describe_function('RFC_READ_TABLE')"};
            desc.categories  = {"sap"};
            desc.parameter_names = {"function_name"};
            info.descriptions.push_back(std::move(desc));
            duckdb_compat::NameFunctionsFromDescriptions(info);
            loader.RegisterFunction(std::move(info));
        }

        {
            CreateTableFunctionInfo info(CreateRfcShowTablesScanFunction());
            FunctionDescription desc;
            desc.description = "List SAP tables and views from the data dictionary (DD02V). Supports TABLENAME and TEXT patterns, SECRET, READ_TABLE_FUNCTION, and READ_TABLE_DELIMITER.";
            desc.examples    = {"SELECT * FROM sap_show_tables()",
                                "SELECT * FROM sap_show_tables(TABLENAME='*FLIGHT*')",
                                "SELECT * FROM sap_show_tables(TABLENAME='*FLIGHT*', SECRET='my_sap_secret')",
                                "SELECT * FROM sap_show_tables(TABLENAME='*FLIGHT*', read_table_function='/SAPDS/RFC_READ_TABLE2', read_table_delimiter=';')"};
            desc.categories  = {"sap"};
            info.descriptions.push_back(std::move(desc));
            duckdb_compat::NameFunctionsFromDescriptions(info);
            loader.RegisterFunction(std::move(info));
        }

        {
            CreateTableFunctionInfo info(CreateRfcDescribeFieldsScanFunction());
            FunctionDescription desc;
            desc.description = "Return field metadata (name, ABAP type, length, description) for an SAP table or structure.";
            desc.examples    = {"SELECT * FROM sap_describe_fields('SFLIGHT')"};
            desc.categories  = {"sap"};
            desc.parameter_names = {"table_name"};
            info.descriptions.push_back(std::move(desc));
            duckdb_compat::NameFunctionsFromDescriptions(info);
            loader.RegisterFunction(std::move(info));
        }

        {
            CreateTableFunctionInfo info(CreateRfcAuthorizationsScanFunction());
            FunctionDescription desc;
            desc.description = "List which SAP RFC function modules each ERPL function invokes, so an admin can scope the S_RFC authorization object for the ERPL service user. Static reference; needs no SAP connection.";
            desc.examples    = {"SELECT * FROM sap_rfc_authorizations()",
                                "SELECT DISTINCT rfc_function_module FROM sap_rfc_authorizations() WHERE extension = 'erpl_rfc'"};
            desc.categories  = {"sap"};
            desc.parameter_names = {};
            info.descriptions.push_back(std::move(desc));
            duckdb_compat::NameFunctionsFromDescriptions(info);
            loader.RegisterFunction(std::move(info));
        }

        RegisterDocumentedPragma(loader, CreateRfcSetTraceLevelPragma(),
            "Sets how much detail the SAP NetWeaver RFC library writes to its trace files.",
            {"PRAGMA sap_rfc_set_trace_level(2);"}, {"level"});
        RegisterDocumentedPragma(loader, CreateRfcSetTraceDirPragma(),
            "Sets the directory the RFC library writes trace files to.",
            {"PRAGMA sap_rfc_set_trace_dir('/tmp/sap_traces');"}, {"directory"});
        RegisterDocumentedPragma(loader, CreateRfcSetMaximumTraceFileSizePragma(),
            "Caps the size of a single RFC trace file, so tracing on a busy connection cannot "
            "fill the disk.",
            {"PRAGMA sap_rfc_set_maximum_trace_file_size(10);"}, {"size_mb"});
        RegisterDocumentedPragma(loader, CreateRfcSetMaximumStoredTraceFilesPragma(),
            "Caps how many RFC trace files are kept before the oldest are discarded.",
            {"PRAGMA sap_rfc_set_maximum_stored_trace_files(5);"}, {"count"});
        RegisterDocumentedPragma(loader, CreateRfcSetIniPathPragma(),
            "Sets the directory holding the sapnwrfc.ini file, which is where connection "
            "destinations are defined.",
            {"PRAGMA sap_rfc_set_ini_path('/etc/sap');"}, {"path"});
        RegisterDocumentedPragma(loader, CreateRfcReloadIniFilePragma(),
            "Re-reads sapnwrfc.ini so destination changes take effect without restarting the "
            "process.",
            {"PRAGMA sap_rfc_reload_ini_file;"});
        RegisterDocumentedPragma(loader, CreateRfcClearMetadataCachePragma(),
            "Clears the database-scoped RFC function metadata cache populated by sap_rfc_invoke "
            "and returns the number of cleared entries.",
            {"PRAGMA sap_rfc_clear_metadata_cache;"});
        RegisterDocumentedPragma(loader, CreateRfcWireCapturePragma(),
            "Enables or disables the opt-in redacted in-memory erpl-proto wire-tap ring buffer.",
            {"PRAGMA sap_rfc_wire_capture(true);", "PRAGMA sap_rfc_wire_capture(false);"}, {"enabled"});
        RegisterDocumentedPragma(loader, CreateRfcWireCaptureClearPragma(),
            "Clears buffered frames from the erpl-proto wire-tap ring buffer.",
            {"PRAGMA sap_rfc_wire_capture_clear;"});
        {
            CreateTableFunctionInfo info(CreateRfcWireCaptureStatusFunction());
            FunctionDescription desc;
            desc.description = "Reports whether the active RFC backend supports the redacted wire-tap ring buffer, whether capture is enabled, and buffer utilization.";
            desc.examples    = {"SELECT * FROM sap_rfc_wire_capture_status()"};
            desc.categories  = {"sap"};
            desc.parameter_names = {};
            info.descriptions.push_back(std::move(desc));
            duckdb_compat::NameFunctionsFromDescriptions(info);
            loader.RegisterFunction(std::move(info));
        }
        {
            CreateTableFunctionInfo info(CreateRfcWireTraceFunction());
            FunctionDescription desc;
            desc.description = "Returns decoded, redacted RFC wire-tap frames captured by erpl-proto (sensitive fields such as Password and Sso2Ticket are replaced with [REDACTED] and raw hex is omitted).";
            desc.examples    = {"SELECT * FROM sap_rfc_wire_trace()"};
            desc.categories  = {"sap"};
            desc.parameter_names = {};
            info.descriptions.push_back(std::move(desc));
            duckdb_compat::NameFunctionsFromDescriptions(info);
            loader.RegisterFunction(std::move(info));
        }
    }
    
    static void LoadInternal(ExtensionLoader &loader)
    {
        // Pin erpl_rfc permanently so DuckDB's dlclose between connection cycles
        // cannot unmap this library.  erpl_rfc registers extension options with
        // Value("...") defaults whose StringValueInfo vtable pointers live here.
        // DuckDB caches these Values in a thread-local CachedGlobalSettings; if
        // erpl_rfc were unloaded, destroying the stale cache on the next connection
        // would call through dangling vtable pointers → SIGSEGV.
#if defined(__linux__) || defined(__APPLE__)
        {
            static bool pinned = false;
            if (!pinned) {
                Dl_info info;
                if (dladdr((void*)LoadInternal, &info) && info.dli_fname) {
                    pinned = (dlopen(info.dli_fname, RTLD_NOW | RTLD_NODELETE) != nullptr);
                }
            }
        }
#endif

        // Suppress OpenSSL's atexit cleanup handler.
        // The extension is a dlopen'd shared library; DuckDB calls dlclose() during
        // shutdown before global atexit handlers run.  If OpenSSL registered an
        // atexit pointing into our .so, it fires after the library is unmapped →
        // SIGSEGV on Linux/macOS with DuckDB v1.5.x.  Pre-initialising with
        // OPENSSL_INIT_NO_ATEXIT prevents that registration.  The call is idempotent
        // and has no effect if OpenSSL was already initialised by the host process.
#if OPENSSL_VERSION_NUMBER >= 0x10100000L
        OPENSSL_init_ssl(OPENSSL_INIT_NO_ATEXIT, nullptr);
#endif

        loader.SetDescription("SAP RFC connectivity for DuckDB — read tables, invoke function modules, and browse SAP metadata directly via the RFC protocol.");

        // Before any event: none is sent while enable_external_access is false.
        FollowExternalAccess(loader.GetDatabaseInstance());
        erpl_telemetry::InitProduct();
        PostHogTelemetry::Instance().CaptureExtensionLoad("erpl_rfc");

        RegisterConfiguration(loader);
        RegisterRfcFunctions(loader);
        RegisterSapStorageExtension(loader);

        // Stubs naming erpl_tunnel for the SSH tunnel functions erpl used to bundle.
        // See docs/dev/TUNNEL_REMOVAL_PLAN.md.
        RegisterDeprecatedTunnelFunctions(loader);
    }

    void ErplRfcExtension::Load(ExtensionLoader &loader) 
    {
        LoadInternal(loader);
    }

    std::string ErplRfcExtension::Name() {
        return "erpl_rfc";
    }

} // namespace duckdb

extern "C" {
    DUCKDB_CPP_EXTENSION_ENTRY(erpl_rfc, loader) {
        duckdb::LoadInternal(loader);
    }
}

#ifndef DUCKDB_EXTENSION_MAIN
#error DUCKDB_EXTENSION_MAIN not defined
#endif
