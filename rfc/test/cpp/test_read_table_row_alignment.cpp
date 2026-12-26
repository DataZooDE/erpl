#include "catch.hpp"
#include "duckdb.hpp"

#include "sap_rfc.hpp"

using namespace duckdb;

// A copy, not kNoMismatch itself: REQUIRE binds a reference, and odr-using
// the constant from a test TU collides with libduckdb_static's definition at link time.
static const idx_t kNoMismatch = idx_t(-1);

// sap_read_table reads every projected column in its own RFC call and zips the
// results by position. When two or more columns are read, every call also carries
// the table's key fields: each batch is put into key order and every output chunk
// must carry the same keys in every column, otherwise the scan fails rather than
// stitch values of different rows together.

TEST_CASE("KeyOrder is the identity for keys already in order", "[erpl_rfc][read_table_alignment]") {
	std::vector<std::string> keys = {"000001", "000002", "000010"};
	auto order = RfcReadRowAlignment::KeyOrder(keys);
	REQUIRE(order == std::vector<unsigned int>({0, 1, 2}));
}

TEST_CASE("KeyOrder sorts a batch the reader returned out of order", "[erpl_rfc][read_table_alignment]") {
	std::vector<std::string> keys = {"000003", "000001", "000002"};
	auto order = RfcReadRowAlignment::KeyOrder(keys);
	REQUIRE(order == std::vector<unsigned int>({1, 2, 0}));
}

TEST_CASE("KeyOrder puts two differently ordered reads of the same rows into the same order",
          "[erpl_rfc][read_table_alignment]") {
	std::vector<std::string> a = {"B", "A", "D", "C"};
	std::vector<std::string> b = {"D", "C", "B", "A"};
	auto oa = RfcReadRowAlignment::KeyOrder(a);
	auto ob = RfcReadRowAlignment::KeyOrder(b);
	for (idx_t i = 0; i < a.size(); i++) {
		REQUIRE(a[oa[i]] == b[ob[i]]);
	}
}

TEST_CASE("KeyOrder is stable for duplicate keys", "[erpl_rfc][read_table_alignment]") {
	std::vector<std::string> keys = {"B", "A", "B", "A"};
	auto order = RfcReadRowAlignment::KeyOrder(keys);
	REQUIRE(order == std::vector<unsigned int>({1, 3, 0, 2}));
}

TEST_CASE("KeyOrder of an empty batch is empty", "[erpl_rfc][read_table_alignment]") {
	REQUIRE(RfcReadRowAlignment::KeyOrder({}).empty());
}

TEST_CASE("FirstMismatch finds the first row whose keys differ", "[erpl_rfc][read_table_alignment]") {
	REQUIRE(RfcReadRowAlignment::FirstMismatch({"1", "2", "3"}, {"1", "2", "3"}) == kNoMismatch);
	REQUIRE(RfcReadRowAlignment::FirstMismatch({"1", "2", "3"}, {"1", "4", "3"}) == 1);
	// A row inserted between the two reads: same count, everything after it shifted.
	REQUIRE(RfcReadRowAlignment::FirstMismatch({"1", "2", "3"}, {"1", "1a", "2"}) == 1);
	// Different counts mismatch at the end of the shorter one.
	REQUIRE(RfcReadRowAlignment::FirstMismatch({"1", "2"}, {"1", "2", "3"}) == 2);
	REQUIRE(RfcReadRowAlignment::FirstMismatch({}, {}) == kNoMismatch);
}

TEST_CASE("The mismatch error names the table and says what to do", "[erpl_rfc][read_table_alignment]") {
	auto msg = RfcReadRowAlignment::MismatchMessage("EDIDC", 5, "0000000000000042", "0000000000000043");
	REQUIRE(msg.find("EDIDC") != std::string::npos);
	REQUIRE(msg.find("changed while") != std::string::npos);
	REQUIRE(msg.find("0000000000000042") != std::string::npos);
}

// BW declares a key for some DataStore object tables, but does not enforce it.
// Rows with the same key come back in any order, and comparing keys cannot show it.
TEST_CASE("FirstDuplicate finds a key that is there more than once", "[erpl_rfc][read_table_alignment]") {
	auto find = [](const std::vector<std::string> &keys) {
		return RfcReadRowAlignment::FirstDuplicate(keys, RfcReadRowAlignment::KeyOrder(keys));
	};
	REQUIRE(find({"1", "2", "2", "3"}) == 2);
	REQUIRE(find({"B", "A", "B"}) == 2);
	REQUIRE(find({"C", "A", "B"}) == kNoMismatch);
	REQUIRE(find({"A"}) == kNoMismatch);
	REQUIRE(find({}) == kNoMismatch);
}

TEST_CASE("The duplicate key error names the table, the key and a way out", "[erpl_rfc][read_table_alignment]") {
	auto msg = RfcReadRowAlignment::DuplicateKeyMessage("/BIC/AZMMR032", "1000\x1f" "0001\x1f");
	REQUIRE(msg.find("/BIC/AZMMR032") != std::string::npos);
	REQUIRE(msg.find("1000 0001") != std::string::npos);
	REQUIRE(msg.find("same key") != std::string::npos);
	REQUIRE(msg.find("WHOLE_ROWS = true") != std::string::npos);
}
