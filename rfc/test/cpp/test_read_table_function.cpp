#include <limits>
#include "catch.hpp"
#include "duckdb.hpp"
#include "duckdb_compat.hpp"

#include "sap_rfc.hpp"
#include "sap_rfc_api.hpp"
#include "sap_secret.hpp"
#include "sap_connection.hpp"
#include "erpl_rfc_extension.hpp"
#include "duckdb/common/enums/on_create_conflict.hpp"
#include "sap_text.hpp"

using namespace duckdb;

namespace {

KeyValueSecret MakeTestSecret(const case_insensitive_map_t<string> &values) {
	vector<string> prefix_paths;
	KeyValueSecret secret(prefix_paths, "sap_rfc", "config", "test_secret");
	for (const auto &kv : values) {
		secret.secret_map[duckdb_compat::Ident(kv.first)] = Value(kv.second);
	}
	return secret;
}

} // namespace

TEST_CASE("ValidateReadTableFunctionName accepts valid SAP function names", "[erpl_rfc][read_table_func]") {
	// Standard functions
	REQUIRE_NOTHROW(ValidateReadTableFunctionName("RFC_READ_TABLE"));
	REQUIRE_NOTHROW(ValidateReadTableFunctionName("/SAPDS/RFC_READ_TABLE"));
	REQUIRE_NOTHROW(ValidateReadTableFunctionName("/SAPDS/RFC_READ_TABLE2"));
	REQUIRE_NOTHROW(ValidateReadTableFunctionName("/BODS/RFC_READ_TABLE"));
	REQUIRE_NOTHROW(ValidateReadTableFunctionName("/BODS/RFC_READ_TABLE2"));

	// Custom Z/Y functions and namespaced custom functions
	REQUIRE_NOTHROW(ValidateReadTableFunctionName("Z_RFC_READ_TABLE"));
	REQUIRE_NOTHROW(ValidateReadTableFunctionName("ZCUSTOM_READ"));
	REQUIRE_NOTHROW(ValidateReadTableFunctionName("Y_READ_TABLE"));
	REQUIRE_NOTHROW(ValidateReadTableFunctionName("/MYCORP/Z_TABLE"));
	REQUIRE_NOTHROW(ValidateReadTableFunctionName("/A1234567/Z_TABLE")); // 8-char namespace
	REQUIRE_NOTHROW(ValidateReadTableFunctionName("A12345678901234567890123456789")); // Exactly 30 chars
}

TEST_CASE("ValidateReadTableFunctionName rejects invalid SAP function names", "[erpl_rfc][read_table_func]") {
	// Empty string
	REQUIRE_THROWS_AS(ValidateReadTableFunctionName(""), InvalidInputException);

	// Exceeds 30 characters (31 chars)
	REQUIRE_THROWS_AS(ValidateReadTableFunctionName("A123456789012345678901234567890"), InvalidInputException);

	// Illegal characters
	REQUIRE_THROWS_AS(ValidateReadTableFunctionName("bad-name!"), InvalidInputException);
	REQUIRE_THROWS_AS(ValidateReadTableFunctionName("RFC READ TABLE"), InvalidInputException);
	REQUIRE_THROWS_AS(ValidateReadTableFunctionName("RFC_READ_TABLE;DROP"), InvalidInputException);
	REQUIRE_THROWS_AS(ValidateReadTableFunctionName("RFC$READ"), InvalidInputException);

	// Illegal start character (must start with letter, or /namespace/ then letter)
	REQUIRE_THROWS_AS(ValidateReadTableFunctionName("123_FUNCTION"), InvalidInputException);
	REQUIRE_THROWS_AS(ValidateReadTableFunctionName("_FUNCTION"), InvalidInputException);

	// Malformed namespace
	REQUIRE_THROWS_AS(ValidateReadTableFunctionName("/TOO_LONG_NAMESPACE/FOO"), InvalidInputException);
	REQUIRE_THROWS_AS(ValidateReadTableFunctionName("//FOO"), InvalidInputException);
	REQUIRE_THROWS_AS(ValidateReadTableFunctionName("/MYCORP"), InvalidInputException);
	REQUIRE_THROWS_AS(ValidateReadTableFunctionName("FOO/BAR"), InvalidInputException);
}

TEST_CASE("read_table_function does not leak into RfcAuthParams or RfcOpenConnection", "[erpl_rfc][read_table_func]") {
	case_insensitive_map_t<string> values = {
		{"ashost", "sap.example.com"},
		{"sysnr", "00"},
		{"client", "100"},
		{"user", "RFCUSER"},
		{"passwd", "secret123"},
		{"read_table_function", "Z_MY_READ_TABLE"}
	};
	auto secret = MakeTestSecret(values);

	// ConvertSecretToAuthParams MUST NOT populate read_table_function in RfcAuthParams
	auto auth_params = ConvertSecretToAuthParams(secret);
	REQUIRE(auth_params.ashost == "sap.example.com");
	REQUIRE(auth_params.user == "RFCUSER");

	// BuildConnectionParams() handed to RfcOpenConnection MUST NEVER contain read_table_function
	auto conn_params = auth_params.BuildConnectionParams();
	for (const auto &p : conn_params) {
		REQUIRE(p.first != "read_table_function");
		REQUIRE(p.first != "READ_TABLE_FUNCTION");
		REQUIRE(p.second != "Z_MY_READ_TABLE");
	}
}

TEST_CASE("NormalizeAndValidateReadTableFunctionName normalizes and validates", "[erpl_rfc][read_table_func]") {
	REQUIRE(NormalizeAndValidateReadTableFunctionName("") == "");
	REQUIRE(NormalizeAndValidateReadTableFunctionName("   ") == "");
	REQUIRE(NormalizeAndValidateReadTableFunctionName("  rfc_read_table  ") == "RFC_READ_TABLE");
	REQUIRE(NormalizeAndValidateReadTableFunctionName("/sapds/rfc_read_table2") == "/SAPDS/RFC_READ_TABLE2");
	REQUIRE_THROWS_AS(NormalizeAndValidateReadTableFunctionName("bad name!"), InvalidInputException);
}

TEST_CASE("ValidateReadTableDelimiter validates delimiter length", "[erpl_rfc][read_table_func]") {
	REQUIRE_NOTHROW(ValidateReadTableDelimiter(""));
	REQUIRE_NOTHROW(ValidateReadTableDelimiter("~"));
	REQUIRE_NOTHROW(ValidateReadTableDelimiter("|"));
	REQUIRE_THROWS_AS(ValidateReadTableDelimiter("~~"), InvalidInputException);
	REQUIRE_THROWS_AS(ValidateReadTableDelimiter("DELIM"), InvalidInputException);
}

TEST_CASE("CREATE SECRET validates read_table_function", "[erpl_rfc][read_table_func]") {
	DuckDB db(nullptr);
	db.LoadStaticExtension<ErplRfcExtension>();
	Connection conn(db);
	auto res = conn.Query("CREATE SECRET sec_invalid (TYPE sap_rfc, ashost 's4', user 'demo', read_table_function 'bad-name!')");
	REQUIRE(res->HasError());
	REQUIRE(res->GetError().find("Invalid READ_TABLE_FUNCTION name") != string::npos);

	auto res_ok = conn.Query("CREATE SECRET sec_valid (TYPE sap_rfc, ashost 's4', user 'demo', read_table_function ' /sapds/rfc_read_table2 ')");
	REQUIRE(!res_ok->HasError());
}

TEST_CASE("ResolveReadTableFunctionOptions follows 5-tier precedence hierarchy", "[erpl_rfc][read_table_func]") {
	DuckDB db(nullptr);
	db.LoadStaticExtension<ErplRfcExtension>();
	Connection conn(db);
	auto &context = *conn.context;

	auto run_query = [&](const string &q) {
		auto res = conn.Query(q);
		REQUIRE(!res->HasError());
		return res;
	};

	// Level 5: Default when nothing is set
	{
		auto opts = ResolveReadTableFunctionOptions(context);
		REQUIRE(opts.function_name == "RFC_READ_TABLE");
		REQUIRE(opts.delimiter.empty());
	}

	// Level 4: Session setting erpl_rfc_read_table_function
	{
		run_query("SET erpl_rfc_read_table_function = 'Z_SESSION_FUNC'");
		auto opts = ResolveReadTableFunctionOptions(context);
		REQUIRE(opts.function_name == "Z_SESSION_FUNC");

		// Reset session setting to empty
		run_query("SET erpl_rfc_read_table_function = ''");
		opts = ResolveReadTableFunctionOptions(context);
		REQUIRE(opts.function_name == "RFC_READ_TABLE");
	}

	// Level 3: Secret option overrides session setting
	{
		run_query("CREATE SECRET sec_custom (TYPE sap_rfc, ashost 's4', user 'demo', read_table_function 'Z_SECRET_FUNC')");
		run_query("SET erpl_rfc_read_table_function = 'Z_SESSION_FUNC'");

		auto opts = ResolveReadTableFunctionOptions(context, nullptr, "sec_custom");
		REQUIRE(opts.function_name == "Z_SECRET_FUNC");

		run_query("DROP SECRET sec_custom");
		run_query("SET erpl_rfc_read_table_function = ''");
	}

	// Level 2: ATTACH option overrides secret and session setting
	{
		run_query("CREATE SECRET sec_custom (TYPE sap_rfc, ashost 's4', user 'demo', read_table_function 'Z_SECRET_FUNC')");
		run_query("SET erpl_rfc_read_table_function = 'Z_SESSION_FUNC'");

		auto opts = ResolveReadTableFunctionOptions(context, nullptr, "sec_custom", "Z_ATTACH_FUNC");
		REQUIRE(opts.function_name == "Z_ATTACH_FUNC");

		run_query("DROP SECRET sec_custom");
		run_query("SET erpl_rfc_read_table_function = ''");
	}

	// Level 1: Named parameter overrides ATTACH, secret, and session
	{
		run_query("CREATE SECRET sec_custom (TYPE sap_rfc, ashost 's4', user 'demo', read_table_function 'Z_SECRET_FUNC')");
		run_query("SET erpl_rfc_read_table_function = 'Z_SESSION_FUNC'");

		duckdb_compat::BindNamedParameters named_params;
		named_params["READ_TABLE_FUNCTION"] = Value("z_named_func"); // lowercase should be normalized
		named_params["READ_TABLE_DELIMITER"] = Value("~");

		auto opts = ResolveReadTableFunctionOptions(context, &named_params, "sec_custom", "Z_ATTACH_FUNC");
		REQUIRE(opts.function_name == "Z_NAMED_FUNC");
		REQUIRE(opts.delimiter == "~");

		run_query("DROP SECRET sec_custom");
		run_query("SET erpl_rfc_read_table_function = ''");
	}

	// Delimiter precedence hierarchy across all tiers (atomic resolution)
	{
		// Tier 5: Default empty
		auto opts5 = ResolveReadTableFunctionOptions(context);
		REQUIRE(opts5.delimiter.empty());

		// Tier 4: Session setting
		run_query("SET erpl_rfc_read_table_delimiter = ';'");
		auto opts4 = ResolveReadTableFunctionOptions(context);
		REQUIRE(opts4.delimiter == ";");

		// Tier 3: Secret option overrides session
		run_query("CREATE SECRET sec_delim (TYPE sap_rfc, ashost 's4', user 'demo', read_table_delimiter '|')");
		auto opts3 = ResolveReadTableFunctionOptions(context, nullptr, "sec_delim");
		REQUIRE(opts3.delimiter == "|");

		// Tier 2: ATTACH override delimiter overrides secret & session
		auto opts2 = ResolveReadTableFunctionOptions(context, nullptr, "sec_delim", "", "^");
		REQUIRE(opts2.delimiter == "^");

		// Tier 1: Query parameter overrides ATTACH, secret & session
		duckdb_compat::BindNamedParameters named_params;
		named_params["READ_TABLE_DELIMITER"] = Value("~");
		auto opts1 = ResolveReadTableFunctionOptions(context, &named_params, "sec_delim", "", "^");
		REQUIRE(opts1.delimiter == "~");
		REQUIRE(opts1.function_name == "RFC_READ_TABLE");

		run_query("DROP SECRET sec_delim");
		run_query("SET erpl_rfc_read_table_delimiter = ''");
	}

	// Secret resolution throws on missing named secret
	{
		REQUIRE_THROWS_AS(ResolveReadTableFunctionOptions(context, nullptr, "nonexistent_secret"), InvalidInputException);
	}

	// Explicit setting of RFC_READ_TABLE pins the reader: allow_fallback is false (F4)
	{
		run_query("SET erpl_rfc_read_table_function = 'RFC_READ_TABLE'");
		auto opts = ResolveReadTableFunctionOptions(context);
		REQUIRE(opts.function_name == "RFC_READ_TABLE");
		REQUIRE(opts.AllowsFallback() == false);
		run_query("SET erpl_rfc_read_table_function = ''");
	}
}

TEST_CASE("ValidateReadTableDelimiter validates printable ASCII characters", "[erpl_rfc][read_table_func]") {
	REQUIRE_NOTHROW(ValidateReadTableDelimiter(""));
	REQUIRE_NOTHROW(ValidateReadTableDelimiter("~"));
	REQUIRE_NOTHROW(ValidateReadTableDelimiter("|"));
	REQUIRE_NOTHROW(ValidateReadTableDelimiter(";"));
	REQUIRE_NOTHROW(ValidateReadTableDelimiter(","));

	REQUIRE_THROWS_AS(ValidateReadTableDelimiter("~~"), InvalidInputException);
	REQUIRE_THROWS_AS(ValidateReadTableDelimiter("DELIM"), InvalidInputException);
	// Whitespace characters (rejected)
	REQUIRE_THROWS_AS(ValidateReadTableDelimiter(" "), InvalidInputException);
	REQUIRE_THROWS_AS(ValidateReadTableDelimiter("\t"), InvalidInputException);
	// Non-printable control characters
	REQUIRE_THROWS_AS(ValidateReadTableDelimiter("\n"), InvalidInputException);
	REQUIRE_THROWS_AS(ValidateReadTableDelimiter("\x01"), InvalidInputException);
	// High-byte characters (> 0x7E)
	REQUIRE_THROWS_AS(ValidateReadTableDelimiter("\xE9"), InvalidInputException);
	REQUIRE_THROWS_AS(ValidateReadTableDelimiter("\xFF"), InvalidInputException);
}

TEST_CASE("CREATE SECRET validates read_table_delimiter", "[erpl_rfc][read_table_func]") {
	DuckDB db(nullptr);
	db.LoadStaticExtension<ErplRfcExtension>();
	Connection conn(db);
	auto res_bad = conn.Query("CREATE SECRET sec_bad_del (TYPE sap_rfc, ashost 's4', user 'demo', read_table_delimiter '~~')");
	REQUIRE(res_bad->HasError());
	REQUIRE(res_bad->GetError().find("READ_TABLE_DELIMITER must be a single printable non-whitespace ASCII character") != string::npos);

	auto res_space = conn.Query("CREATE SECRET sec_bad_spc (TYPE sap_rfc, ashost 's4', user 'demo', read_table_delimiter ' ')");
	REQUIRE(res_space->HasError());
	REQUIRE(res_space->GetError().find("READ_TABLE_DELIMITER must be a single printable non-whitespace ASCII character") != string::npos);

	auto res_ok = conn.Query("CREATE SECRET sec_ok_del (TYPE sap_rfc, ashost 's4', user 'demo', read_table_delimiter '~')");
	REQUIRE(!res_ok->HasError());
}

TEST_CASE("ResolveReadTableFunctionOptions coupling, clearing, and fallback rules", "[erpl_rfc][read_table_func]") {
	DuckDB db(nullptr);
	db.LoadStaticExtension<ErplRfcExtension>();
	Connection conn(db);
	auto &context = *conn.context;

	auto run_query = [&](const string &q) {
		auto res = conn.Query(q);
		REQUIRE(!res->HasError());
		return res;
	};

	// 1. Explicit empty delimiter at query level clears lower-tier secret delimiter
	{
		run_query("CREATE SECRET sec_del_override (TYPE sap_rfc, ashost 's4', user 'demo', read_table_delimiter '~')");
		duckdb_compat::BindNamedParameters empty_del_params;
		empty_del_params["READ_TABLE_DELIMITER"] = Value("");
		auto opts = ResolveReadTableFunctionOptions(context, &empty_del_params, "sec_del_override");
		REQUIRE(opts.delimiter.empty());
		run_query("DROP SECRET sec_del_override");
	}

	// 2. Independent precedence: function and delimiter are each resolved by highest tier independently.
	{
		run_query("CREATE SECRET sec_bods (TYPE sap_rfc, ashost 's4', user 'demo', read_table_function '/BODS/RFC_READ_TABLE', read_table_delimiter '~')");
		
		// Query specifies function only -> delimiter is inherited from secret ('~') independently.
		// Explicit RFC_READ_TABLE query override pins the reader (AllowsFallback is false).
		duckdb_compat::BindNamedParameters fn_override_params;
		fn_override_params["READ_TABLE_FUNCTION"] = Value("RFC_READ_TABLE");
		auto opts = ResolveReadTableFunctionOptions(context, &fn_override_params, "sec_bods");
		REQUIRE(opts.function_name == "RFC_READ_TABLE");
		REQUIRE(opts.delimiter == "~");
		REQUIRE(opts.AllowsFallback() == false);

		// Query specifies delimiter only -> function is inherited from secret ('/BODS/RFC_READ_TABLE'), delimiter is overridden by query ('^')
		duckdb_compat::BindNamedParameters del_override_params;
		del_override_params["READ_TABLE_DELIMITER"] = Value("^");
		auto opts_del = ResolveReadTableFunctionOptions(context, &del_override_params, "sec_bods");
		REQUIRE(opts_del.function_name == "/BODS/RFC_READ_TABLE");
		REQUIRE(opts_del.delimiter == "^");
		REQUIRE(opts_del.AllowsFallback() == false);

		run_query("DROP SECRET sec_bods");
	}

	// 3. AllowsFallback rules: true for default RFC_READ_TABLE, false for pinned or custom (F4)
	{
		// Default
		auto opts_def = ResolveReadTableFunctionOptions(context);
		REQUIRE(opts_def.AllowsFallback() == true);

		// Explicit RFC_READ_TABLE via session pins the reader (AllowsFallback is false)
		run_query("SET erpl_rfc_read_table_function = 'RFC_READ_TABLE'");
		auto opts_rfc = ResolveReadTableFunctionOptions(context);
		REQUIRE(opts_rfc.AllowsFallback() == false);
		run_query("SET erpl_rfc_read_table_function = ''");

		// Custom function via session
		run_query("SET erpl_rfc_read_table_function = 'Z_CUSTOM'");
		auto opts_custom = ResolveReadTableFunctionOptions(context);
		REQUIRE(opts_custom.AllowsFallback() == false);
		run_query("SET erpl_rfc_read_table_function = ''");
	}
}

TEST_CASE("ValidateReadTableDelimiter reports specific whitespace character names", "[erpl_rfc][read_table_func]") {
	try {
		ValidateReadTableDelimiter(" ");
		FAIL("Expected exception for space");
	} catch (const InvalidInputException &ex) {
		REQUIRE(string(ex.what()).find("(space, U+0020)") != string::npos);
	}

	try {
		ValidateReadTableDelimiter("\t");
		FAIL("Expected exception for tab");
	} catch (const InvalidInputException &ex) {
		REQUIRE(string(ex.what()).find("(tab, U+0009)") != string::npos);
	}

	try {
		ValidateReadTableDelimiter("\n");
		FAIL("Expected exception for newline");
	} catch (const InvalidInputException &ex) {
		REQUIRE(string(ex.what()).find("(line feed, U+000A)") != string::npos);
	}

	try {
		ValidateReadTableDelimiter("\r");
		FAIL("Expected exception for CR");
	} catch (const InvalidInputException &ex) {
		REQUIRE(string(ex.what()).find("(carriage return, U+000D)") != string::npos);
	}
}

TEST_CASE("ReadTableFunctionDescriptor contract validation and helper methods", "[erpl_rfc][read_table_func]") {
	ReadTableFunctionDescriptor desc;
	desc.function_name = "Z_MY_READER";

	// Default-constructed descriptor is not valid (positive check requires result_path, FIELDS, QUERY_TABLE)
	REQUIRE(!desc.IsValidContract());

	// Valid descriptor
	desc.result_path = "/DATA";
	desc.settable_params = {"QUERY_TABLE", "FIELDS", "OPTIONS", "ROWSKIPS", "ROWCOUNT"};
	desc.has_fields = true;
	desc.contract_error.clear();
	REQUIRE(desc.IsValidContract());
	REQUIRE_NOTHROW(desc.ValidateContract());

	// Invalid descriptor throws and mentions sap_rfc_describe_function
	desc.contract_error = "missing required parameter 'QUERY_TABLE'";
	REQUIRE(!desc.IsValidContract());
	try {
		desc.ValidateContract();
		FAIL("Expected InvalidInputException");
	} catch (const InvalidInputException &ex) {
		REQUIRE(string(ex.what()).find("missing required parameter 'QUERY_TABLE'") != string::npos);
		REQUIRE(string(ex.what()).find("SELECT * FROM sap_rfc_describe_function('Z_MY_READER')") != string::npos);
	}
}

TEST_CASE("Fallback candidate filtering requires valid contract and supports_et_data", "[erpl_rfc][read_table_func]") {
	// A candidate lacking ET_DATA or with invalid contract must not qualify as a string fallback
	ReadTableFunctionDescriptor valid_et_data;
	valid_et_data.function_name = "/SAPDS/RFC_READ_TABLE2";
	valid_et_data.result_path = "/ET_DATA";
	valid_et_data.settable_params = {"QUERY_TABLE", "FIELDS", "OPTIONS", "ROWSKIPS", "ROWCOUNT"};
	valid_et_data.has_fields = true;
	valid_et_data.supports_et_data = true;
	valid_et_data.contract_error.clear();
	REQUIRE(valid_et_data.IsValidContract());
	REQUIRE(valid_et_data.supports_et_data);

	ReadTableFunctionDescriptor no_et_data;
	no_et_data.function_name = "/SAPDS/RFC_READ_TABLE";
	no_et_data.result_path = "/DATA";
	no_et_data.settable_params = {"QUERY_TABLE", "FIELDS", "OPTIONS", "ROWSKIPS", "ROWCOUNT"};
	no_et_data.has_fields = true;
	no_et_data.supports_et_data = false;
	no_et_data.contract_error.clear();
	REQUIRE(no_et_data.IsValidContract());
	REQUIRE(!no_et_data.supports_et_data);
	// Condition in TrySelectFallbackReadTableFunction:
	// if (!desc.IsValidContract() || !desc.supports_et_data) continue;
	REQUIRE((!no_et_data.IsValidContract() || !no_et_data.supports_et_data) == true);
	REQUIRE((!valid_et_data.IsValidContract() || !valid_et_data.supports_et_data) == false);
}

TEST_CASE("PlanReadCall call planning rules", "[erpl_rfc][read_table_func]") {
	ReadTableFunctionDescriptor desc_standard;
	desc_standard.function_name = "RFC_READ_TABLE";
	desc_standard.result_path = "/DATA";
	desc_standard.supports_et_data = true;
	desc_standard.supports_et_data_switch = true;

	ReadTableFunctionDescriptor desc_bods;
	desc_bods.function_name = "/BODS/RFC_READ_TABLE";
	desc_bods.result_path = "/ET_DATA";
	desc_bods.supports_et_data = true;

	ReadTableFunctionDescriptor desc_legacy;
	desc_legacy.function_name = "Z_LEGACY_READER";
	desc_legacy.result_path = "/DATA";
	desc_legacy.supports_et_data = false;

	auto str_type = RfcType::FromTypeName("STRING", 0, 0);
	auto char_type = RfcType::FromTypeName("CHAR", 10, 0);

	// 1. Non-string column with /DATA result path
	{
		auto plan = PlanReadCall(desc_standard, char_type, "");
		REQUIRE(plan.function_name == "RFC_READ_TABLE");
		REQUIRE(plan.data_path == "/DATA");
		REQUIRE(plan.use_et_data == false);
		REQUIRE(plan.delimiter.empty());
	}

	// 2. Non-string column with custom delimiter
	{
		auto plan = PlanReadCall(desc_standard, char_type, "|");
		REQUIRE(plan.function_name == "RFC_READ_TABLE");
		REQUIRE(plan.data_path == "/DATA");
		REQUIRE(plan.use_et_data == false);
		REQUIRE(plan.delimiter == "|");
	}

	// 3. String column with ET_DATA support defaults delimiter to kDefaultReadTableDelimiter ("~")
	{
		auto plan = PlanReadCall(desc_standard, str_type, "");
		REQUIRE(plan.function_name == "RFC_READ_TABLE");
		REQUIRE(plan.data_path == "/ET_DATA");
		REQUIRE(plan.use_et_data == true);
		REQUIRE(plan.delimiter == kDefaultReadTableDelimiter);
	}

	// 4. String column with ET_DATA support respects configured delimiter
	{
		auto plan = PlanReadCall(desc_standard, str_type, "^");
		REQUIRE(plan.function_name == "RFC_READ_TABLE");
		REQUIRE(plan.data_path == "/ET_DATA");
		REQUIRE(plan.use_et_data == true);
		REQUIRE(plan.delimiter == "^");
	}

	// 5. Non-string column with /ET_DATA result path uses ET_DATA and defaults delimiter to "~"
	{
		auto plan = PlanReadCall(desc_bods, char_type, "");
		REQUIRE(plan.function_name == "/BODS/RFC_READ_TABLE");
		REQUIRE(plan.data_path == "/ET_DATA");
		REQUIRE(plan.use_et_data == true);
		REQUIRE(plan.delimiter == kDefaultReadTableDelimiter);
	}

	// 6. String column on reader WITHOUT ET_DATA throws InvalidInputException
	{
		REQUIRE_THROWS_AS(PlanReadCall(desc_legacy, str_type, ""), InvalidInputException);
	}
}

TEST_CASE("PlanReadCall reads binary columns whole or not at all", "[erpl_rfc][read_table_func]") {
	ReadTableFunctionDescriptor desc;
	desc.function_name = "RFC_READ_TABLE";
	desc.result_path = "/DATA";
	desc.supports_et_data = true;
	desc.supports_et_data_switch = true;
	desc.settable_params = {"QUERY_TABLE", "FIELDS", "DELIMITER", "USE_ET_DATA_4_RETURN"};

	auto raw_type = RfcType::FromTypeName("RAW", 16, 0);
	auto char_type = RfcType::FromTypeName("CHAR", 10, 0);

	// DATA has half the bytes; the configured delimiter is for DATA and may occur in values.
	auto plan = PlanReadCall(desc, raw_type, "|");
	REQUIRE(plan.use_et_data);
	REQUIRE(plan.data_path == "/ET_DATA");
	REQUIRE(plan.delimiter == std::string(1, '\x1f'));

	// Another column goes the same way only when the scan does.
	REQUIRE(PlanReadCall(desc, char_type, "").use_et_data == false);
	REQUIRE(PlanReadCall(desc, char_type, "", "", "", "", true).use_et_data == true);

	// A text is read with the key next to it then, so it needs the same separator.
	auto text_type = RfcType::FromTypeName("STRING", 0, 0);
	REQUIRE(PlanReadCall(desc, text_type, "|", "", "", "", true).use_et_data);
	REQUIRE(PlanReadCall(desc, text_type, "|", "", "", "", true).delimiter == RfcExtendedOutput::SEPARATOR);
	REQUIRE(PlanReadCall(desc, text_type, "|").delimiter == "|");
	// Alone, an empty text is just the separator: one that no text consists of.
	REQUIRE(PlanReadCall(desc, text_type, "").delimiter == RfcExtendedOutput::SEPARATOR);

	// A system without SAP Note 2246160: the value cannot be read, other columns can.
	auto old_system = desc;
	old_system.supports_et_data = false;
	old_system.supports_et_data_switch = false;
	old_system.settable_params.erase("USE_ET_DATA_4_RETURN");
	REQUIRE_THROWS_AS(PlanReadCall(old_system, raw_type, "", "NODE_KEY", "SNWD_PD"), InvalidInputException);
	REQUIRE(PlanReadCall(old_system, char_type, "", "", "", "", true).data_path == "/DATA");

	// What a custom reader returns for RAW is its own business.
	auto custom = old_system;
	custom.function_name = "Z_READ_TABLE";
	REQUIRE(PlanReadCall(custom, raw_type, "").data_path == "/DATA");
}

TEST_CASE("RfcExtendedOutput reads numbers in any SAP user's notation", "[erpl_rfc][read_table_func]") {
	auto read = [](const std::string &type_name, unsigned int length, const std::string &cell) {
		auto type = RfcType::FromTypeName(type_name, length, 0);
		return type.ConvertCsvValue(Value(RfcExtendedOutput::CellText(type, cell))).ToString();
	};
	for (auto &cell : {"3.132", "3,132", "3 132", "3132"}) {
		REQUIRE(read("INT4", 10, cell) == "3132");
	}
	REQUIRE(read("INT2", 5, "32.768-") == "-32768");
	REQUIRE(read("INT8", 19, "9.223.372.036.854.775.808-") == "-9223372036854775808");
	REQUIRE(read("INT1", 3, "255") == "255");
	REQUIRE(read("INT4", 10, "0") == "0");
	REQUIRE(read("INT4", 10, "") == "NULL");
	REQUIRE(read("FLTP", 16, " 2,5000000000000000E-01") == "0.25");
	REQUIRE(read("FLTP", 16, "-2.5000000000000000E-01") == "-0.25");
	REQUIRE(read("CHAR", 10, "3.132,5") == "3.132,5");
	REQUIRE(read("DATS", 8, "20251031") == "2025-10-31");

	// Blanks behind a text go, as in the other output, and nothing else.
	for (auto type_name : {"CHAR", "STRING"}) {
		REQUIRE(read(type_name, 40, "pretra\xc5\xbeiva\xc4\x8d \n\n") == "pretra\xc5\xbeiva\xc4\x8d");
		REQUIRE(read(type_name, 40, "\xe9\x8c\xaf\xe8\xaa\xa4") == "\xe9\x8c\xaf\xe8\xaa\xa4");
		REQUIRE(read(type_name, 40, "  a b") == "  a b");
	}

	REQUIRE(RfcExtendedOutput::Carries(RfcType::FromTypeName("RAW", 16, 0)));
	REQUIRE(RfcExtendedOutput::Carries(RfcType::FromTypeName("CURR", 13, 2)));
	// '1.234' is 1234 or 1.234, and a date is in the user's order.
	REQUIRE(!RfcExtendedOutput::Carries(RfcType::FromTypeName("D34N", 34, 0)));
	REQUIRE(!RfcExtendedOutput::Carries(RfcType::FromTypeName("UTCL", 27, 0)));
	REQUIRE(RfcExtendedOutput::Carries(RfcType::FromTypeName("STRG", 0, 0)));
	// A text read next to the key ends where it ends when read alone.
	REQUIRE(read("STRG", 0, " a b \r\n") == " a b");
}

TEST_CASE("RfcExtendedOutput sorts keys as SAP does, from either output", "[erpl_rfc][read_table_func]") {
	auto type = [](const std::string &name, unsigned int length, unsigned int decimals) {
		return RfcType::FromTypeName(name, length, decimals);
	};
	auto ascend = [](const RfcType &t, const std::vector<std::string> &cells) {
		for (idx_t i = 1; i < cells.size(); i++) {
			INFO(cells[i - 1] << " before " << cells[i]);
			REQUIRE(RfcExtendedOutput::SortText(t, cells[i - 1]) < RfcExtendedOutput::SortText(t, cells[i]));
		}
	};
	ascend(type("INT4", 10, 0), {"2.147.483.648-", "1.000-", "999-", "10-", "9-", "0", "9", "10", "999", "1.000"});
	ascend(type("DEC", 15, 2), {"-10.00", "-9.99", "-0.01", "0.00", "0.01", "9.99", "10.00"});
	ascend(type("CHAR", 10, 0), {"", " A", "A", "A B", "AA", "a"});
	ascend(type("NUMC", 4, 0), {"0000", "0009", "0010"});
	ascend(type("RAW", 4, 0), {"0009FFFF", "000A0000", "FF000000"});

	// DATA pads and has no thousands separators.
	auto int_type = type("INT4", 10, 0);
	REQUIRE(RfcExtendedOutput::SortText(int_type, "    32768-") == RfcExtendedOutput::SortText(int_type, "32.768-"));
	REQUIRE(RfcExtendedOutput::SortText(int_type, "     3132 ") == RfcExtendedOutput::SortText(int_type, "3,132"));
	REQUIRE(RfcExtendedOutput::SortText(type("CHAR", 10, 0), "USD  ") == "USD");
}

TEST_CASE("RfcExtendedOutput names a key in a filter", "[erpl_rfc][read_table_func]") {
	auto literal = [](const std::string &name, unsigned int length, const std::string &cell) {
		return RfcExtendedOutput::FilterLiteral(RfcType::FromTypeName(name, length, 0), cell);
	};
	REQUIRE(literal("CHAR", 10, "1000") == "'1000'");
	REQUIRE(literal("CHAR", 10, " A  ") == "' A'");
	REQUIRE(literal("CHAR", 10, "O'Neill' OR '1' = '1") == "'O''Neill'' OR ''1'' = ''1'");
	// The initial value: ABAP has no empty literal.
	REQUIRE(literal("CHAR", 10, "") == "' '");
	REQUIRE(literal("INT4", 10, "32.768-") == "'-32768'");
	REQUIRE(literal("INT4", 10, "0") == "'0'");
	REQUIRE(literal("DEC", 15, "-99.99") == "'-99.99'");
	REQUIRE(literal("DATS", 8, "20251031") == "'20251031'");
	REQUIRE(literal("RAW", 4, "0A71FFFF") == "'0A71FFFF'");
	// A binary fraction has no exact text, and one line of OPTIONS has 70 characters.
	REQUIRE(literal("FLTP", 16, " 2,5000000000000000E-01").empty());
	REQUIRE(literal("CHAR", 80, std::string(67, 'x')).size() == 69);
	REQUIRE(literal("CHAR", 80, std::string(68, 'x')).empty());
	REQUIRE(RfcReadTableBindData::ChunkWhereClause("A = '1' AND FIELD = " + literal("CHAR", 80, std::string(67, 'x')),
	                                               RfcReadTableBindData::MAX_OPTION_LEN).size() == 2);
}

TEST_CASE("RfcExtendedOutput keeps numeric keys in numeric order", "[erpl_rfc][read_table_func]") {
	auto int_type = RfcType::FromTypeName("INT4", 10, 0);
	auto dec_type = RfcType::FromTypeName("DEC", 15, 2);
	REQUIRE(RfcExtendedOutput::KeyText(int_type, "999") < RfcExtendedOutput::KeyText(int_type, "1.000"));
	REQUIRE(RfcExtendedOutput::KeyText(dec_type, "9.50") < RfcExtendedOutput::KeyText(dec_type, "10.00"));
	REQUIRE(RfcExtendedOutput::KeyText(RfcType::FromTypeName("RAW", 16, 0), "0A71") == "0A71");
	REQUIRE(RfcExtendedOutput::KeyText(RfcType::FromTypeName("CHAR", 10, 0), " A") == " A");
}

TEST_CASE("RfcExtendedOutput splits a row into exactly its cells", "[erpl_rfc][read_table_func]") {
	std::vector<std::string> cells;
	REQUIRE(RfcExtendedOutput::Split("USD\x1f" "0A71\x1f", 3, cells));
	REQUIRE(cells == std::vector<std::string>({"USD", "0A71", ""}));
	REQUIRE(RfcExtendedOutput::Split("", 1, cells));
	REQUIRE(cells == std::vector<std::string>({""}));
	// SAP writes a row whose only field is empty as a lone separator.
	REQUIRE(RfcExtendedOutput::Split("\x1f", 1, cells));
	REQUIRE(cells == std::vector<std::string>({""}));
	REQUIRE(RfcExtendedOutput::Split("a~b", 1, cells));
	// A value that holds the separator: refused, never shifted into the next cell.
	REQUIRE(!RfcExtendedOutput::Split("a\x1f" "b\x1f" "c", 2, cells));
	REQUIRE(!RfcExtendedOutput::Split("a", 2, cells));
	// Behind a column come only the keys, so there it can be told apart.
	REQUIRE(RfcExtendedOutput::Split("a\x1f" "b\x1f" "K1\x1f" "K2", 3, cells, true));
	REQUIRE(cells == std::vector<std::string>({"a\x1f" "b", "K1", "K2"}));
	REQUIRE(RfcExtendedOutput::Split("a\x1f" "b", 1, cells, true));
	REQUIRE(cells == std::vector<std::string>({"a\x1f" "b"}));
	REQUIRE(!RfcExtendedOutput::Split("K1", 2, cells, true));
}

TEST_CASE("LookupSecretOption throws InvalidInputException on wrong secret type", "[erpl_rfc][read_table_func]") {
	DuckDB db(nullptr);
	db.LoadStaticExtension<ErplRfcExtension>();
	Connection conn(db);
	auto &context = *conn.context;

	auto &secret_manager = SecretManager::Get(context);
	SecretType sec_type {"custom_dummy", nullptr, "config", "test"};
	secret_manager.RegisterSecretType(sec_type);

	SecretType kv_sec_type {"custom_kv", KeyValueSecret::Deserialize<KeyValueSecret>, "config", "test"};
	secret_manager.RegisterSecretType(kv_sec_type);

	auto transaction = SapSystemTransaction(context);
	secret_manager.RegisterSecret(transaction,
		make_uniq<BaseSecret>(vector<string>(), "custom_dummy", "config", "sec_wrong_type"),
		OnCreateConflict::ERROR_ON_CONFLICT,
		SecretPersistType::TEMPORARY);

	auto wrong_kv = make_uniq<KeyValueSecret>(vector<string>(), "custom_kv", "config", "sec_wrong_kv");
	wrong_kv->secret_map[duckdb_compat::Ident("read_table_function")] = Value("Z_CUSTOM");
	secret_manager.RegisterSecret(transaction,
		std::move(wrong_kv),
		OnCreateConflict::ERROR_ON_CONFLICT,
		SecretPersistType::TEMPORARY);

	REQUIRE_THROWS_AS(LookupSecretOption(context, "sec_wrong_type", "read_table_function"), InvalidInputException);
	REQUIRE_THROWS_AS(LookupSecretOption(context, "sec_wrong_kv", "read_table_function"), InvalidInputException);

	// Default secret with non-sap_rfc type does not throw (F8)
	auto default_wrong = make_uniq<BaseSecret>(vector<string>(), "custom_dummy", "config", "default_wrong");
	secret_manager.RegisterSecret(transaction,
		std::move(default_wrong),
		OnCreateConflict::ERROR_ON_CONFLICT,
		SecretPersistType::TEMPORARY);
	auto default_opts = LookupSecretOptions(context, "");
	REQUIRE(default_opts.read_table_function.empty());
	REQUIRE(default_opts.read_table_delimiter.empty());
}

TEST_CASE("AllowsFallback accurately distinguishes default from pinned RFC_READ_TABLE", "[erpl_rfc][read_table_func]") {
	DuckDB db(nullptr);
	db.LoadStaticExtension<ErplRfcExtension>();
	Connection conn(db);
	auto &context = *conn.context;

	// 1. Default (no tier sets anything): AllowsFallback is true
	auto def_opts = ResolveReadTableFunctionOptions(context, nullptr, "");
	REQUIRE(def_opts.function_name == "RFC_READ_TABLE");
	REQUIRE(!def_opts.explicitly_set);
	REQUIRE(def_opts.AllowsFallback());

	// 2. Query parameter pins RFC_READ_TABLE: AllowsFallback is false
	duckdb_compat::BindNamedParameters params;
	params["read_table_function"] = Value("RFC_READ_TABLE");
	auto pinned_opts = ResolveReadTableFunctionOptions(context, &params, "");
	REQUIRE(pinned_opts.function_name == "RFC_READ_TABLE");
	REQUIRE(pinned_opts.explicitly_set);
	REQUIRE(!pinned_opts.AllowsFallback());

	// 3. Custom function: AllowsFallback is false
	params["read_table_function"] = Value("Z_CUSTOM_TABLE");
	auto custom_opts = ResolveReadTableFunctionOptions(context, &params, "");
	REQUIRE(custom_opts.function_name == "Z_CUSTOM_TABLE");
	REQUIRE(custom_opts.explicitly_set);
	REQUIRE(!custom_opts.AllowsFallback());

	// 4. Session setting pins RFC_READ_TABLE: AllowsFallback is false
	conn.Query("SET erpl_rfc_read_table_function = 'RFC_READ_TABLE'");
	auto sess_opts = ResolveReadTableFunctionOptions(context, nullptr, "");
	REQUIRE(sess_opts.function_name == "RFC_READ_TABLE");
	REQUIRE(sess_opts.explicitly_set);
	REQUIRE(!sess_opts.AllowsFallback());

	// 5. Session setting cleared with '': AllowsFallback is true again
	conn.Query("SET erpl_rfc_read_table_function = ''");
	auto reset_opts = ResolveReadTableFunctionOptions(context, nullptr, "");
	REQUIRE(reset_opts.function_name == "RFC_READ_TABLE");
	REQUIRE(!reset_opts.explicitly_set);
	REQUIRE(reset_opts.AllowsFallback());
}

TEST_CASE("PlanReadCall provides rich error context when reader lacks ET_DATA", "[erpl_rfc][read_table_func]") {
	ReadTableFunctionDescriptor desc;
	desc.function_name = "Z_OLD_READER";
	desc.supports_et_data = false;
	desc.result_path = "/DATA";

	RfcType str_type(RFCTYPE_STRING, 0);
	try {
		PlanReadCall(desc, str_type, "", "NOTE_TEXT", "STXH", "query parameter");
		FAIL("Expected InvalidInputException");
	} catch (const InvalidInputException &ex) {
		string msg = ex.what();
		REQUIRE(msg.find("column 'NOTE_TEXT'") != string::npos);
		REQUIRE(msg.find("table 'STXH'") != string::npos);
		REQUIRE(msg.find("custom reader 'Z_OLD_READER'") != string::npos);
		REQUIRE(msg.find("configured via query parameter") != string::npos);
		REQUIRE(msg.find("reader does not support ET_DATA") != string::npos);
	}
}

TEST_CASE("TrySelectFallbackReadTableFunction and accessor concurrent thread safety", "[erpl_rfc][read_table_func]") {
	DuckDB db(nullptr);
	Connection conn(db);
	auto &context = *conn.context;

	auto opts = ReadTableFunctionOptions();
	opts.function_name = "RFC_READ_TABLE";
	opts.explicitly_set = false;

	RfcReadTableBindData bind_data("DEMO_TAB", 4, 0, opts, &DefaultRfcConnectionFactory, context);

	std::vector<std::thread> threads;
	for (int i = 0; i < 8; ++i) {
		threads.emplace_back([&]() {
			bind_data.TrySelectFallbackReadTableFunction(nullptr);
			(void)bind_data.GetReadTableFunctionName();
			(void)bind_data.GetReadTableDelimiter();
		});
	}
	for (auto &t : threads) {
		t.join();
	}
	REQUIRE(bind_data.GetReadTableFunctionName() == "RFC_READ_TABLE");
}


TEST_CASE("ReadTableFunctionDescriptor::Inspect validates connection", "[erpl_rfc][read_table_func]") {
	REQUIRE_THROWS_AS(ReadTableFunctionDescriptor::Inspect(nullptr, "ANY_FUNC"), InvalidInputException);
}

// DuckDB 1.5's StringUtil::Trim takes every byte above 0x7F for a blank.
TEST_CASE("Trimming a text removes blanks only", "[erpl_rfc][text]") {
	auto trim = [](std::string text) { erpl_text::Trim(text); return text; };
	auto rtrim = [](std::string text) { erpl_text::RTrim(text); return text; };
	const std::string malmo = "Malm\xc3\xb6", oesterreich = "\xc3\x96sterreich", error = "\xe9\x8c\xaf\xe8\xaa\xa4";
	for (auto &text : {malmo, oesterreich, error, std::string("a b"), std::string("")}) {
		REQUIRE(trim(text) == text);
		REQUIRE(rtrim(text) == text);
		REQUIRE(trim(" \t" + text + " \r\n") == text);
		REQUIRE(rtrim(text + " \v\f") == text);
	}
	REQUIRE(rtrim("  a") == "  a");
	REQUIRE(trim(std::string("a\0\0", 3)) == "a");
	REQUIRE(trim(" \n ").empty());
}

TEST_CASE("SAP's refusal to sort a view is recognised in English and German", "[erpl_rfc][read_table_func]") {
	// As SAP sends it: the parser's message is cut off at 50 characters.
	auto message = [](const std::string &text) {
		return "Failed to invoke function:\n--- RFC error info: RFC_ABAP_EXCEPTION ---\n\tMessage: ID:SAIS Type:E "
		       "Number:000 DB_Error onIWEEKDAY:" + text + "\n\tKey: OPTION_NOT_VALID\n\tAbapMsgClass: SAIS";
	};
	REQUIRE(IsSortRefusedError(message("The parser produced the error: \"ORDER BY PRIMARY K")));
	REQUIRE(IsSortRefusedError(message("Der Parser lieferte den Fehler: \"ORDER BY PRIMARY ")));
	REQUIRE_FALSE(IsSortRefusedError(message("The parser produced the error: Only the prefixed l")));
	REQUIRE_FALSE(IsSortRefusedError("Failed to invoke function: TABLE_NOT_AVAILABLE"));
}

TEST_CASE("the types DATA cuts make a scan take the second output", "[erpl_rfc][read_table_func]") {
	auto cut = [](const char *name, unsigned int length) {
		return RfcExtendedOutput::CutInData(RfcType::FromTypeName(name, length, 0));
	};
	// RAW: half the hex digits. Signed integers: the sign goes at the end of a field too
	// narrow for a negative number with all its digits.
	REQUIRE(cut("RAW", 16));
	REQUIRE(cut("INT2", 2));
	REQUIRE(cut("INT4", 4));
	REQUIRE(cut("INT8", 8));
	// FLTP: DATA holds nine digits of a double, without an error.
	REQUIRE(cut("FLTP", 16));
	REQUIRE_FALSE(cut("CHAR", 10));
	REQUIRE_FALSE(cut("INT1", 1));
	REQUIRE_FALSE(cut("DATS", 8));
	REQUIRE_FALSE(cut("DATN", 8));
	REQUIRE_FALSE(cut("DEC", 15));
	REQUIRE_FALSE(cut("UTCL", 27));
}

TEST_CASE("an FLTP from the second output is read in every decimal notation", "[erpl_rfc][read_table_func]") {
	auto type = RfcType::FromTypeName("FLTP", 16, 0);
	auto value = [&](const char *cell) {
		return type.ConvertCsvValue(Value(RfcExtendedOutput::CellText(type, cell))).GetValue<double>();
	};
	// ET_DATA is written with the SAP user's decimal sign: ',' for the notations
	// 1.234.567,89 and 1 234 567,89, '.' for 1,234,567.89. One digit stands before it,
	// so there is never a thousands separator.
	REQUIRE(value(" 1,4285714285714285E-01") == 1.0 / 7.0);
	REQUIRE(value(" 1.4285714285714285E-01") == 1.0 / 7.0);
	REQUIRE(value("-1,7976931348623157E+308") == -std::numeric_limits<double>::max());
	REQUIRE(value(" 2,2250738585072014E-308") == std::numeric_limits<double>::min());
	REQUIRE(value(" 0,0000000000000000E+00") == 0.0);
}

TEST_CASE("a number with a conversion exit is not taken from the second output", "[erpl_rfc][read_table_func]") {
	// The server writes these types into ET_DATA with the exit of the column's domain:
	// with SDURA 361 arrives as '6:01'.
	for (auto name : {"INT1", "INT2", "INT4", "INT8", "FLTP"}) {
		auto type = RfcType::FromTypeName(name, 10, 0);
		REQUIRE(RfcExtendedOutput::Carries(type));
		type.SetConversionExit();
		REQUIRE_FALSE(RfcExtendedOutput::Carries(type));
	}
	// Characters, packed numbers, dates, times and bytes are written without it
	// (CL_RFC_READ_TABLE->CONVERT_LINES; sap_read_table_float.test on a system).
	for (auto name : {"CHAR", "NUMC", "DEC", "CURR", "QUAN", "UNIT", "LANG", "DATS", "TIMS", "RAW"}) {
		auto type = RfcType::FromTypeName(name, 10, 0);
		type.SetConversionExit();
		REQUIRE(RfcExtendedOutput::Carries(type));
	}
}

TEST_CASE("an FLTP key is ordered by its number", "[erpl_rfc][read_table_func]") {
	auto type = RfcType::FromTypeName("FLTP", 16, 16);
	// Ascending, as ET_DATA writes them with a decimal comma and DATA with a point.
	std::vector<std::vector<std::string>> spellings = {
	    {"-2,0000000000000000E+01", "-3,0000000000000000E+00", "-1,0000000000000001E-01", " 0,0000000000000000E+00",
	     " 1,0000000000000001E-01", " 2,0000000000000000E+00", " 1,0000000000000000E+01"},
	    {"-2.000000000E+01", "-3.000000000E+00", "-1.000000000E-01", " 0.000000000E+00", " 1.000000000E-01",
	     " 2.000000000E+00", " 1.000000000E+01"}};
	for (auto &cells : spellings) {
		for (idx_t i = 1; i < cells.size(); i++) {
			INFO(cells[i - 1] << " before " << cells[i]);
			REQUIRE(RfcExtendedOutput::KeyText(type, cells[i - 1]) < RfcExtendedOutput::KeyText(type, cells[i]));
			REQUIRE(RfcExtendedOutput::SortText(type, cells[i - 1]) < RfcExtendedOutput::SortText(type, cells[i]));
		}
		for (auto &cell : cells) {
			// A scan that goes on reads the key KeyText made of the row before.
			REQUIRE(RfcExtendedOutput::SortText(type, RfcExtendedOutput::KeyText(type, cell)) ==
			        RfcExtendedOutput::SortText(type, cell));
		}
	}
	REQUIRE(RfcExtendedOutput::KeyText(type, "-0,0000000000000000E+00") ==
	        RfcExtendedOutput::KeyText(type, " 0,0000000000000000E+00"));
	// A person reads the number, not how it is ordered.
	auto key = RfcExtendedOutput::KeyText(type, " 2,5000000000000000E+00") + "\x1f";
	auto message = RfcReadRowAlignment::DuplicateKeyMessage("T", key);
	INFO(message);
	REQUIRE(message.find("('2.5000000000000000E+00')") != std::string::npos);
}

TEST_CASE("a RAW value ET_DATA cut is refused, not read as NULL", "[erpl_rfc][read_table_func]") {
	// CL_RFC_READ_TABLE writes a RAW field into 255 characters: at most 127 bytes.
	auto raw = RfcType::FromTypeName("RAW", 255, 0);
	REQUIRE_THROWS_WITH(raw.ConvertCsvValue(Value(std::string(255, 'F'))),
	                    Catch::Matchers::Contains("127 bytes"));
	REQUIRE_NOTHROW(raw.ConvertCsvValue(Value(std::string(510, 'F'))));
	REQUIRE_NOTHROW(RfcType::FromTypeName("RAW", 127, 0).ConvertCsvValue(Value(std::string(254, 'F'))));
}

TEST_CASE("RfcExtendedOutput orders negative keys as SAP does", "[erpl_rfc][read_table_func]") {
	auto int_type = RfcType::FromTypeName("INT4", 10, 0);
	auto dec_type = RfcType::FromTypeName("DEC", 15, 2);
	auto key = [&](const char *cell) { return RfcExtendedOutput::KeyText(int_type, cell); };
	// Padded as DATA writes them, and with ET_DATA's thousands separators.
	REQUIRE(key("      10-") < key("       1-"));
	REQUIRE(key("1.000-") < key("999-"));
	REQUIRE(key("       1-") < key("        0 "));
	REQUIRE(key("        0 ") < key("        2 "));
	REQUIRE(RfcExtendedOutput::KeyText(dec_type, "10.50-") < RfcExtendedOutput::KeyText(dec_type, "9.50-"));
}

TEST_CASE("a key number that DATA cut is not taken for a real one", "[erpl_rfc][read_table_func]") {
	auto int_type = RfcType::FromTypeName("INT4", 10, 0);
	auto char_type = RfcType::FromTypeName("CHAR", 4, 0);
	// -2147483648 and -1000000000: both below every number that fits, and alike.
	auto cut = RfcExtendedOutput::KeyText(int_type, "*47483648-");
	REQUIRE(cut == RfcExtendedOutput::KeyText(int_type, "*00000000-"));
	REQUIRE(cut < RfcExtendedOutput::KeyText(int_type, "999999999-"));
	// Whole rows are ordered and filtered by the key, also by one a column read left behind.
	auto sorted = RfcExtendedOutput::SortText(int_type, "*47483648-");
	REQUIRE(sorted == RfcExtendedOutput::SortText(int_type, cut));
	REQUIRE(sorted < RfcExtendedOutput::SortText(int_type, "999999999-"));
	REQUIRE(RfcExtendedOutput::FilterLiteral(int_type, "*47483648-").empty());
	// CHAR data can hold a '*'.
	REQUIRE(RfcExtendedOutput::KeyText(char_type, "*A") == "*A");

	// What stands behind a cut number must not reorder the rows: SAP sorted them by the
	// number's lost digits first.
	std::string first, second;
	REQUIRE_FALSE(RfcExtendedOutput::AppendKey(first, int_type, "*47483648-"));
	REQUIRE_FALSE(RfcExtendedOutput::AppendKey(second, int_type, "*00000000-"));
	REQUIRE(first == second);
	REQUIRE(RfcExtendedOutput::AppendKey(first, char_type, "A"));
}

TEST_CASE("the message for equal keys says when a number was only cut", "[erpl_rfc][read_table_func]") {
	auto int_type = RfcType::FromTypeName("INT4", 10, 0);
	std::string cut;
	RfcExtendedOutput::AppendKey(cut, int_type, "*47483648-");
	auto message = RfcReadRowAlignment::DuplicateKeyMessage("T", cut);
	REQUIRE(message.find("does not fit") != std::string::npos);
	REQUIRE(message.find("2246160") != std::string::npos);
	REQUIRE(message.find("same key") == std::string::npos);

	// The blanks that order numbers are no part of what is said.
	std::string positive;
	RfcExtendedOutput::AppendKey(positive, int_type, "       42");
	REQUIRE(RfcReadRowAlignment::DuplicateKeyMessage("T", positive).find("('42')") != std::string::npos);

	auto dec_type = RfcType::FromTypeName("DEC", 15, 2);
	std::string small;
	RfcExtendedOutput::AppendKey(small, dec_type, "0.50-");
	REQUIRE(RfcReadRowAlignment::DuplicateKeyMessage("T", small).find("('-0.50')") != std::string::npos);
	// Only a key part that is nothing but the marker is a cut number: CHAR data can hold the byte.
	REQUIRE(RfcReadRowAlignment::DuplicateKeyMessage("T", std::string("a\x01" "b\x1f")).find("same key") !=
	        std::string::npos);
	// Whole rows go on behind a key the column reads made: both have to order alike.
	REQUIRE(RfcExtendedOutput::SortText(int_type, RfcExtendedOutput::KeyText(int_type, "10-")) ==
	        RfcExtendedOutput::SortText(int_type, "10-"));
	REQUIRE(RfcExtendedOutput::SortText(dec_type, RfcExtendedOutput::KeyText(dec_type, "0.50-")) ==
	        RfcExtendedOutput::SortText(dec_type, "0.50-"));

	std::string negative;
	RfcExtendedOutput::AppendKey(negative, int_type, "     1050-");
	REQUIRE(RfcReadRowAlignment::DuplicateKeyMessage("T", negative).find("-1050") != std::string::npos);
}

TEST_CASE("the order of whole rows stops at a number DATA cut", "[erpl_rfc][read_table_func]") {
	auto int_type = RfcType::FromTypeName("INT4", 10, 0);
	std::string first, second;
	REQUIRE_FALSE(RfcExtendedOutput::AppendSortKey(first, int_type, "*47483648-"));
	REQUIRE_FALSE(RfcExtendedOutput::AppendSortKey(second, int_type, "*00000000-"));
	REQUIRE(first == second);
	REQUIRE(RfcExtendedOutput::AppendSortKey(first, int_type, "1"));
}
