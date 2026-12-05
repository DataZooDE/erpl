#include "sap_rfc_api.hpp"
#include "sap_rfc_unit.hpp"

#include "duckdb.hpp"
#include "erpl_tracing.hpp"
#include "sap_connection.hpp"
#include "sap_function.hpp"
#include "sap_type_conversion.hpp"

#include <cctype>
#include <cstring>

namespace duckdb {

namespace {

constexpr idx_t QRFC_QUEUE_NAME_MAX = 24; // RFC_QUEUE_NAME_LN in the tRFC/qRFC protocol

const Value *NamedParam(const named_parameter_map_t &params, const char *name) {
	auto it = params.find(name);
	if (it == params.end() || it->second.IsNull()) {
		return nullptr;
	}
	return &it->second;
}

bool IsHex(const std::string &s) {
	for (auto c : s) {
		if (!std::isxdigit(static_cast<unsigned char>(c))) {
			return false;
		}
	}
	return true;
}

[[noreturn]] void ThrowRfc(const char *what, RFC_ERROR_INFO &error_info) {
	throw IOException("%s failed: %s", what, rfcerrorinfo2std(error_info));
}

std::string UcToStd(const SAP_UC *uc) {
	return uc2std(uc);
}

// Owns an RFC_TRANSACTION_HANDLE: destroyed on every path, including a failed submit.
struct TransactionHandle {
	RFC_TRANSACTION_HANDLE handle = nullptr;
	~TransactionHandle() {
		if (handle) {
			RFC_ERROR_INFO error_info;
			if (RfcDestroyTransaction(handle, &error_info) != RFC_OK) {
				ERPL_TRACE_ERROR("RfcUnit", "RfcDestroyTransaction failed: " + rfcerrorinfo2std(error_info));
			}
		}
	}
};

// Owns an RFC_UNIT_HANDLE, likewise.
struct UnitHandle {
	RFC_UNIT_HANDLE handle = nullptr;
	~UnitHandle() {
		if (handle) {
			RFC_ERROR_INFO error_info;
			if (RfcDestroyUnit(handle, &error_info) != RFC_OK) {
				ERPL_TRACE_ERROR("RfcUnit", "RfcDestroyUnit failed: " + rfcerrorinfo2std(error_info));
			}
		}
	}
};

RFC_UNIT_IDENTIFIER MakeUnitIdentifier(const std::string &unit_id, const std::string &queue) {
	RFC_UNIT_IDENTIFIER identifier;
	std::memset(&identifier, 0, sizeof(identifier));
	identifier.unitType = queue.empty() ? cU('T') : cU('Q');
	auto id = unit_id;
	std2uc(id, identifier.unitID, RFC_UNITID_LN + 1);
	return identifier;
}

} // namespace

const char *RfcUnitTypeName(RfcUnitType type) {
	switch (type) {
	case RfcUnitType::TRFC:
		return "trfc";
	case RfcUnitType::QRFC:
		return "qrfc";
	case RfcUnitType::BGRFC:
		return "bgrfc";
	default:
		return "";
	}
}

RfcUnitType ParseRfcUnitType(const std::string &name) {
	auto lower = StringUtil::Lower(StringUtil::Replace(name, " ", ""));
	if (lower == "trfc") {
		return RfcUnitType::TRFC;
	}
	if (lower == "qrfc") {
		return RfcUnitType::QRFC;
	}
	if (lower == "bgrfc") {
		return RfcUnitType::BGRFC;
	}
	throw InvalidInputException("unit must be one of 'trfc', 'qrfc', 'bgrfc', not '%s'", name);
}

RfcUnitOptions ParseRfcUnitOptions(const named_parameter_map_t &params, bool has_path, bool in_explicit_transaction) {
	RfcUnitOptions options;
	auto unit = NamedParam(params, "unit");
	auto queue = NamedParam(params, "queue");
	auto tid = NamedParam(params, "tid");
	auto confirm = NamedParam(params, "confirm");
	auto no_commit_check = NamedParam(params, "no_commit_check");

	if (!unit) {
		if (queue || tid || confirm || no_commit_check) {
			throw InvalidInputException(
			    "tid, queue, confirm and no_commit_check require unit := 'trfc' | 'qrfc' | 'bgrfc'");
		}
		return options;
	}

	options.type = ParseRfcUnitType(unit->GetValue<string>());
	auto type_name = RfcUnitTypeName(options.type);
	options.queue = queue ? queue->GetValue<string>() : "";
	options.tid = tid ? tid->GetValue<string>() : "";
	options.confirm = confirm ? confirm->GetValue<bool>() : true;
	options.no_commit_check = no_commit_check ? no_commit_check->GetValue<bool>() : false;
	if (no_commit_check && options.type != RfcUnitType::BGRFC) {
		throw InvalidInputException("no_commit_check only applies to unit 'bgrfc': it is a bgRFC unit attribute");
	}

	if (options.type == RfcUnitType::TRFC && queue) {
		throw InvalidInputException("queue only applies to unit 'qrfc' or 'bgrfc'; a 'trfc' unit has no queue");
	}
	if (options.type == RfcUnitType::QRFC && options.queue.empty()) {
		throw InvalidInputException("unit 'qrfc' requires queue: qRFC units are serialised in a named inbound queue");
	}
	if (options.type == RfcUnitType::QRFC && options.queue.size() > QRFC_QUEUE_NAME_MAX) {
		throw InvalidInputException("queue name is longer than %llu characters: '%s'", QRFC_QUEUE_NAME_MAX,
		                            options.queue);
	}
	if (!options.tid.empty()) {
		if (options.type == RfcUnitType::BGRFC) {
			if (options.tid.size() != RFC_UNITID_LN || !IsHex(options.tid)) {
				throw InvalidInputException("tid for unit 'bgrfc' must be %d hexadecimal characters (a bgRFC unit "
				                            "id), got '%s'",
				                            RFC_UNITID_LN, options.tid);
			}
		} else if (options.tid.size() != RFC_TID_LN) {
			throw InvalidInputException("tid for unit '%s' must be %d characters (a tRFC transaction id), got '%s'",
			                            type_name, RFC_TID_LN, options.tid);
		}
	}
	if (has_path) {
		throw InvalidInputException("path does not apply to unit calls: a unit returns no exports, only its tid "
		                            "and status");
	}
	if (in_explicit_transaction) {
		throw InvalidInputException(
		    "unit calls cannot run inside BEGIN ... COMMIT: a unit commits on its own (submit, then confirm) "
		    "and would not follow the DuckDB transaction's COMMIT or ROLLBACK");
	}
	return options;
}

RfcUnitResult InvokeInUnit(std::shared_ptr<RfcConnection> connection, const std::string &function_name,
                           std::vector<Value> &arguments, const RfcUnitOptions &options) {
	// Arguments are adapted exactly as for a synchronous call; only the execution differs.
	auto function = std::make_shared<RfcFunction>(connection, function_name);
	auto invocation = arguments.empty() ? function->BeginInvocation() : function->BeginInvocation(arguments);
	auto function_handle = invocation->GetFunctionHandle();

	RfcUnitResult result;
	result.type = options.type;
	result.queue = options.queue;
	RFC_ERROR_INFO error_info;

	// One guard for the whole lifecycle: a shared session must not interleave another
	// round-trip between submit and confirm.
	auto guard = connection->CallGuard();
	auto check = [&](RFC_RC rc, const char *what) {
		guard.Note(rc);
		if (rc != RFC_OK) {
			ThrowRfc(what, error_info);
		}
	};

	if (options.type == RfcUnitType::BGRFC) {
		RFC_UNITID unit_id;
		std::memset(unit_id, 0, sizeof(unit_id));
		if (options.tid.empty()) {
			check(RfcGetUnitID(guard.Handle(), unit_id, &error_info), "RfcGetUnitID");
		} else {
			auto tid = StringUtil::Upper(options.tid);
			std2uc(tid, unit_id, RFC_UNITID_LN + 1);
		}
		result.tid = UcToStd(unit_id);

		auto queue_uc = std2uc(options.queue);
		const SAP_UC *queue_names[1] = {queue_uc.get()};
		RFC_UNIT_ATTRIBUTES attributes;
		std::memset(&attributes, 0, sizeof(attributes));
		attributes.noCommitCheck = options.no_commit_check ? 1 : 0;
		RFC_UNIT_IDENTIFIER identifier;
		std::memset(&identifier, 0, sizeof(identifier));

		UnitHandle unit;
		unit.handle = RfcCreateUnit(guard.Handle(), unit_id, options.queue.empty() ? nullptr : queue_names,
		                            options.queue.empty() ? 0 : 1, &attributes, &identifier, &error_info);
		if (!unit.handle) {
			ThrowRfc("RfcCreateUnit", error_info);
		}
		check(RfcInvokeInUnit(unit.handle, function_handle, &error_info), "RfcInvokeInUnit");
		check(RfcSubmitUnit(unit.handle, &error_info), "RfcSubmitUnit");
		result.status = "submitted";
		if (options.confirm) {
			check(RfcConfirmUnit(guard.Handle(), &identifier, &error_info), "RfcConfirmUnit");
			result.status = "confirmed";
		}
		return result;
	}

	// tRFC / qRFC
	RFC_TID tid;
	std::memset(tid, 0, sizeof(tid));
	if (options.tid.empty()) {
		check(RfcGetTransactionID(guard.Handle(), tid, &error_info), "RfcGetTransactionID");
	} else {
		auto copy = options.tid;
		std2uc(copy, tid, RFC_TID_LN + 1);
	}
	result.tid = UcToStd(tid);

	auto queue_uc = std2uc(options.queue);
	TransactionHandle transaction;
	transaction.handle = RfcCreateTransaction(guard.Handle(), tid,
	                                          options.type == RfcUnitType::QRFC ? queue_uc.get() : nullptr,
	                                          &error_info);
	if (!transaction.handle) {
		ThrowRfc("RfcCreateTransaction", error_info);
	}
	check(RfcInvokeInTransaction(transaction.handle, function_handle, &error_info), "RfcInvokeInTransaction");
	check(RfcSubmitTransaction(transaction.handle, &error_info), "RfcSubmitTransaction");
	result.status = "submitted";
	if (options.confirm) {
		check(RfcConfirmTransaction(transaction.handle, &error_info), "RfcConfirmTransaction");
		result.status = "confirmed";
	}
	return result;
}

void ConfirmUnit(std::shared_ptr<RfcConnection> connection, RfcUnitType type, const std::string &tid,
                 const std::string &queue) {
	RFC_ERROR_INFO error_info;
	auto guard = connection->CallGuard();
	RFC_RC rc;
	if (type == RfcUnitType::BGRFC) {
		auto identifier = MakeUnitIdentifier(StringUtil::Upper(tid), queue);
		rc = RfcConfirmUnit(guard.Handle(), &identifier, &error_info);
	} else {
		RFC_TID uc_tid;
		std::memset(uc_tid, 0, sizeof(uc_tid));
		auto copy = tid;
		std2uc(copy, uc_tid, RFC_TID_LN + 1);
		rc = RfcConfirmTransactionID(guard.Handle(), uc_tid, &error_info);
	}
	guard.Note(rc);
	if (rc != RFC_OK) {
		ThrowRfc(type == RfcUnitType::BGRFC ? "RfcConfirmUnit" : "RfcConfirmTransactionID", error_info);
	}
}

std::string GetBgRfcUnitState(std::shared_ptr<RfcConnection> connection, const std::string &unit_id,
                              const std::string &queue) {
	RFC_ERROR_INFO error_info;
	auto identifier = MakeUnitIdentifier(StringUtil::Upper(unit_id), queue);
	RFC_UNIT_STATE state;
	auto guard = connection->CallGuard();
	auto rc = RfcGetUnitState(guard.Handle(), &identifier, &state, &error_info);
	guard.Note(rc);
	if (rc != RFC_OK) {
		ThrowRfc("RfcGetUnitState", error_info);
	}
	switch (state) {
	case RFC_UNIT_NOT_FOUND:
		return "not_found";
	case RFC_UNIT_IN_PROCESS:
		return "in_process";
	case RFC_UNIT_COMMITTED:
		return "committed";
	case RFC_UNIT_ROLLED_BACK:
		return "rolled_back";
	case RFC_UNIT_CONFIRMED:
		return "confirmed";
	default:
		return "unknown";
	}
}

void RfcUnitResultSchema(vector<LogicalType> &types, vector<string> &names) {
	names = {"tid", "unit_type", "queue", "status"};
	types = {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR};
}

} // namespace duckdb
