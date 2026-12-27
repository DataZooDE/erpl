#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb.hpp"
#include "duckdb_compat.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <limits>
#include <mutex>
#include <optional>
#include <thread>
#include <condition_variable>
#include <vector>

#include "sap_rfc.hpp"
#include "scanner_read_table.hpp"
#include "erpl_rfc_extension.hpp"

using namespace duckdb;

namespace duckdb {
struct RfcReadTableRowSkipsTestAccess {
	static void SetupSingleColumn(RfcReadTableBindData &bind, const std::string &col_name) {
		bind.column_names = {col_name};
		bind.column_types = {RfcType::FromTypeName("CHAR", 10, 0)};
		bind.column_widths = {10};
		bind.projected_to_rfc_column = {0};
		bind.align_rows = false;
	}

	// `count` projected columns, so a step has that many column reads to run.
	static void SetupColumns(RfcReadTableBindData &bind, idx_t count) {
		bind.column_names.clear();
		bind.column_types.clear();
		bind.column_widths.clear();
		bind.projected_to_rfc_column.clear();
		for (idx_t i = 0; i < count; i++) {
			bind.column_names.push_back("C" + std::to_string(i));
			bind.column_types.push_back(RfcType::FromTypeName("CHAR", 10, 0));
			bind.column_widths.push_back(10);
			bind.projected_to_rfc_column.push_back(i);
		}
		bind.align_rows = false;
	}

	// A table with these key fields and columns, read by a system that has ET_DATA.
	using Fields = std::vector<std::pair<std::string, RfcType>>;
	// Every field is 10 wide, unless `key_width` says how wide the keys are together.
	static void SetupTable(RfcReadTableBindData &bind, const Fields &keys, const Fields &columns,
	                       unsigned int key_width = 0) {
		auto desc = std::make_shared<ReadTableFunctionDescriptor>();
		desc->function_name = "RFC_READ_TABLE";
		desc->result_path = "/DATA";
		desc->supports_et_data_switch = true;
		desc->settable_params = {"DELIMITER"};
		bind.read_table_descriptor = desc;
		bind.align_key_fields.clear();
		bind.align_key_types.clear();
		bind.align_key_width = 0;
		for (auto &key : keys) {
			bind.align_key_fields.push_back(key.first);
			bind.align_key_types.push_back(key.second);
			bind.align_key_width += 11;
		}
		if (key_width) {
			bind.align_key_width = key_width + 1;
		}
		bind.column_names.clear();
		bind.column_types.clear();
		bind.column_widths.clear();
		for (auto &column : columns) {
			bind.column_names.push_back(column.first);
			bind.column_types.push_back(column.second);
			bind.column_widths.push_back(10);
		}
		bind.column_state_machines = bind.CreateWindowStateMachines();
	}

	static void Select(RfcReadTableBindData &bind) {
		duckdb::vector<column_t> ids;
		for (idx_t i = 0; i < bind.column_names.size(); i++) {
			ids.push_back(i);
		}
		bind.ActivateColumns(ids);
	}

	static unsigned int BatchSize(RfcReadTableBindData &bind, idx_t partitions) {
		bind.partition_count = partitions;
		bind.column_state_machines = bind.CreateWindowStateMachines();
		for (idx_t i = 0; i < bind.column_state_machines.size(); i++) {
			bind.column_state_machines[i].SetActive(i);
		}
		bind.ResolveEffectiveMaxBatchSize();
		return bind.effective_max_batch_size;
	}

	static void ReadColumnByColumn(RfcReadTableBindData &bind) {
		bind.column_state_machines = bind.CreateWindowStateMachines();
		bind.SetWholeRows(false);
	}

	static void AlignByKey(RfcReadTableBindData &bind) {
		bind.align_key_fields = {"TABNAME"};
		bind.align_key_types = {RfcType::FromTypeName("CHAR", 10, 0)};
		bind.align_rows = true;
	}

	static std::vector<Value> BuildArgsWithContext(ClientContext &context,
	                                               RfcReadColumnStateMachine &sm,
	                                               const ReadTableFunctionDescriptor &desc,
	                                               const std::string &delimiter = "",
	                                               bool use_et_data = false) {
		auto &scheduler = TaskScheduler::GetScheduler(context);
		TaskExecutor executor(scheduler);
		Vector dummy_vec(LogicalType::VARCHAR);
		RfcReadColumnTask task(&sm, executor, dummy_vec);
		return task.CreateFunctionArguments(desc, delimiter, use_et_data);
	}
};
} // namespace duckdb

namespace {

constexpr idx_t kInt32Max = static_cast<idx_t>(std::numeric_limits<int32_t>::max());

ReadTableFunctionDescriptor MakeStandardReadTableDesc() {
	ReadTableFunctionDescriptor desc;
	desc.function_name = "RFC_READ_TABLE";
	desc.result_path = "/DATA";
	desc.has_fields = true;
	desc.settable_params = {"QUERY_TABLE", "FIELDS", "OPTIONS", "ROWSKIPS", "ROWCOUNT", "GET_SORTED", "DELIMITER"};
	return desc;
}

int32_t FindInt32Arg(const std::vector<Value> &args, const std::string &key) {
	for (const auto &entry : args) {
		if (entry.type().id() != LogicalTypeId::STRUCT) {
			continue;
		}
		auto &children = StructValue::GetChildren(entry);
		auto &struct_types = StructType::GetChildTypes(entry.type());
		for (idx_t i = 0; i < struct_types.size(); i++) {
			if (struct_types[i].first == key) {
				return children[i].GetValue<int32_t>();
			}
		}
	}
	FAIL("Argument '" << key << "' not found in RFC function args");
	return -1;
}

struct SimulatedCall {
	int32_t rowskips = 0;
	int32_t rowcount = 0;
	unsigned int returned = 0;
};

struct SimulationResult {
	std::vector<idx_t> emitted_rows;
	std::vector<SimulatedCall> calls;
};

// Drives RfcReadColumnStateMachine end-to-end against an in-memory synthetic table of
// `table_rows` rows (0, 1, ..., table_rows - 1), recording every (ROWSKIPS, ROWCOUNT)
// sent to SAP and checking SAP's strict ROWSKIPS % ROWCOUNT == 0 server rule.
SimulationResult SimulateSerialScan(idx_t table_rows, idx_t rowskips, unsigned int limit,
                                    unsigned int max_batch_size = RfcReadColumnStateMachine::MAX_BATCH_SIZE) {
	SimulationResult out;
	auto plan = RfcReadColumnStateMachine::PlanInitialSkip(rowskips, limit, max_batch_size);
	RfcReadColumnStateMachine sm(/*bind_data=*/nullptr, /*column_idx=*/0, limit);
	sm.SetWindow(plan.aligned_skip, plan.batch_size, limit, plan.head_discard,
	             /*allow_warmup=*/true, max_batch_size);

	int guard_steps = 0;
	while (!sm.Finished()) {
		REQUIRE(++guard_steps < 10000);
		auto req = sm.NextRfcBatchRequest("TEST_TAB");
		REQUIRE(req.rowcount > 0);
		REQUIRE(req.rowskips >= 0);
		// SAP RFC_READ_TABLE hard invariant: ROWSKIPS MOD ROWCOUNT = 0.
		REQUIRE((req.rowskips % req.rowcount) == 0);

		idx_t start = static_cast<idx_t>(req.rowskips);
		unsigned int returned = 0;
		if (start < table_rows) {
			idx_t avail = table_rows - start;
			returned = static_cast<unsigned int>(std::min<idx_t>(avail, static_cast<idx_t>(req.rowcount)));
		}
		out.calls.push_back({req.rowskips, req.rowcount, returned});
		sm.ApplyExtractedBatch(returned, static_cast<unsigned int>(req.rowcount));

		// Drain emitted DuckDB chunks from this batch.
		while (!sm.Finished()) {
			idx_t b_start = 0, b_end = 0;
			if (!sm.NextEmitRange(b_start, b_end)) {
				sm.AdvanceEmittedChunk(0);
				break;
			}
			for (idx_t i = b_start; i < b_end; i++) {
				out.emitted_rows.push_back(start + i);
			}
			sm.AdvanceEmittedChunk(static_cast<unsigned int>(b_end - b_start));
			if (sm.GetCardinality() == 0) {
				break;
			}
			// If no pending records remain in this batch, break to next EXTRACT.
			idx_t next_start = 0, next_end = 0;
			if (!sm.Finished() && !sm.NextEmitRange(next_start, next_end)) {
				break;
			}
		}
	}
	return out;
}

std::vector<idx_t> ExpectedRange(idx_t table_rows, idx_t rowskips, unsigned int limit) {
	std::vector<idx_t> expected;
	if (rowskips >= table_rows) {
		return expected;
	}
	idx_t end = table_rows;
	if (limit > 0 && rowskips + limit < end) {
		end = rowskips + limit;
	}
	for (idx_t i = rowskips; i < end; i++) {
		expected.push_back(i);
	}
	return expected;
}

SimulationResult SimulatePartitionedScan(idx_t table_rows, idx_t rowskips, unsigned int limit,
                                         unsigned int partitions, idx_t main_batch_size,
                                         idx_t window_size = 0) {
	idx_t effective_batch = main_batch_size;
	if (rowskips > 0 && limit > 0 && limit < effective_batch) {
		effective_batch = limit;
	}
	if (window_size == 0) {
		window_size = effective_batch;
	}
	RfcRowWindowScheduler scheduler(window_size, effective_batch, limit, rowskips);

	std::mutex lock;
	SimulationResult out;

	auto worker = [&]() {
		while (true) {
			RfcRowWindowScheduler::WindowClaim claim;
			auto res = scheduler.Claim(claim);
			REQUIRE(res != RfcRowWindowScheduler::ClaimResult::ADDRESS_LIMIT);
			if (res != RfcRowWindowScheduler::ClaimResult::CLAIMED) {
				return;
			}
			RfcReadColumnStateMachine sm(/*bind_data=*/nullptr, /*column_idx=*/0,
			                             static_cast<unsigned int>(claim.count));
			sm.SetWindow(claim.offset, static_cast<unsigned int>(claim.batch_size),
			             static_cast<unsigned int>(claim.count),
			             static_cast<unsigned int>(claim.head_discard),
			             claim.allow_warmup,
			             static_cast<unsigned int>(scheduler.BatchSize()));

			std::vector<idx_t> local_rows;
			std::vector<SimulatedCall> local_calls;
			int guard_steps = 0;
			while (!sm.Finished()) {
				REQUIRE(++guard_steps < 10000);
				auto req = sm.NextRfcBatchRequest("TEST_TAB");
				REQUIRE(req.rowcount > 0);
				REQUIRE(req.rowskips >= 0);
				REQUIRE((req.rowskips % req.rowcount) == 0);

				idx_t start = static_cast<idx_t>(req.rowskips);
				unsigned int returned = 0;
				if (start < table_rows) {
					idx_t avail = table_rows - start;
					returned = static_cast<unsigned int>(std::min<idx_t>(avail, static_cast<idx_t>(req.rowcount)));
				}
				local_calls.push_back({req.rowskips, req.rowcount, returned});
				sm.ApplyExtractedBatch(returned, static_cast<unsigned int>(req.rowcount));

				while (!sm.Finished()) {
					idx_t b_start = 0, b_end = 0;
					if (!sm.NextEmitRange(b_start, b_end)) {
						sm.AdvanceEmittedChunk(0);
						break;
					}
					for (idx_t i = b_start; i < b_end; i++) {
						local_rows.push_back(start + i);
					}
					sm.AdvanceEmittedChunk(static_cast<unsigned int>(b_end - b_start));
					idx_t next_start = 0, next_end = 0;
					if (!sm.Finished() && !sm.NextEmitRange(next_start, next_end)) {
						break;
					}
				}
			}

			if (sm.GetTotalRows() < claim.count) {
				scheduler.ReportExhausted();
			}

			std::lock_guard<std::mutex> g(lock);
			out.emitted_rows.insert(out.emitted_rows.end(), local_rows.begin(), local_rows.end());
			out.calls.insert(out.calls.end(), local_calls.begin(), local_calls.end());
		}
	};

	std::vector<std::thread> threads;
	for (unsigned int i = 0; i < partitions; i++) {
		threads.emplace_back(worker);
	}
	for (auto &t : threads) {
		t.join();
	}
	std::sort(out.emitted_rows.begin(), out.emitted_rows.end());
	return out;
}

} // namespace

// ---------------------------------------------------------------------------
// 1. Named parameter registration & bind-data validation
// ---------------------------------------------------------------------------

TEST_CASE("sap_read_table exposes optional ROWSKIPS UINTEGER named parameter",
          "[erpl_rfc][rowskips]") {
	auto fn = CreateRfcReadTableScanFunction();
	auto params = duckdb_compat::NamedParameterTypes(fn);
	auto it = std::find_if(params.begin(), params.end(), [](const auto &kv) {
		return StringUtil::CIEquals(kv.first, "ROWSKIPS");
	});
	REQUIRE(it != params.end());
	REQUIRE(it->second.id() == LogicalTypeId::UINTEGER);
}

TEST_CASE("RfcReadTableBindData::SetRowSkips enforces INT32_MAX ceiling",
          "[erpl_rfc][rowskips]") {
	DuckDB db(nullptr);
	Connection con(db);
	ReadTableFunctionOptions opts;
	RfcReadTableBindData bind_data("SFLIGHT", 0, 0, opts, &DefaultRfcConnectionFactory, *con.context);

	REQUIRE(bind_data.GetRowSkips() == 0u);
	REQUIRE_NOTHROW(bind_data.SetRowSkips(0));
	REQUIRE_NOTHROW(bind_data.SetRowSkips(100));
	REQUIRE(bind_data.GetRowSkips() == 100u);
	REQUIRE_NOTHROW(bind_data.SetRowSkips(static_cast<unsigned int>(kInt32Max)));
	REQUIRE(bind_data.GetRowSkips() == static_cast<unsigned int>(kInt32Max));

	REQUIRE_THROWS_AS(bind_data.SetRowSkips(static_cast<unsigned int>(kInt32Max) + 1u), InvalidInputException);
	REQUIRE_THROWS_AS(bind_data.SetRowSkips(std::numeric_limits<unsigned int>::max()), InvalidInputException);
}

// ---------------------------------------------------------------------------
// 2. PlanInitialSkip invariants
// ---------------------------------------------------------------------------

TEST_CASE("PlanInitialSkip preserves existing behavior when ROWSKIPS == 0",
          "[erpl_rfc][rowskips]") {
	using SM = RfcReadColumnStateMachine;

	auto p0 = SM::PlanInitialSkip(0, 0);
	REQUIRE(p0.aligned_skip == 0);
	REQUIRE(p0.batch_size == STANDARD_VECTOR_SIZE);
	REQUIRE(p0.head_discard == 0);

	auto p10 = SM::PlanInitialSkip(0, 10);
	REQUIRE(p10.aligned_skip == 0);
	REQUIRE(p10.batch_size == 10u);
	REQUIRE(p10.head_discard == 0);

	auto pmax = SM::PlanInitialSkip(0, SM::MAX_BATCH_SIZE);
	REQUIRE(pmax.aligned_skip == 0);
	REQUIRE(pmax.batch_size == SM::MAX_BATCH_SIZE);
	REQUIRE(pmax.head_discard == 0);

	auto pover = SM::PlanInitialSkip(0, SM::MAX_BATCH_SIZE + 1);
	REQUIRE(pover.aligned_skip == 0);
	REQUIRE(pover.batch_size == STANDARD_VECTOR_SIZE);
	REQUIRE(pover.head_discard == 0);
}

TEST_CASE("PlanInitialSkip sends real server-side ROWSKIPS > 0 and satisfies ROWSKIPS % ROWCOUNT == 0",
          "[erpl_rfc][rowskips]") {
	using SM = RfcReadColumnStateMachine;

	// Exact multiple: ROWSKIPS=100, MAX_ROWS=10 MUST send ROWSKIPS=100, ROWCOUNT=10 (not aligned_skip=0!)
	{
		auto p = SM::PlanInitialSkip(100, 10);
		REQUIRE(p.aligned_skip == 100);
		REQUIRE(p.batch_size == 10u);
		REQUIRE(p.head_discard == 0u);
		REQUIRE(p.aligned_skip % p.batch_size == 0);
	}

	// Non-multiple: ROWSKIPS=105, MAX_ROWS=10 -> aligned_skip=100, batch=10, head_discard=5
	{
		auto p = SM::PlanInitialSkip(105, 10);
		REQUIRE(p.aligned_skip == 100);
		REQUIRE(p.batch_size == 10u);
		REQUIRE(p.head_discard == 5u);
		REQUIRE(p.aligned_skip % p.batch_size == 0);
	}

	// Small skip without MAX_ROWS: ROWSKIPS=100, MAX_ROWS=0 -> must still push ROWSKIPS=100!
	{
		auto p = SM::PlanInitialSkip(100, 0);
		REQUIRE(p.aligned_skip == 100);
		REQUIRE(p.batch_size == 100u);
		REQUIRE(p.head_discard == 0u);
		REQUIRE(p.aligned_skip % p.batch_size == 0);
	}

	// Large skip with small MAX_ROWS: ROWSKIPS=5000, MAX_ROWS=10 -> ROWSKIPS=5000, ROWCOUNT=10
	{
		auto p = SM::PlanInitialSkip(5000, 10);
		REQUIRE(p.aligned_skip == 5000);
		REQUIRE(p.batch_size == 10u);
		REQUIRE(p.head_discard == 0u);
	}

	// Sweep a wide variety of (rowskips, limit, max_batch) combinations.
	for (idx_t skip : {idx_t(1), idx_t(7), idx_t(10), idx_t(100), idx_t(105), idx_t(107),
	                   idx_t(2048), idx_t(5000), idx_t(5003), idx_t(100000), kInt32Max}) {
		for (unsigned int lim : {0u, 1u, 5u, 10u, 100u, 2048u, 50000u}) {
			for (unsigned int cap : {2048u, 8192u, SM::MAX_BATCH_SIZE}) {
				auto p = SM::PlanInitialSkip(skip, lim, cap);
				REQUIRE(p.batch_size >= 1u);
				REQUIRE(p.batch_size <= cap);
				REQUIRE(p.aligned_skip > 0);
				REQUIRE(p.aligned_skip <= kInt32Max);
				REQUIRE((p.aligned_skip % p.batch_size) == 0);
				REQUIRE(p.aligned_skip + p.head_discard == skip);
				REQUIRE(p.head_discard < p.batch_size);
			}
		}
	}

	// INT32_MAX overflow guard
	REQUIRE_THROWS_AS(SM::PlanInitialSkip(kInt32Max + 1, 0), InvalidInputException);
	REQUIRE_THROWS_AS(SM::PlanInitialSkip(kInt32Max + 1, 10), InvalidInputException);
}

// ---------------------------------------------------------------------------
// 3. Actual RFC argument list emitted by RfcReadColumnTask::CreateFunctionArguments
// ---------------------------------------------------------------------------

TEST_CASE("CreateFunctionArguments sends aligned ROWSKIPS > 0 and ROWCOUNT to the RFC layer",
          "[erpl_rfc][rowskips]") {
	DuckDB db(nullptr);
	Connection con(db);
	ReadTableFunctionOptions opts;
	RfcReadTableBindData bind_data("DD02L", 0, 10, opts, &DefaultRfcConnectionFactory, *con.context);
	RfcReadTableRowSkipsTestAccess::SetupSingleColumn(bind_data, "TABNAME");
	auto desc = MakeStandardReadTableDesc();

	SECTION("ROWSKIPS=100, MAX_ROWS=10 sends ROWSKIPS=100, ROWCOUNT=10") {
		auto plan = RfcReadColumnStateMachine::PlanInitialSkip(100, 10);
		RfcReadColumnStateMachine sm(&bind_data, 0, 10);
		sm.SetWindow(plan.aligned_skip, plan.batch_size, 10, plan.head_discard, true);

		auto args = RfcReadTableRowSkipsTestAccess::BuildArgsWithContext(*con.context, sm, desc);
		auto sent_skip = FindInt32Arg(args, "ROWSKIPS");
		auto sent_count = FindInt32Arg(args, "ROWCOUNT");
		REQUIRE(sent_skip == 100);
		REQUIRE(sent_count == 10);
		REQUIRE((sent_skip % sent_count) == 0);
	}

	SECTION("a MAX_ROWS read that carries the key sees the row behind the last one") {
		RfcReadTableRowSkipsTestAccess::AlignByKey(bind_data);
		RfcReadColumnStateMachine sm(&bind_data, 0, 10);
		// The first batch of a serial scan: its size is not pinned.
		auto args = RfcReadTableRowSkipsTestAccess::BuildArgsWithContext(*con.context, sm, desc);
		REQUIRE(FindInt32Arg(args, "ROWSKIPS") == 0);
		REQUIRE(FindInt32Arg(args, "ROWCOUNT") == 11);

		// 11 rows from SAP, 10 returned, and the scan is over.
		sm.ApplyExtractedBatch(11, 11);
		REQUIRE(sm.EndRow() == 11);
		idx_t start = 0, end = 0;
		REQUIRE(sm.NextEmitRange(start, end));
		REQUIRE(end - start == 10);
		sm.AdvanceEmittedChunk(10);
		REQUIRE(sm.Finished());

		// Elsewhere SAP would refuse the extra row: ROWSKIPS has to be a multiple.
		RfcReadColumnStateMachine later(&bind_data, 0, 10);
		later.SetWindow(100, 10, 10, 0, true);
		args = RfcReadTableRowSkipsTestAccess::BuildArgsWithContext(*con.context, later, desc);
		REQUIRE(FindInt32Arg(args, "ROWCOUNT") == 10);
		// And a window's size is pinned.
		RfcReadColumnStateMachine window(&bind_data, 0, 10);
		window.SetWindow(0, 10, 10);
		args = RfcReadTableRowSkipsTestAccess::BuildArgsWithContext(*con.context, window, desc);
		REQUIRE(FindInt32Arg(args, "ROWCOUNT") == 10);
	}

	SECTION("ROWSKIPS=105, MAX_ROWS=10 sends aligned calls (100, 10) then (110, 5)") {
		auto plan = RfcReadColumnStateMachine::PlanInitialSkip(105, 10);
		RfcReadColumnStateMachine sm(&bind_data, 0, 10);
		sm.SetWindow(plan.aligned_skip, plan.batch_size, 10, plan.head_discard, true);

		// First call
		auto args1 = RfcReadTableRowSkipsTestAccess::BuildArgsWithContext(*con.context, sm, desc);
		auto skip1 = FindInt32Arg(args1, "ROWSKIPS");
		auto count1 = FindInt32Arg(args1, "ROWCOUNT");
		REQUIRE(skip1 == 100);
		REQUIRE(count1 == 10);
		REQUIRE((skip1 % count1) == 0);

		// Simulate SAP returning 10 rows -> 5 discarded, 5 emitted
		sm.ApplyExtractedBatch(10, 10);
		idx_t bs = 0, be = 0;
		REQUIRE(sm.NextEmitRange(bs, be));
		REQUIRE(bs == 5);
		REQUIRE(be == 10);
		sm.AdvanceEmittedChunk(5);

		// Second call
		auto args2 = RfcReadTableRowSkipsTestAccess::BuildArgsWithContext(*con.context, sm, desc);
		auto skip2 = FindInt32Arg(args2, "ROWSKIPS");
		auto count2 = FindInt32Arg(args2, "ROWCOUNT");
		REQUIRE(skip2 == 110);
		REQUIRE(count2 > 0);
		REQUIRE((skip2 % count2) == 0);
	}

	SECTION("INT32_MAX overflow during execution is rejected loudly by CreateFunctionArguments") {
		auto plan = RfcReadColumnStateMachine::PlanInitialSkip(kInt32Max, 10);
		RfcReadColumnStateMachine sm(&bind_data, 0, 10);
		sm.SetWindow(plan.aligned_skip, plan.batch_size, 10, plan.head_discard, true);

		// First call at 2147483640 is legal
		auto args1 = RfcReadTableRowSkipsTestAccess::BuildArgsWithContext(*con.context, sm, desc);
		REQUIRE(FindInt32Arg(args1, "ROWSKIPS") == 2147483640);
		REQUIRE(FindInt32Arg(args1, "ROWCOUNT") == 10);

		// Simulate SAP returning 10 rows -> 7 discarded, 3 emitted; next offset is 2147483650 > INT32_MAX
		sm.ApplyExtractedBatch(10, 10);
		sm.AdvanceEmittedChunk(3);

		REQUIRE_THROWS_WITH(
		    RfcReadTableRowSkipsTestAccess::BuildArgsWithContext(*con.context, sm, desc),
		    Catch::Contains("32-bit integer"));
	}
}

// ---------------------------------------------------------------------------
// 4. End-to-end serial state-machine simulations
// ---------------------------------------------------------------------------

TEST_CASE("Serial state machine handles ROWSKIPS=0, exact, non-multiple, warmup, and past EOF",
          "[erpl_rfc][rowskips]") {
	SECTION("ROWSKIPS=0 unchanged") {
		auto r = SimulateSerialScan(/*table_rows=*/5000, /*rowskips=*/0, /*limit=*/0);
		REQUIRE(r.emitted_rows == ExpectedRange(5000, 0, 0));
		REQUIRE(r.calls.front().rowskips == 0);
	}

	SECTION("Exact multiple ROWSKIPS=100, MAX_ROWS=10") {
		auto r = SimulateSerialScan(/*table_rows=*/500, /*rowskips=*/100, /*limit=*/10);
		REQUIRE(r.emitted_rows == ExpectedRange(500, 100, 10));
		REQUIRE(r.calls.size() == 1);
		REQUIRE(r.calls[0].rowskips == 100);
		REQUIRE(r.calls[0].rowcount == 10);
	}

	SECTION("Non-multiple ROWSKIPS=105, MAX_ROWS=10") {
		auto r = SimulateSerialScan(/*table_rows=*/500, /*rowskips=*/105, /*limit=*/10);
		REQUIRE(r.emitted_rows == ExpectedRange(500, 105, 10));
		REQUIRE(r.calls.size() == 2);
		REQUIRE(r.calls[0].rowskips == 100);
		REQUIRE(r.calls[0].rowcount == 10);
		REQUIRE(r.calls[1].rowskips == 110);
		REQUIRE(r.calls[1].rowcount == 5);
	}

	SECTION("Non-multiple prime-tail ROWSKIPS=107, MAX_ROWS=10 over-fetches safely and clips") {
		auto r = SimulateSerialScan(/*table_rows=*/500, /*rowskips=*/107, /*limit=*/10);
		REQUIRE(r.emitted_rows == ExpectedRange(500, 107, 10));
		REQUIRE(r.calls.size() == 2);
		REQUIRE(r.calls[0].rowskips == 100);
		REQUIRE(r.calls[0].rowcount == 10);
		REQUIRE(r.calls[1].rowskips == 110);
		REQUIRE(r.calls[1].rowcount == 10);
	}

	SECTION("Small skip with large table warms up cleanly instead of stalling at tiny batches") {
		auto r = SimulateSerialScan(/*table_rows=*/10000, /*rowskips=*/100, /*limit=*/0);
		REQUIRE(r.emitted_rows == ExpectedRange(10000, 100, 0));
		REQUIRE(r.calls.front().rowskips == 100);
		REQUIRE(r.calls.size() < 20);
	}

	SECTION("Small skip with large MAX_ROWS warms up cleanly") {
		auto r = SimulateSerialScan(/*table_rows=*/10000, /*rowskips=*/5, /*limit=*/5000);
		REQUIRE(r.emitted_rows == ExpectedRange(10000, 5, 5000));
		REQUIRE(r.calls.front().rowskips == 5);
		REQUIRE(r.calls.size() < 25);
	}

	SECTION("Large skip >= STANDARD_VECTOR_SIZE with head_discard spanning multi-chunk batch") {
		auto r = SimulateSerialScan(/*table_rows=*/25000, /*rowskips=*/10000, /*limit=*/0);
		REQUIRE(r.emitted_rows == ExpectedRange(25000, 10000, 0));
		REQUIRE(r.calls.front().rowskips > 0);
	}

	SECTION("ROWSKIPS past EOF returns 0 rows cleanly") {
		// Table ends inside head_discard window (100..102 < 105)
		{
			auto r = SimulateSerialScan(/*table_rows=*/103, /*rowskips=*/105, /*limit=*/10);
			REQUIRE(r.emitted_rows.empty());
			REQUIRE(r.calls.size() == 1);
			REQUIRE(r.calls[0].rowskips == 100);
		}
		// Table ends right at ROWSKIPS
		{
			auto r = SimulateSerialScan(/*table_rows=*/105, /*rowskips=*/105, /*limit=*/10);
			REQUIRE(r.emitted_rows.empty());
		}
		// Table ends far before aligned_skip
		{
			auto r = SimulateSerialScan(/*table_rows=*/50, /*rowskips=*/105, /*limit=*/10);
			REQUIRE(r.emitted_rows.empty());
		}
		// Empty table
		{
			auto r = SimulateSerialScan(/*table_rows=*/0, /*rowskips=*/100, /*limit=*/0);
			REQUIRE(r.emitted_rows.empty());
		}
	}

	SECTION("Partial tail when fewer than MAX_ROWS remain after ROWSKIPS") {
		// Ends inside first batch after head_discard
		REQUIRE(SimulateSerialScan(108, 105, 10).emitted_rows == ExpectedRange(108, 105, 10));
		// Ends right on batch boundary (110)
		REQUIRE(SimulateSerialScan(110, 105, 10).emitted_rows == ExpectedRange(110, 105, 10));
		// Ends inside second batch (112)
		REQUIRE(SimulateSerialScan(112, 105, 10).emitted_rows == ExpectedRange(112, 105, 10));
	}
}

// ---------------------------------------------------------------------------
// 5. Partitioned scans (PARTITIONS > 1 via RfcRowWindowScheduler)
// ---------------------------------------------------------------------------

TEST_CASE("RfcRowWindowScheduler supports start_rowskips with alignment, concurrency, and INT32_MAX guard",
          "[erpl_rfc][rowskips][partition]") {
	SECTION("Exact multiple ROWSKIPS=100, MAX_ROWS=10, PARTITIONS=2") {
		auto r = SimulatePartitionedScan(/*table_rows=*/500, /*rowskips=*/100, /*limit=*/10,
		                                 /*partitions=*/2, /*main_batch_size=*/2048);
		REQUIRE(r.emitted_rows == ExpectedRange(500, 100, 10));
		REQUIRE_FALSE(r.calls.empty());
		for (auto &c : r.calls) {
			REQUIRE(c.rowskips >= 100);
			REQUIRE((c.rowskips % c.rowcount) == 0);
		}
	}

	SECTION("Non-multiple ROWSKIPS=105, MAX_ROWS=10, PARTITIONS=2") {
		auto r = SimulatePartitionedScan(/*table_rows=*/500, /*rowskips=*/105, /*limit=*/10,
		                                 /*partitions=*/2, /*main_batch_size=*/2048);
		REQUIRE(r.emitted_rows == ExpectedRange(500, 105, 10));
		REQUIRE_FALSE(r.calls.empty());
		for (auto &c : r.calls) {
			REQUIRE(c.rowskips >= 100);
			REQUIRE((c.rowskips % c.rowcount) == 0);
		}
	}

	SECTION("Small skip with unlimited MAX_ROWS uses bridge window + full parallel windows") {
		auto r = SimulatePartitionedScan(/*table_rows=*/15000, /*rowskips=*/100, /*limit=*/0,
		                                 /*partitions=*/4, /*main_batch_size=*/2048);
		REQUIRE(r.emitted_rows == ExpectedRange(15000, 100, 0));
		REQUIRE_FALSE(r.calls.empty());
		bool saw_bridge = false;
		bool saw_full_window = false;
		for (auto &c : r.calls) {
			REQUIRE(c.rowskips > 0);
			REQUIRE((c.rowskips % c.rowcount) == 0);
			if (c.rowskips == 100) {
				saw_bridge = true;
			}
			if (c.rowskips >= 2048 && c.rowcount == 2048) {
				saw_full_window = true;
			}
		}
		REQUIRE(saw_bridge);
		REQUIRE(saw_full_window);
	}

	SECTION("Large non-aligned skip across 8 workers with MAX_ROWS produces exact disjoint cover") {
		auto r = SimulatePartitionedScan(/*table_rows=*/50000, /*rowskips=*/5005, /*limit=*/15000,
		                                 /*partitions=*/8, /*main_batch_size=*/2048, /*window_size=*/4096);
		REQUIRE(r.emitted_rows == ExpectedRange(50000, 5005, 15000));
		for (auto &c : r.calls) {
			REQUIRE(c.rowskips >= 4096);
			REQUIRE((c.rowskips % c.rowcount) == 0);
		}
	}

	SECTION("ROWSKIPS past EOF under PARTITIONS=4 returns 0 rows cleanly") {
		REQUIRE(SimulatePartitionedScan(103, 105, 10, 4, 2048).emitted_rows.empty());
		REQUIRE(SimulatePartitionedScan(50, 105, 0, 4, 2048).emitted_rows.empty());
	}

	SECTION("INT32_MAX ceiling guard in RfcRowWindowScheduler") {
		// start_rowskips > INT32_MAX refuses immediately with ADDRESS_LIMIT
		{
			RfcRowWindowScheduler sched(2048, 2048, 0, kInt32Max + 1);
			RfcRowWindowScheduler::WindowClaim c;
			REQUIRE(sched.Claim(c) == RfcRowWindowScheduler::ClaimResult::ADDRESS_LIMIT);
			REQUIRE(sched.Claim(c) == RfcRowWindowScheduler::ClaimResult::EXHAUSTED);
		}

		// Bounded scan ending at or past INT32_MAX finishes with EXHAUSTED once covered
		{
			RfcRowWindowScheduler sched(10, 10, /*max_rows=*/10, /*start_rowskips=*/kInt32Max - 7);
			RfcRowWindowScheduler::WindowClaim c;
			REQUIRE(sched.Claim(c) == RfcRowWindowScheduler::ClaimResult::CLAIMED);
			REQUIRE(c.offset == 2147483640);
			REQUIRE(c.head_discard == 0);
			REQUIRE(c.count == 10);
			// Next claim starts at 2147483650 == raw_end -> EXHAUSTED, not ADDRESS_LIMIT
			REQUIRE(sched.Claim(c) == RfcRowWindowScheduler::ClaimResult::EXHAUSTED);
		}

		// Unbounded scan starting at INT32_MAX hands out final legal window then ADDRESS_LIMIT
		{
			RfcRowWindowScheduler sched(2048, 2048, /*max_rows=*/0, /*start_rowskips=*/kInt32Max);
			RfcRowWindowScheduler::WindowClaim c;
			REQUIRE(sched.Claim(c) == RfcRowWindowScheduler::ClaimResult::CLAIMED);
			REQUIRE(c.offset == 2147481600);
			REQUIRE(c.head_discard == 2047);
			REQUIRE(c.count == 1);
			REQUIRE(sched.Claim(c) == RfcRowWindowScheduler::ClaimResult::ADDRESS_LIMIT);
		}
	}
}

// ---------------------------------------------------------------------------
// How many RFC calls a step has in flight
// ---------------------------------------------------------------------------

namespace {

std::mutex g_calls_lock;
std::condition_variable g_call_arrived;
int g_calls_in_flight = 0;
int g_calls_peak = 0;
int g_calls_expected = 0;

// Stands for SAP: every column read asks for its connection first. It stays long
// enough for every read that runs at the same time to arrive, then fails.
std::shared_ptr<RfcConnection> CountingConnectionFactory(ClientContext &) {
	std::unique_lock<std::mutex> lock(g_calls_lock);
	auto now = ++g_calls_in_flight;
	g_calls_peak = std::max(g_calls_peak, now);
	g_call_arrived.notify_all();
	// Stay until the reads that are expected at the same time are all here: however
	// slow the machine, up to a timeout that only a test that fails runs into.
	if (!g_call_arrived.wait_for(lock, std::chrono::seconds(20), [] { return g_calls_peak >= g_calls_expected; })) {
		g_calls_expected = 0;
		g_call_arrived.notify_all();
	}
	// And a moment longer, for one too many to show up.
	g_call_arrived.wait_for(lock, std::chrono::milliseconds(200), [] { return g_calls_peak > g_calls_expected; });
	--g_calls_in_flight;
	throw InvalidInputException("no SAP here");
}

// The number of column reads of a 12-column scan that run at the same time.
int PeakCalls(Connection &con, int expected, std::optional<unsigned int> threads = std::nullopt) {
	RfcReadTableBindData bind("T", 0, 0, ReadTableFunctionOptions {}, &CountingConnectionFactory, *con.context);
	if (threads) {
		bind.SetThreads(*threads);
	}
	RfcReadTableRowSkipsTestAccess::SetupColumns(bind, 12);
	auto machines = bind.CreateWindowStateMachines();
	for (idx_t i = 0; i < machines.size(); i++) {
		machines[i].SetActive(i);
	}
	DataChunk chunk;
	chunk.Initialize(Allocator::DefaultAllocator(), vector<LogicalType>(12, LogicalType::VARCHAR));
	{
		std::lock_guard<std::mutex> lock(g_calls_lock);
		g_calls_peak = 0;
		g_calls_expected = expected;
	}
	REQUIRE_THROWS(bind.Step(*con.context, chunk, machines));
	return g_calls_peak;
}

void RunSql(Connection &con, const std::string &sql) {
	auto result = con.Query(sql);
	INFO(result->ToString());
	REQUIRE_FALSE(result->HasError());
}

} // namespace

TEST_CASE("a scan has at most 4 column reads in flight unless told otherwise", "[erpl_rfc][threads]") {
	DuckDB db(nullptr);
	db.LoadStaticExtension<ErplRfcExtension>();
	Connection con(db);
	// More workers than columns: only erpl holds the reads back.
	RunSql(con, "SET threads = 16");

	REQUIRE(PeakCalls(con, 4) == 4);
	// THREADS of the query, which wins over the setting.
	REQUIRE(PeakCalls(con, 6, 6) == 6);

	RunSql(con, "SET erpl_rfc_max_threads = 2");
	REQUIRE(PeakCalls(con, 2) == 2);
	REQUIRE(PeakCalls(con, 6, 6) == 6);

	RunSql(con, "SET erpl_rfc_max_threads = 8");
	REQUIRE(PeakCalls(con, 8) == 8);
	REQUIRE(PeakCalls(con, 3, 3) == 3);

	// 0: one call per column.
	RunSql(con, "SET erpl_rfc_max_threads = 0");
	REQUIRE(PeakCalls(con, 12) == 12);

	RunSql(con, "RESET erpl_rfc_max_threads");
	REQUIRE(PeakCalls(con, 4) == 4);
	// THREADS = 0 removes the limit for one query.
	REQUIRE(PeakCalls(con, 12, 0) == 12);
	Value shown;
	REQUIRE(static_cast<bool>(con.context->TryGetCurrentSetting("erpl_rfc_max_threads", shown)));
	REQUIRE(shown.GetValue<unsigned int>() == 4);
}

TEST_CASE("the limit holds for the workers of a partitioned scan", "[erpl_rfc][threads]") {
	DuckDB db(nullptr);
	db.LoadStaticExtension<ErplRfcExtension>();
	Connection con(db);
	// A worker reads one column at a time: as many workers as calls in flight.
	auto workers = [&](idx_t partitions, std::optional<unsigned int> threads) {
		RfcReadTableBindData bind("T", 0, 0, ReadTableFunctionOptions {}, &CountingConnectionFactory,
		                          *con.context);
		if (threads) {
			bind.SetThreads(*threads);
		}
		return bind.ConcurrentCalls(*con.context, partitions);
	};
	REQUIRE(workers(8, std::nullopt) == 4);
	REQUIRE(workers(2, std::nullopt) == 2);
	REQUIRE(workers(8, 6) == 6);
	REQUIRE(workers(8, 0) == 8);
	RunSql(con, "SET erpl_rfc_max_threads = 1");
	REQUIRE(workers(8, std::nullopt) == 1);
}

TEST_CASE("a column with a conversion exit never turns row alignment off silently", "[erpl_rfc][read_table_func]") {
	DuckDB db(nullptr);
	db.LoadStaticExtension<ErplRfcExtension>();
	Connection con(db);
	RfcReadTableBindData bind("T", 0, 0, ReadTableFunctionOptions {}, &DefaultRfcConnectionFactory, *con.context);
	using Access = RfcReadTableRowSkipsTestAccess;
	auto text = RfcType::FromTypeName("CHAR", 10, 0);
	auto raw = RfcType::FromTypeName("RAW", 16, 0);
	auto number = RfcType::FromTypeName("INT4", 10, 0);
	auto converted = number;
	converted.SetConversionExit();

	SECTION("a text key: the column with the exit comes from DATA, the RAW column from ET_DATA") {
		Access::SetupTable(bind, {{"ID", text}}, {{"ID", text}, {"DURATION", converted}, {"HASH", raw}});
		Access::Select(bind);
		REQUIRE(bind.AlignsRows());
		REQUIRE(bind.ReadsExtended(0));
		REQUIRE_FALSE(bind.ReadsExtended(1));
		REQUIRE(bind.ReadsExtended(2));
		// The next execution of the same bound plan may read other columns.
		Access::SetupTable(bind, {{"ID", text}}, {{"ID", text}, {"DURATION", number}, {"HASH", raw}});
		Access::Select(bind);
		REQUIRE(bind.ReadsExtended(1));
	}
	SECTION("a key with the exit is matched in DATA where DATA carries every column") {
		Access::SetupTable(bind, {{"DURATION", converted}}, {{"DURATION", converted}, {"NAME", text}});
		Access::Select(bind);
		REQUIRE(bind.AlignsRows());
		REQUIRE_FALSE(bind.ReadsExtended(1));
	}
	SECTION("a key with the exit and a column only ET_DATA carries: an error that names the key") {
		Access::SetupTable(bind, {{"DURATION", converted}}, {{"NAME", text}, {"HASH", raw}});
		REQUIRE_THROWS_WITH(Access::Select(bind), Catch::Matchers::Contains("key column 'DURATION'") &&
		                                              Catch::Matchers::Contains("conversion exit"));
	}
	SECTION("a key DATA spells differently: an error that names both columns") {
		auto packed = RfcType::FromTypeName("DEC", 10, 0);
		Access::SetupTable(bind, {{"AMOUNT", packed}}, {{"DURATION", converted}, {"HASH", raw}});
		REQUIRE_THROWS_WITH(Access::Select(bind), Catch::Matchers::Contains("'DURATION'") &&
		                                              Catch::Matchers::Contains("key column 'AMOUNT'"));
	}
}

TEST_CASE("one column next to a conversion exit needs no matching", "[erpl_rfc][read_table_func]") {
	DuckDB db(nullptr);
	db.LoadStaticExtension<ErplRfcExtension>();
	Connection con(db);
	RfcReadTableBindData bind("T", 0, 0, ReadTableFunctionOptions {}, &DefaultRfcConnectionFactory, *con.context);
	using Access = RfcReadTableRowSkipsTestAccess;
	auto text = RfcType::FromTypeName("CHAR", 10, 0);
	auto raw = RfcType::FromTypeName("RAW", 16, 0);
	auto converted = RfcType::FromTypeName("INT4", 10, 0);
	converted.SetConversionExit();

	SECTION("a key too wide to stand next to the column in DATA") {
		Access::SetupTable(bind, {{"LONG", RfcType::FromTypeName("CHAR", 505, 0)}}, {{"DURATION", converted}}, 505);
		REQUIRE_NOTHROW(Access::Select(bind));
		REQUIRE_FALSE(bind.AlignsRows());
		REQUIRE_FALSE(bind.ReadsExtended(0));
	}
	SECTION("a key with the exit and one RAW column") {
		Access::SetupTable(bind, {{"DURATION", converted}}, {{"HASH", raw}});
		REQUIRE_NOTHROW(Access::Select(bind));
		REQUIRE_FALSE(bind.AlignsRows());
		REQUIRE_FALSE(bind.ReadsExtended(0));
	}
	SECTION("a key DATA spells differently and a column too wide for DATA next to it") {
		auto packed = RfcType::FromTypeName("DEC", 10, 0);
		Access::SetupTable(bind, {{"AMOUNT", packed}}, {{"DURATION", converted}}, 505);
		REQUIRE_NOTHROW(Access::Select(bind));
		REQUIRE_FALSE(bind.AlignsRows());
	}
	SECTION("two columns and a key too wide for DATA: erpl's error, not SAP's") {
		Access::SetupTable(bind, {{"LONG", RfcType::FromTypeName("CHAR", 505, 0)}},
		                   {{"DURATION", converted}, {"NAME", text}}, 505);
		REQUIRE_THROWS_WITH(Access::Select(bind), Catch::Matchers::Contains("'DURATION'") &&
		                                              Catch::Matchers::Contains("512 characters"));
	}
}

TEST_CASE("a plain FLTP next to a converted column is cut where the key cannot match the outputs",
          "[erpl_rfc][read_table_func]") {
	DuckDB db(nullptr);
	db.LoadStaticExtension<ErplRfcExtension>();
	Connection con(db);
	RfcReadTableBindData bind("T", 0, 0, ReadTableFunctionOptions {}, &DefaultRfcConnectionFactory, *con.context);
	using Access = RfcReadTableRowSkipsTestAccess;
	auto converted = RfcType::FromTypeName("INT4", 10, 0);
	converted.SetConversionExit();
	auto number = RfcType::FromTypeName("FLTP", 16, 16);

	Access::SetupTable(bind, {{"N", RfcType::FromTypeName("INT4", 10, 0)}},
	                   {{"DURATION", converted}, {"VALUE", number}});
	Access::Select(bind);
	REQUIRE(bind.AlignsRows());
	REQUIRE_FALSE(bind.ReadsExtended(1));
	// With a text key the FLTP comes whole from ET_DATA, and whole rows cannot take over.
	Access::SetupTable(bind, {{"ID", RfcType::FromTypeName("CHAR", 10, 0)}},
	                   {{"DURATION", converted}, {"VALUE", number}});
	Access::Select(bind);
	REQUIRE(bind.ReadsExtended(1));
	REQUIRE(bind.ReadsMixed());
}

TEST_CASE("the fetch budget is shared by the workers that run", "[erpl_rfc][threads]") {
	DuckDB db(nullptr);
	db.LoadStaticExtension<ErplRfcExtension>();
	Connection con(db);
	RfcReadTableBindData bind("T", 0, 0, ReadTableFunctionOptions {}, &DefaultRfcConnectionFactory, *con.context);
	RfcReadTableRowSkipsTestAccess::SetupColumns(bind, 16);
	bind.SetThreads(4);
	// 16 partitions, 4 workers: each has the batch 4 partitions would have.
	REQUIRE(RfcReadTableRowSkipsTestAccess::BatchSize(bind, 16) ==
	        RfcReadTableRowSkipsTestAccess::BatchSize(bind, 4));
}

TEST_CASE("a partitioned scan starts no more workers than calls may be in flight", "[erpl_rfc][threads]") {
	DuckDB db(nullptr);
	db.LoadStaticExtension<ErplRfcExtension>();
	Connection con(db);
	auto function = CreateRfcReadTableScanFunction();
	auto workers = [&](unsigned int partitions) {
		RfcReadTableBindData bind("T", 0, 0, ReadTableFunctionOptions {}, &DefaultRfcConnectionFactory, *con.context);
		RfcReadTableRowSkipsTestAccess::SetupColumns(bind, 1);
		RfcReadTableRowSkipsTestAccess::ReadColumnByColumn(bind);
		bind.SetPartitionCount(partitions);
		duckdb::vector<column_t> column_ids {0};
		duckdb::vector<idx_t> projection_ids;
		TableFunctionInitInput input(&bind, column_ids, projection_ids, nullptr);
		idx_t result = 0;
		con.context->RunFunctionInTransaction(
		    [&] { result = function.init_global(*con.context, input)->MaxThreads(); });
		return result;
	};
	REQUIRE(workers(8) == 4);
	REQUIRE(workers(2) == 2);
	RunSql(con, "SET erpl_rfc_max_threads = 1");
	REQUIRE(workers(8) == 1);
}
