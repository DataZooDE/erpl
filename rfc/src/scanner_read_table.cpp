#include <limits>
#include <regex>
#ifdef __GLIBC__
#include <malloc.h>
#endif

#include "duckdb/parallel/pipeline.hpp"
#include "duckdb/parallel/event.hpp"

#include "scanner_read_table.hpp"
#include "duckdb_argument_helper.hpp"
#include "sap_rfc.hpp"
#include "sap_whole_rows.hpp"
#include "erpl_tracing.hpp"
#include "sap_storage.hpp"
#include "telemetry.hpp"
#include "erpl_telemetry.hpp"
#include "duckdb_compat.hpp"

namespace duckdb
{
    // One execution of sap_read_table.
    struct RfcReadTableScanState : public RfcReadTableGlobalState {
        using RfcReadTableGlobalState::RfcReadTableGlobalState;

        vector<column_t> column_ids;
        // Set: the rows are read whole, no longer column by column.
        duckdb::unique_ptr<RfcWholeRowReader> whole_rows;
        // What the column reads returned: how many rows, and the last one's key.
        idx_t rows_returned = 0;
        std::string last_key;
        // The key does not identify a row, found where only one of the rows was read.
        bool repeated_key = false;

        // Partitioned: the keys at the edges of the windows read so far, by the number of
        // the row the window starts with, or the next one would.
        std::mutex edges_lock;
        std::unordered_map<idx_t, std::string> first_keys;
        std::unordered_map<idx_t, std::string> last_keys;
    };

    static unique_ptr<FunctionData> RfcReadTableBind(ClientContext &context,
                                                     TableFunctionBindInput &input,
                                                     vector<LogicalType> &return_types,
                                                     duckdb_compat::BindNames &names)
    {
        PostHogTelemetry::Instance().RecordFunctionCall("sap_read_table");

        // Telemetry: rfc_table_read fires once per statement (bind), timing the
        // SAP metadata round-trip. Emits feature_used {feature, duration_ms} on
        // success; a failure below emits an enumerated $exception. No table name,
        // column list, FILTER/where clause or SQL is ever sent.
        erpl_telemetry::ScopedFeature feat_timer(erpl_telemetry::feature::kRfcTableRead);

        auto table_name = input.inputs[0].ToString();
        auto &named_params = input.named_parameters;
        auto limit = named_params.find("MAX_ROWS") != named_params.end()
                                    ? named_params["MAX_ROWS"].GetValue<unsigned int>()
                                    : 0;
        unsigned int rowskips = 0;
        auto rowskips_it = named_params.find("ROWSKIPS");
        if (rowskips_it != named_params.end() && !rowskips_it->second.IsNull()) {
            rowskips = rowskips_it->second.GetValue<unsigned int>();
        }
        auto where_clause = named_params.find("FILTER") != named_params.end()
                                ? named_params["FILTER"].ToString()
                                : "";
        auto secret_name = named_params.find("SECRET") != named_params.end()
                                ? named_params["SECRET"].ToString()
                                : "";
        string attach_fn, attach_del;
        if (input.info) {
            auto *injector = dynamic_cast<SapSecretInjectorInfo*>(input.info.get());
            if (injector) {
                attach_fn = injector->read_table_function;
                attach_del = injector->read_table_delimiter;
            }
        }
        auto rtf_opts = ResolveReadTableFunctionOptions(context, &named_params, secret_name, attach_fn, attach_del);

        auto fields = named_params.find("COLUMNS") != named_params.end()
                            ? ConvertListValueToVector<std::string>(named_params["COLUMNS"])
                            : std::vector<std::string>();

        // `fetch_size` is the shared name across sap_read_table, sap_odp_read_* and the
        // BICS scanners.  Each protocol keeps its own natural unit -- here it is
        // concurrent result rows, which is what bounds the SAP SDK's own buffer.
        auto fetch_size = named_params.find("FETCH_SIZE") != named_params.end()
                                ? named_params["FETCH_SIZE"].GetValue<unsigned int>()
                                : 0;

        auto bind_data = make_uniq<RfcReadTableBindData>(table_name, /*max_read_threads=*/0, limit,
                                                         rtf_opts,
                                                         &DefaultRfcConnectionFactory, context);
        if (named_params.find("THREADS") != named_params.end()) {
            bind_data->SetThreads(named_params["THREADS"].GetValue<unsigned int>());
        }
        if (!secret_name.empty()) {
            bind_data->SetSecretName(secret_name);
        }
        bind_data->SetFetchSize(fetch_size);
        bind_data->SetRowSkips(rowskips);
        auto whole_rows_it = named_params.find("WHOLE_ROWS");
        if (whole_rows_it != named_params.end() && !whole_rows_it->second.IsNull()) {
            auto whole_rows = whole_rows_it->second.GetValue<bool>();
            if (whole_rows && rowskips > 0) {
                throw InvalidInputException(
                    "sap_read_table: ROWSKIPS cannot be combined with WHOLE_ROWS = true. Rows with the same key come "
                    "back in a different order in every call, so skipping the first ones loses or repeats rows.");
            }
            bind_data->SetWholeRows(whole_rows);
        }
        if (named_params.find("PARTITIONS") != named_params.end()) {
            bind_data->SetPartitionCount((idx_t)named_params["PARTITIONS"].GetValue<unsigned int>());
        }
        bind_data->InitOptionsFromWhereClause(where_clause);
        try {
            bind_data->InitAndVerifyFields(fields);
        } catch (...) {
            feat_timer.Cancel();
            erpl_telemetry::CaptureError(erpl_telemetry::error_class::kRfcError,
                                         erpl_telemetry::feature::kRfcTableRead,
                                         erpl_telemetry::phase::kRead);
            throw;
        }

        duckdb_compat::AssignBindNames(names, bind_data->GetRfcColumnNames());
        return_types = bind_data->GetReturnTypes();

        return std::move(bind_data);
    }

    static unique_ptr<GlobalTableFunctionState> RfcReadTableInitGlobalState(ClientContext &context,
                                                                            TableFunctionInitInput &input)
    {
        auto &bind_data = input.bind_data->CastNoConst<RfcReadTableBindData>();
        auto column_ids = input.column_ids;

        bind_data.ActivateColumns(column_ids);
        bind_data.AddOptionsFromFilters(input.filters);
        // Per-execution setup: pin the credentials for this run, hand back persistent-connection
        // slots, and resolve batch size.
        bind_data.PrepareForExecution(context);

        // Partitioning is opt-in.  With it off this returns a state whose MaxThreads()
        // is 1 and whose scheduler is null, so DuckDB creates one worker and the scan
        // runs the column-parallel path exactly as it always has.
        auto partitions = bind_data.GetPartitionCount();

        // Whole rows instead of columns: on request, and for a view that SAP does not sort. It
        // cannot skip rows of it either, so that takes a single call, even for one column, for
        // count(*), and with PARTITIONS. SAP sorts no view without a key (the client is none);
        // for others the first call shows it, which has to come before the partitions start.
        auto data_columns = std::count_if(column_ids.begin(), column_ids.end(),
                                          [](const column_t &id) { return !IsRowIdColumnId(id); });
        auto whole_rows = bind_data.GetWholeRows();
        bool requested = whole_rows && *whole_rows && data_columns > 0;
        bool may_be_whole = (!whole_rows || *whole_rows) && bind_data.GetRowSkips() == 0;
        bool no_key = bind_data.GetAlignKeyFields().empty();
        if (may_be_whole && partitions > 1 && !requested && !no_key && !bind_data.IsSortRefused()) {
            RfcWholeRowReader::ProbeSort(bind_data);
        }
        if (requested || (may_be_whole && (no_key || bind_data.IsSortRefused()))) {
            std::string why_not;
            auto state = make_uniq<RfcReadTableScanState>(1, nullptr);
            state->column_ids = column_ids;
            state->whole_rows = RfcWholeRowReader::Create(bind_data, column_ids, why_not);
            if (state->whole_rows) {
                return std::move(state);
            }
            if (requested) {
                throw InvalidInputException("sap_read_table('%s'): WHOLE_ROWS = true is not possible here: %s.",
                                            SanitizeForErrorMessage(bind_data.table_name), why_not);
            }
        }

        if (partitions <= 1) {
            // Build this execution's OWN machines. Global state is created per
            // execution; bind data is not. Reusing the bind-owned set made the second
            // EXECUTE of a prepared statement resume from an exhausted cursor and
            // return zero rows with no error.
            auto gstate = make_uniq<RfcReadTableScanState>(1, nullptr);
            gstate->column_ids = column_ids;
            gstate->serial_machines = bind_data.CreateWindowStateMachines();
            if (bind_data.GetRowSkips() > 0) {
                auto max_batch = bind_data.GetEffectiveMaxBatchSize();
                auto plan = RfcReadColumnStateMachine::PlanInitialSkip(
                    bind_data.GetRowSkips(), bind_data.GetLimit(), max_batch);
                for (auto &sm : gstate->serial_machines) {
                    if (sm.Active()) {
                        sm.SetWindow(plan.aligned_skip, plan.batch_size, bind_data.GetLimit(),
                                     plan.head_discard, /*allow_warmup=*/true, max_batch);
                    }
                }
            }
            return std::move(gstate);
        }

        // Use the same batch size the unpartitioned path warms up to, not
        // STANDARD_VECTOR_SIZE.  A partitioned window cannot let the batch double --
        // that would break ROWSKIPS alignment -- so whatever is chosen here is the size
        // for the whole scan.  Pinning it at 2048 made a 131k-row window cost 64 RFC
        // round-trips where the serial path's warm-up reaches 32768 and needs a
        // handful, and measured ~2x SLOWER than not partitioning at all.
        auto batch_size = (idx_t)bind_data.GetEffectiveMaxBatchSize();
        if (batch_size == 0) {
            batch_size = (idx_t)STANDARD_VECTOR_SIZE;
        }
        auto rowskips = (idx_t)bind_data.GetRowSkips();
        auto limit = (idx_t)bind_data.GetLimit();
        if (rowskips > 0 && limit > 0 && limit < batch_size) {
            batch_size = limit;
        }

        // One batch per window by default: the finest granularity that still issues
        // full-size RFC calls, so workers share the table evenly instead of one worker
        // taking a huge window while the rest idle.
        auto window = bind_data.GetPartitionWindowRows();
        if (window == 0) {
            window = batch_size;
        }
        auto scheduler = make_uniq<RfcRowWindowScheduler>(window, batch_size, limit, rowskips);
        // A worker has one call in flight at a time, so the limit is on the workers.
        return make_uniq<RfcReadTableScanState>(bind_data.ConcurrentCalls(context, partitions), std::move(scheduler));
    }

    static unique_ptr<LocalTableFunctionState> RfcReadTableInitLocalState(ExecutionContext &context,
                                                                          TableFunctionInitInput &input,
                                                                          GlobalTableFunctionState *global_state)
    {
        auto &gstate = global_state->Cast<RfcReadTableScanState>();
        if (! gstate.IsPartitioned()) {
            return nullptr;
        }

        auto &bind_data = input.bind_data->CastNoConst<RfcReadTableBindData>();
        auto local = make_uniq<RfcReadTableWindowState>();
        local->machines = bind_data.CreateWindowStateMachines();
        return std::move(local);
    }

    // The machine whose keys stand for all of them; nullptr when the keys are not known.
    static RfcReadColumnStateMachine *KeyedMachine(std::vector<RfcReadColumnStateMachine> &machines)
    {
        for (auto &sm : machines) {
            if (sm.Active() && !sm.IsRowIdColumnId() && sm.IsRowAligned() && !sm.LastKey().empty()) {
                return &sm;
            }
        }
        return nullptr;
    }

    // Column reads notice a repeated key only when they read two of its rows. If the scan
    // starts or ends between them, each column can still have taken another one's value for
    // the one row it did read. So look at the row next to the edge.
    static void CheckScanEdges(RfcReadTableBindData &bind_data, RfcReadTableScanState &state)
    {
        auto sm = KeyedMachine(state.serial_machines);
        if (!sm) {
            return;
        }
        auto check = [&](idx_t neighbour, const std::string &key) {
            if (RfcWholeRowReader::KeyAt(bind_data, neighbour) == key) {
                state.repeated_key = true;
                throw InvalidInputException(RfcReadRowAlignment::DuplicateKeyMessage(bind_data.table_name, key));
            }
        };
        auto skips = (idx_t)bind_data.GetRowSkips();
        auto limit = (idx_t)bind_data.GetLimit();
        if (skips > 0 && state.rows_returned == 0 && sm->FirstRow() == skips) {
            check(skips - 1, sm->FirstKey());
        }
        if (limit > 0 && sm->EndRow() == skips + limit && !bind_data.HasMoreResults(state.serial_machines) &&
            sm->EndRow() <= (idx_t)std::numeric_limits<int32_t>::max()) {
            check(sm->EndRow(), sm->LastKey());
        }
    }

    // The same between two windows of a partitioned scan, once both are read.
    static void CheckWindowEdges(RfcReadTableBindData &bind_data, RfcReadTableScanState &state,
                                 std::vector<RfcReadColumnStateMachine> &machines)
    {
        auto sm = KeyedMachine(machines);
        if (!sm) {
            return;
        }
        std::lock_guard<std::mutex> guard(state.edges_lock);
        state.first_keys[sm->FirstRow()] = sm->FirstKey();
        state.last_keys[sm->EndRow()] = sm->LastKey();
        for (auto row : {sm->FirstRow(), sm->EndRow()}) {
            auto before = state.last_keys.find(row);
            auto behind = state.first_keys.find(row);
            if (before != state.last_keys.end() && behind != state.first_keys.end() &&
                before->second == behind->second) {
                throw InvalidInputException(
                    RfcReadRowAlignment::DuplicateKeyMessage(bind_data.table_name, before->second));
            }
        }
    }

    // Goes on with whole rows after the column reads found that the key repeats, or that SAP
    // does not sort the view. The rows returned so far had a key each of their own, so they
    // are the first ones in key order.
    static bool SwitchToWholeRows(RfcReadTableBindData &bind_data, RfcReadTableScanState &state)
    {
        auto whole_rows = bind_data.GetWholeRows();
        if ((whole_rows && !*whole_rows) || bind_data.GetRowSkips() > 0) {
            return false;
        }
        // Columns of both outputs: whole rows take one for all of them, DATA, which would
        // cut the FLTP and large integers that the column reads return whole. A view that
        // SAP does not sort has no column reads to differ from.
        if (bind_data.ReadsMixed() && !bind_data.IsSortRefused()) {
            return false;
        }
        std::string why_not;
        auto reader = RfcWholeRowReader::Create(bind_data, state.column_ids, why_not);
        if (!reader || !reader->ResumeAfter(state.rows_returned, state.last_key)) {
            return false;
        }
        ERPL_TRACE_INFO("sap_rfc", StringUtil::Format("sap_read_table('%s'): the key repeats or SAP does not sort by it, "
                                                      "reading whole rows", bind_data.table_name));
        state.whole_rows = std::move(reader);
        state.serial_machines.clear();
        return true;
    }

    // The next chunk of a serial scan; empty at the end.
    static void NextSerialChunk(ClientContext &context, RfcReadTableBindData &bind_data, RfcReadTableScanState &state,
                                DataChunk &output)
    {
        const bool whole = state.whole_rows != nullptr;
        const bool sort_refused = bind_data.IsSortRefused();
        try {
            if (whole) {
                state.whole_rows->Next(output);
                return;
            }
            if (!bind_data.HasMoreResults(state.serial_machines)) {
                return;
            }
            bind_data.Step(context, output, state.serial_machines);
            CheckScanEdges(bind_data, state);
            auto sm = KeyedMachine(state.serial_machines);
            if (sm && !sm->GetChunkKeys().empty()) {
                state.last_key = sm->GetChunkKeys().back();
            }
            state.rows_returned += output.size();
            return;
        } catch (...) {
            // The first call shows that SAP does not sort, so nothing has been returned yet.
            bool newly_refused = !sort_refused && bind_data.IsSortRefused();
            bool repeated_key = !whole && (state.repeated_key ||
                                           std::any_of(state.serial_machines.begin(), state.serial_machines.end(),
                                                       [](RfcReadColumnStateMachine &sm) { return sm.HasRepeatedKey(); }));
            if (!(newly_refused || repeated_key) || !SwitchToWholeRows(bind_data, state)) {
                throw;
            }
        }
        output.Reset();
        state.whole_rows->Next(output);
    }

    // Drive one worker of a partitioned scan.
    static void RfcReadTableScanPartitioned(ClientContext &context,
                                            RfcReadTableBindData &bind_data,
                                            RfcReadTableScanState &gstate,
                                            RfcReadTableWindowState &lstate,
                                            DataChunk &output)
    {
        while (true) {
            if (! lstate.holds_window) {
                RfcRowWindowScheduler::WindowClaim claim;
                auto claim_res = gstate.scheduler->Claim(claim);
                if (claim_res == RfcRowWindowScheduler::ClaimResult::ADDRESS_LIMIT) {
                    // Refuse loudly. Retiring the worker here would return a truncated
                    // prefix and call it success, because DuckDB reads the empty chunk
                    // that retires a worker as end-of-scan.
                    throw InvalidInputException(
                        "sap_read_table: a partitioned scan reached the ROWSKIPS limit of %d rows "
                        "(ABAP INT4). Restrict the scan with a WHERE clause on an indexed column, "
                        "or read it in ranges; erpl will not silently return a partial result.",
                        std::numeric_limits<int32_t>::max());
                }
                if (claim_res != RfcRowWindowScheduler::ClaimResult::CLAIMED) {
                    // Nothing left to claim; an empty chunk retires this worker.
#ifdef __GLIBC__
                    // Mirror the serial path: this worker is done, its per-column SDK
                    // handles are released, and each worker thread has its own glibc
                    // arena. Without this the arenas keep their high-water mark and
                    // getrusage still reports the peak long after the rows are gone.
                    malloc_trim(0);
#endif
                    return;
                }
                for (auto &sm : lstate.machines) {
                    if (sm.Active()) {
                        sm.SetWindow(claim.offset, (unsigned int)claim.batch_size,
                                     (unsigned int)claim.count,
                                     (unsigned int)claim.head_discard,
                                     claim.allow_warmup,
                                     (unsigned int)gstate.scheduler->BatchSize());
                    }
                }
                lstate.holds_window = true;
                lstate.window_rows = claim.count;
            }

            bool window_finished = true;
            for (auto &sm : lstate.machines) {
                if (sm.Active() && ! sm.Finished()) {
                    window_finished = false;
                    break;
                }
            }

            if (! window_finished) {
                bind_data.StepWindow(context, output, lstate.machines);
                bind_data.ApplyResidualFilters(context, output);
                if (output.size() > 0) {
                    return;
                }
                // Everything in this batch was filtered out.  Reset before the next
                // step: ApplyResidualFilters sliced the chunk, and Step would otherwise
                // write through dictionary vectors as if they were flat.
                output.Reset();
                continue;
            }

            CheckWindowEdges(bind_data, gstate, lstate.machines);

            // The window is done.  If it yielded fewer rows than it asked for, the
            // table ended inside it -- tell the scheduler to stop handing out new
            // windows.  Workers already holding one still finish it.
            idx_t produced = 0;
            for (auto &sm : lstate.machines) {
                if (sm.Active()) {
                    produced = sm.GetTotalRows();
                    break;
                }
            }
            if (produced < lstate.window_rows) {
                gstate.scheduler->ReportExhausted();
            }
            lstate.holds_window = false;
            output.Reset();
        }
    }

    static void RfcReadTableScan(ClientContext &context,
                                 TableFunctionInput &data,
                                 DataChunk &output)
    {
        auto &bind_data = data.bind_data->CastNoConst<RfcReadTableBindData>();

        // The state belongs to this execution, so a re-scan of the same bound plan starts
        // from the beginning instead of resuming an exhausted cursor.
        if (data.global_state == nullptr) {
            throw InternalException("sap_read_table: scan without global state");
        }
        auto &state = data.global_state->Cast<RfcReadTableScanState>();
        if (state.IsPartitioned()) {
            if (data.local_state == nullptr) {
                return;
            }
            auto &lstate = data.local_state->Cast<RfcReadTableWindowState>();
            RfcReadTableScanPartitioned(context, bind_data, state, lstate, output);
            return;
        }

        // Loop, because an empty chunk is how a table function says "scan finished".
        // Residual filtering can legitimately reject every row of a batch, and returning
        // that empty chunk would end the scan and silently discard everything still
        // unread.  Observed on DD03L: the scan stopped at the first fully-rejected batch
        // and returned 25,578 rows instead of 114,566.  Keep pulling until a batch has a
        // surviving row or the table is genuinely exhausted.
        while (true) {
            NextSerialChunk(context, bind_data, state, output);
            if (output.size() == 0) {
#ifdef __GLIBC__
                // Scan finished: per-column SDK handles were released at FINISHED
                // and the streaming reader holds no whole-batch buffers, so hand
                // the emptied allocator arenas back to the OS instead of letting
                // RSS linger as glibc free-list fragmentation (issue #69).
                malloc_trim(0);
#endif
                return;
            }
            if (! bind_data.HasResidualFilters()) {
                return;
            }

            // DuckDB removed these from the plan when it handed them to us, so if we do
            // not apply them nobody does.  See ApplyResidualFilters.
            bind_data.ApplyResidualFilters(context, output);
            if (output.size() > 0) {
                return;
            }

            // Nothing survived.  Reset before the next Step: ApplyResidualFilters sliced
            // the chunk, leaving dictionary vectors that Step would otherwise write
            // through as if they were flat.
            output.Reset();
        }
    }

    double RfcReadTableProgress(ClientContext &, const FunctionData *func_data, const GlobalTableFunctionState *)
    {

        auto &bind_data = func_data->CastNoConst<RfcReadTableBindData>();
        auto progress = bind_data.GetProgress();

        //printf(">> RfcReadTableProgress %f\n", progress);
        return progress;
    }

    TableFunction CreateRfcReadTableScanFunction()
    {
        auto fun = TableFunction("sap_read_table", { LogicalType::VARCHAR },
                                 RfcReadTableScan,
                                 RfcReadTableBind,
                                 RfcReadTableInitGlobalState,
                                 RfcReadTableInitLocalState);
        duckdb_compat::AddNamedParameter(fun, "THREADS", LogicalType::UINTEGER);
        duckdb_compat::AddNamedParameter(fun, "FETCH_SIZE", LogicalType::UINTEGER);
        duckdb_compat::AddNamedParameter(fun, "PARTITIONS", LogicalType::UINTEGER);
        duckdb_compat::AddNamedParameter(fun, "COLUMNS", LogicalType::LIST(LogicalType::VARCHAR));
        duckdb_compat::AddNamedParameter(fun, "FILTER", LogicalType::VARCHAR);
        duckdb_compat::AddNamedParameter(fun, "MAX_ROWS", LogicalType::UINTEGER);
        duckdb_compat::AddNamedParameter(fun, "ROWSKIPS", LogicalType::UINTEGER);
        duckdb_compat::AddNamedParameter(fun, "WHOLE_ROWS", LogicalType::BOOLEAN);
        duckdb_compat::AddNamedParameter(fun, "READ_TABLE_FUNCTION", LogicalType::VARCHAR);
        duckdb_compat::AddNamedParameter(fun, "READ_TABLE_DELIMITER", LogicalType::VARCHAR);
        duckdb_compat::AddNamedParameter(fun, "SECRET", LogicalType::VARCHAR);
        fun.table_scan_progress = RfcReadTableProgress;
        fun.projection_pushdown = true;
        fun.filter_pushdown = true;

        return fun;
    }

} // namespace duckdb
