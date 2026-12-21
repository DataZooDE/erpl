#include "duckdb.hpp"
#include "sap_luw.hpp"
#include "sap_metadata_cache.hpp"
#include "sap_rfc_unit.hpp"
#include "scanner_invoke.hpp"
#include "sap_secret.hpp"
#include "telemetry.hpp"
#include "erpl_telemetry.hpp"
#include "duckdb_compat.hpp"

#include <thread>

namespace duckdb
{
    std::string GetPathNamedParam(TableFunctionBindInput &input) {
        auto &named_params = input.named_parameters;
        if (named_params.find("path") != named_params.end()) {
            return named_params["path"].GetValue<string>();
        } else {
            return std::string();
        }
    }

    // sap_rfc_invoke calls SAP at EXECUTION, never at bind.
    //
    // DuckDB binds a statement without executing it (EXPLAIN, PREPARE) and binds some
    // statements more than once (a prepared statement's rebind, the 2.0 CLI's agent mode).
    // Calling the function module while binding therefore ran a writing function on SAP
    // for an EXPLAIN, and twice for one statement -- two IDocs from one call. Bind derives
    // the schema from the function's metadata (RfcGetFunctionDesc, a read); the call runs
    // once per execution, in the global init.
    struct RfcInvokeBindData : public TableFunctionData {
        std::string function_name;
        std::vector<Value> arguments;
        std::string path;
        std::string secret_name;
        // The unit named parameters as given, re-validated per execution: a statement
        // prepared outside BEGIN ... COMMIT may be executed inside one.
        Value unit, queue, tid, confirm, no_commit_check;
        bool is_unit = false;
        // The function has no export/changing/table parameters (e.g. RFC_PING): the
        // result is a single synthetic BOOLEAN 'ok' row.
        bool ok_only = false;

        RfcUnitOptions UnitOptions(bool in_explicit_transaction) const {
            RfcUnitOptionValues values;
            auto given = [](const Value &v) { return v.IsNull() ? nullptr : &v; };
            values.unit = given(unit);
            values.queue = given(queue);
            values.tid = given(tid);
            values.confirm = given(confirm);
            values.no_commit_check = given(no_commit_check);
            return ParseRfcUnitOptionValues(values, !path.empty(), in_explicit_transaction);
        }
    };

    // Per execution: the call's result. Bind data is shared by every execution of a
    // prepared statement and must stay immutable.
    struct RfcInvokeGlobalState : public GlobalTableFunctionState {
        std::shared_ptr<RfcResultSet> result_set;
        // A single row to emit (unit identity, or ok=true); empty for a result set.
        std::vector<Value> single_row;
        bool single_row_emitted = false;
    };

    static Value NamedParamOrNull(TableFunctionBindInput &input, const char *name) {
        auto value = duckdb_compat::FindNamedParameter(input.named_parameters, name);
        return value ? *value : Value();
    }

    /**
     * @brief (Step 1) Binds the input arguments and derives the result schema -- without calling SAP's function.
    */
    static unique_ptr<FunctionData> RfcInvokeBind(ClientContext &context,
                                                  TableFunctionBindInput &input,
                                                  vector<LogicalType> &return_types,
                                                  duckdb_compat::BindNames &names)
    {
        PostHogTelemetry::Instance().RecordFunctionCall("sap_rfc_invoke");

        auto &inputs = input.inputs;
        auto bind_data = make_uniq<RfcInvokeBindData>();
        bind_data->path = GetPathNamedParam(input);
        bind_data->secret_name = GetSecretNameFromParams(input);
        bind_data->function_name = inputs[0].GetValue<string>();
        bind_data->arguments = std::vector<Value>(inputs.begin()+1, inputs.end());
        bind_data->unit = NamedParamOrNull(input, "unit");
        bind_data->queue = NamedParamOrNull(input, "queue");
        bind_data->tid = NamedParamOrNull(input, "tid");
        bind_data->confirm = NamedParamOrNull(input, "confirm");
        bind_data->no_commit_check = NamedParamOrNull(input, "no_commit_check");

        // Transactional units (erpl#259) are validated before any connection is opened,
        // so a wrong call fails fast and without a SAP system. Their result schema is
        // fixed, so a unit call does not connect at bind at all.
        auto unit_options = bind_data->UnitOptions(InExplicitTransaction(context));
        if (unit_options.IsUnit()) {
            bind_data->is_unit = true;
            vector<string> unit_names;
            RfcUnitResultSchema(return_types, unit_names);
            duckdb_compat::AssignBindNames(names, unit_names);
            return std::move(bind_data);
        }

        // Metadata only: the function description (RfcGetFunctionDesc) and a local
        // adaptation of the arguments, so a wrong argument still fails at bind.
        // On a DB-scoped metadata cache hit we skip connecting at bind altogether.
        // On a miss outside BEGIN ... COMMIT we stash the opened connection in a
        // per-ClientContext handoff so Execute reuses it (1 logon even when cold).
        // Inside BEGIN ... COMMIT this is the transaction's SAP session (see sap_luw.hpp).
        auto auth = GetAuthParamsFromContext(context, bind_data->secret_name);
        const bool in_luw = InExplicitTransaction(context);
        const bool cache_enabled = RfcMetadataCache::IsEnabled(context);
        const auto backend = GetResolvedRfcBackend();
        const auto target_key = RfcMetadataCache::BuildTargetKey(auth, backend);
        const auto entry_key = RfcMetadataCache::BuildEntryKey(target_key, bind_data->function_name);

        std::shared_ptr<RfcConnection> bind_connection;
        std::shared_ptr<RfcFunction> function;
        RFC_FUNCTION_DESC_HANDLE cached_desc = nullptr;
        auto metadata_cache = cache_enabled ? RfcMetadataCache::Lookup(context, true) : nullptr;
        if (metadata_cache) {
            cached_desc = metadata_cache->Get(entry_key);
        }

        if (cached_desc != nullptr) {
            function = std::make_shared<RfcFunction>(bind_data->function_name, cached_desc);
        } else {
            bind_connection = ConnectInContext(context, auth);
            function = std::make_shared<RfcFunction>(bind_connection, bind_data->function_name);
            if (metadata_cache) {
                metadata_cache->Put(entry_key, function->GetDescriptionHandle());
            }
        }
        {
            auto args = bind_data->arguments;
            auto invocation = args.empty() ? function->BeginInvocation() : function->BeginInvocation(args);
        }
        auto schema = RfcResultSet::InferResultSchema(*function, bind_data->path);
        duckdb_compat::AssignBindNames(names, schema.first);
        return_types.assign(schema.second.begin(), schema.second.end());

        // DuckDB requires every table function to expose at least one column.
        // RFC modules like RFC_PING have no export/changing/table parameters,
        // so the natural schema is empty. Inject a synthetic BOOLEAN 'ok'
        // column so the call is still usable as `SELECT * FROM sap_rfc_invoke(...)`.
        bind_data->ok_only = return_types.empty();
        if (bind_data->ok_only) {
            names.emplace_back("ok");
            return_types.push_back(LogicalType::BOOLEAN);
        }

        // Release `function` before stashing so the handoff is the sole owner of
        // `bind_connection`. If Execute never runs (EXPLAIN, PREPARE, error,
        // cancel), QueryEnd / TransactionCommit / destructor closes it.
        function.reset();
        if (bind_connection && !in_luw) {
            auto handoff = RfcBindConnectionHandoff::Lookup(context, true);
            handoff->Stash(bind_data.get(), std::move(bind_connection), RfcAuthFingerprint(auth, backend),
                           std::this_thread::get_id(), backend);
        }

        return std::move(bind_data);
    }

    /**
     * @brief (Step 2) Calls the function: once per execution of the statement.
    */
    static unique_ptr<GlobalTableFunctionState> RfcInvokeInitGlobal(ClientContext &context,
                                                                    TableFunctionInitInput &input)
    {
        auto &bind_data = input.bind_data->Cast<RfcInvokeBindData>();
        auto state = make_uniq<RfcInvokeGlobalState>();
        auto args = bind_data.arguments;
        auto auth = GetAuthParamsFromContext(context, bind_data.secret_name);

        if (bind_data.is_unit) {
            auto unit_options = bind_data.UnitOptions(InExplicitTransaction(context));
            auto connection = ConnectInContext(context, auth);
            auto unit = InvokeInUnit(connection, bind_data.function_name, args, unit_options);
            state->single_row = {Value(unit.tid), Value(RfcUnitTypeName(unit.type)),
                                 unit.queue.empty() ? Value(LogicalType::VARCHAR) : Value(unit.queue),
                                 Value(unit.status)};
            return std::move(state);
        }

        // Telemetry: SAP BAPIs are RFC-enabled function modules whose names start
        // with "BAPI_"; classify by that prefix so the dashboard can split BAPI
        // vs plain RFC. The prefix check is a code-controlled classification — the
        // function name itself is NEVER sent. Times only the RFC round-trip and
        // emits feature_used {feature, duration_ms} on success; a failure emits an
        // enumerated $exception instead (feature timer cancelled).
        const char *feat = StringUtil::StartsWith(StringUtil::Upper(bind_data.function_name), "BAPI_")
                               ? erpl_telemetry::feature::kBapiCall
                               : erpl_telemetry::feature::kSapRfc;
        erpl_telemetry::ScopedFeature feat_timer(feat);
        std::shared_ptr<RfcResultSet> result_set;
        try {
            const bool in_luw = InExplicitTransaction(context);
            const auto backend = GetResolvedRfcBackend();
            std::shared_ptr<RfcConnection> connection;
            if (!in_luw) {
                auto existing_luw = RfcLuwState::Lookup(context, false);
                if (existing_luw) {
                    existing_luw->RaisePendingError();
                }
                auto handoff = RfcBindConnectionHandoff::Lookup(context, false);
                if (handoff) {
                    connection = handoff->Take(input.bind_data.get(), RfcAuthFingerprint(auth, backend),
                                               std::this_thread::get_id(), backend);
                }
            }
            if (!connection) {
                connection = ConnectInContext(context, auth);
            }

            const bool cache_enabled = RfcMetadataCache::IsEnabled(context);
            auto metadata_cache = cache_enabled ? RfcMetadataCache::Lookup(context, true) : nullptr;
            std::string entry_key;
            RFC_FUNCTION_DESC_HANDLE cached_desc = nullptr;
            if (metadata_cache) {
                entry_key = RfcMetadataCache::BuildEntryKey(RfcMetadataCache::BuildTargetKey(auth, backend),
                                                            bind_data.function_name);
                cached_desc = metadata_cache->Get(entry_key);
            }

            std::shared_ptr<RfcFunction> func;
            if (cached_desc != nullptr) {
                func = std::make_shared<RfcFunction>(bind_data.function_name, cached_desc, std::move(connection));
            } else {
                func = std::make_shared<RfcFunction>(connection, bind_data.function_name);
                if (metadata_cache) {
                    metadata_cache->Put(entry_key, func->GetDescriptionHandle());
                }
            }
            result_set = RfcResultSet::InvokeFunction(std::move(func), args, bind_data.path);
        } catch (...) {
            feat_timer.Cancel();
            erpl_telemetry::CaptureError(erpl_telemetry::error_class::kRfcError,
                                         feat, erpl_telemetry::phase::kInvoke);
            throw;
        }
        feat_timer.Fire();

        if (bind_data.ok_only) {
            // The invocation itself has succeeded if we reached this line.
            state->single_row = {Value::BOOLEAN(true)};
        } else {
            state->result_set = std::move(result_set);
        }
        return std::move(state);
    }

    /**
     * @brief (Step 3) Returns the next chunk of the execution's result.
    */
    static void RfcInvokeScan(ClientContext &context,
                              TableFunctionInput &data,
                              DataChunk &output)
    {
        auto &state = data.global_state->Cast<RfcInvokeGlobalState>();

        if (!state.single_row.empty()) {
            // Emit once, then signal end-of-stream.
            if (state.single_row_emitted) {
                return;
            }
            state.single_row_emitted = true;
            for (idx_t col = 0; col < state.single_row.size(); col++) {
                output.SetValue(col, 0, state.single_row[col]);
            }
            duckdb_compat::SetChildCardinality(output, 1);
            return;
        }

        auto &result_set = state.result_set;
        if (!result_set || !result_set->HasMoreResults()) {
            return;
        }

        result_set->FetchNextResult(output);
    }

    TableFunction CreateRfcInvokeScanFunction()
    {
        auto fun = TableFunction("sap_rfc_invoke", { LogicalType::VARCHAR }, RfcInvokeScan, RfcInvokeBind,
                                 RfcInvokeInitGlobal);
        fun.projection_pushdown = false;
        duckdb_compat::SetVarArgs(fun, LogicalType::ANY);
        duckdb_compat::AddNamedParameter(fun, "path", LogicalType::VARCHAR);
        duckdb_compat::AddNamedParameter(fun, "secret", LogicalType::VARCHAR);
        // Transactional units (erpl#259), see sap_rfc_unit.hpp.
        duckdb_compat::AddNamedParameter(fun, "unit", LogicalType::VARCHAR);
        duckdb_compat::AddNamedParameter(fun, "queue", LogicalType::VARCHAR);
        duckdb_compat::AddNamedParameter(fun, "tid", LogicalType::VARCHAR);
        duckdb_compat::AddNamedParameter(fun, "confirm", LogicalType::BOOLEAN);
        duckdb_compat::AddNamedParameter(fun, "no_commit_check", LogicalType::BOOLEAN);

        return fun;
    }
} // namespace duckdb
