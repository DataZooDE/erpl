#include "duckdb.hpp"
#include "duckdb/execution/execution_context.hpp"
#include "duckdb_compat.hpp"
#include "sap_connection.hpp"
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

struct UnitConfirmBindData : public TableFunctionData {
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

idx_t FindColumn(const vector<string> &names, const char *name) {
	for (idx_t i = 0; i < names.size(); i++) {
		if (StringUtil::CIEquals(names[i], name)) {
			return i;
		}
	}
	return DConstants::INVALID_INDEX;
}

unique_ptr<FunctionData> UnitConfirmBind(ClientContext &context, TableFunctionBindInput &input,
                                         vector<LogicalType> &return_types, duckdb_compat::BindNames &names) {
	PostHogTelemetry::Instance().RecordFunctionCall("sap_rfc_unit_confirm");
	auto bind_data = make_uniq<UnitConfirmBindData>();
	bind_data->tid_col = FindColumn(input.input_table_names, "tid");
	bind_data->type_col = FindColumn(input.input_table_names, "unit_type");
	bind_data->queue_col = FindColumn(input.input_table_names, "queue");
	if (bind_data->tid_col == DConstants::INVALID_INDEX || bind_data->type_col == DConstants::INVALID_INDEX) {
		throw BinderException("sap_rfc_unit_confirm needs columns tid and unit_type (and queue for a bgRFC unit of "
		                      "type Q), as sap_rfc_invoke(..., unit := ...) returns them");
	}
	bind_data->auth = GetAuthParamsFromContext(context, input);

	vector<string> result_names;
	RfcUnitResultSchema(return_types, result_names);
	duckdb_compat::AssignBindNames(names, result_names);
	return std::move(bind_data);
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
		ConfirmUnit(connection, unit_type, tid.ToString(), queue);
		output.SetValue(0, row, Value(tid.ToString()));
		output.SetValue(1, row, Value(RfcUnitTypeName(unit_type)));
		output.SetValue(2, row, queue.empty() ? Value(LogicalType::VARCHAR) : Value(queue));
		output.SetValue(3, row, Value("confirmed"));
	}
	duckdb_compat::SetChildCardinality(output, input.size());
	return OperatorResultType::NEED_MORE_INPUT;
}

} // namespace

TableFunction CreateRfcUnitConfirmFunction() {
	TableFunction fun("sap_rfc_unit_confirm", {LogicalType::TABLE}, nullptr, UnitConfirmBind);
	fun.in_out_function = UnitConfirmInOut;
	duckdb_compat::AddNamedParameter(fun, "secret", LogicalType::VARCHAR);
	return fun;
}

} // namespace duckdb
