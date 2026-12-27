#pragma once
#include "duckdb/planner/table_filter.hpp"

#include <set>
#include <atomic>
#include <mutex>
#include <optional>
#include <thread>

#include "duckdb.hpp"
#include "duckdb/parallel/base_pipeline_event.hpp"
#include "duckdb/parallel/task_executor.hpp"
#include "sap_rfc_api.hpp"

#include "sap_function.hpp"
#include "duckdb_compat.hpp"

namespace duckdb 
{
	string RfcFunctionDesc(ClientContext &context, const FunctionParameters &parameters);

	// Toggle for caching one RFC connection + function descriptor per
	// RfcReadColumnStateMachine across all batches of a scan.  Default true.
	// Wired to the `erpl_rfc_persistent_connections` extension option.
	void SetRfcPersistentConnections(bool enabled);
	bool GetRfcPersistentConnections();

	// Upper bound on the number of persistent RFC connections that may be
	// cached concurrently within one process.  Wide-table scans have more
	// columns than realistic SAP-side resources can serve in parallel
	// (CPIC default 200, gateway max_conn ~500, DWP pool, HANA worker
	// limits), so state machines beyond this cap fall back to per-batch
	// open/close.  Wired to the `erpl_rfc_max_persistent_connections`
	// extension option.
	void SetRfcMaxPersistentConnections(unsigned int n);
	unsigned int GetRfcMaxPersistentConnections();

	// Concurrent-row budget for sap_read_table: caps (projected columns x
	// batch_size) to bound the SAP SDK result buffer on wide scans (#69).
	// Wired to the `erpl_rfc_read_table_batch_budget` extension option.
	void SetRfcReadTableBatchBudget(unsigned int n);
	unsigned int GetRfcReadTableBatchBudget();

	//struct RfcReadTableGlobalState; // forward declaration
	//struct RfcReadTableLocalState; // forward declaration
	class RfcReadColumnStateMachine; // forward declaration
	class RfcReadColumnTask; // forward declaration

	typedef std::shared_ptr<RfcConnection> (* RfcConnectionFactory_t)(ClientContext &context);
	std::shared_ptr<RfcConnection> DefaultRfcConnectionFactory(ClientContext &context);

	void SetRfcPushdownFilters(bool enabled);
	bool GetRfcPushdownFilters();

	// How many RFC calls one scan has in flight unless THREADS or erpl_rfc_max_threads say
	// otherwise. Every call holds a dialog work process of the SAP system while it runs:
	// one call per column of a wide table took all of them and hung the system.
	inline constexpr unsigned int DEFAULT_RFC_MAX_THREADS = 4;

	void SetRfcPartitions(idx_t n);
	idx_t GetRfcPartitions();
	void SetRfcPartitionWindowRows(idx_t n);
	idx_t GetRfcPartitionWindowRows();

	// Hands out disjoint row windows to the workers of a partitioned sap_read_table
	// scan.  Kept free of any RFC dependency on purpose: this is the code that loses
	// or duplicates rows if it is wrong, and the equivalent logic in erpl_odp could
	// only be exercised through a live connection -- which is why an observed
	// under-count there went unexplained.
	//
	// Two SAP-side rules shape it, both verified against the trial:
	//   * RFC_READ_TABLE rejects ROWSKIPS % ROWCOUNT != 0 outright, so every offset
	//     handed out is a multiple of the batch size.
	//   * A read at or past the end returns zero rows rather than erroring, so a
	//     short read is how a worker discovers the table is exhausted.
	struct RfcReadSkipPlan {
		idx_t aligned_skip = 0;
		unsigned int batch_size = STANDARD_VECTOR_SIZE;
		unsigned int head_discard = 0;
	};

	struct RfcReadBatchRequest {
		int32_t rowskips = 0;
		int32_t rowcount = 0;
	};

	class RfcRowWindowScheduler
	{
		public:
			struct WindowClaim {
				idx_t offset = 0;
				idx_t count = 0;
				idx_t batch_size = 0;
				idx_t head_discard = 0;
				bool allow_warmup = false;
			};

			// window_size is rounded up to a multiple of batch_size so that every
			// offset stays batch-aligned.  max_rows == 0 means "no limit".
			RfcRowWindowScheduler(idx_t window_size, idx_t batch_size, idx_t max_rows,
			                      idx_t start_rowskips = 0);

			// Claims the next window.  `count` is the LOGICAL row count for the window,
			// which may be smaller than the window size when MAX_ROWS clips it; the
			// caller still asks SAP for whole batches and clips locally, because
			// ROWCOUNT must stay batch-aligned.
			//
			// EXHAUSTED and ADDRESS_LIMIT must NOT be collapsed into one "false".  A
			// worker retires on an empty chunk, and DuckDB reads an empty chunk as
			// end-of-scan -- so returning the same answer for both would turn the
			// ROWSKIPS ceiling into a silently truncated result, which is exactly what
			// the ceiling exists to prevent.
			enum class ClaimResult { CLAIMED, EXHAUSTED, ADDRESS_LIMIT };
			ClaimResult Claim(WindowClaim &claim);
			ClaimResult Claim(idx_t &offset, idx_t &count);

			// Called by a worker that read fewer rows than it asked for.  Prevents
			// NEW claims only -- a worker already holding a window must always be
			// allowed to finish it, which is exactly the invariant erpl_odp broke.
			void ReportExhausted();

			bool IsExhausted() const;
			idx_t BatchSize() const { return batch_size; }
			idx_t WindowSize() const { return window_size; }

		private:
			idx_t window_size;
			idx_t batch_size;
			idx_t max_rows;
			idx_t start_rowskips = 0;
			bool start_overflow = false;
			bool has_raw_end = false;
			idx_t raw_end = 0;
			WindowClaim initial_claim;
			std::atomic<bool> initial_window_pending{false};
			std::atomic<idx_t> next_offset{0};
			std::atomic<bool> exhausted{false};
	};

	inline constexpr const char *kDefaultReadTableDelimiter = "~";

	// Row alignment across the per-column reads of one sap_read_table scan.
	//
	// sap_read_table reads every projected column in its own RFC call and zips the
	// results by position. Position is the same row in every call only if every call
	// returns the same rows in the same order -- not guaranteed by a reader without
	// GET_SORTED (HANA returns rows in any order), nor when the table changes between
	// the calls (another session inserting, deleting or updating rows). So when two or
	// more columns are read, every call also asks for the table's key fields; each
	// batch is put into key order, and every output chunk must carry the same keys in
	// every column before it is emitted. A disagreement fails the scan; it never
	// stitches values of different rows together.
	//
	// All of this needs the key to identify a row. The DDIC key does not always: BW
	// declares one for the active table of some DataStore objects (non-cumulative key
	// figures) without enforcing it, and a view can declare any field a key. Two rows
	// with the same key can come back in a different order in every call, and equal keys
	// cannot show it. That is wrong for a single column too: a page that ends between
	// the two loses one and repeats the other. So a repeated key ends the column reads,
	// and the rows are read whole instead (RfcWholeRowReader), or the scan fails.
	struct RfcReadRowAlignment {
		// The permutation that puts `keys` into ascending order (stable). The identity
		// -- and no sort -- when they already are, which is the GET_SORTED case.
		static std::vector<unsigned int> KeyOrder(const std::vector<std::string> &keys);
		// Index of the first row whose key differs, or DConstants::INVALID_INDEX when the
		// two sequences are identical (sizes included).
		static idx_t FirstMismatch(const std::vector<std::string> &a, const std::vector<std::string> &b);
		// The first position in `order` (as KeyOrder returns it) whose key repeats the one
		// before it, or DConstants::INVALID_INDEX when every key is there once.
		static idx_t FirstDuplicate(const std::vector<std::string> &keys, const std::vector<unsigned int> &order);
		// The error a scan raises when the key does not identify a row.
		static std::string DuplicateKeyMessage(const std::string &table_name, const std::string &key);
		// The error a scan raises when its column reads disagree.
		static std::string MismatchMessage(const std::string &table_name, idx_t row,
		                                   const std::string &key_a, const std::string &key_b);
		static std::string CardinalityMessage(const std::string &table_name, unsigned int rows_a,
		                                      unsigned int rows_b);
		// The most characters a row of DATA has.
		static constexpr unsigned int MAX_DATA_WIDTH = 512;
	};

	// Where the reader put each of `names` in its fixed-width result row: offset and length
	// in characters, as FIELDS of the executed call reports them.
	std::vector<std::pair<unsigned int, unsigned int>> ReadFieldSlices(RfcInvocation &invocation,
	                                                                   const std::vector<std::string> &names,
	                                                                   const std::string &table_name);
	// Whether a failed call is worth another attempt: the connection was lost.
	bool IsRetryableRfcError(const std::string &error_message);
	// Whether SAP refused to sort a view by its key (GET_SORTED). ABAP's ORDER BY PRIMARY KEY
	// has rules a view's key need not follow, and a view without a key never does.
	bool IsSortRefusedError(const std::string &error_message);

	std::string SanitizeForErrorMessage(const std::string &input, size_t max_len = 32);
	void ValidateReadTableFunctionName(const std::string &name);
	std::string NormalizeAndValidateReadTableFunctionName(const std::string &input);
	void ValidateReadTableDelimiter(const std::string &delimiter);

	struct ReadTableFunctionOptions {
		std::string function_name = "RFC_READ_TABLE";
		std::string delimiter;
		std::string function_source = "default";
		std::string delimiter_source = "default";
		bool explicitly_set = false;

		bool AllowsFallback() const {
			return !explicitly_set && function_name == "RFC_READ_TABLE";
		}
	};

	ReadTableFunctionOptions ResolveReadTableFunctionOptions(
		ClientContext &context,
		const duckdb_compat::BindNamedParameters *named_params = nullptr,
		const std::string &secret_name = "",
		const std::string &attach_override_function = "",
		const std::string &attach_override_delimiter = "");

	// Marked contract: ReadTableFunctionDescriptor is consumed cross-repository
	// by erpl_bics (RfcReadTableHelper) and erpl_odp.
	struct ReadTableFunctionDescriptor {
		std::string function_name;
		std::string result_path; // e.g. "/DATA", "/TBLOUT512", "/ET_DATA"
		bool has_fields = false; // Note: FIELDS may appear as RFC_EXPORT or RFC_TABLES depending on function module
		bool supports_et_data = false;
		bool supports_et_data_switch = false;
		std::string contract_error;
		// Includes all non-RFC_EXPORT parameters (RFC_IMPORT, RFC_CHANGING, RFC_TABLES)
		// that can be supplied during a read call (e.g. QUERY_TABLE, FIELDS, OPTIONS, DELIMITER).
		std::set<std::string> settable_params;

		bool HasParam(const std::string &param_name) const {
			return settable_params.find(param_name) != settable_params.end();
		}

		bool IsValidContract() const {
			return contract_error.empty() && !result_path.empty() && HasParam("FIELDS") && HasParam("QUERY_TABLE");
		}

		void ValidateContract(const std::string &source = "") const;

		static ReadTableFunctionDescriptor Inspect(std::shared_ptr<RfcConnection> connection, const std::string &function_name);
	};

	struct ReadCallPlan {
		std::string function_name;
		std::string data_path;
		std::string delimiter;
		bool use_et_data = false;
	};

	// RFC_READ_TABLE's second output, ET_DATA (USE_ET_DATA_4_RETURN, SAP Note 2246160).
	//
	// DATA is one fixed-width line per row and gives RAW(n) only n characters, half of
	// its 2n hex digits: a GUID arrives as its first 8 bytes. That is a wrong value, and
	// as a key it no longer tells rows apart. ET_DATA carries every byte. Its rows are
	// joined by a separator instead of padded, and numbers follow the SAP user's
	// notation (3132 is '3.132'), so it is used only where DATA cannot carry the row:
	// RAW and STRING fields, signed integers, FLTP, and rows of more than 512 characters.
	//
	// Signed integers: DATA gives INT2 5, INT4 10 and INT8 19 characters and puts the sign
	// at the END, so a negative number with all its digits arrives as '*47483648-'.
	// FLTP: DATA rounds a double to nine digits, without any sign of it.
	struct RfcExtendedOutput {
		// Joins the fields of a row. A control character, because CHAR data can hold any
		// printable one; ReadTable's configured delimiter is for the reader's DATA.
		static constexpr const char *SEPARATOR = "\x1f";
		// Whether this reader has the switch. Readers whose only output is ET_DATA or a
		// TBLOUTxxxx have none and are read as before.
		static bool IsAvailable(const ReadTableFunctionDescriptor &desc);
		// Whether a cell of this type can be read back from ET_DATA whatever notation the
		// SAP user has. Not DECFLOAT ('1.234' is 1234 or 1.234) nor UTCLONG (date format),
		// nor an integer or FLTP with a conversion exit: the server writes those with the
		// exit (SDURA turns 361 into '6:01'). FLTP's decimal sign is the user's, with one
		// digit before it.
		static bool Carries(const RfcType &type);
		// An integer or FLTP with a conversion exit: ET_DATA has what the exit makes of
		// it, DATA what is stored. No other type is affected.
		static bool ShowsConverted(const RfcType &type);
		// Whether a key field of this type has the same text in DATA and in ET_DATA, so
		// rows of the two can be matched.
		static bool SpellsKeyAsData(const RfcType &type);
		// Whether DATA can hand out a wrong or unreadable value for this type, so that a
		// scan with such a column takes ET_DATA where it can.
		static bool CutInData(const RfcType &type);
		// The cell as DATA would spell it, for ConvertCsvValue.
		static std::string CellText(const RfcType &type, const std::string &cell);
		// The cell as part of a row's key: numbers in numeric order.
		static std::string KeyText(const RfcType &type, const std::string &cell);
		// Appends the cell's part to a row's key. False for a number DATA cut: rows then
		// keep SAP's order, so no further part may be appended.
		static bool AppendKey(std::string &key, const RfcType &type, const std::string &cell);
		// The same for SortText, the order of whole rows.
		static bool AppendSortKey(std::string &key, const RfcType &type, const std::string &cell);
		// Whether DATA cut this number ('*47483648-'), or the cell is the key part that
		// KeyText makes of one.
		static bool IsCutNumber(const RfcType &type, const std::string &cell);
		// The cell so that text order is the order SAP sorts by, negative numbers included,
		// and so that DATA's and ET_DATA's spelling of a value are the same.
		static std::string SortText(const RfcType &type, const std::string &cell);
		// The cell as an ABAP literal for OPTIONS; empty when no filter can name it.
		// Whether FilterLiteral writes values of this type at all: not FLTP, for one.
		static bool CanFilter(const RfcType &type);
		static std::string FilterLiteral(const RfcType &type, const std::string &cell);
		// Splits a row into exactly `field_count` cells; false when it has more or fewer.
		// With `first_takes_rest`, separators there are too many of belong to the first cell.
		static bool Split(const std::string &row, idx_t field_count, std::vector<std::string> &cells,
		                  bool first_takes_rest = false);
		// The error when it cannot be split.
		static std::string SeparatorMessage(const std::string &table_name);
		// The error for a reader that returns no ET_DATA although rows are in DATA.
		static std::string IgnoredSwitchMessage(const std::string &table_name, const std::string &function_name);
	};

	// `extended`: this scan reads every column through RfcExtendedOutput.
	ReadCallPlan PlanReadCall(
		const ReadTableFunctionDescriptor &desc,
		const RfcType &rfc_type,
		const std::string &configured_delimiter,
		const std::string &col_name = "",
		const std::string &table_name = "",
		const std::string &function_source = "",
		bool extended = false);

	class RfcReadTableBindData : public TableFunctionData
    {
		public: 
			static constexpr idx_t MAX_OPTION_LEN = 70;
			// Budget for the whole generated pushdown clause.  The OPTIONS table holds
			// 512 lines, but spending all of it on one predicate risks tripping ABAP's
			// own dynamic-WHERE limits, and a pathological IN list is never worth it --
			// pushing nothing is always correct, just slower.
			static constexpr idx_t MAX_PUSHDOWN_CLAUSE_LEN = 4000;

			RfcReadTableBindData(std::string table_name, 
								 int max_read_threads,
								 unsigned int limit, 
								 const ReadTableFunctionOptions &function_options,
								 RfcConnectionFactory_t connection_factory, 
								 ClientContext &context);

			void PrepareForExecution(ClientContext &context);
			void InitOptionsFromWhereClause(std::string &where_clause);
			void AddOptionsFromWhereClause(std::string &where_clause);
			void InitAndVerifyFields(std::vector<std::string> req_fields);
			
			void ActivateColumns(vector<column_t> &column_ids);
			void AddOptionsFromFilters(duckdb::optional_ptr<duckdb::TableFilterSet> filters);

			std::vector<std::string> GetRfcColumnNames();
			duckdb::vector<Value> GetRfcColumnName(unsigned int column_idx);
			// The FIELDS of one column's read: the column, then -- when `with_keys` --
			// the key fields the rows are aligned by (the column itself only once).
			duckdb::vector<Value> GetRfcReadFields(unsigned int column_idx, bool with_keys);
			// Whether this execution's column reads carry the key fields and are aligned by
			// them (see RfcReadRowAlignment and ActivateColumns): all or none of the columns.
			bool AlignsRows() const { return align_rows; }
			const std::vector<std::string> &GetAlignKeyFields() const { return align_key_fields; }
			const std::vector<RfcType> &GetAlignKeyTypes() const { return align_key_types; }
			// The key fields' summed width plus one delimiter each.
			unsigned int GetAlignKeyWidth() const { return align_key_width; }
			unsigned int GetColumnWidth(unsigned int column_idx) const { return column_widths[column_idx]; }
			// Whether this execution reads its rows through RfcExtendedOutput.
			bool ReadsExtended() const { return extended_rows; }
			// The same for one column: one that ET_DATA would show converted stays on DATA.
			// Whether some columns come from DATA and others from RfcExtendedOutput.
			bool ReadsMixed() const { return !data_columns.empty(); }
			bool ReadsExtended(idx_t column_idx) const { return extended_rows && !data_columns.count(column_idx); }
			// Fails the scan if the active, key-aligned machines' last chunks do not
			// carry the same keys in the same order.
			void VerifyRowAlignment(std::vector<RfcReadColumnStateMachine> &machines);
			std::string GetProjectedColumnName(unsigned int projected_column_idx);
			std::vector<LogicalType> GetReturnTypes();
			RfcType GetColumnType(unsigned int column_idx);
			duckdb::vector<Value> GetOptions();
			std::shared_ptr<RfcConnection> OpenNewConnection();
			std::string GetReadTableFunctionName();
			std::string GetReadTableDelimiter();
			std::shared_ptr<const ReadTableFunctionDescriptor> GetReadTableDescriptor() const;
			bool AllowsFallback() const { return allow_fallback; }
			const std::string &GetReadTableFunctionSource() const { return read_table_function_source; }
			const std::string &GetReadTableDelimiterSource() const { return read_table_delimiter_source; }
			bool SupportsEtDataSwitch(std::shared_ptr<RfcConnection> connection);
			bool TrySelectFallbackReadTableFunction(std::shared_ptr<RfcConnection> connection);
			void EnsureReadTableDescriptor(std::shared_ptr<RfcConnection> connection);
			bool ReadTableHasParam(const std::string &param_name);
			
			// The machine set is passed in rather than read from bind data. DuckDB
			// shares bind data across executions of one bound plan, so state machines
			// living there make a second scan resume from an exhausted cursor and
			// return nothing -- silently. The partitioned path already owned its
			// machines per worker; these overloads let the serial path own them per
			// execution, in the global state.
			bool HasMoreResults(std::vector<RfcReadColumnStateMachine> &machines);
			void Step(ClientContext &context, DataChunk &output,
			          std::vector<RfcReadColumnStateMachine> &machines);
			bool AreActiveStateMachineCaridnalitiesEqual(std::vector<RfcReadColumnStateMachine> &machines);
			unsigned int FirstActiveStateMachineCardinality(std::vector<RfcReadColumnStateMachine> &machines);

			// Per-scan ceiling for the warm-up batch doubling, capped so that
			// (projected columns x batch_size) stays within a fixed row budget
			// — bounds the SAP SDK result buffer on wide scans (issue #69).
			// Computed in Step() from the active column count; defaults to the
			// absolute MAX_BATCH_SIZE for narrow scans.
			unsigned int GetEffectiveMaxBatchSize() const { return effective_max_batch_size; }

			std::string ToString();
			double GetProgress();

		public:
			std::string table_name;
			std::vector<std::string> options;
			unsigned int limit = 0;
			// The query's THREADS; 0 for no limit. Unset: erpl_rfc_max_threads.
			void SetThreads(unsigned int n) { threads = n; }
			// How many of `wanted` RFC calls this scan may have in flight at once.
			idx_t ConcurrentCalls(ClientContext &context, idx_t wanted) const;

			void SetSecretName(const std::string &name) { secret_name = name; }
			const std::string &GetSecretName() const { return secret_name; }

			// Persistent-connection budget shared across all state machines
			// of this scan.  Each state machine that wants to cache a
			// connection calls TryReservePersistentSlot() once on first use;
			// success means it can keep a persistent connection, failure
			// means it must use per-batch open/close.  Slots are NOT
			// released until the bind data dies (the connections live for
			// the whole scan), so the counter is monotonically increasing.
			bool TryReservePersistentSlot();
			void ReleasePersistentSlot();
			void ResetPersistentSlots();

			// Resolve the SAP credentials ONCE per execution and reuse them.
			// OpenNewConnection used to re-resolve the DuckDB secret on every open, so a
			// scan that opens a connection per window could silently move to a different
			// system mid-query if the secret was replaced underneath it.
			void PinAuthParams(ClientContext &context);

		private:
			friend struct RfcReadTableFilterTestAccess;
			friend struct RfcReadTableRowSkipsTestAccess;
			std::string read_table_function;
			std::string read_table_delimiter;
			std::string read_table_function_source = "default";
			std::string read_table_delimiter_source = "default";
			bool allow_fallback = true;
			std::shared_ptr<const ReadTableFunctionDescriptor> read_table_descriptor;

			std::string secret_name;
			RfcConnectionFactory_t connection_factory;
			ClientContext &client_context;
			// Set by PinAuthParams() at init-global; read by OpenNewConnection().
			std::shared_ptr<RfcAuthParams> pinned_auth;
			std::mutex pinned_auth_lock;
			std::vector<std::string> column_names;
			std::vector<RfcType> column_types;
			// Output width of each column (max of DDIC LENG and OUTPUTLEN).
			std::vector<unsigned int> column_widths;
			// The table's key fields without the client, and their summed width plus one
			// delimiter each. Empty: the table has no key and rows cannot be aligned.
			std::vector<std::string> align_key_fields;
			std::vector<RfcType> align_key_types;
			unsigned int align_key_width = 0;
			// Per execution (ActivateColumns): every column read carries the key.
			bool align_rows = false;
			// Per execution: the aligned rows need RfcExtendedOutput.
			bool extended_rows = false;
			// Per execution: the columns read from DATA next to ones from RfcExtendedOutput.
			std::set<idx_t> data_columns;
			// Columns whose DDIC type is CLNT.  RFC_READ_TABLE's OPTIONS parser rejects
			// any clause naming the client field, so these are never pushed.
			std::set<std::string> client_columns;
			std::vector<RfcReadColumnStateMachine> column_state_machines;
			// Slots are LEASED, not consumed. The counter used to be a monotonic
			// fetch_add that never gave a slot back, and it lives on bind data -- which
			// DuckDB reuses across executions -- so a second execution of a bound plan
			// started with the budget already spent and every machine was denied a
			// persistent connection. ResetPersistentSlots() is called once per
			// execution from init-global; ReleasePersistentSlot() returns a slot when
			// its connection is dropped.
			std::atomic<unsigned int> persistent_slots_used{0};
			std::atomic<bool> sort_refused{false};
			// Filters that could not be translated into OPTIONS, keyed by projected
			// column index.  Copied because the TableFilterSet belongs to the plan.
			std::vector<std::pair<idx_t, duckdb::unique_ptr<TableFilter>>> residual_filters;
			unsigned int fetch_size_override = 0;
			// projected column index -> RFC column index, built once by
			// ActivateColumns() and read-only afterwards.  Keeps the projection
			// reachable without the state machines.
			std::vector<idx_t> projected_to_rfc_column;
			idx_t partition_count = 0;
			// Set per execution by PrepareForExecution().
			bool in_luw = false;
			// Guards the one post-bind write to the bind data: the runtime
			// RFC_READ_TABLE fallback, which reassigns read_table_function.
			mutable std::mutex fallback_selection_lock;
			bool fallback_selection_done = false;
			bool fallback_selection_succeeded = false;
			// Defaults to RfcReadColumnStateMachine::MAX_BATCH_SIZE (that class
			// is defined later in this header, so we can't name the constant
			// here); Step() overwrites this with the column-count-aware cap.
			unsigned int effective_max_batch_size = 16u * STANDARD_VECTOR_SIZE;

			std::vector<RfcReadColumnStateMachine> CreateReadColumnStateMachines();
			unsigned int NActiveStateMachines();
		public:
			static std::vector<Value> GetTableFieldMetas(std::shared_ptr<RfcConnection> connection, std::string table_name);
			static RfcType GetRfcTypeForFieldMeta(Value &DFIES_entry);
	
			static std::string TransformFilter(std::string &column_name, const TableFilter &filter);
			static std::string TransformLiteral(const Value &val);
			static std::string TransformBlob(const std::string &val);
			static std::string CreateExpression(string &column_name, const vector<unique_ptr<TableFilter>> &filters, string op);
			static std::string TransformConjunction(std::string &column_name,
			                                        const vector<unique_ptr<TableFilter>> &children,
			                                        const std::string &op);
			static std::string TransformComparision(ExpressionType type);

			// Split a generated WHERE clause into OPTIONS lines.  Never splits inside a
			// quoted literal: ABAP literals may contain spaces, so the obvious
			// "back up to the previous whitespace" rule can land in the middle of one
			// and leave an unbalanced apostrophe on both lines.
			static std::vector<std::string> ChunkWhereClause(const std::string &where_clause, idx_t max_len);

			// Apply the predicates RFC_READ_TABLE could not express.  Required, not
			// optional: filter_pushdown = true makes DuckDB drop the filter from the
			// plan, so anything the scan does not apply is simply not applied.
			void ApplyResidualFilters(ClientContext &context, DataChunk &output);

			// A fresh set of state machines carrying the current projection, for one
			// worker of a partitioned scan.  Built from the projection recorded by
			// ActivateColumns() so a worker's set matches the bind-owned one.
			std::vector<RfcReadColumnStateMachine> CreateWindowStateMachines();

			// Read one step of `machines` into `output`.  Columns are read one after
			// another rather than fanned out: a partitioned scan already has one RFC
			// call in flight per worker, and fanning out per column inside each worker
			// would multiply concurrent calls by the column count with nothing bounding
			// the product.
			void StepWindow(ClientContext &context, DataChunk &output,
			                std::vector<RfcReadColumnStateMachine> &machines);
			bool HasResidualFilters() const { return ! residual_filters.empty(); }

			// Per-scan override for the concurrent-row budget (the `fetch_size` named
			// parameter).  0 means "use the erpl_rfc_fetch_size session setting".
			void SetFetchSize(unsigned int n) { fetch_size_override = n; }

			// Row-range partitioning (opt-in).  0 or 1 means the scan runs the
			// column-parallel path unchanged.
			void SetPartitionCount(idx_t n) { partition_count = n; }
			idx_t GetPartitionCount() const {
				if (in_luw) {
					return 1;
				}
				return partition_count != 0 ? partition_count : GetRfcPartitions();
			}
			// True when this execution runs inside an explicit DuckDB transaction, i.e.
			// on the transaction's single SAP session (see sap_luw.hpp). The scan then
			// reads serially -- no row partitions, one RFC call at a time, no cached
			// per-column connections -- so every read sees that session's LUW.
			bool InLuw() const { return in_luw; }
			idx_t GetPartitionWindowRows() const;
			// Compute effective_max_batch_size from the active column count once, before
			// any worker runs.  Step() does the same for the unpartitioned path.
			void ResolveEffectiveMaxBatchSize();
			unsigned int GetLimit() const { return limit; }
			// Whether to read whole rows (RfcWholeRowReader) instead of columns; unset: only
			// where the column reads cannot be put together.
			void SetWholeRows(std::optional<bool> n) { whole_rows = n; }
			std::optional<bool> GetWholeRows() const { return whole_rows; }
			// SAP refused to sort this view, so it can only be read in one call. Stays set:
			// the view is the same in the next execution.
			void SetSortRefused() { sort_refused = true; }
			bool IsSortRefused() const { return sort_refused; }
			void SetRowSkips(unsigned int n);
			unsigned int GetRowSkips() const { return rowskips; }
			unsigned int EffectiveFetchSize() const {
				return fetch_size_override != 0 ? fetch_size_override : GetRfcReadTableBatchBudget();
			}
		private:
			unsigned int rowskips = 0;
			std::optional<bool> whole_rows;
			std::optional<unsigned int> threads;
    };

	enum class ReadTableStates {
		INIT,
		EXTRACT_FROM_SAP,
		LOAD_TO_DUCKDB,
		FINAL_LOAD_TO_DUCKDB,
		FINISHED
	};

	std::string ReadTableStatesToString(ReadTableStates &state);

	class RfcReadColumnStateMachine 
	{
		friend class RfcReadColumnTask;
		friend struct RfcReadTableRowSkipsTestAccess;

		public:
			RfcReadColumnStateMachine(RfcReadTableBindData *bind_data, idx_t column_idx, unsigned int limit);
			RfcReadColumnStateMachine(const RfcReadColumnStateMachine& other);
			~RfcReadColumnStateMachine();

			bool Active();
			void SetInactive();
			void SetActive(idx_t projected_column_idx);
			bool Finished();
			duckdb::unique_ptr<RfcReadColumnTask> CreateTaskForNextStep(duckdb::TaskExecutor &executor, duckdb::Vector &column_output);
			unsigned int GetRfcColumnIndex();
			unsigned int GetProjectedColumnIndex();
			bool IsRowIdColumnId();
			void SetRowIdColumnId();
			unsigned int GetCardinality();
			unsigned int GetTotalRows() const { return total_rows; }
			// Whether the current batch was read with the key fields, and the keys of the
			// rows the last step emitted (empty when not aligned).
			bool IsRowAligned() const { return batch_aligned; }
			const std::vector<std::string> &GetChunkKeys() const { return chunk_keys; }
			// Whether the last step failed because the key does not identify a row.
			bool HasRepeatedKey() const { return repeated_key; }
			// The rows read from SAP so far: from and up to (not including) which one, and the
			// keys of the first and the last. Empty when unknown.
			idx_t FirstRow() const { return window_offset; }
			idx_t EndRow() const { return window_offset + fetched_rows; }
			std::string FirstKey() const { return has_last_key ? first_key : std::string(); }
			std::string LastKey() const { return has_last_key ? last_key : std::string(); }
			unsigned int GetBatchCount();
			unsigned int GetDesiredBatchSize();
			std::string ToString();

			// Persistent-connection cache (issue #63 throughput follow-up).
			// Each state machine owns one RFC connection and one cached
			// RfcFunction descriptor for the duration of a scan, instead of
			// opening + logging on + RfcGetFunctionDesc'ing on every batch.
			// AcquireConnection returns the cached connection if alive, else
			// opens a fresh one via bind_data->OpenNewConnection().
			// AcquireFunction does the same for the function descriptor,
			// rebuilding it whenever the function name changes (RFC_READ_TABLE
			// fallback path) or the connection has been invalidated.
			// InvalidateCachedConnection drops both — call on any RFC error so
			// the next batch starts from a clean state.
			std::shared_ptr<RfcConnection> AcquireConnection();
			std::shared_ptr<RfcFunction> AcquireFunction(std::shared_ptr<RfcConnection> connection,
			                                             const std::string &function_name);
			void InvalidateCachedConnection();

			// True once AcquireConnection has confirmed this state machine
			// won a persistent slot from the bind-data budget.  Used by
			// ExecuteNextTableReadForColumn to decide whether to close the
			// connection at the end of a successful batch.
			// Point this state machine at one window of a partitioned scan.  The batch
			// size is pinned for the window's lifetime; see CreateFunctionArguments.
			void SetWindow(idx_t offset, unsigned int batch_size, unsigned int rows_in_window,
			               unsigned int head_discard = 0, bool allow_warmup = false,
			               unsigned int max_batch_size = 0);

			static RfcReadSkipPlan PlanInitialSkip(idx_t rowskips, unsigned int limit,
			                                       unsigned int max_batch_size = MAX_BATCH_SIZE);
			static unsigned int TrimmedActualBatchSizeForOffset(unsigned int desired, idx_t sap_offset,
			                                                    idx_t raw_remaining);
			RfcReadBatchRequest NextRfcBatchRequest(const std::string &table_name = "") const;
			void ApplyExtractedBatch(unsigned int extracted_from_sap, unsigned int actual_batch_size);
			bool NextEmitRange(idx_t &batch_start, idx_t &batch_end) const;
			void AdvanceEmittedChunk(unsigned int emitted_rows);

			bool HasApprovedPersistentSlot() const {
				return persistent_decision == PersistentDecision::APPROVED;
			}

		public:
			// Per-RFC batch size.  RFC_READ_TABLE enforces server-side that
			// ROWSKIPS must be an integer multiple of ROWCOUNT.  We start
			// each scan at a small STANDARD_VECTOR_SIZE batch and double
			// after each round-trip — but only at moments when total_rows
			// is divisible by the larger size.  That preserves the ABAP
			// invariant while keeping the first batch cheap so LIMIT N
			// queries terminate before paying for a full SDK buffer.  Cap
			// is a power-of-two so the doubling sequence reaches it cleanly.
			static constexpr unsigned int MAX_BATCH_SIZE = 16 * STANDARD_VECTOR_SIZE;

			// Default concurrent-row budget for MaxBatchSizeForColumnCount: the
			// target upper bound on (projected columns x batch_size), which
			// bounds the SAP SDK result buffer on wide scans (issue #69).
			// ~1.25M rows keeps a BSEG-shaped (~150 col) scan near an 8k batch
			// — a balance between peak memory and RFC round-trip count.
			// Overridable at runtime via erpl_rfc_read_table_batch_budget.
			static constexpr unsigned int DEFAULT_READ_TABLE_BATCH_BUDGET = 1280u * 1024u;

			// Pure helpers that encode the two ABAP-divisibility-preserving
			// rules used inside the state machine.  Exposed so they can be
			// tested without driving a live RFC scan.
			//
			//   NextDesiredBatchSize: the size to use for the *next* RFC call
			//     after a successful EXTRACT.  Doubles the current size only
			//     when total_rows is already a multiple of the larger size,
			//     so ROWSKIPS % ROWCOUNT stays valid forever.
			//
			//   TrimmedActualBatchSize: the ROWCOUNT to send when MAX_ROWS
			//     would otherwise force the final batch below desired_batch_size.
			//     Returns the desired size unchanged when trimming would
			//     produce an illegal (non-divisor) ROWCOUNT — in that case
			//     we over-fetch and rely on LoadNextBatchToDuckDBColumn() to
			//     clip the surplus client-side.
			static unsigned int NextDesiredBatchSize(unsigned int current, idx_t total_rows_after,
			                                         unsigned int max_batch_size = MAX_BATCH_SIZE);
			static unsigned int TrimmedActualBatchSize(unsigned int desired, unsigned int total_rows, unsigned int limit);

			//   MaxBatchSizeForColumnCount: the per-scan warm-up ceiling that
			//     keeps (projected columns x batch_size) within a fixed row
			//     budget, bounding the SAP SDK result buffer on wide scans
			//     (issue #69).  Returns a power of two in
			//     [STANDARD_VECTOR_SIZE, MAX_BATCH_SIZE].
			static unsigned int MaxBatchSizeForColumnCount(unsigned int num_columns,
			                                               unsigned int concurrent_row_budget = DEFAULT_READ_TABLE_BATCH_BUDGET);

		private:
			bool active = true;
			bool row_id_column_id = false;
			unsigned int desired_batch_size = STANDARD_VECTOR_SIZE;
			// Window / ROWSKIPS state.  window_offset is the aligned SAP starting
			// offset of this state machine (0 for an unskipped serial scan).
			// fixed_batch_size pins desired_batch_size so it never doubles or trims
			// (used by full-size partitioned windows).  head_discard_remaining is the
			// unaligned remainder (rowskips - aligned_skip) discarded client-side
			// before emitting rows; fetched_rows tracks all raw rows consumed from
			// SAP (including discarded head rows) so the next ROWSKIPS stays aligned.
			idx_t window_offset = 0;
			bool fixed_batch_size = false;
			idx_t fetched_rows = 0;
			unsigned int head_discard_remaining = 0;
			unsigned int batch_row_offset = 0;
			unsigned int last_actual_batch_size = 0;
			unsigned int max_warmup_batch_size = 0;
			unsigned int pending_records = 0;
			unsigned int cardinality = 0;
			unsigned int batch_count = 0;
			unsigned int duck_count = 0;
			unsigned int total_rows = 0;
			unsigned int limit;
			std::shared_ptr<RfcConnection> cached_connection;
			std::shared_ptr<RfcFunction> cached_function;
			std::string cached_function_name;
			// The SAP NW RFC SDK requires that any one RFC_CONNECTION_HANDLE
			// be used by at most one thread.  DuckDB's TaskExecutor pumps
			// tasks from a shared worker pool, so a single state machine's
			// successive batches can land on different worker threads.
			// When that happens we drop the cached handle and open a fresh
			// one on the new thread.
			std::optional<std::thread::id> cached_connection_thread;
			// Tri-state: not yet decided / approved by the bind-data budget /
			// denied by the bind-data budget.  Once approved or denied the
			// answer never flips, so we only consult
			// RfcReadTableBindData::TryReservePersistentSlot() once per
			// state machine (the bind-data counter is monotonic).
			enum class PersistentDecision { UNDECIDED, APPROVED, DENIED };
			PersistentDecision persistent_decision = PersistentDecision::UNDECIDED;

			idx_t column_idx;
			idx_t projected_column_idx = DConstants::INVALID_INDEX;

			RfcReadTableBindData *bind_data;
			ReadTableStates current_state = ReadTableStates::INIT;

			// Streaming read path (issue #69): instead of materialising the
			// whole RFC batch as a duckdb::Value tree (RfcResultSet), we keep
			// the live invocation — which owns the SDK function/result-table
			// handle — and walk its rows straight into the output Vector one
			// STANDARD_VECTOR_SIZE window at a time.  current_invocation must
			// outlive every LoadNextBatchToDuckDBColumn call for the batch, so
			// the SDK handle (and therefore current_table_handle) stays valid.
			std::shared_ptr<RfcInvocation> current_invocation = nullptr;
			RFC_TABLE_HANDLE current_table_handle = nullptr;
			unsigned int current_batch_rows = 0;
			// The single result-row field carrying the column's CSV payload
			// (e.g. "WA"), resolved per batch from the result-table metadata.
			std::shared_ptr<RfcType> wa_field_type = nullptr;
			std::string wa_field_name;
			// Row alignment (RfcReadRowAlignment). When the batch was read with the key
			// fields, the column's value and the keys are cut out of the row at the
			// offsets the reader reported in FIELDS (in characters); batch_order puts the
			// batch into key order and chunk_keys holds the keys of the rows emitted last.
			bool batch_aligned = false;
			// The aligned batch came through RfcExtendedOutput: `batch_field_count` cells per
			// row, the column's own first, instead of offsets.
			bool batch_extended = false;
			idx_t batch_field_count = 0;
			// What SAP writes for an empty text that is read alone; empty: nothing special.
			std::string empty_text;
			unsigned int value_offset = 0;
			unsigned int value_length = 0;
			std::vector<std::pair<unsigned int, unsigned int>> key_slices;
			std::vector<std::string> batch_keys;
			std::vector<unsigned int> batch_order;
			std::vector<std::string> chunk_keys;
			// The lowest key of the scan or window and the highest one so far, to notice a
			// key that repeats across a batch or window boundary. Valid when has_last_key.
			std::string first_key;
			std::string last_key;
			bool has_last_key = false;
			bool repeated_key = false;

			std::mutex thread_lock;
	};

	// Per-scan state for a partitioned read.  Holds the window scheduler; a null
	// scheduler means the scan runs the unpartitioned, column-parallel path exactly as
	// before.
	class RfcReadTableGlobalState : public duckdb::GlobalTableFunctionState
	{
		public:
			RfcReadTableGlobalState(idx_t max_threads_p,
			                        duckdb::unique_ptr<RfcRowWindowScheduler> scheduler_p)
				: max_threads(max_threads_p), scheduler(std::move(scheduler_p)) { }

			// Serial (unpartitioned) scans own their state machines here, one set per
			// EXECUTION. Global state is rebuilt for every execution of a bound plan;
			// bind data is not, which is why these cannot live there.
			std::vector<RfcReadColumnStateMachine> serial_machines;

			idx_t MaxThreads() const override { return max_threads; }
			bool IsPartitioned() const { return scheduler != nullptr; }

			idx_t max_threads;
			duckdb::unique_ptr<RfcRowWindowScheduler> scheduler;
	};

	// One worker of a partitioned scan: its own state machines, reading its own window.
	class RfcReadTableWindowState : public duckdb::LocalTableFunctionState
	{
		public:
			std::vector<RfcReadColumnStateMachine> machines;
			bool holds_window = false;
			idx_t window_rows = 0;
	};

	class RfcReadColumnTask : public duckdb::BaseExecutorTask 
	{
		friend struct RfcReadTableRowSkipsTestAccess;
		public:
			RfcReadColumnTask(RfcReadColumnStateMachine *owning_state_machine, duckdb::TaskExecutor &executor, duckdb::Vector &current_column_output);
			void ExecuteTask();
			
		private:
			unsigned int ExecuteNextTableReadForColumn();
			std::vector<Value> CreateFunctionArguments(const ReadTableFunctionDescriptor &desc, const std::string &delimiter, bool use_et_data);

			// Resolves the SDK result-table handle + its CSV-carrying field for
			// the just-executed invocation, storing them on the state machine
			// for streaming.  Returns the batch row count.  Handles the
			// /TBLOUTxxxx size-bucket fallback used by /SAPDS RFC_READ_TABLE2.
			unsigned int ResolveResultTable(std::shared_ptr<RfcInvocation> invocation, std::string data_path);
			void ResolveRowAlignment(RFC_FUNCTION_HANDLE fh, unsigned int rows);
			// Fill batch_keys from fixed-width rows / from RfcExtendedOutput rows. The former
			// returns whether SAP cut a RAW key field.
			bool ReadFixedWidthKeys(RFC_FUNCTION_HANDLE fh, unsigned int rows);
			void ReadExtendedKeys(unsigned int rows);
			std::vector<std::string> ReadExtendedRow(unsigned int row_number);

			unsigned int LoadNextBatchToDuckDBColumn();
			Value ParseCsvValue(const RfcType &rfc_type, const Value &orig) const;

		private:
			RfcReadColumnStateMachine *owning_state_machine;
			duckdb::Vector &current_column_output;
	};
} // namespace duckdb
