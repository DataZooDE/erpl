#include "catch.hpp"

#include <algorithm>
#include <map>
#include <random>
#include <set>
#include <string>
#include <vector>

#include "sap_whole_rows.hpp"

using namespace duckdb;

// RfcWholeRowPager against a stand-in for RFC_READ_TABLE that behaves as measured on a real
// system: rows sorted by key, rows with the same key in another order in every call, and an
// offset that is no multiple of the page size refused.
namespace {

struct FakeSap {
	// Rows by key. Every row is unique: 'key<sep>number'.
	std::map<std::string, std::vector<std::string>> rows;
	std::mt19937 random {42};
	bool sorted = true;
	// Whether a call can ask for the rows of one key.
	bool filters = true;
	idx_t calls = 0;
	idx_t most_rows = 0;
	// Called before every call, to change the table meanwhile.
	std::function<void(idx_t call)> before_call;

	static std::string Key(idx_t number) {
		auto text = std::to_string(number);
		return "K" + std::string(6 - text.size(), '0') + text;
	}
	static std::string KeyOf(const std::string &row) {
		return row.substr(0, row.find('\x1f'));
	}
	void Add(const std::string &key, idx_t count) {
		for (idx_t i = 0; i < count; i++) {
			rows[key].push_back(key + "\x1f" + std::to_string(i));
		}
	}
	std::vector<std::string> All() const {
		std::vector<std::string> all;
		for (auto &entry : rows) {
			all.insert(all.end(), entry.second.begin(), entry.second.end());
		}
		return all;
	}
	std::vector<std::string> Read(idx_t skip, idx_t count, const std::string *like) {
		if (before_call) {
			before_call(calls);
		}
		calls++;
		if (count > 0 && skip % count != 0) {
			throw std::runtime_error("ROWSKIPS is no multiple of ROWCOUNT");
		}
		std::vector<std::string> all;
		for (auto &entry : rows) {
			if (like && !filters) {
				throw std::runtime_error("this key cannot be filtered");
			}
			if (like && entry.first != KeyOf(*like)) {
				continue;
			}
			auto same_key = entry.second;
			std::shuffle(same_key.begin(), same_key.end(), random);
			all.insert(all.end(), same_key.begin(), same_key.end());
		}
		if (!sorted) {
			std::shuffle(all.begin(), all.end(), random);
		}
		std::vector<std::string> page;
		for (idx_t i = skip; i < all.size() && (count == 0 || page.size() < count); i++) {
			page.push_back(all[i]);
		}
		most_rows = std::max<idx_t>(most_rows, page.size());
		return page;
	}
	RfcWholeRowPager Pager(idx_t page_rows, idx_t max_rows = 0, idx_t max_call_rows = 0, bool with_key = true,
	                       bool can_filter = true) {
		RfcWholeRowPager::Limits limits;
		limits.can_filter = can_filter;
		limits.page_rows = page_rows;
		limits.max_rows = max_rows;
		limits.max_call_rows = max_call_rows;
		return RfcWholeRowPager(
		    "ZTEST", [this](idx_t skip, idx_t count, const std::string *like) { return Read(skip, count, like); },
		    with_key ? RfcWholeRowPager::KeyOf(KeyOf) : RfcWholeRowPager::KeyOf(), limits);
	}
};

std::vector<std::string> ReadAll(RfcWholeRowPager pager) {
	std::vector<std::string> all;
	while (true) {
		auto rows = pager.Next();
		if (rows.empty()) {
			// and it stays at the end
			REQUIRE(pager.Next().empty());
			return all;
		}
		all.insert(all.end(), rows.begin(), rows.end());
	}
}

std::vector<std::string> Sorted(std::vector<std::string> rows) {
	std::sort(rows.begin(), rows.end());
	return rows;
}

bool KeysAscend(const std::vector<std::string> &rows) {
	return std::is_sorted(rows.begin(), rows.end(), [](const std::string &a, const std::string &b) {
		return FakeSap::KeyOf(a) < FakeSap::KeyOf(b);
	});
}

// A table of up to `keys` keys; most of them have few rows, some have many.
FakeSap RandomTable(unsigned int seed, idx_t keys, idx_t most_per_key) {
	FakeSap sap;
	sap.random.seed(seed);
	for (idx_t k = 0; k < keys; k++) {
		auto count = sap.random() % 4 == 0 ? 1 + sap.random() % most_per_key : 1 + sap.random() % 2;
		sap.Add(FakeSap::Key(k * 3), count);
	}
	return sap;
}

} // namespace

TEST_CASE("whole rows: every row exactly once, whatever the page size", "[read_table][whole_rows]") {
	for (unsigned int seed = 0; seed < 150; seed++) {
		for (idx_t page : {1, 2, 8, 64, 512}) {
			auto sap = RandomTable(seed, seed % 60, 1 + seed % 90);
			auto rows = ReadAll(sap.Pager(page));
			INFO("seed " << seed << ", page " << page);
			REQUIRE(Sorted(rows) == Sorted(sap.All()));
			REQUIRE(KeysAscend(rows));
		}
	}
}

// Why the pages are not simply read one after the other.
TEST_CASE("whole rows: plain pages lose rows of a repeated key", "[read_table][whole_rows]") {
	FakeSap sap;
	sap.Add("K1", 100);
	std::set<std::string> rows;
	for (idx_t skip = 0; skip < 100; skip += 10) {
		auto page = sap.Read(skip, 10, nullptr);
		rows.insert(page.begin(), page.end());
	}
	REQUIRE(rows.size() < 100);
	REQUIRE(ReadAll(sap.Pager(10)).size() == 100);
}

TEST_CASE("whole rows: MAX_ROWS returns that many different rows, the first in key order",
          "[read_table][whole_rows]") {
	for (unsigned int seed = 0; seed < 150; seed++) {
		auto sap = RandomTable(seed, 40, 30);
		auto total = sap.All().size();
		for (idx_t max_rows : {(idx_t)1, (idx_t)7, (idx_t)16, (idx_t)17, (idx_t)100, total - 1, total, total + 1}) {
			auto rows = ReadAll(sap.Pager(16, max_rows, 1000));
			INFO("seed " << seed << ", max_rows " << max_rows);
			REQUIRE(rows.size() == std::min<idx_t>(max_rows, total));
			REQUIRE(std::set<std::string>(rows.begin(), rows.end()).size() == rows.size());
			REQUIRE(KeysAscend(rows));
			// The same keys as the first rows of the table.
			auto all = sap.All();
			for (idx_t i = 0; i < rows.size(); i++) {
				REQUIRE(FakeSap::KeyOf(rows[i]) == FakeSap::KeyOf(all[i]));
			}
		}
	}
}

TEST_CASE("whole rows: a key with more rows than one call may return", "[read_table][whole_rows]") {
	FakeSap sap;
	sap.Add("K1", 5);
	sap.Add("K2", 200);
	sap.Add("K3", 5);

	// One row above the limit is enough to refuse, and no more than that is fetched.
	REQUIRE_THROWS_WITH(ReadAll(sap.Pager(8, 0, 199)), Catch::Matchers::Contains("have the same key"));
	REQUIRE(sap.most_rows == 200);
	REQUIRE(ReadAll(sap.Pager(8, 0, 200)).size() == 210);
	// MAX_ROWS below it reads only as many rows of the key as are needed.
	sap.most_rows = 0;
	REQUIRE(ReadAll(sap.Pager(8, 50, 60)).size() == 50);
	REQUIRE(sap.most_rows == 50);

	// Fewer rows are wanted of the key than the page already had.
	FakeSap few;
	for (idx_t k = 0; k < 8; k++) {
		few.Add(FakeSap::Key(k), 1);
	}
	few.Add(FakeSap::Key(8), 30);
	auto rows = ReadAll(few.Pager(8, 10));
	REQUIRE(rows.size() == 10);
	REQUIRE(std::set<std::string>(rows.begin(), rows.end()).size() == 10);
}

TEST_CASE("whole rows: without a key everything is read in one call", "[read_table][whole_rows]") {
	auto sap = RandomTable(7, 50, 20);
	sap.sorted = false;
	auto total = sap.All().size();
	REQUIRE(Sorted(ReadAll(sap.Pager(8, 0, total, false))) == Sorted(sap.All()));
	REQUIRE(sap.calls == 1);
	REQUIRE(ReadAll(sap.Pager(8, 20, 0, false)).size() == 20);
	REQUIRE_THROWS_WITH(ReadAll(sap.Pager(8, 0, total - 1, false)), Catch::Matchers::Contains("have no key"));
	REQUIRE(ReadAll(FakeSap().Pager(8, 0, 5, false)).empty());
}

// A database that sorts differently from the text order of the keys.
TEST_CASE("whole rows: keys that do not ascend are read in one call", "[read_table][whole_rows]") {
	auto sap = RandomTable(3, 60, 10);
	sap.sorted = false;
	REQUIRE(Sorted(ReadAll(sap.Pager(32))) == Sorted(sap.All()));
	REQUIRE(sap.calls == 2);
	REQUIRE_THROWS_WITH(ReadAll(sap.Pager(32, 0, 40)), Catch::Matchers::Contains("in one RFC call") ||
	                                                       Catch::Matchers::Contains("only a single RFC call"));
}

TEST_CASE("whole rows: go on behind the rows the column reads returned", "[read_table][whole_rows]") {
	for (idx_t unique : {1, 7, 8, 9, 16, 40}) {
		FakeSap sap;
		for (idx_t k = 0; k < unique; k++) {
			sap.Add(FakeSap::Key(k), 1);
		}
		sap.Add(FakeSap::Key(unique), 30);
		sap.Add(FakeSap::Key(unique + 1), 1);
		sap.Add(FakeSap::Key(unique + 2), 3);
		auto all = sap.All();
		for (idx_t returned = 0; returned <= unique; returned++) {
			auto pager = sap.Pager(8);
			pager.ResumeAfter(returned, returned == 0 ? std::string() : FakeSap::KeyOf(all[returned - 1]));
			auto rows = ReadAll(std::move(pager));
			INFO("unique " << unique << ", returned " << returned);
			REQUIRE(Sorted(rows) == Sorted(std::vector<std::string>(all.begin() + returned, all.end())));
		}
		// MAX_ROWS counts the rows returned before.
		auto limited = sap.Pager(8, unique + 5);
		limited.ResumeAfter(unique, FakeSap::Key(unique - 1));
		REQUIRE(ReadAll(std::move(limited)).size() == 5);

		// The last row returned shares its key with rows not returned: it may be a mix.
		auto mixed = sap.Pager(8);
		mixed.ResumeAfter(unique + 1, FakeSap::Key(unique));
		REQUIRE_THROWS_WITH(ReadAll(std::move(mixed)), Catch::Matchers::Contains("same key as a later one"));
	}
}

TEST_CASE("whole rows: a table that changes meanwhile is noticed", "[read_table][whole_rows]") {
	auto table = []() {
		FakeSap sap;
		for (idx_t k = 1; k <= 60; k++) {
			sap.Add(FakeSap::Key(k), 1 + k % 3);
		}
		return sap;
	};
	SECTION("a row is added in front") {
		auto sap = table();
		sap.before_call = [&](idx_t call) { if (call == 2) { sap.Add(FakeSap::Key(0), 1); } };
		REQUIRE_THROWS_WITH(ReadAll(sap.Pager(16)), Catch::Matchers::Contains("the table changed"));
	}
	SECTION("a row is removed in front") {
		auto sap = table();
		sap.before_call = [&](idx_t call) { if (call == 2) { sap.rows.erase(FakeSap::Key(1)); } };
		REQUIRE_THROWS_WITH(ReadAll(sap.Pager(16)), Catch::Matchers::Contains("the table changed"));
	}
	SECTION("the rows of the key being read are removed") {
		auto sap = table();
		sap.before_call = [&](idx_t call) { if (call == 1) { sap.rows.clear(); } };
		REQUIRE_THROWS_WITH(ReadAll(sap.Pager(16)), Catch::Matchers::Contains("the table changed"));
	}
	SECTION("rows added behind are read") {
		auto sap = table();
		auto before = sap.All().size();
		sap.before_call = [&](idx_t call) { if (call == 2) { sap.Add(FakeSap::Key(99), 40); } };
		REQUIRE(ReadAll(sap.Pager(16)).size() == before + 40);
	}
}

TEST_CASE("whole rows: a key that cannot be filtered is read in one call", "[erpl_rfc][read_table_func][whole_rows]") {
	// Three full pages of different keys, as an FLTP key has them.
	auto table = [] {
		FakeSap sap;
		sap.filters = false;
		for (idx_t k = 0; k < 24; k++) {
			sap.Add(FakeSap::Key(k), 1);
		}
		return sap;
	};
	auto pager = [](FakeSap &sap, idx_t max_rows = 0, idx_t max_call_rows = 100) {
		return sap.Pager(8, max_rows, max_call_rows, true, false);
	};

	SECTION("all rows") {
		auto sap = table();
		REQUIRE(ReadAll(pager(sap)) == sap.All());
		REQUIRE(sap.calls == 1);
	}
	SECTION("MAX_ROWS of more than a page are the first in key order") {
		auto sap = table();
		auto rows = ReadAll(pager(sap, 10));
		REQUIRE(rows.size() == 10);
		REQUIRE(rows.front() == sap.All().front());
		REQUIRE(rows.back() == sap.All()[9]);
		REQUIRE(sap.most_rows == 10);
	}
	SECTION("behind the rows the column reads returned") {
		for (idx_t max_rows : {0, 20}) {
			auto sap = table();
			auto rest = pager(sap, max_rows);
			rest.ResumeAfter(5, FakeSap::Key(4));
			auto rows = ReadAll(std::move(rest));
			auto all = sap.All();
			REQUIRE(rows == std::vector<std::string>(all.begin() + 5, all.begin() + (max_rows ? max_rows : 24)));
		}
	}
	SECTION("behind rows that are no longer there") {
		auto sap = table();
		auto rest = pager(sap);
		rest.ResumeAfter(5, FakeSap::Key(7));
		REQUIRE_THROWS_WITH(rest.Next(), Catch::Matchers::Contains("changed"));
	}
	SECTION("more rows than one call may return") {
		auto sap = table();
		auto few = pager(sap, 0, 16);
		REQUIRE_THROWS_WITH(few.Next(), Catch::Matchers::Contains("only a single RFC call"));
	}
}
