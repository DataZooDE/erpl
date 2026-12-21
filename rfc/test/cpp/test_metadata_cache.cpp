#include "catch.hpp"
#include "duckdb.hpp"
#include "duckdb/main/client_context.hpp"

#include "erpl_rfc_extension.hpp"
#include "sap_metadata_cache.hpp"

#include <cstdint>
#include <string>
#include <thread>

using namespace duckdb;

namespace {

RfcAuthParams MakeAuth(const std::string &user = "DEVELOPER", const std::string &password = "super-secret-pw") {
	RfcAuthParams auth;
	auth.ashost = "sap.example.local";
	auth.sysnr = "00";
	auth.mshost = "ms.example.local";
	auth.msserv = "3600";
	auth.sysid = "A4H";
	auth.group = "PUBLIC";
	auth.saprouter = "/H/router.example";
	auth.client = "001";
	auth.user = user;
	auth.lang = "EN";
	auth.password = password;
	auth.mysapsso2 = "sso2-secret-token";
	auth.x509cert = "x509-secret-cert";
	auth.ws_client_cert = "/path/to/client.pem";
	auth.ws_client_key = "/path/to/client.key";
	auth.tls_client_pse = "/path/to/client.pse";
	return auth;
}

std::shared_ptr<RfcConnection> MakeFakeConnection(uintptr_t tag) {
	return std::make_shared<RfcConnection>(reinterpret_cast<RFC_CONNECTION_HANDLE>(tag));
}

RFC_FUNCTION_DESC_HANDLE MakeFakeDesc(uintptr_t tag) {
	return reinterpret_cast<RFC_FUNCTION_DESC_HANDLE>(tag);
}

// Dummy FunctionData instances whose addresses act as distinct bind keys.
struct FakeBindKey : public FunctionData {
	int id = 0;
	explicit FakeBindKey(int id_p) : id(id_p) {
	}
	unique_ptr<FunctionData> Copy() const override {
		return make_uniq<FakeBindKey>(id);
	}
	bool Equals(const FunctionData &other) const override {
		return id == other.Cast<FakeBindKey>().id;
	}
};

} // namespace

TEST_CASE("RfcMetadataCache target key includes non-secret identity and excludes secrets (issue #276)",
          "[erpl_rfc][metadata_cache]") {
	auto a = MakeAuth("DEVELOPER", "secret-one");
	auto b = MakeAuth("DEVELOPER", "secret-two");
	b.mysapsso2 = "other-sso-token";
	b.x509cert = "other-cert";
	b.ws_client_cert = "/other/client.pem";
	b.ws_client_key = "/other/client.key";
	b.tls_client_pse = "/other/client.pse";

	auto key_a = RfcMetadataCache::BuildTargetKey(a, RfcBackend::PROTO);
	auto key_b = RfcMetadataCache::BuildTargetKey(b, RfcBackend::PROTO);

	// Secrets never affect or appear in the metadata cache key.
	REQUIRE(key_a == key_b);
	REQUIRE(key_a.find("secret-one") == std::string::npos);
	REQUIRE(key_a.find("sso2-secret-token") == std::string::npos);
	REQUIRE(key_a.find("x509-secret-cert") == std::string::npos);
	REQUIRE(key_a.find("/path/to/client.pem") == std::string::npos);
	REQUIRE(key_a.find("/path/to/client.key") == std::string::npos);
	REQUIRE(key_a.find("/path/to/client.pse") == std::string::npos);

	// Non-secret identity fields and backend DO distinguish cache keys.
	REQUIRE(key_a.find("proto") != std::string::npos);
	REQUIRE(RfcMetadataCache::BuildTargetKey(a, RfcBackend::NWRFC) != key_a);

	auto diff_user = a;
	diff_user.user = "OTHER";
	REQUIRE(RfcMetadataCache::BuildTargetKey(diff_user, RfcBackend::PROTO) != key_a);

	auto diff_client = a;
	diff_client.client = "100";
	REQUIRE(RfcMetadataCache::BuildTargetKey(diff_client, RfcBackend::PROTO) != key_a);

	auto diff_host = a;
	diff_host.ashost = "other.example.local";
	REQUIRE(RfcMetadataCache::BuildTargetKey(diff_host, RfcBackend::PROTO) != key_a);

	auto diff_lang = a;
	diff_lang.lang = "DE";
	REQUIRE(RfcMetadataCache::BuildTargetKey(diff_lang, RfcBackend::PROTO) != key_a);

	// Case-insensitive function name and target normalization.
	REQUIRE(RfcMetadataCache::BuildEntryKey(key_a, "stfc_connection") ==
	        RfcMetadataCache::BuildEntryKey(key_a, "STFC_CONNECTION"));
	auto upper_host = a;
	upper_host.ashost = "SAP.EXAMPLE.LOCAL";
	upper_host.user = "developer";
	REQUIRE(RfcMetadataCache::BuildTargetKey(upper_host, RfcBackend::PROTO) == key_a);
}

TEST_CASE("RfcAuthFingerprint includes secrets without leaking plaintext (issue #276)",
          "[erpl_rfc][metadata_cache]") {
	auto a = MakeAuth("DEVELOPER", "secret-one");
	auto b = MakeAuth("DEVELOPER", "secret-two");

	auto fp_a = RfcAuthFingerprint(a, RfcBackend::PROTO);
	auto fp_b = RfcAuthFingerprint(b, RfcBackend::PROTO);
	REQUIRE(fp_a.size() == 64);
	REQUIRE(fp_a != fp_b);
	REQUIRE(fp_a.find("secret-one") == std::string::npos);
	REQUIRE(fp_a != RfcAuthFingerprint(a, RfcBackend::NWRFC));
}

TEST_CASE("RfcMetadataCache is scoped per DatabaseInstance and respects clear/setting (issue #276)",
          "[erpl_rfc][metadata_cache]") {
	DuckDB db1(nullptr);
	DuckDB db2(nullptr);
	db1.LoadStaticExtension<ErplRfcExtension>();
	db2.LoadStaticExtension<ErplRfcExtension>();
	Connection con1(db1);
	Connection con2(db2);

	auto cache1 = RfcMetadataCache::Lookup(*con1.context, true);
	auto cache2 = RfcMetadataCache::Lookup(*con2.context, true);
	REQUIRE(cache1.get() != cache2.get());

	auto key = RfcMetadataCache::BuildEntryKey(RfcMetadataCache::BuildTargetKey(MakeAuth(), RfcBackend::PROTO),
	                                           "STFC_CONNECTION");
	cache1->Put(key, MakeFakeDesc(0x1111));
	cache2->Put(key, MakeFakeDesc(0x2222));

	REQUIRE(cache1->Get(key) == MakeFakeDesc(0x1111));
	REQUIRE(cache2->Get(key) == MakeFakeDesc(0x2222));
	REQUIRE(cache1->Clear() == 1);
	REQUIRE(cache1->Size() == 0);
	REQUIRE(cache2->Size() == 1);
	REQUIRE(cache2->Get(key) == MakeFakeDesc(0x2222));

	// Setting defaults to true and is DB/session scoped.
	REQUIRE(RfcMetadataCache::IsEnabled(*con1.context));
	REQUIRE_FALSE(con1.Query("SET erpl_rfc_cache_metadata = false")->HasError());
	REQUIRE_FALSE(RfcMetadataCache::IsEnabled(*con1.context));
	REQUIRE(RfcMetadataCache::IsEnabled(*con2.context));

	// PRAGMA sap_rfc_clear_metadata_cache clears only the current DB's cache.
	cache1->Put(key, MakeFakeDesc(0x3333));
	auto res = con1.Query("PRAGMA sap_rfc_clear_metadata_cache");
	REQUIRE_FALSE(res->HasError());
	auto chunk = res->Fetch();
	REQUIRE(chunk);
	REQUIRE(chunk->size() == 1);
	REQUIRE(chunk->GetValue(0, 0) == Value::UBIGINT(1));
	REQUIRE(cache1->Size() == 0);
	REQUIRE(cache2->Size() == 1);
}

TEST_CASE("RfcBindConnectionHandoff isolates keys, checks auth & thread affinity, and cleans up (issue #276)",
          "[erpl_rfc][metadata_cache]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto handoff = RfcBindConnectionHandoff::Lookup(*con.context, true);

	auto auth_a = MakeAuth("DEVELOPER", "pw-a");
	auto auth_b = MakeAuth("DEVELOPER", "pw-b");
	auto fp_a = RfcAuthFingerprint(auth_a, RfcBackend::PROTO);
	auto fp_b = RfcAuthFingerprint(auth_b, RfcBackend::PROTO);

	FakeBindKey k1(1), k2(2);
	auto c1 = MakeFakeConnection(0xA001);
	auto c2 = MakeFakeConnection(0xA002);

	const auto this_thread = std::this_thread::get_id();
	handoff->Stash(&k1, c1, fp_a, this_thread, RfcBackend::PROTO);
	handoff->Stash(&k2, c2, fp_b, this_thread, RfcBackend::PROTO);
	REQUIRE(handoff->StashedCount() == 2);

	// Taking k1 succeeds and leaves k2 untouched.
	auto taken1 = handoff->Take(&k1, fp_a, this_thread, RfcBackend::PROTO);
	REQUIRE(taken1.get() == c1.get());
	REQUIRE(handoff->StashedCount() == 1);
	// Second Take returns nullptr (one-shot).
	REQUIRE(handoff->Take(&k1, fp_a, this_thread, RfcBackend::PROTO) == nullptr);
	taken1->Abandon();

	// Auth mismatch drops and returns nullptr.
	auto taken2 = handoff->Take(&k2, fp_a, this_thread, RfcBackend::PROTO);
	REQUIRE(taken2 == nullptr);
	REQUIRE(handoff->StashedCount() == 0);
	c2->Abandon();

	// Thread affinity: PROTO allows cross-thread handoff; NWRFC requires same thread.
	auto c_proto = MakeFakeConnection(0xA003);
	auto c_nwrfc = MakeFakeConnection(0xA004);
	std::thread::id other_thread;
	std::thread([&] { other_thread = std::this_thread::get_id(); }).join();
	REQUIRE(other_thread != this_thread);

	auto fp_nwrfc = RfcAuthFingerprint(auth_a, RfcBackend::NWRFC);
	handoff->Stash(&k1, c_proto, fp_a, other_thread, RfcBackend::PROTO);
	auto got_proto = handoff->Take(&k1, fp_a, this_thread, RfcBackend::PROTO);
	REQUIRE(got_proto.get() == c_proto.get());
	got_proto->Abandon();

	handoff->Stash(&k2, c_nwrfc, fp_nwrfc, other_thread, RfcBackend::NWRFC);
	REQUIRE(handoff->Take(&k2, fp_nwrfc, this_thread, RfcBackend::NWRFC) == nullptr);
	REQUIRE(handoff->StashedCount() == 0);
	c_nwrfc->Abandon();

	// Unconsumed entries are cleared on QueryEnd.
	auto c_query_end = MakeFakeConnection(0xA005);
	handoff->Stash(&k1, c_query_end, fp_a, this_thread, RfcBackend::PROTO);
	REQUIRE(handoff->StashedCount() == 1);
	c_query_end->Abandon(); // Avoid calling RfcCloseConnection on fake handle.
	handoff->QueryEnd(*con.context);
	REQUIRE(handoff->StashedCount() == 0);
}
