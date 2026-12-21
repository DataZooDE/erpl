#pragma once

#include "duckdb.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/storage/object_cache.hpp"
#include "sap_connection.hpp"
#include "sap_rfc_api.hpp"

#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>

namespace duckdb {

class FunctionData;

// DB-instance-scoped cache of RFC_FUNCTION_DESC_HANDLEs (issue #276).
//
// Stored inside DatabaseInstance::GetObjectCache() as a non-evictable entry so
// cached handles die cleanly when the database closes (never via a raw
// DatabaseInstance* table). Handles are NEVER passed to RfcDestroyFunctionDesc on
// clear or destruction because they are owned by the SAP NW RFC SDK / erpl-proto
// repository (see ~RfcFunction).
class RfcMetadataCache : public ObjectCacheEntry {
public:
	static constexpr const char *CACHE_KEY = "erpl_rfc_metadata_cache/v1";

	static string ObjectType() {
		return CACHE_KEY;
	}
	string GetObjectType() override {
		return ObjectType();
	}
	// Non-evictable: metadata handles are tiny and must not be evicted by DuckDB's
	// buffer pool LRU pressure. Cleared explicitly via
	// PRAGMA sap_rfc_clear_metadata_cache or when the DatabaseInstance closes.
	optional_idx GetEstimatedCacheMemory() const override {
		return optional_idx();
	}

	static duckdb::shared_ptr<RfcMetadataCache> Lookup(ClientContext &context, bool create);
	static bool IsEnabled(ClientContext &context);

	// Canonical target key built strictly from an allowlist of non-secret
	// connection parameters plus the RFC backend. Passwords, SSO tickets,
	// certificates, keys, and PSE paths are NEVER included.
	static std::string BuildTargetKey(const RfcAuthParams &auth, RfcBackend backend);
	static std::string BuildEntryKey(const std::string &target_key, const std::string &function_name);

	RFC_FUNCTION_DESC_HANDLE Get(const std::string &entry_key) const;
	void Put(const std::string &entry_key, RFC_FUNCTION_DESC_HANDLE handle);
	idx_t Clear();
	idx_t Size() const;

private:
	mutable std::mutex lock;
	std::unordered_map<std::string, RFC_FUNCTION_DESC_HANDLE> entries;
};

// Computes a SHA-256 hex fingerprint over the RFC backend and ALL connection
// parameters (including secrets) so Bind->Execute handoff only reuses a
// connection when the resolved credentials and target match exactly.
std::string RfcAuthFingerprint(const RfcAuthParams &auth, RfcBackend backend);

// Per-ClientContext handoff holding connections opened during RfcInvokeBind on
// a metadata cache miss (outside an explicit BEGIN ... COMMIT LUW), keyed by
// the bind data pointer so multiple sap_rfc_invoke calls in one query never
// collide (issue #276).
//
// Any unconsumed connection is unconditionally closed on QueryEnd,
// TransactionCommit/Rollback (covers C++ ClientContext::Prepare which does not
// invoke QueryEnd), and destruction so EXPLAIN, PREPARE, errors, and
// cancellations leak zero SAP connections.
class RfcBindConnectionHandoff : public ClientContextState {
public:
	static constexpr const char *KEY = "erpl_rfc_bind_handoff/v1";

	~RfcBindConnectionHandoff() override;

	static duckdb::shared_ptr<RfcBindConnectionHandoff> Lookup(ClientContext &context, bool create);

	void Stash(const FunctionData *bind_data, std::shared_ptr<RfcConnection> connection, std::string auth_fingerprint,
	           std::thread::id bind_thread_id, RfcBackend backend);

	std::shared_ptr<RfcConnection> Take(const FunctionData *bind_data, const std::string &auth_fingerprint,
	                                    std::thread::id exec_thread_id, RfcBackend backend);

	void CloseAll();
	idx_t StashedCount() const;

	void QueryEnd(ClientContext &context) override;
	void TransactionCommit(MetaTransaction &transaction, ClientContext &context) override;
	using ClientContextState::TransactionRollback;
	void TransactionRollback(MetaTransaction &transaction, ClientContext &context,
	                         optional_ptr<ErrorData> error) override;

private:
	struct Entry {
		std::shared_ptr<RfcConnection> connection;
		std::string auth_fingerprint;
		std::thread::id bind_thread_id;
		RfcBackend backend;
	};

	mutable std::mutex lock;
	std::unordered_map<const FunctionData *, Entry> stashed;
};

// PRAGMA sap_rfc_clear_metadata_cache
string PragmaClearMetadataCache(ClientContext &context, const FunctionParameters &parameters);
PragmaFunction CreateRfcClearMetadataCachePragma();

} // namespace duckdb
