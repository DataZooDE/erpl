#pragma once

// Transactional units for sap_rfc_invoke (erpl#259): tRFC, qRFC and bgRFC.
//
// A unit call executes a function module exactly once on the SAP side, identified by a
// transaction ID (tRFC/qRFC TID, 24 characters) or a bgRFC unit ID (32 hex characters).
// The client keeps that ID; SAP remembers it until the unit is *confirmed*. Until then a
// second submission with the same ID is recognised as a duplicate and not executed again,
// which is what makes a resend after a timeout or crash safe:
//
//   submit (confirm := false) -> persist the TID -> ... crash ... -> resend with the TID
//   -> confirm (sap_rfc_unit_confirm).
//
// After a confirm SAP forgets the ID, so a resend after confirming executes again. A unit
// call returns no exports, only the unit's identity and state.

#include "duckdb.hpp"
#include "duckdb/function/table_function.hpp"
#include "sap_rfc_api.hpp"

#include "duckdb_compat.hpp"

#include <memory>
#include <string>
#include <vector>

namespace duckdb {

// A struct (sap_connection.hpp): MSVC mangles class and struct differently, so a
// forward declaration with the other key leaves the definitions unresolved at link time.
struct RfcConnection;

enum class RfcUnitType : uint8_t { NONE, TRFC, QRFC, BGRFC };

const char *RfcUnitTypeName(RfcUnitType type);
RfcUnitType ParseRfcUnitType(const std::string &name);

struct RfcUnitOptions {
	RfcUnitType type = RfcUnitType::NONE;
	// qRFC queue, or the bgRFC queue that makes a unit type Q. Empty: tRFC / bgRFC type T.
	std::string queue;
	// Caller-supplied TID / unit id for a resend. Empty: a new one is drawn from SAP.
	std::string tid;
	bool confirm = true;
	// bgRFC only: lets the unit's function module run COMMIT WORK itself (the unit
	// attribute noCommitCheck), as IDOC_INBOUND_ASYNCHRONOUS does.
	bool no_commit_check = false;

	bool IsUnit() const {
		return type != RfcUnitType::NONE;
	}
};

// Reads and validates unit/queue/tid/confirm from sap_rfc_invoke's named parameters.
// Everything is checked here, before a connection is opened, so a wrong call fails fast
// and offline. `has_path` and `in_explicit_transaction` feed the checks that depend on
// the rest of the call.
struct RfcUnitOptionValues {
	const Value *unit = nullptr;
	const Value *queue = nullptr;
	const Value *tid = nullptr;
	const Value *confirm = nullptr;
	const Value *no_commit_check = nullptr;
};
RfcUnitOptions ParseRfcUnitOptionValues(const RfcUnitOptionValues &values, bool has_path,
                                        bool in_explicit_transaction);

// The named-parameter map is keyed by string before DuckDB 2.0 and by Identifier in 2.0;
// FindNamedParameter reads either. A NULL value counts as not given.
template <class MAP>
RfcUnitOptions ParseRfcUnitOptions(const MAP &params, bool has_path, bool in_explicit_transaction) {
	auto find = [&](const char *name) -> const Value * {
		auto value = duckdb_compat::FindNamedParameter(params, name);
		return value && !value->IsNull() ? value : nullptr;
	};
	RfcUnitOptionValues values;
	values.unit = find("unit");
	values.queue = find("queue");
	values.tid = find("tid");
	values.confirm = find("confirm");
	values.no_commit_check = find("no_commit_check");
	return ParseRfcUnitOptionValues(values, has_path, in_explicit_transaction);
}

struct RfcUnitResult {
	std::string tid;
	RfcUnitType type = RfcUnitType::NONE;
	std::string queue;
	// 'submitted' (SAP holds the unit and recognises the TID) or 'confirmed'.
	std::string status;
};

// Executes `function_name` with `arguments` (adapted exactly as for a synchronous call) as
// one unit on `connection`.
RfcUnitResult InvokeInUnit(std::shared_ptr<RfcConnection> connection, const std::string &function_name,
                           std::vector<Value> &arguments, const RfcUnitOptions &options);

// Confirms a unit submitted earlier (possibly by another process): SAP then forgets the ID.
// For bgRFC, `queue` non-empty means the unit was type Q.
void ConfirmUnit(std::shared_ptr<RfcConnection> connection, RfcUnitType type, const std::string &tid,
                 const std::string &queue);

// The bgRFC unit state SAP reports for a unit id ('not_found', 'in_process', 'committed',
// 'rolled_back', 'confirmed'). bgRFC only: classic tRFC has no state query.
std::string GetBgRfcUnitState(std::shared_ptr<RfcConnection> connection, const std::string &unit_id,
                              const std::string &queue);

// The unit-call result schema of sap_rfc_invoke: tid, unit_type, queue, status.
void RfcUnitResultSchema(vector<LogicalType> &types, vector<string> &names);

} // namespace duckdb
