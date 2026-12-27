#pragma once

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "duckdb.hpp"

#include "sap_rfc.hpp"

namespace duckdb
{
	// Reads the rows of one RFC_READ_TABLE scan whole -- all fields in one call -- and in
	// pages, although several rows may have the same key.
	//
	// The columns of a scan are normally read in a call each and matched by key
	// (RfcReadRowAlignment). That needs a key no two rows share. BW's generated views and
	// some DataStore tables declare one that repeats, and a view may declare none. SAP does
	// not sort a view without a key, nor every view with one (IsSortRefusedError), and
	// without sorting there are no pages: it is read in one call.
	//
	// Whole rows need no matching, but pages do have a problem: SAP sorts by the key, and
	// returns rows with equal keys in a different order in every call. A page that ends
	// between two of them, followed by one that starts there, loses rows and repeats
	// others. So the rows of a page's last key are not taken from the page. They are read
	// in one call of their own, by a filter on that key, and dropped from later pages.
	//
	// No dependency on RFC: this is the code that loses or repeats rows if it is wrong.
	class RfcWholeRowPager
	{
		public:
			// Rows [skip, skip + count) in key order; count 0 is all of them. With `like`,
			// only the rows that have the same key as that one.
			using Fetch = std::function<std::vector<std::string>(idx_t skip, idx_t count, const std::string *like)>;
			// A row's key, such that keys sort as SAP sorts them.
			using KeyOf = std::function<std::string(const std::string &row)>;

			struct Limits {
				idx_t page_rows = 0;
				idx_t max_rows = 0;       // 0: no limit
				idx_t max_call_rows = 0;  // the most rows of one key; 0: no limit
				// Whether `fetch` can ask for the rows of one key; if not, there are no
				// pages: the rows are read in a single call, in key order.
				bool can_filter = true;
			};

			// Without `key_of` the rows have no key: they are read in a single call.
			RfcWholeRowPager(std::string table_name, Fetch fetch, KeyOf key_of, Limits limits);

			// Goes on behind the first `rows` rows, which were read another way and have a key
			// each of their own; `key` is the last one's. Before the first Next().
			void ResumeAfter(idx_t rows, const std::string &key);

			// The next rows; empty at the end.
			std::vector<std::string> Next();

		private:
			std::vector<std::string> ReadPage();
			// The same as ReadAtOnce, behind the rows returned before; for a key that
			// cannot be filtered.
			std::vector<std::string> ReadRestAtOnce();
			// All rows, or all that have the key of `like`; no more than MAX_ROWS still allows.
			std::vector<std::string> ReadAtOnce(const std::string *like = nullptr);
			void GoOnAt(idx_t row, const std::string &key);

			std::string table_name;
			Fetch fetch;
			KeyOf key_of;
			Limits limits;
			idx_t returned = 0;
			bool finished = false;
			// Where the next page starts, the highest key returned, and how many rows up to
			// that key are at the front of the page because its start had to be rounded down.
			idx_t offset = 0;
			std::string done_key;
			bool has_done_key = false;
			idx_t overlap = 0;
	};

	// RfcWholeRowPager over RFC_READ_TABLE, into DuckDB chunks.
	class RfcWholeRowReader
	{
		public:
			// The most rows of one key, or without a key, that are read in one call unless
			// fetch_size allows more.
			static constexpr idx_t MAX_CALL_ROWS = RfcReadColumnStateMachine::DEFAULT_READ_TABLE_BATCH_BUDGET;

			// A reader for these columns, or nullptr and why not: some rows fit neither
			// output of the function.
			static duckdb::unique_ptr<RfcWholeRowReader> Create(RfcReadTableBindData &bind_data,
			                                                    const vector<column_t> &column_ids,
			                                                    std::string &why_not);

			// Goes on behind `row_count` rows that column reads returned; `key` is the last
			// one's (GetChunkKeys). False if this reader does not return rows in key order.
			bool ResumeAfter(idx_t row_count, const std::string &key);

			// The next chunk; empty at the end.
			void Next(DataChunk &output);

			// Asks SAP for one row, to find out whether it sorts the table. If not, the bind
			// data's IsSortRefused is set.
			static void ProbeSort(RfcReadTableBindData &bind_data);

			// The key of one row, as the column reads spell it; empty behind the last row.
			static std::string KeyAt(RfcReadTableBindData &bind_data, idx_t row);

		private:
			struct Field {
				std::string name;
				RfcType type;
			};

			explicit RfcWholeRowReader(RfcReadTableBindData &bind_data) : bind_data(bind_data) { }
			// The column that is cheapest to read when only the number of rows matters.
			static idx_t CountedColumn(RfcReadTableBindData &bind_data);
			std::vector<std::string> Fetch(idx_t skip, idx_t count, const std::string *like);
			std::vector<std::string> Call(std::vector<Value> &args);
			// The keys at the front of a row, or of what GetChunkKeys returned, so that they
			// sort as SAP sorts them.
			std::string SortKey(const std::string &row) const;
			std::string KeyFilter(const std::string &row) const;

			RfcReadTableBindData &bind_data;
			// The key fields, then the projected columns that are not among them.
			std::vector<Field> fields;
			idx_t key_count = 0;
			// The field each output column shows; DConstants::INVALID_INDEX for the row id.
			std::vector<idx_t> output_fields;
			// Read through RfcExtendedOutput, or DATA.
			bool extended = false;
			// SAP returns the rows in key order, so they can be read in pages.
			bool sorted = false;
			duckdb::unique_ptr<RfcWholeRowPager> pager;
			std::vector<std::string> rows;
			idx_t next_row = 0;
	};

} // namespace duckdb
