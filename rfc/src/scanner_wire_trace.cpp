#include "scanner_wire_trace.hpp"

#include "duckdb_compat.hpp"
#include "sap_rfc_api.hpp"
#include "yyjson.hpp"

#include <cstdint>
#include <cstdlib>
#include <memory>
#include <string>
#include <vector>

using namespace duckdb_yyjson; // NOLINT

namespace duckdb {

namespace {

struct WireTapFrameRow {
	uint64_t seq = 0;
	uint64_t timestamp_ms = 0;
	uint64_t elapsed_us = 0;
	std::string direction;
	std::string layer;
	std::string function_name;
	uint64_t raw_bytes = 0;
	uint64_t wire_bytes = 0;
	bool compressed = false;
	double compression_ratio = 1.0;
	std::string fields_json;
	std::string hex_preview;
};

struct WireTraceGlobalState : public GlobalTableFunctionState {
	std::vector<WireTapFrameRow> rows;
	idx_t offset = 0;
	idx_t MaxThreads() const override { return 1; }
};

struct StatusGlobalState : public GlobalTableFunctionState {
	bool emitted = false;
	idx_t MaxThreads() const override { return 1; }
};

std::string ReadJsonString(yyjson_val *obj, const char *key) {
	yyjson_val *v = yyjson_obj_get(obj, key);
	if (!v || !yyjson_is_str(v)) {
		return "";
	}
	return std::string(yyjson_get_str(v), yyjson_get_len(v));
}

uint64_t ReadJsonUint(yyjson_val *obj, const char *key) {
	yyjson_val *v = yyjson_obj_get(obj, key);
	if (!v || !yyjson_is_num(v)) {
		return 0;
	}
	return yyjson_get_uint(v);
}

std::string PragmaWireCapture(ClientContext &, const FunctionParameters &parameters) {
	const auto &tap = GetRfcWireTapApi();
	if (!tap.supported()) {
		throw InvalidInputException(
		    "sap_rfc_wire_capture requires the erpl-proto backend with wire-tap support (active backend: '%s').",
		    RfcBackendName(GetResolvedRfcBackend()));
	}
	const bool enabled = BooleanValue::Get(parameters.values[0]);
	unsigned int max_frames = 0;
	if (parameters.values.size() >= 2 && !parameters.values[1].IsNull()) {
		const auto v = parameters.values[1].GetValue<int64_t>();
		if (v < 0 || v > 2048) {
			throw InvalidInputException("sap_rfc_wire_capture max_frames must be between 0 and 2048.");
		}
		max_frames = static_cast<unsigned int>(v);
	}
	tap.set(enabled ? 1 : 0, max_frames);
	return StringUtil::Format("SELECT %s AS enabled, 'Wire capture %s' AS status", enabled ? "true" : "false",
	                          enabled ? "enabled" : "disabled");
}

std::string PragmaWireCaptureClear(ClientContext &, const FunctionParameters &) {
	const auto &tap = GetRfcWireTapApi();
	if (tap.supported()) {
		tap.clear();
	}
	return "SELECT true AS cleared";
}

unique_ptr<FunctionData> StatusBind(ClientContext &, TableFunctionBindInput &, vector<LogicalType> &return_types,
                                    duckdb_compat::BindNames &names) {
	duckdb_compat::AssignBindNames(names, {"supported", "enabled", "buffered_frames", "capacity", "backend"});
	return_types = {LogicalType::BOOLEAN, LogicalType::BOOLEAN, LogicalType::UBIGINT, LogicalType::UBIGINT,
	                LogicalType::VARCHAR};
	return make_uniq<TableFunctionData>();
}

unique_ptr<GlobalTableFunctionState> StatusInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<StatusGlobalState>();
}

void StatusScan(ClientContext &, TableFunctionInput &data, DataChunk &output) {
	auto &state = data.global_state->Cast<StatusGlobalState>();
	if (state.emitted) {
		output.SetCardinality(0);
		return;
	}
	state.emitted = true;
	const auto &tap = GetRfcWireTapApi();
	bool supported = tap.supported();
	bool enabled = false;
	unsigned int count = 0;
	unsigned int capacity = 0;
	if (supported) {
		enabled = tap.status(&count, &capacity) != 0;
	}
	output.SetValue(0, 0, Value::BOOLEAN(supported));
	output.SetValue(1, 0, Value::BOOLEAN(enabled));
	output.SetValue(2, 0, Value::UBIGINT(count));
	output.SetValue(3, 0, Value::UBIGINT(capacity));
	output.SetValue(4, 0, Value(RfcBackendName(GetResolvedRfcBackend())));
	output.SetCardinality(1);
}

unique_ptr<FunctionData> TraceBind(ClientContext &, TableFunctionBindInput &, vector<LogicalType> &return_types,
                                   duckdb_compat::BindNames &names) {
	duckdb_compat::AssignBindNames(
	    names, {"seq", "timestamp_ms", "elapsed_us", "direction", "layer", "function_name", "raw_bytes", "wire_bytes",
	            "compressed", "compression_ratio", "fields_json", "hex_preview"});
	return_types = {LogicalType::UBIGINT, LogicalType::UBIGINT, LogicalType::UBIGINT, LogicalType::VARCHAR,
	                LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::UBIGINT, LogicalType::UBIGINT,
	                LogicalType::BOOLEAN, LogicalType::DOUBLE,  LogicalType::VARCHAR, LogicalType::VARCHAR};
	return make_uniq<TableFunctionData>();
}

unique_ptr<GlobalTableFunctionState> TraceInit(ClientContext &, TableFunctionInitInput &) {
	auto state = make_uniq<WireTraceGlobalState>();
	const auto &tap = GetRfcWireTapApi();
	if (!tap.supported()) {
		return std::move(state);
	}
	char *raw = tap.snapshot_json();
	if (!raw) {
		return std::move(state);
	}
	std::string json(raw);
	tap.free_string(raw);

	yyjson_doc *doc = yyjson_read(json.data(), json.size(), 0);
	if (!doc) {
		return std::move(state);
	}
	yyjson_val *root = yyjson_doc_get_root(doc);
	if (root && yyjson_is_arr(root)) {
		size_t idx = 0, max = 0;
		yyjson_val *item = nullptr;
		yyjson_arr_foreach(root, idx, max, item) {
			if (!yyjson_is_obj(item)) {
				continue;
			}
			WireTapFrameRow row;
			row.seq = ReadJsonUint(item, "seq");
			row.timestamp_ms = ReadJsonUint(item, "timestamp_ms");
			row.elapsed_us = ReadJsonUint(item, "elapsed_us");
			row.direction = ReadJsonString(item, "direction");
			row.layer = ReadJsonString(item, "layer");
			row.function_name = ReadJsonString(item, "function_name");
			row.raw_bytes = ReadJsonUint(item, "raw_bytes");
			row.wire_bytes = ReadJsonUint(item, "wire_bytes");
			yyjson_val *comp = yyjson_obj_get(item, "compressed");
			row.compressed = comp && yyjson_is_bool(comp) && yyjson_get_bool(comp);
			yyjson_val *ratio = yyjson_obj_get(item, "compression_ratio");
			row.compression_ratio = (ratio && yyjson_is_num(ratio)) ? yyjson_get_num(ratio) : 1.0;
			yyjson_val *fields = yyjson_obj_get(item, "fields");
			if (fields) {
				size_t flen = 0;
				char *fjson = yyjson_val_write(fields, 0, &flen);
				if (fjson) {
					row.fields_json.assign(fjson, flen);
					free(fjson);
				}
			} else {
				row.fields_json = "[]";
			}
			row.hex_preview = ReadJsonString(item, "hex_preview");
			state->rows.push_back(std::move(row));
		}
	}
	yyjson_doc_free(doc);
	return std::move(state);
}

void TraceScan(ClientContext &, TableFunctionInput &data, DataChunk &output) {
	auto &state = data.global_state->Cast<WireTraceGlobalState>();
	idx_t count = 0;
	while (state.offset < state.rows.size() && count < STANDARD_VECTOR_SIZE) {
		const auto &r = state.rows[state.offset++];
		output.SetValue(0, count, Value::UBIGINT(r.seq));
		output.SetValue(1, count, Value::UBIGINT(r.timestamp_ms));
		output.SetValue(2, count, Value::UBIGINT(r.elapsed_us));
		output.SetValue(3, count, Value(r.direction));
		output.SetValue(4, count, Value(r.layer));
		output.SetValue(5, count, Value(r.function_name));
		output.SetValue(6, count, Value::UBIGINT(r.raw_bytes));
		output.SetValue(7, count, Value::UBIGINT(r.wire_bytes));
		output.SetValue(8, count, Value::BOOLEAN(r.compressed));
		output.SetValue(9, count, Value::DOUBLE(r.compression_ratio));
		output.SetValue(10, count, Value(r.fields_json));
		output.SetValue(11, count, Value(r.hex_preview));
		count++;
	}
	output.SetCardinality(count);
}

} // namespace

PragmaFunction CreateRfcWireCapturePragma() {
	return PragmaFunction::PragmaCall("sap_rfc_wire_capture", PragmaWireCapture, {LogicalType::BOOLEAN});
}

PragmaFunction CreateRfcWireCaptureClearPragma() {
	return PragmaFunction::PragmaCall("sap_rfc_wire_capture_clear", PragmaWireCaptureClear, {});
}

TableFunction CreateRfcWireCaptureStatusFunction() {
	return TableFunction("sap_rfc_wire_capture_status", {}, StatusScan, StatusBind, StatusInit);
}

TableFunction CreateRfcWireTraceFunction() {
	return TableFunction("sap_rfc_wire_trace", {}, TraceScan, TraceBind, TraceInit);
}

} // namespace duckdb
