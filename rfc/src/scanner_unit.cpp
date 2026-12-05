#include "duckdb.hpp"
#include "duckdb/execution/execution_context.hpp"
#include "duckdb_compat.hpp"
#include "sap_connection.hpp"
#include "sap_function.hpp"
#include "sap_luw.hpp"
#include "sap_rfc_unit.hpp"
#include "sap_secret.hpp"
#include "scanner_unit.hpp"
#include "telemetry.hpp"

#include <mutex>

namespace duckdb {

// sap_rfc_unit_confirm((SELECT tid, unit_type [, queue] FROM ...)) — confirms units that
// sap_rfc_invoke(..., unit := ..., confirm := false) submitted, typically after a job has
// persisted their TIDs and resent whatever it was unsure about (erpl#259). A table in, so
// a job confirms everything it sent in one statement: table-function arguments must be
// constants, so a per-TID function could not take them from a table.

namespace {

enum class UnitAction : uint8_t { CONFIRM, STATE };

struct UnitConfirmBindData : public TableFunctionData {
	UnitAction action = UnitAction::CONFIRM;
	RfcAuthParams auth;
	idx_t tid_col = DConstants::INVALID_INDEX;
	idx_t type_col = DConstants::INVALID_INDEX;
	idx_t queue_col = DConstants::INVALID_INDEX;

	// Opened on the first chunk and reused; the session serialises its own round-trips.
	mutable std::mutex lock;
	mutable std::shared_ptr<RfcConnection> connection;

	std::shared_ptr<RfcConnection> Connection() const {
		std::lock_guard<std::mutex> guard(lock);
		if (!connection) {
			auto copy = auth;
			connection = copy.Connect();
		}
		return connection;
	}
};

idx_t FindColumn(const std::vector<std::string> &names, const char *name) {
	for (idx_t i = 0; i < names.size(); i++) {
		if (StringUtil::CIEquals(names[i], name)) {
			return i;
		}
	}
	return DConstants::INVALID_INDEX;
}

unique_ptr<FunctionData> UnitBind(ClientContext &context, TableFunctionBindInput &input,
                                  vector<LogicalType> &return_types, duckdb_compat::BindNames &names,
                                  UnitAction action) {
	const char *fn = action == UnitAction::CONFIRM ? "sap_rfc_unit_confirm" : "sap_rfc_unit_state";
	PostHogTelemetry::Instance().RecordFunctionCall(fn);
	auto bind_data = make_uniq<UnitConfirmBindData>();
	bind_data->action = action;
	auto input_names = duckdb_compat::Strs(input.input_table_names);
	bind_data->tid_col = FindColumn(input_names, "tid");
	bind_data->type_col = FindColumn(input_names, "unit_type");
	bind_data->queue_col = FindColumn(input_names, "queue");
	if (bind_data->tid_col == DConstants::INVALID_INDEX || bind_data->type_col == DConstants::INVALID_INDEX) {
		throw BinderException("%s needs columns tid and unit_type (and queue for a bgRFC unit of type Q), as "
		                      "sap_rfc_invoke(..., unit := ...) returns them",
		                      fn);
	}
	bind_data->auth = GetAuthParamsFromContext(context, input);

	vector<string> result_names;
	RfcUnitResultSchema(return_types, result_names);
	if (action == UnitAction::STATE) {
		result_names.back() = "state";
	}
	duckdb_compat::AssignBindNames(names, result_names);
	return std::move(bind_data);
}

unique_ptr<FunctionData> UnitConfirmBind(ClientContext &context, TableFunctionBindInput &input,
                                         vector<LogicalType> &return_types, duckdb_compat::BindNames &names) {
	return UnitBind(context, input, return_types, names, UnitAction::CONFIRM);
}

unique_ptr<FunctionData> UnitStateBind(ClientContext &context, TableFunctionBindInput &input,
                                       vector<LogicalType> &return_types, duckdb_compat::BindNames &names) {
	return UnitBind(context, input, return_types, names, UnitAction::STATE);
}

OperatorResultType UnitConfirmInOut(ExecutionContext &context, TableFunctionInput &data, DataChunk &input,
                                    DataChunk &output) {
	auto &bind_data = data.bind_data->Cast<UnitConfirmBindData>();
	if (input.size() == 0) {
		return OperatorResultType::NEED_MORE_INPUT;
	}
	auto connection = bind_data.Connection();
	for (idx_t row = 0; row < input.size(); row++) {
		auto tid = input.GetValue(bind_data.tid_col, row);
		auto type = input.GetValue(bind_data.type_col, row);
		if (tid.IsNull() || type.IsNull()) {
			throw InvalidInputException("sap_rfc_unit_confirm: tid and unit_type must not be NULL (row %llu)", row);
		}
		string queue;
		if (bind_data.queue_col != DConstants::INVALID_INDEX) {
			auto q = input.GetValue(bind_data.queue_col, row);
			queue = q.IsNull() ? "" : q.ToString();
		}
		auto unit_type = ParseRfcUnitType(type.ToString());
		string outcome = "confirmed";
		if (bind_data.action == UnitAction::CONFIRM) {
			ConfirmUnit(connection, unit_type, tid.ToString(), queue);
		} else if (unit_type == RfcUnitType::BGRFC) {
			outcome = GetBgRfcUnitState(connection, tid.ToString(), queue);
		} else {
			throw InvalidInputException("sap_rfc_unit_state: SAP keeps a queryable state only for bgRFC units; a "
			                            "'%s' unit has none (row %llu)",
			                            RfcUnitTypeName(unit_type), row);
		}
		output.SetValue(0, row, Value(tid.ToString()));
		output.SetValue(1, row, Value(RfcUnitTypeName(unit_type)));
		output.SetValue(2, row, queue.empty() ? Value(LogicalType::VARCHAR) : Value(queue));
		output.SetValue(3, row, Value(outcome));
	}
	duckdb_compat::SetChildCardinality(output, input.size());
	return OperatorResultType::NEED_MORE_INPUT;
}

// --- sap_rfc_invoke_units --------------------------------------------------------
// One transactional unit per input row. Columns named after the function's parameters
// (case-insensitive) are its arguments; tid and queue columns set the unit per row (a
// resend); every other column passes through ahead of tid, unit_type, queue, status.

struct InvokeUnitsBindData : public TableFunctionData {
	std::string function_name;
	RfcUnitOptions options;
	std::shared_ptr<RfcConnection> connection;
	// input column -> SAP parameter name, for the columns that are arguments
	vector<std::pair<idx_t, std::string>> argument_cols;
	vector<idx_t> passthrough_cols;
	idx_t tid_col = DConstants::INVALID_INDEX;
	idx_t queue_col = DConstants::INVALID_INDEX;
};

unique_ptr<FunctionData> InvokeUnitsBind(ClientContext &context, TableFunctionBindInput &input,
                                         vector<LogicalType> &return_types, duckdb_compat::BindNames &names) {
	PostHogTelemetry::Instance().RecordFunctionCall("sap_rfc_invoke_units");
	auto bind_data = make_uniq<InvokeUnitsBindData>();
	if (!duckdb_compat::FindNamedParameter(input.named_parameters, "unit")) {
		throw BinderException("sap_rfc_invoke_units requires unit := 'trfc' | 'qrfc' | 'bgrfc': it sends one "
		                      "transactional unit per row (use sap_rfc_invoke for a synchronous call)");
	}
	bind_data->options = ParseRfcUnitOptions(input.named_parameters, false, InExplicitTransaction(context));
	bind_data->function_name = input.inputs[1].GetValue<string>();

	auto auth = GetAuthParamsFromContext(context, input);
	bind_data->connection = auth.Connect();
	auto function = std::make_shared<RfcFunction>(bind_data->connection, bind_data->function_name);
	auto parameter_names = function->GetParameterNames();

	vector<string> result_names;
	// strings before DuckDB 2.0, Identifiers in 2.0
	auto input_names = duckdb_compat::Strs(input.input_table_names);
	for (idx_t col = 0; col < input_names.size(); col++) {
		const auto &name = input_names[col];
		if (StringUtil::CIEquals(name, "tid")) {
			bind_data->tid_col = col;
			continue;
		}
		if (StringUtil::CIEquals(name, "queue")) {
			bind_data->queue_col = col;
			continue;
		}
		std::string sap_name;
		for (const auto &param : parameter_names) {
			if (StringUtil::CIEquals(param, name)) {
				sap_name = param;
				break;
			}
		}
		if (!sap_name.empty()) {
			bind_data->argument_cols.emplace_back(col, sap_name);
		} else {
			bind_data->passthrough_cols.push_back(col);
			return_types.push_back(input.input_table_types[col]);
			result_names.push_back(name);
		}
	}
	if (bind_data->argument_cols.empty() && !parameter_names.empty()) {
		throw BinderException("sap_rfc_invoke_units: no input column is named after a parameter of %s",
		                      bind_data->function_name);
	}
	vector<LogicalType> unit_types;
	vector<string> unit_names;
	RfcUnitResultSchema(unit_types, unit_names);
	for (idx_t i = 0; i < unit_types.size(); i++) {
		return_types.push_back(unit_types[i]);
		result_names.push_back(unit_names[i]);
	}
	duckdb_compat::AssignBindNames(names, result_names);
	return std::move(bind_data);
}

OperatorResultType InvokeUnitsInOut(ExecutionContext &context, TableFunctionInput &data, DataChunk &input,
                                    DataChunk &output) {
	auto &bind_data = data.bind_data->Cast<InvokeUnitsBindData>();
	if (input.size() == 0) {
		return OperatorResultType::NEED_MORE_INPUT;
	}
	auto passthrough = bind_data.passthrough_cols.size();
	for (idx_t row = 0; row < input.size(); row++) {
		child_list_t<Value> arguments;
		for (const auto &arg : bind_data.argument_cols) {
			arguments.emplace_back(arg.second, input.GetValue(arg.first, row));
		}
		std::vector<Value> args;
		if (!arguments.empty()) {
			args.push_back(Value::STRUCT(std::move(arguments)));
		}
		auto options = bind_data.options;
		if (bind_data.tid_col != DConstants::INVALID_INDEX) {
			auto tid = input.GetValue(bind_data.tid_col, row);
			options.tid = tid.IsNull() ? "" : tid.ToString();
		}
		if (bind_data.queue_col != DConstants::INVALID_INDEX) {
			auto queue = input.GetValue(bind_data.queue_col, row);
			options.queue = queue.IsNull() ? "" : queue.ToString();
		}
		auto unit = InvokeInUnit(bind_data.connection, bind_data.function_name, args, options);

		for (idx_t i = 0; i < passthrough; i++) {
			output.SetValue(i, row, input.GetValue(bind_data.passthrough_cols[i], row));
		}
		output.SetValue(passthrough + 0, row, Value(unit.tid));
		output.SetValue(passthrough + 1, row, Value(RfcUnitTypeName(unit.type)));
		output.SetValue(passthrough + 2, row, unit.queue.empty() ? Value(LogicalType::VARCHAR) : Value(unit.queue));
		output.SetValue(passthrough + 3, row, Value(unit.status));
	}
	duckdb_compat::SetChildCardinality(output, input.size());
	return OperatorResultType::NEED_MORE_INPUT;
}

} // namespace

TableFunction CreateRfcInvokeUnitsFunction() {
	TableFunction fun("sap_rfc_invoke_units", {LogicalType::TABLE, LogicalType::VARCHAR}, nullptr, InvokeUnitsBind);
	fun.in_out_function = InvokeUnitsInOut;
	duckdb_compat::AddNamedParameter(fun, "secret", LogicalType::VARCHAR);
	duckdb_compat::AddNamedParameter(fun, "unit", LogicalType::VARCHAR);
	duckdb_compat::AddNamedParameter(fun, "queue", LogicalType::VARCHAR);
	duckdb_compat::AddNamedParameter(fun, "confirm", LogicalType::BOOLEAN);
	duckdb_compat::AddNamedParameter(fun, "no_commit_check", LogicalType::BOOLEAN);
	return fun;
}

TableFunction CreateRfcUnitStateFunction() {
	TableFunction fun("sap_rfc_unit_state", {LogicalType::TABLE}, nullptr, UnitStateBind);
	fun.in_out_function = UnitConfirmInOut;
	duckdb_compat::AddNamedParameter(fun, "secret", LogicalType::VARCHAR);
	return fun;
}

TableFunction CreateRfcUnitConfirmFunction() {
	TableFunction fun("sap_rfc_unit_confirm", {LogicalType::TABLE}, nullptr, UnitConfirmBind);
	fun.in_out_function = UnitConfirmInOut;
	duckdb_compat::AddNamedParameter(fun, "secret", LogicalType::VARCHAR);
	return fun;
}

} // namespace duckdb
