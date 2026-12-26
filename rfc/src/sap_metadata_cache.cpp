#include "sap_metadata_cache.hpp"

#include "duckdb/main/client_context.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/parser/parsed_data/create_pragma_function_info.hpp"
#include "sap_text.hpp"

#include <openssl/evp.h>

#include <cstdio>
#include <stdexcept>

namespace duckdb {

namespace {

std::string NormalizeLower(std::string value) {
	erpl_text::Trim(value);
	return StringUtil::Lower(value);
}

std::string NormalizeUpper(std::string value) {
	erpl_text::Trim(value);
	return StringUtil::Upper(value);
}

std::string NormalizeTrim(std::string value) {
	erpl_text::Trim(value);
	return value;
}

void AppendField(std::string &out, const char *name, const std::string &value) {
	if (value.empty()) {
		return;
	}
	out += name;
	out += '\x1f';
	out += value;
	out += '\x1e';
}

std::string Sha256Hex(const std::string &input) {
	unsigned char digest[EVP_MAX_MD_SIZE];
	unsigned int digest_len = 0;
	if (EVP_Digest(input.data(), input.size(), digest, &digest_len, EVP_sha256(), nullptr) != 1) {
		throw std::runtime_error("EVP_Digest(SHA-256) failed while computing RFC auth fingerprint");
	}
	static const char kHex[] = "0123456789abcdef";
	std::string hex;
	hex.reserve(static_cast<size_t>(digest_len) * 2);
	for (unsigned int i = 0; i < digest_len; i++) {
		hex.push_back(kHex[(digest[i] >> 4) & 0x0F]);
		hex.push_back(kHex[digest[i] & 0x0F]);
	}
	return hex;
}

} // namespace

// --- RfcMetadataCache ------------------------------------------------------

duckdb::shared_ptr<RfcMetadataCache> RfcMetadataCache::Lookup(ClientContext &context, bool create) {
	auto &object_cache = ObjectCache::GetObjectCache(context);
	if (!create) {
		return object_cache.Get<RfcMetadataCache>(CACHE_KEY);
	}
	return object_cache.GetOrCreate<RfcMetadataCache>(CACHE_KEY);
}

bool RfcMetadataCache::IsEnabled(ClientContext &context) {
	Value value;
	if (context.TryGetCurrentSetting("erpl_rfc_cache_metadata", value) && !value.IsNull()) {
		return value.GetValue<bool>();
	}
	return true;
}

std::string RfcMetadataCache::BuildTargetKey(const RfcAuthParams &auth, RfcBackend backend) {
	// Strict allowlist of non-secret target/logon identity parameters.
	// Never include passwd, mysapsso2, x509cert, ws_client_cert, ws_client_key,
	// or tls_client_pse.
	std::string key;
	AppendField(key, "backend", RfcBackendName(backend));
	AppendField(key, "ashost", NormalizeLower(auth.ashost));
	AppendField(key, "sysnr", NormalizeTrim(auth.sysnr));
	AppendField(key, "mshost", NormalizeLower(auth.mshost));
	AppendField(key, "msserv", NormalizeTrim(auth.msserv));
	AppendField(key, "sysid", NormalizeUpper(auth.sysid));
	AppendField(key, "group", NormalizeTrim(auth.group));
	AppendField(key, "saprouter", NormalizeTrim(auth.saprouter));
	AppendField(key, "client", NormalizeTrim(auth.client));
	AppendField(key, "user", NormalizeUpper(auth.user));
	AppendField(key, "lang", NormalizeUpper(auth.lang));
	AppendField(key, "wshost", NormalizeLower(auth.wshost));
	AppendField(key, "wsport", NormalizeTrim(auth.wsport));
	AppendField(key, "use_tls", NormalizeTrim(auth.use_tls));
	AppendField(key, "tls_trust_all", NormalizeTrim(auth.tls_trust_all));
	AppendField(key, "alias_user", NormalizeUpper(auth.alias_user));
	AppendField(key, "dest", NormalizeTrim(auth.dest));
	AppendField(key, "gwhost", NormalizeLower(auth.gwhost));
	AppendField(key, "gwserv", NormalizeTrim(auth.gwserv));
	AppendField(key, "codepage", NormalizeTrim(auth.codepage));
	AppendField(key, "snc_mode", NormalizeTrim(auth.snc_mode));
	AppendField(key, "snc_sso", NormalizeTrim(auth.snc_sso));
	AppendField(key, "snc_qop", NormalizeTrim(auth.snc_qop));
	AppendField(key, "snc_myname", NormalizeTrim(auth.snc_myname));
	AppendField(key, "snc_partnername", NormalizeTrim(auth.snc_partnername));
	AppendField(key, "erpl_mshost_override", NormalizeLower(auth.erpl_mshost_override));
	return key;
}

std::string RfcMetadataCache::BuildEntryKey(const std::string &target_key, const std::string &function_name) {
	return target_key + '\x1d' + NormalizeUpper(function_name);
}

RFC_FUNCTION_DESC_HANDLE RfcMetadataCache::Get(const std::string &entry_key) const {
	std::lock_guard<std::mutex> guard(lock);
	auto it = entries.find(entry_key);
	return it == entries.end() ? nullptr : it->second;
}

void RfcMetadataCache::Put(const std::string &entry_key, RFC_FUNCTION_DESC_HANDLE handle) {
	if (handle == nullptr) {
		return;
	}
	std::lock_guard<std::mutex> guard(lock);
	entries[entry_key] = handle;
}

idx_t RfcMetadataCache::Clear() {
	// Never call RfcDestroyFunctionDesc: handles are owned by the NW RFC SDK /
	// erpl-proto repository.
	std::lock_guard<std::mutex> guard(lock);
	const auto count = static_cast<idx_t>(entries.size());
	entries.clear();
	return count;
}

idx_t RfcMetadataCache::Size() const {
	std::lock_guard<std::mutex> guard(lock);
	return static_cast<idx_t>(entries.size());
}

// --- RfcAuthFingerprint ----------------------------------------------------

std::string RfcAuthFingerprint(const RfcAuthParams &auth, RfcBackend backend) {
	std::string serialized;
	AppendField(serialized, "backend", RfcBackendName(backend));
	for (const auto &param : auth.BuildConnectionParams()) {
		serialized += param.first;
		serialized += '\x1f';
		serialized += param.second;
		serialized += '\x1e';
	}
	return Sha256Hex(serialized);
}

// --- RfcBindConnectionHandoff ----------------------------------------------

RfcBindConnectionHandoff::~RfcBindConnectionHandoff() {
	try {
		CloseAll();
	} catch (...) {
		// A destructor must never throw.
	}
}

duckdb::shared_ptr<RfcBindConnectionHandoff> RfcBindConnectionHandoff::Lookup(ClientContext &context, bool create) {
	if (!create) {
		return context.registered_state->Get<RfcBindConnectionHandoff>(KEY);
	}
	return context.registered_state->GetOrCreate<RfcBindConnectionHandoff>(KEY);
}

void RfcBindConnectionHandoff::Stash(const FunctionData *bind_data, std::shared_ptr<RfcConnection> connection,
                                     std::string auth_fingerprint, std::thread::id bind_thread_id,
                                     RfcBackend backend) {
	if (!bind_data || !connection) {
		return;
	}
	std::shared_ptr<RfcConnection> displaced;
	{
		std::lock_guard<std::mutex> guard(lock);
		auto it = stashed.find(bind_data);
		if (it != stashed.end()) {
			displaced = std::move(it->second.connection);
			it->second = Entry {std::move(connection), std::move(auth_fingerprint), bind_thread_id, backend};
		} else {
			stashed.emplace(bind_data,
			                Entry {std::move(connection), std::move(auth_fingerprint), bind_thread_id, backend});
		}
	}
	// Dropping `displaced` outside the lock closes it immediately if unshared.
	displaced.reset();
}

std::shared_ptr<RfcConnection> RfcBindConnectionHandoff::Take(const FunctionData *bind_data,
                                                              const std::string &auth_fingerprint,
                                                              std::thread::id exec_thread_id, RfcBackend backend) {
	Entry entry;
	{
		std::lock_guard<std::mutex> guard(lock);
		auto it = stashed.find(bind_data);
		if (it == stashed.end()) {
			return nullptr;
		}
		entry = std::move(it->second);
		stashed.erase(it);
	}

	const bool auth_matches = (entry.auth_fingerprint == auth_fingerprint);
	const bool backend_matches = (entry.backend == backend);
	// NW RFC connections can have thread affinity; erpl-proto's Registry is
	// mutex-protected and non-thread-affine.
	const bool thread_ok = (entry.bind_thread_id == exec_thread_id) || (backend == RfcBackend::PROTO);

	if (auth_matches && backend_matches && thread_ok) {
		return std::move(entry.connection);
	}
	// Drop outside the lock to close immediately.
	entry.connection.reset();
	return nullptr;
}

void RfcBindConnectionHandoff::CloseAll() {
	std::unordered_map<const FunctionData *, Entry> taken;
	{
		std::lock_guard<std::mutex> guard(lock);
		taken.swap(stashed);
	}
	// Explicitly close every unconsumed connection outside the lock, then release.
	for (auto &kv : taken) {
		try {
			if (kv.second.connection) {
				kv.second.connection->Close();
			}
		} catch (...) {
			// Best effort cleanup; never throw out of QueryEnd or destructor.
		}
	}
}

idx_t RfcBindConnectionHandoff::StashedCount() const {
	std::lock_guard<std::mutex> guard(lock);
	return static_cast<idx_t>(stashed.size());
}

void RfcBindConnectionHandoff::QueryEnd(ClientContext &) {
	CloseAll();
}

void RfcBindConnectionHandoff::TransactionCommit(MetaTransaction &, ClientContext &) {
	CloseAll();
}

void RfcBindConnectionHandoff::TransactionRollback(MetaTransaction &, ClientContext &, optional_ptr<ErrorData>) {
	CloseAll();
}

// --- PRAGMA sap_rfc_clear_metadata_cache -----------------------------------

string PragmaClearMetadataCache(ClientContext &context, const FunctionParameters &) {
	auto cache = RfcMetadataCache::Lookup(context, false);
	const idx_t cleared = cache ? cache->Clear() : 0;
	return StringUtil::Format("SELECT %llu AS cleared", static_cast<unsigned long long>(cleared));
}

PragmaFunction CreateRfcClearMetadataCachePragma() {
	return PragmaFunction::PragmaStatement("sap_rfc_clear_metadata_cache", PragmaClearMetadataCache);
}

} // namespace duckdb
