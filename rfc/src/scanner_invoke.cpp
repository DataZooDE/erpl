#include "duckdb.hpp"
#include "sap_luw.hpp"
#include "sap_rfc_unit.hpp"
#include "scanner_invoke.hpp"
#include "sap_secret.hpp"
#include "telemetry.hpp"
#include "erpl_telemetry.hpp"
#include "duckdb_compat.hpp"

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

    /**
     * @brief (Step 1) Binds the input arguments to the function.
    */
    static unique_ptr<FunctionData> RfcInvokeBind(ClientContext &context,
                                                  TableFunctionBindInput &input,
                                                  vector<LogicalType> &return_types,
                                                  duckdb_compat::BindNames &names)
    {
        PostHogTelemetry::Instance().RecordFunctionCall("sap_rfc_invoke");

        auto &inputs = input.inputs;
        auto path = GetPathNamedParam(input);

        // Transactional units (erpl#259) are validated before any connection is opened,
        // so a wrong call fails fast and without a SAP system.
        auto unit_options = ParseRfcUnitOptions(input.named_parameters, !path.empty(),
                                                InExplicitTransaction(context));

        // Connect to the SAP system
        // Inside BEGIN ... COMMIT this is the transaction's SAP session (see sap_luw.hpp).
        // Unit calls never get here inside a transaction (refused above).
        auto connection = ConnectInContext(context, input);

        // Create the function
        auto func_name = inputs[0].GetValue<string>();
        auto func_args = std::vector<Value>(inputs.begin()+1, inputs.end());

        if (unit_options.IsUnit()) {
            auto unit = InvokeInUnit(connection, func_name, func_args, unit_options);
            vector<string> unit_names;
            RfcUnitResultSchema(return_types, unit_names);
            duckdb_compat::AssignBindNames(names, unit_names);
            auto bind_data = make_uniq<RfcFunctionBindData>();
            bind_data->unit_row = {Value(unit.tid), Value(RfcUnitTypeName(unit.type)),
                                   unit.queue.empty() ? Value(LogicalType::VARCHAR) : Value(unit.queue),
                                   Value(unit.status)};
            return std::move(bind_data);
        }

        // Telemetry: SAP BAPIs are RFC-enabled function modules whose names start
        // with "BAPI_"; classify by that prefix so the dashboard can split BAPI
        // vs plain RFC. The prefix check is a code-controlled classification — the
        // function name itself is NEVER sent. Times only the RFC round-trip and
        // emits feature_used {feature, duration_ms} on success; a failure emits an
        // enumerated $exception instead (feature timer cancelled).
        const char *feat = StringUtil::StartsWith(StringUtil::Upper(func_name), "BAPI_")
                               ? erpl_telemetry::feature::kBapiCall
                               : erpl_telemetry::feature::kSapRfc;
        erpl_telemetry::ScopedFeature feat_timer(feat);
        std::shared_ptr<RfcResultSet> result_set;
        try {
            result_set = RfcResultSet::InvokeFunction(connection, func_name, func_args, path);
        } catch (...) {
            feat_timer.Cancel();
            erpl_telemetry::CaptureError(erpl_telemetry::error_class::kRfcError,
                                         feat, erpl_telemetry::phase::kInvoke);
            throw;
        }
        feat_timer.Fire();
        duckdb_compat::AssignBindNames(names, result_set->GetResultNames());
        return_types = result_set->GetResultTypes();

        // DuckDB requires every table function to expose at least one column.
        // RFC modules like RFC_PING have no export/changing/table parameters,
        // so the natural schema is empty. Inject a synthetic BOOLEAN 'ok'
        // column so the call is still usable as `SELECT * FROM sap_rfc_invoke(...)`.
        // The invocation itself has already succeeded if we reached this line.
        auto bind_data = make_uniq<RfcFunctionBindData>();
        bind_data->result_set = result_set;
        bind_data->ok_only = return_types.empty();
        if (bind_data->ok_only) {
            names.emplace_back("ok");
            return_types.push_back(LogicalType::BOOLEAN);
        }

        return std::move(bind_data);
    }

    /**
     * @brief (Step 2) Scans the function and returns the next chunk of data.
    */
    static void RfcInvokeScan(ClientContext &context,
                              TableFunctionInput &data,
                              DataChunk &output)
    {
	    auto &bind_data = data.bind_data->CastNoConst<RfcFunctionBindData>();
        auto result_set = bind_data.result_set;

        if (!bind_data.unit_row.empty()) {
            if (bind_data.unit_row_emitted) {
                return;
            }
            bind_data.unit_row_emitted = true;
            for (idx_t col = 0; col < bind_data.unit_row.size(); col++) {
                output.SetValue(col, 0, bind_data.unit_row[col]);
            }
            duckdb_compat::SetChildCardinality(output, 1);
            return;
        }

        if (bind_data.ok_only) {
            // Synthetic single-row 'ok=true' for functions with no real
            // result params. Emit once, then signal end-of-stream.
            if (bind_data.ok_only_emitted) {
                return;
            }
            bind_data.ok_only_emitted = true;
            duckdb_compat::SetChildCardinality(output, 1);
            output.SetValue(0, 0, Value::BOOLEAN(true));
            return;
        }

        if (! result_set->HasMoreResults()) {
            return;
        }

        result_set->FetchNextResult(output);
    }

    TableFunction CreateRfcInvokeScanFunction()
    {
        auto fun = TableFunction("sap_rfc_invoke", { LogicalType::VARCHAR }, RfcInvokeScan, RfcInvokeBind);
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
