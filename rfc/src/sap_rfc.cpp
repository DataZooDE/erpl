#include "duckdb.hpp"
#include "sap_luw.hpp"
#include <limits>
#include <cmath>
#include <functional>
#include <iostream>
#include <numeric>
#include <set>
#include <thread>

#include <stdint.h>
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/expression/cast_expression.hpp"
#include <cstring>
#include "duckdb/common/operator/cast_operators.hpp"
#include "duckdb/common/types/date.hpp"
#include "duckdb/common/types/time.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/storage/table/row_group.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/storage/storage_extension.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "duckdb/planner/filter/conjunction_filter.hpp"
#include "duckdb/planner/filter/constant_filter.hpp"
#include "duckdb/planner/filter/dynamic_filter.hpp"
#include <unordered_map>
#include "duckdb/planner/filter/in_filter.hpp"
#include "duckdb/planner/filter/optional_filter.hpp"
#include "duckdb/planner/filter/struct_filter.hpp"

#include "sap_rfc.hpp"
#include "duckdb_compat/filter.hpp"
#include "sap_function.hpp"
#include "sap_secret.hpp"
#include "duckdb_argument_helper.hpp"
#include "erpl_tracing.hpp"
#include <regex>
#include "duckdb_compat.hpp"
#include "sap_text.hpp"

namespace duckdb
{
    // Persistent-connection toggle.  Default true: the scan path caches one
    // RFC connection + function descriptor per RfcReadColumnStateMachine for
    // the lifetime of the scan instead of opening + RfcGetFunctionDesc'ing on
    // every batch.  Toggle via `SET erpl_rfc_persistent_connections=false`
    // to fall back to per-batch open/close (useful for A/B benchmarking or
    // working around SDK regressions).
    static std::atomic<bool> g_rfc_persistent_connections{true};
    void SetRfcPersistentConnections(bool enabled) { g_rfc_persistent_connections.store(enabled, std::memory_order_relaxed); }
    bool GetRfcPersistentConnections()             { return g_rfc_persistent_connections.load(std::memory_order_relaxed); }

    // Hard ceiling on persistent connections per scan.  Wide tables (BSEG,
    // ACDOCA) have more columns than realistic SAP-side resources can
    // serve in parallel (CPIC default 200, gateway max_conn ~500, DWP pool,
    // HANA worker limits).  State machines past the cap fall back to
    // per-batch open/close.  See [[project_rfc_intra_process_throughput_cap]]
    // — effective concurrency against the SAP gateway tops out around 3-4
    // even with unlimited connections, so 16 leaves ample headroom while
    // staying well under any plausible SAP-side limit.
    static std::atomic<unsigned int> g_rfc_max_persistent_connections{16};
    void SetRfcMaxPersistentConnections(unsigned int n) { g_rfc_max_persistent_connections.store(n, std::memory_order_relaxed); }
    unsigned int GetRfcMaxPersistentConnections()       { return g_rfc_max_persistent_connections.load(std::memory_order_relaxed); }

    // Whether SQL predicates are translated into RFC_READ_TABLE's OPTIONS table.
    // Pushdown is a pure optimisation -- this scan evaluates every filter it does
    // not send to SAP -- so turning this off can only cost throughput.  That is
    // exactly what makes it the test suite's oracle: the same query with it on and off
    // must return the same rows.  It is also the escape hatch if a particular SAP
    // release rejects the generated syntax.
    static std::atomic<bool> g_rfc_pushdown_filters{true};
    void SetRfcPushdownFilters(bool enabled) { g_rfc_pushdown_filters.store(enabled, std::memory_order_relaxed); }
    bool GetRfcPushdownFilters()             { return g_rfc_pushdown_filters.load(std::memory_order_relaxed); }

    // Row-range partitioning.  Off by default: a partitioned scan returns rows in
    // worker-completion order, whereas RFC_READ_TABLE is called with GET_SORTED='X'
    // and an unpartitioned scan returns them sorted.  That is an observable change,
    // so it is opt-in.
    static std::atomic<idx_t> g_rfc_partitions{0};
    void SetRfcPartitions(idx_t n) { g_rfc_partitions.store(n, std::memory_order_relaxed); }
    idx_t GetRfcPartitions()       { return g_rfc_partitions.load(std::memory_order_relaxed); }

    // Rows per window.  Bigger windows mean fewer, larger RFC calls and coarser load
    // balancing across workers; smaller ones the reverse.
    // 0 means "one batch per window", which init_global resolves against the batch
    // size actually in use.
    static std::atomic<idx_t> g_rfc_partition_window_rows{0};
    void SetRfcPartitionWindowRows(idx_t n) {
        g_rfc_partition_window_rows.store(n, std::memory_order_relaxed);
    }
    idx_t GetRfcPartitionWindowRows() {
        return g_rfc_partition_window_rows.load(std::memory_order_relaxed);
    }

    // Concurrent-row budget that bounds the SAP SDK result buffer on wide
    // sap_read_table scans (issue #69).  See MaxBatchSizeForColumnCount.
    static std::atomic<unsigned int> g_rfc_read_table_batch_budget{RfcReadColumnStateMachine::DEFAULT_READ_TABLE_BATCH_BUDGET};
    void SetRfcReadTableBatchBudget(unsigned int n) { g_rfc_read_table_batch_budget.store(n, std::memory_order_relaxed); }
    unsigned int GetRfcReadTableBatchBudget()       { return g_rfc_read_table_batch_budget.load(std::memory_order_relaxed); }

    string RfcFunctionDesc(ClientContext &context, const FunctionParameters &parameters)
    {
        auto auth_params = RfcAuthParams::FromContext(context);
        auto connection = ConnectInContext(context, auth_params);
        auto func_name = StringValue::Get(parameters.values[0]);
        auto func = make_uniq<RfcFunction>(connection, func_name);

        auto params = func->GetParameterInfos();

        std::stringstream ss;
        // Iterate over the params vector and include parameter names as literals
        for (auto it = params.begin(); it != params.end(); ++it)
        {
            // Start building the SQL SELECT statement for each parameter
            ss << "SELECT '" << it->GetName() << "' AS parameter_name";
            ss << ", '" << it->GetRfcTypeAsString() << "' AS parameter_type";
            ss << ", '" << it->GetLength() << "' AS parameter_length";
            ss << ", '" << it->GetDirectionAsString() << "' AS parameter_direction";
            ss << ", '" << it->IsOptional() << "' AS parameter_is_optional";
            ss << ", '" << it->GetDescription() << "' AS parameter_description";
            ss << ", " << it->GetRfcType()->ToSqlLiteral() << " AS parameter_type_declaration";

            // Add a UNION ALL clause between SELECT statements, except for the last one
            if (std::next(it) != params.end())
            {
                ss << " UNION ALL ";
            }
        }

        auto pragma_query = ss.str();
        return pragma_query;
    }

    // --------------------------------------------------------------------------------------------

    std::shared_ptr<RfcConnection> DefaultRfcConnectionFactory(ClientContext &context)
    {
        auto auth_params = RfcAuthParams::FromContext(context);
        return ConnectInContext(context, auth_params);
    }

    RfcReadTableBindData::RfcReadTableBindData(std::string table_name,
                                               int max_read_threads,
                                               unsigned int limit,
                                               const ReadTableFunctionOptions &function_options,
                                               RfcConnectionFactory_t connection_factory,
                                               ClientContext &client_context)
        : table_name(std::move(table_name)),
          limit(limit),
          read_table_function(function_options.function_name),
          read_table_delimiter(function_options.delimiter),
          read_table_function_source(function_options.function_source),
          read_table_delimiter_source(function_options.delimiter_source),
          allow_fallback(function_options.AllowsFallback()),
          connection_factory(connection_factory),
          client_context(client_context)
    {
        // 0 is what callers without a THREADS parameter pass, not a wish for no limit.
        if (max_read_threads > 0) {
            SetThreads((unsigned int)max_read_threads);
        }
    }

    idx_t RfcReadTableBindData::ConcurrentCalls(ClientContext &context, idx_t wanted) const
    {
        idx_t limit = DEFAULT_RFC_MAX_THREADS;
        Value setting;
        if (threads) {
            limit = *threads;
        } else if (context.TryGetCurrentSetting("erpl_rfc_max_threads", setting)) {
            limit = setting.GetValue<unsigned int>();
        }
        return limit == 0 ? wanted : std::min<idx_t>(limit, wanted);
    }

    void RfcReadTableBindData::PrepareForExecution(ClientContext &context)
    {
        // Note: read_table_descriptor and fallback_selection_* are intentionally sticky
        // across executions of the same bound plan to avoid redundant RFC introspection.
        in_luw = InExplicitTransaction(context);
        PinAuthParams(context);
        ResetPersistentSlots();
        ResolveEffectiveMaxBatchSize();
    }

    std::vector<std::string> RfcReadTableBindData::GetRfcColumnNames()
    {
        return column_names;
    }

    duckdb::vector<Value> RfcReadTableBindData::GetRfcReadFields(unsigned int column_idx, bool with_keys)
    {
        auto ret = GetRfcColumnName(column_idx);
        if (!with_keys) {
            return ret;
        }
        for (auto &key : align_key_fields) {
            if (key == column_names[column_idx]) {
                continue;
            }
            ret.push_back(ArgBuilder().Add("FIELDNAME", Value(key)).Build());
        }
        return ret;
    }

    void RfcReadTableBindData::VerifyRowAlignment(std::vector<RfcReadColumnStateMachine> &machines)
    {
        RfcReadColumnStateMachine *anchor = nullptr;
        for (auto &sm : machines) {
            if (!sm.Active() || sm.IsRowIdColumnId() || !sm.IsRowAligned()) {
                continue;
            }
            if (!anchor) {
                anchor = &sm;
                continue;
            }
            auto &a = anchor->GetChunkKeys();
            auto &b = sm.GetChunkKeys();
            auto row = RfcReadRowAlignment::FirstMismatch(a, b);
            if (row != DConstants::INVALID_INDEX) {
                throw InvalidInputException(RfcReadRowAlignment::MismatchMessage(
                    table_name, (idx_t)anchor->GetTotalRows() - a.size() + row,
                    row < a.size() ? a[row] : std::string("(none)"), row < b.size() ? b[row] : std::string("(none)")));
            }
        }
    }

    // Stand-ins in key parts for numbers that need one. Both sort before the blanks a
    // number that is not negative is padded with.
    static constexpr char CUT_KEY = '\x01';
    static constexpr char NEGATIVE_KEY = '\x02';
    // Starts the key part of an FLTP: 16 characters that sort as the number does, a
    // blank, and the number for people.
    static constexpr char FLOAT_KEY = '\x03';
    static constexpr size_t FLOAT_ORDER_WIDTH = 16;
    static constexpr size_t NUMBER_KEY_WIDTH = 48;

    std::vector<unsigned int> RfcReadRowAlignment::KeyOrder(const std::vector<std::string> &keys)
    {
        std::vector<unsigned int> order(keys.size());
        for (unsigned int i = 0; i < order.size(); i++) {
            order[i] = i;
        }
        if (std::is_sorted(keys.begin(), keys.end())) {
            return order;
        }
        std::stable_sort(order.begin(), order.end(),
                         [&keys](unsigned int x, unsigned int y) { return keys[x] < keys[y]; });
        return order;
    }

    idx_t RfcReadRowAlignment::FirstMismatch(const std::vector<std::string> &a, const std::vector<std::string> &b)
    {
        auto n = std::min(a.size(), b.size());
        for (idx_t i = 0; i < n; i++) {
            if (a[i] != b[i]) {
                return i;
            }
        }
        return a.size() == b.size() ? DConstants::INVALID_INDEX : (idx_t)n;
    }

    idx_t RfcReadRowAlignment::FirstDuplicate(const std::vector<std::string> &keys,
                                              const std::vector<unsigned int> &order)
    {
        for (idx_t i = 1; i < order.size(); i++) {
            if (keys[order[i]] == keys[order[i - 1]]) {
                return i;
            }
        }
        return DConstants::INVALID_INDEX;
    }

    // A key for people: a negative number as such, not as KeyText orders it.
    static std::string ReadableKey(const std::string &key)
    {
        std::string result;
        for (auto &part : StringUtil::Split(key, '\x1f')) {
            std::string text = part;
            if (text.size() > FLOAT_ORDER_WIDTH + 2 && text[0] == FLOAT_KEY) {
                text = text.substr(FLOAT_ORDER_WIDTH + 2);
            } else if (!text.empty() && text[0] == NEGATIVE_KEY) {
                std::string digits;
                for (size_t i = 1; i < text.size(); i++) {
                    digits += text[i] == '.' ? '.' : (char)('0' + ('9' - text[i]));
                }
                auto first = digits.find_first_not_of('0');
                digits = first == std::string::npos ? std::string() : digits.substr(first);
                // '0.50', not '.50'.
                text = (digits.empty() || digits[0] == '.' ? "-0" : "-") + digits;
            } else if (text.size() >= NUMBER_KEY_WIDTH) {
                auto first = text.find_first_not_of(' ');
                text = first == std::string::npos ? text : text.substr(first);
            }
            result += (result.empty() ? "" : " ") + text;
        }
        return result;
    }

    std::string RfcReadRowAlignment::DuplicateKeyMessage(const std::string &table_name, const std::string &key)
    {
        auto parts = StringUtil::Split(key, '\x1f');
        if (std::find(parts.begin(), parts.end(), std::string(1, CUT_KEY)) != parts.end()) {
            return StringUtil::Format(
                "sap_read_table('%s'): a number in the key does not fit into RFC_READ_TABLE's fixed-width "
                "output, so its rows cannot be told apart. Read the table without DECFLOAT and UTCLONG columns "
                "and without integer or FLTP columns that have a conversion exit (SAP Note 2246160), or with "
                "WHOLE_ROWS = true and without ROWSKIPS.",
                SanitizeForErrorMessage(table_name));
        }
        return StringUtil::Format(
            "sap_read_table('%s'): several rows have the same key ('%s'), so the key of this table does not "
            "identify a row. sap_read_table reads each column in its own RFC call and puts the rows together "
            "by key; here it would mix values of different rows. Read the table with WHOLE_ROWS = true, which "
            "gets all columns of a row in one call, and without ROWSKIPS.",
            SanitizeForErrorMessage(table_name),
            SanitizeForErrorMessage(ReadableKey(key), 64));
    }

    std::string RfcReadRowAlignment::MismatchMessage(const std::string &table_name, idx_t row,
                                                     const std::string &key_a, const std::string &key_b)
    {
        return StringUtil::Format(
            "sap_read_table('%s'): the table changed while it was being read. sap_read_table reads each "
            "column in its own RFC call, and around row %llu those calls returned different rows (key '%s' "
            "in one, '%s' in another). No row mixing values of different rows was returned. Run the query "
            "again, or read the rows while nothing writes to them.",
            SanitizeForErrorMessage(table_name), (unsigned long long)row,
            SanitizeForErrorMessage(StringUtil::Replace(key_a, "\x1f", " "), 64),
            SanitizeForErrorMessage(StringUtil::Replace(key_b, "\x1f", " "), 64));
    }

    std::string RfcReadRowAlignment::CardinalityMessage(const std::string &table_name, unsigned int rows_a,
                                                        unsigned int rows_b)
    {
        return StringUtil::Format(
            "sap_read_table('%s'): the table changed while it was being read. sap_read_table reads each "
            "column in its own RFC call, and those calls returned %u and %u rows. No row mixing values of "
            "different rows was returned. Run the query again, or read the rows while nothing writes to them.",
            SanitizeForErrorMessage(table_name), rows_a, rows_b);
    }

    duckdb::vector<Value> RfcReadTableBindData::GetRfcColumnName(unsigned int column_idx)
    {
        if (column_idx >= column_names.size()) {
            throw std::runtime_error(StringUtil::Format("Column index %d out of bounds", column_idx));
        }
        auto arg_builder = ArgBuilder().Add("FIELDNAME", Value(column_names[column_idx]));
        auto ret = duckdb::vector<Value>();
        ret.push_back(arg_builder.Build());
        return ret;
    }

    std::string RfcReadTableBindData::GetProjectedColumnName(unsigned int projected_column_idx)
    {
        // Reads the projection map rather than scanning the state machines, so this
        // keeps working when a partitioned scan moves them into its workers.
        idx_t rfc_column_idx = (idx_t)DConstants::INVALID_INDEX;
        if (projected_column_idx < projected_to_rfc_column.size()) {
            rfc_column_idx = projected_to_rfc_column[projected_column_idx];
        }

        if (rfc_column_idx == (idx_t)DConstants::INVALID_INDEX) {
            throw std::runtime_error(StringUtil::Format("Could not find column with projected index %d", projected_column_idx));
        }

        return column_names[rfc_column_idx];
    }

    std::vector<LogicalType> RfcReadTableBindData::GetReturnTypes()
    {
        std::vector<LogicalType> ret(column_types.size());
        std::transform(column_types.begin(), column_types.end(), ret.begin(), [](auto &t) {
            return t.CreateDuckDbType();
        });
        return ret;
    }

    RfcType RfcReadTableBindData::GetColumnType(unsigned int column_idx)
    {
        return column_types[column_idx];
    }

    duckdb::vector<Value> RfcReadTableBindData::GetOptions()
    {
        auto ret = duckdb::vector<Value>();
        for (auto &o : options) {
            auto arg_builder = ArgBuilder().Add("TEXT", Value(o));
            ret.push_back(arg_builder.Build());
        }

        return ret;
    }

    void RfcReadTableBindData::PinAuthParams(ClientContext &context)
    {
        if (secret_name.empty()) {
            return;
        }
        // Resolve once per execution. Re-resolving on every open let a scan follow a
        // secret that was replaced mid-query -- half its windows read one system and
        // half another, with no error and no way to tell from the result.
        auto resolved = std::make_shared<RfcAuthParams>(
            RfcAuthParams::FromContext(context, secret_name));
        std::lock_guard<std::mutex> guard(pinned_auth_lock);
        pinned_auth = std::move(resolved);
    }

    std::shared_ptr<RfcConnection> RfcReadTableBindData::OpenNewConnection()
    {
        if (!secret_name.empty()) {
            std::shared_ptr<RfcAuthParams> auth;
            {
                std::lock_guard<std::mutex> guard(pinned_auth_lock);
                auth = pinned_auth;
            }
            if (auth) {
                return ConnectInContext(client_context, *auth);
            }
            // No pin (a helper that never went through init-global): resolve now.
            auto resolved = RfcAuthParams::FromContext(client_context, secret_name);
            return ConnectInContext(client_context, resolved);
        }
        return connection_factory(client_context);
    }

    std::string RfcReadTableBindData::GetReadTableFunctionName()
    {
        // Guarded because TrySelectFallbackReadTableFunction can reassign this at
        // execute time.  Returned by value so the caller holds a stable copy.
        std::lock_guard<std::mutex> guard(fallback_selection_lock);
        return read_table_function;
    }

    std::shared_ptr<const ReadTableFunctionDescriptor> RfcReadTableBindData::GetReadTableDescriptor() const
    {
        std::lock_guard<std::mutex> guard(fallback_selection_lock);
        if (!read_table_descriptor) {
            throw InternalException("RfcReadTableBindData: read_table_descriptor not initialized before read");
        }
        return read_table_descriptor;
    }

    // Delimiter is immutable after bind; threads can read it without locking.
    std::string RfcReadTableBindData::GetReadTableDelimiter()
    {
        return read_table_delimiter;
    }

    bool RfcReadTableBindData::TryReservePersistentSlot()
    {
        // Lock-free fetch-and-cap.  Each caller atomically increments the
        // counter; the first MAX callers see a previous value below the
        // cap and win the slot, the rest see a value at-or-above the cap
        // and lose.  We deliberately do not decrement on failure (so the
        // global counter remains monotonically tracking attempted slots
        // and stays a clean ceiling without an ABA window).
        auto cap = GetRfcMaxPersistentConnections();
        if (cap == 0) {
            return false;
        }
        auto previous = persistent_slots_used.fetch_add(1, std::memory_order_relaxed);
        if (previous >= cap) {
            // Give the slot straight back. Leaving it counted made the budget
            // monotonic: once `cap` attempts had been made the counter never fell
            // below the cap again, so every later machine -- and every later
            // execution, since this lives on bind data -- was denied.
            persistent_slots_used.fetch_sub(1, std::memory_order_relaxed);
            return false;
        }
        return true;
    }

    void RfcReadTableBindData::ReleasePersistentSlot()
    {
        auto previous = persistent_slots_used.load(std::memory_order_relaxed);
        while (previous > 0 &&
               !persistent_slots_used.compare_exchange_weak(previous, previous - 1,
                                                            std::memory_order_relaxed)) {
        }
    }

    void RfcReadTableBindData::ResetPersistentSlots()
    {
        persistent_slots_used.store(0, std::memory_order_relaxed);
    }

    std::string SanitizeForErrorMessage(const std::string &input, size_t max_len)
    {
        std::string out;
        for (char c : input) {
            if (out.size() >= max_len) {
                out += "...";
                break;
            }
            if (std::isprint(static_cast<unsigned char>(c))) {
                out += c;
            } else {
                out += "?";
            }
        }
        return out;
    }

    static void ValidateReadTableFunctionNameInternal(const std::string &normalized, const std::string &raw_for_message)
    {
        if (normalized.empty()) {
            throw InvalidInputException("READ_TABLE_FUNCTION cannot be empty.");
        }
        if (normalized.length() > 30) {
            throw InvalidInputException(
                "READ_TABLE_FUNCTION '%s' exceeds maximum SAP function module name length of 30 characters.",
                SanitizeForErrorMessage(raw_for_message));
        }
        static const std::regex valid_fm_regex(R"(^(/[A-Z][A-Z0-9_]{0,7}/)?[A-Z][A-Z0-9_]*$)");
        if (!std::regex_match(normalized, valid_fm_regex)) {
            throw InvalidInputException(
                "Invalid READ_TABLE_FUNCTION name '%s'. Must follow SAP function module naming conventions "
                "(up to 30 characters, letters, digits, underscores, optional '/<namespace>/' prefix with up to 8 characters starting with a letter, e.g. 'RFC_READ_TABLE', '/SAPDS/RFC_READ_TABLE2', or 'Z_MY_READER').",
                SanitizeForErrorMessage(raw_for_message));
        }
    }

    void ValidateReadTableFunctionName(const std::string &name)
    {
        ValidateReadTableFunctionNameInternal(name, name);
    }

    std::string NormalizeAndValidateReadTableFunctionName(const std::string &input)
    {
        auto fn = input;
        erpl_text::Trim(fn);
        if (fn.empty()) {
            return "";
        }
        fn = StringUtil::Upper(fn);
        ValidateReadTableFunctionNameInternal(fn, input);
        return fn;
    }

    void ValidateReadTableDelimiter(const std::string &delimiter)
    {
        if (delimiter.empty()) {
            return;
        }
        unsigned char c = static_cast<unsigned char>(delimiter[0]);
        if (delimiter.size() != 1 || c < 0x20 || c > 0x7E || std::isspace(c)) {
            std::string desc;
            if (delimiter.size() == 1) {
                if (c == ' ') {
                    desc = "' ' (space, U+0020)";
                } else if (c == '\t') {
                    desc = "'\\t' (tab, U+0009)";
                } else if (c == '\n') {
                    desc = "'\\n' (line feed, U+000A)";
                } else if (c == '\r') {
                    desc = "'\\r' (carriage return, U+000D)";
                } else {
                    desc = StringUtil::Format("'%s' (U+%04X)", SanitizeForErrorMessage(delimiter), (unsigned int)c);
                }
            } else {
                desc = StringUtil::Format("'%s'", SanitizeForErrorMessage(delimiter));
            }
            throw InvalidInputException(
                "READ_TABLE_DELIMITER must be a single printable non-whitespace ASCII character (0x21-0x7E), got %s",
                desc);
        }
    }

    ReadTableFunctionOptions ResolveReadTableFunctionOptions(
        ClientContext &context,
        const duckdb_compat::BindNamedParameters *named_params,
        const std::string &secret_name,
        const std::string &attach_override_function,
        const std::string &attach_override_delimiter)
    {
        ReadTableFunctionOptions opts;

        struct TierData {
            int tier;
            std::string name;
            bool has_fn = false;
            std::string fn;
            bool has_del = false;
            std::string del;
        };

        std::vector<TierData> tiers;

        // Tier 1: Per-query named parameters
        {
            TierData t1{1, "query parameter"};
            if (named_params) {
                auto fn_it = named_params->find("READ_TABLE_FUNCTION");
                if (fn_it != named_params->end() && !fn_it->second.IsNull()) {
                    t1.has_fn = true;
                    t1.fn = fn_it->second.ToString();
                }
                auto del_it = named_params->find("READ_TABLE_DELIMITER");
                if (del_it != named_params->end() && !del_it->second.IsNull()) {
                    t1.has_del = true;
                    t1.del = del_it->second.ToString();
                }
            }
            tiers.push_back(std::move(t1));
        }

        // Tier 2: ATTACH options
        {
            TierData t2{2, "ATTACH option"};
            if (!attach_override_function.empty()) {
                t2.has_fn = true;
                t2.fn = attach_override_function;
            }
            if (!attach_override_delimiter.empty()) {
                t2.has_del = true;
                t2.del = attach_override_delimiter;
            }
            tiers.push_back(std::move(t2));
        }

        // Tier 3: Secret options (checks named secret or default scoped secret if empty)
        {
            TierData t3{3, StringUtil::Format("secret '%s'", secret_name.empty() ? "(default)" : secret_name)};
            auto sec_opts = LookupSecretOptions(context, secret_name);
            if (!sec_opts.read_table_function.empty()) {
                t3.has_fn = true;
                t3.fn = sec_opts.read_table_function;
            }
            if (!sec_opts.read_table_delimiter.empty()) {
                t3.has_del = true;
                t3.del = sec_opts.read_table_delimiter;
            }
            tiers.push_back(std::move(t3));
        }

        // Tier 4: Session settings erpl_rfc_read_table_function and erpl_rfc_read_table_delimiter
        {
            TierData t4{4, "session setting"};
            Value session_fn_val, session_del_val;
            if (context.TryGetCurrentSetting("erpl_rfc_read_table_function", session_fn_val) &&
                !session_fn_val.IsNull() && !session_fn_val.ToString().empty()) {
                t4.has_fn = true;
                t4.fn = session_fn_val.ToString();
            }
            if (context.TryGetCurrentSetting("erpl_rfc_read_table_delimiter", session_del_val) &&
                !session_del_val.IsNull() && !session_del_val.ToString().empty()) {
                t4.has_del = true;
                t4.del = session_del_val.ToString();
            }
            tiers.push_back(std::move(t4));
        }

        // 1. Resolve function by independent precedence (highest tier wins; default "RFC_READ_TABLE")
        size_t fn_tier_idx = tiers.size();
        std::string fn_source = "default";
        opts.explicitly_set = false;
        for (size_t i = 0; i < tiers.size(); i++) {
            if (tiers[i].has_fn) {
                opts.function_name = NormalizeAndValidateReadTableFunctionName(tiers[i].fn);
                if (opts.function_name.empty()) {
                    opts.function_name = "RFC_READ_TABLE";
                    opts.explicitly_set = false;
                } else {
                    opts.explicitly_set = true;
                }
                fn_tier_idx = i;
                fn_source = tiers[i].name;
                break;
            }
        }
        if (fn_tier_idx == tiers.size()) {
            opts.function_name = "RFC_READ_TABLE";
            opts.explicitly_set = false;
        }
        opts.function_source = fn_source;

        // 2. Resolve delimiter: highest tier that supplies a delimiter wins.
        std::string del_source = "default";
        for (size_t i = 0; i < tiers.size(); i++) {
            if (tiers[i].has_del) {
                ValidateReadTableDelimiter(tiers[i].del);
                opts.delimiter = tiers[i].del;
                del_source = tiers[i].name;
                break;
            }
        }
        opts.delimiter_source = del_source;

        std::string source_info = (fn_source == del_source) ? fn_source : StringUtil::Format("function from %s, delimiter from %s", fn_source, del_source);
        ERPL_TRACE_INFO("sap_rfc", StringUtil::Format(
            "Resolved read table function='%s', delimiter='%s' (source: %s)",
            opts.function_name, opts.delimiter, source_info));

        return opts;
    }

    void ReadTableFunctionDescriptor::ValidateContract(const std::string &source) const
    {
        if (!IsValidContract()) {
            std::string source_info = source.empty() ? "" : StringUtil::Format(" (configured via %s)", source);
            throw InvalidInputException(
                "RFC function '%s'%s does not satisfy the RFC_READ_TABLE interface contract: %s. "
                "Inspect the function signature with SELECT * FROM sap_rfc_describe_function('%s').",
                function_name, source_info, contract_error, function_name);
        }
    }

    ReadCallPlan PlanReadCall(
        const ReadTableFunctionDescriptor &desc,
        const RfcType &rfc_type,
        const std::string &configured_delimiter,
        const std::string &col_name,
        const std::string &table_name,
        const std::string &function_source,
        bool extended)
    {
        ReadCallPlan plan;
        plan.function_name = desc.function_name;
        plan.delimiter = configured_delimiter;

        bool binary = rfc_type.GetTypeId() == RFCTYPE_BYTE;
        if ((extended || binary) && RfcExtendedOutput::IsAvailable(desc)) {
            // Before STRING below: next to the keys, a text needs the separator as well.
            plan.use_et_data = true;
            plan.data_path = "/ET_DATA";
            plan.delimiter = RfcExtendedOutput::SEPARATOR;
        } else if (rfc_type.IsStringType()) {
            if (!desc.supports_et_data || (desc.HasParam("USE_ET_DATA_4_RETURN") && !desc.supports_et_data_switch)) {
                std::string col_info = col_name.empty() ? "" : StringUtil::Format(" column '%s'", SanitizeForErrorMessage(col_name));
                std::string tbl_info = table_name.empty() ? "" : StringUtil::Format(" from table '%s'", SanitizeForErrorMessage(table_name));
                std::string src_info = function_source.empty() ? "" : StringUtil::Format(" (configured via %s)", function_source);
                throw InvalidInputException(
                    "Cannot read string/xstring%s%s using custom reader '%s'%s: reader does not support ET_DATA. "
                    "Specify a reader function that supports ET_DATA.",
                    col_info, tbl_info, SanitizeForErrorMessage(desc.function_name), src_info);
            }
            plan.use_et_data = true;
            plan.data_path = "/ET_DATA";
            if (plan.delimiter.empty()) {
                plan.delimiter = RfcExtendedOutput::IsAvailable(desc) ? RfcExtendedOutput::SEPARATOR
                                                                      : kDefaultReadTableDelimiter;
            }
        } else if (binary && desc.function_name == "RFC_READ_TABLE" &&
                   desc.result_path == "/DATA") {
            // Half a GUID looks like a value and joins like one; refuse it as the
            // STRING columns above are refused.
            throw InvalidInputException(
                "Cannot read binary column '%s' of table '%s': RFC_READ_TABLE on this system returns only the "
                "first half of its bytes. Apply SAP Note 2246160 (USE_ET_DATA_4_RETURN), configure a reader "
                "function that returns the whole value, or leave the column out.",
                SanitizeForErrorMessage(col_name), SanitizeForErrorMessage(table_name));
        } else {
            plan.data_path = desc.result_path;
            if (plan.data_path == "/ET_DATA") {
                plan.use_et_data = true;
                if (plan.delimiter.empty()) {
                    plan.delimiter = kDefaultReadTableDelimiter;
                }
            }
        }
        return plan;
    }

    bool RfcExtendedOutput::IsAvailable(const ReadTableFunctionDescriptor &desc)
    {
        return desc.result_path == "/DATA" && desc.supports_et_data_switch && desc.HasParam("DELIMITER");
    }

    bool RfcExtendedOutput::CutInData(const RfcType &type)
    {
        switch (type.GetTypeId()) {
            case RFCTYPE_BYTE:
            case RFCTYPE_INT2:
            case RFCTYPE_INT:
            case RFCTYPE_INT8:
            case RFCTYPE_FLOAT:
                return true;
            default:
                return false;
        }
    }

    bool RfcExtendedOutput::ShowsConverted(const RfcType &type)
    {
        switch (type.GetTypeId()) {
            case RFCTYPE_INT:
            case RFCTYPE_INT1:
            case RFCTYPE_INT2:
            case RFCTYPE_INT8:
            case RFCTYPE_FLOAT:
                return type.HasConversionExit();
            default:
                return false;
        }
    }

    bool RfcExtendedOutput::SpellsKeyAsData(const RfcType &type)
    {
        switch (type.GetTypeId()) {
            case RFCTYPE_CHAR:
            case RFCTYPE_NUM:
            case RFCTYPE_DATE:
            case RFCTYPE_TIME:
                return true;
            default:
                return false;
        }
    }

    bool RfcExtendedOutput::Carries(const RfcType &type)
    {
        // CL_RFC_READ_TABLE->CONVERT_LINES puts every other type into ET_DATA without WRITE,
        // or WRITEs it under a type that has no conversion exit (NUMC).
        switch (type.GetTypeId()) {
            case RFCTYPE_CHAR:
            case RFCTYPE_NUM:
            case RFCTYPE_DATE:
            case RFCTYPE_TIME:
            case RFCTYPE_BCD:
            case RFCTYPE_BYTE:
            case RFCTYPE_STRING:
            case RFCTYPE_XSTRING:
                return true;
            case RFCTYPE_INT:
            case RFCTYPE_INT1:
            case RFCTYPE_INT2:
            case RFCTYPE_INT8:
            case RFCTYPE_FLOAT:
                return !ShowsConverted(type);
            default:
                return false;
        }
    }

    std::string RfcExtendedOutput::CellText(const RfcType &type, const std::string &cell)
    {
        switch (type.GetTypeId()) {
            case RFCTYPE_INT:
            case RFCTYPE_INT1:
            case RFCTYPE_INT2:
            case RFCTYPE_INT8: {
                // '32.768-', '32,768-' or '32 768-': an integer has no decimals, so
                // whatever is neither digit nor sign separates thousands.
                std::string text;
                for (auto c : cell) {
                    if ((c >= '0' && c <= '9') || c == '-' || c == '+') {
                        text += c;
                    }
                }
                return text;
            }
            case RFCTYPE_FLOAT:
                // ' 1,4285714285714285E-01': always one digit before the decimal sign.
                return StringUtil::Replace(cell, ",", ".");
            case RFCTYPE_CHAR:
            case RFCTYPE_STRING: {
                // As in DATA, and as when a STRING is read alone.
                auto text = cell;
                erpl_text::RTrim(text);
                return text;
            }
            default:
                return cell;
        }
    }

    static bool IsExactNumber(const RfcType &type);
    static std::string NumberDigits(const RfcType &type, const std::string &cell, bool &negative);

    // ' 1,4285714285714285E-01' from ET_DATA or ' 1.428571429E-01' from DATA as characters
    // that sort as the number does, and the number with a decimal point. False if the
    // cell is no number.
    static bool FloatKey(const std::string &cell, std::string &order, std::string &text)
    {
        text = StringUtil::Replace(cell, ",", ".");
        StringUtil::Trim(text);
        double number = 0;
        if (!TryCast::Operation<string_t, double>(string_t(text), number, false)) {
            return false;
        }
        if (number == 0) {
            number = 0;  // no negative zero
            if (!text.empty() && text[0] == '-') {
                text.erase(0, 1);
            }
        }
        uint64_t bits = 0;
        memcpy(&bits, &number, sizeof(bits));
        // IEEE 754 sorts as unsigned once the negative numbers are turned around.
        const auto sign = uint64_t(1) << 63;
        bits = (bits & sign) ? ~bits : bits | sign;
        static constexpr const char *HEX = "0123456789abcdef";
        order.assign(FLOAT_ORDER_WIDTH, '0');
        for (size_t i = FLOAT_ORDER_WIDTH; i-- > 0; bits >>= 4) {
            order[i] = HEX[bits & 0xf];
        }
        return true;
    }

    bool RfcExtendedOutput::IsCutNumber(const RfcType &type, const std::string &cell)
    {
        // Only the sign goes behind a number, so only negative ones are cut.
        return IsExactNumber(type) &&
               (cell.find('*') != std::string::npos || (!cell.empty() && cell[0] == CUT_KEY));
    }

    std::string RfcExtendedOutput::KeyText(const RfcType &type, const std::string &cell)
    {
        switch (type.GetTypeId()) {
            case RFCTYPE_FLOAT: {
                std::string order, text;
                return FloatKey(cell, order, text) ? FLOAT_KEY + order + ' ' + text : cell;
            }
            case RFCTYPE_INT:
            case RFCTYPE_INT1:
            case RFCTYPE_INT2:
            case RFCTYPE_INT8:
            case RFCTYPE_BCD: {
                // In numeric order: the rows a MAX_ROWS or ROWSKIPS cuts off are cut in
                // key order, so it has to be the order SAP sends them in.
                if (IsCutNumber(type, cell)) {
                    // All below the numbers that fit, and alike: the digit that would tell
                    // them apart is gone.
                    return std::string(1, CUT_KEY);
                }
                auto text = CellText(type, cell);
                if (text.find('-') != std::string::npos) {
                    return NEGATIVE_KEY + SortText(type, text).substr(1);
                }
                // Right-justified, as in DATA: '999' sorts before '1000'.
                return text.size() < NUMBER_KEY_WIDTH ? std::string(NUMBER_KEY_WIDTH - text.size(), ' ') + text
                                                      : text;
            }
            default:
                return cell;
        }
    }

    bool RfcExtendedOutput::AppendKey(std::string &key, const RfcType &type, const std::string &cell)
    {
        key += KeyText(type, cell);
        key += '\x1f';
        return !IsCutNumber(type, cell);
    }

    bool RfcExtendedOutput::AppendSortKey(std::string &key, const RfcType &type, const std::string &cell)
    {
        key += SortText(type, cell);
        key += SEPARATOR;
        return !IsCutNumber(type, cell);
    }

    static bool IsExactNumber(const RfcType &type)
    {
        switch (type.GetTypeId()) {
            case RFCTYPE_INT:
            case RFCTYPE_INT1:
            case RFCTYPE_INT2:
            case RFCTYPE_INT8:
            case RFCTYPE_BCD:
                return true;
            default:
                return false;
        }
    }

    // '32.768-' and '  32768-' as '-' and '32768': the sign, and the digits. A packed
    // number keeps its decimal point; both outputs write it as a point.
    static std::string NumberDigits(const RfcType &type, const std::string &cell, bool &negative)
    {
        negative = cell.find('-') != std::string::npos;
        std::string digits;
        for (auto c : cell) {
            if ((c >= '0' && c <= '9') || (c == '.' && type.GetTypeId() == RFCTYPE_BCD)) {
                digits += c;
            }
        }
        return digits;
    }

    bool RfcExtendedOutput::CanFilter(const RfcType &type)
    {
        switch (type.GetTypeId()) {
            case RFCTYPE_CHAR:
            case RFCTYPE_NUM:
            case RFCTYPE_DATE:
            case RFCTYPE_TIME:
            case RFCTYPE_BYTE:
                return true;
            default:
                return IsExactNumber(type);
        }
    }

    std::string RfcExtendedOutput::SortText(const RfcType &type, const std::string &cell)
    {
        if (type.GetTypeId() == RFCTYPE_FLOAT) {
            // Also reads what KeyText made of it.
            if (!cell.empty() && cell[0] == FLOAT_KEY) {
                return cell.substr(1, FLOAT_ORDER_WIDTH);
            }
            std::string order, text;
            if (FloatKey(cell, order, text)) {
                return order;
            }
        }
        if (!IsExactNumber(type)) {
            auto text = cell;
            erpl_text::RTrim(text);
            return text;
        }
        if (IsCutNumber(type, cell)) {
            return std::string();
        }
        // Also reads what KeyText made of a negative number.
        if (!cell.empty() && cell[0] == NEGATIVE_KEY) {
            return "0" + cell.substr(1);
        }
        bool negative = false;
        auto digits = NumberDigits(type, cell, negative);
        if (digits.size() < NUMBER_KEY_WIDTH) {
            digits.insert(0, NUMBER_KEY_WIDTH - digits.size(), '0');
        }
        if (negative) {
            // The larger the digits, the smaller the number.
            for (auto &c : digits) {
                c = c == '.' ? c : (char)('0' + ('9' - c));
            }
        }
        return (negative ? "0" : "1") + digits;
    }

    std::string RfcExtendedOutput::FilterLiteral(const RfcType &type, const std::string &cell)
    {
        std::string text;
        switch (type.GetTypeId()) {
            case RFCTYPE_CHAR:
            case RFCTYPE_NUM:
            case RFCTYPE_DATE:
            case RFCTYPE_TIME:
            case RFCTYPE_BYTE:
                text = cell;
                erpl_text::RTrim(text);
                break;
            default: {
                if (!IsExactNumber(type) || IsCutNumber(type, cell)) {
                    return std::string();
                }
                bool negative = false;
                text = NumberDigits(type, cell, negative);
                text = (negative ? "-" : "") + text;
            }
        }
        // ABAP has no empty literal: a blank is the initial value.
        text = "'" + (text.empty() ? std::string(" ") : StringUtil::Replace(text, "'", "''")) + "'";
        // It has to fit in one line of OPTIONS, behind a blank.
        return text.size() < RfcReadTableBindData::MAX_OPTION_LEN ? text : std::string();
    }

    bool RfcExtendedOutput::Split(const std::string &row, idx_t field_count, std::vector<std::string> &cells,
                                  bool first_takes_rest)
    {
        cells.clear();
        if (field_count == 1 && (first_takes_rest || row == SEPARATOR)) {
            // SAP writes a row whose only field is empty as a lone separator.
            cells.push_back(row == SEPARATOR ? std::string() : row);
            return true;
        }
        size_t start = 0;
        while (true) {
            auto end = row.find(SEPARATOR[0], start);
            cells.push_back(row.substr(start, end == std::string::npos ? std::string::npos : end - start));
            if (end == std::string::npos) {
                break;
            }
            start = end + 1;
        }
        if (first_takes_rest && cells.size() > field_count) {
            auto rest = cells.size() - field_count;
            for (idx_t i = 1; i <= rest; i++) {
                cells[0] += SEPARATOR + cells[i];
            }
            cells.erase(cells.begin() + 1, cells.begin() + 1 + rest);
        }
        return cells.size() == field_count;
    }

    std::string RfcExtendedOutput::IgnoredSwitchMessage(const std::string &table_name,
                                                        const std::string &function_name)
    {
        return StringUtil::Format(
            "sap_read_table('%s'): '%s' was asked for USE_ET_DATA_4_RETURN and returned its rows in DATA all the "
            "same, so they cannot be read. Use a reader function that passes the parameter on.",
            SanitizeForErrorMessage(table_name), SanitizeForErrorMessage(function_name));
    }

    std::string RfcExtendedOutput::SeparatorMessage(const std::string &table_name)
    {
        return StringUtil::Format(
            "sap_read_table('%s'): a value holds the control character U+001F, which separates the fields of a "
            "row, so the row cannot be read. Leave out the column that holds it.",
            SanitizeForErrorMessage(table_name));
    }

    ReadTableFunctionDescriptor ReadTableFunctionDescriptor::Inspect(
        std::shared_ptr<RfcConnection> connection, const std::string &function_name)
    {
        ReadTableFunctionDescriptor desc;
        desc.function_name = function_name;

        if (!connection || !connection->handle) {
            throw InvalidInputException("Cannot inspect RFC function '%s': invalid or null connection",
                                        SanitizeForErrorMessage(function_name));
        }

        std::shared_ptr<RfcFunction> func;
        try {
            func = std::make_shared<RfcFunction>(connection, function_name);
        } catch (const std::exception &ex) {
            throw InvalidInputException(StringUtil::Format("Failed to inspect RFC function '%s': %s",
                                                           SanitizeForErrorMessage(function_name),
                                                           SanitizeForErrorMessage(ex.what(), 512)));
        } catch (...) {
            throw InvalidInputException(StringUtil::Format("Failed to inspect RFC function '%s': unknown error",
                                                           SanitizeForErrorMessage(function_name)));
        }

        bool found_fields = false;
        desc.supports_et_data = false;
        desc.supports_et_data_switch = false;
        desc.result_path.clear();
        desc.contract_error.clear();

        for (auto &param : func->GetParameterInfos()) {
            auto name = param.GetName();
            auto direction = param.GetDirection();
            if (direction != RFC_EXPORT) {
                desc.settable_params.insert(name);
            }
            if (name == "FIELDS") {
                found_fields = true;
            }
        }

        auto result_infos = func->GetResultInfos();
        for (auto &param : result_infos) {
            auto name = param.GetName();
            if (name == "FIELDS") {
                found_fields = true;
            } else if (name == "ET_DATA") {
                desc.supports_et_data = true;
            }
        }
        if (desc.settable_params.find("ET_DATA") != desc.settable_params.end()) {
            desc.supports_et_data = true;
        }

        desc.has_fields = found_fields;
        desc.supports_et_data_switch = desc.supports_et_data && desc.HasParam("USE_ET_DATA_4_RETURN");

        static const std::vector<std::string> candidates = {
            "TBLOUT30000", "TBLOUT8192", "TBLOUT2048", "TBLOUT512", "TBLOUT128", "DATA"
        };
        for (auto &cand : candidates) {
            auto it = std::find_if(result_infos.begin(), result_infos.end(), [&](auto &p) {
                return p.GetName() == cand;
            });
            if (it != result_infos.end()) {
                desc.result_path = "/" + cand;
                break;
            }
        }

        if (desc.result_path.empty() && desc.supports_et_data) {
            desc.result_path = "/ET_DATA";
        }

        // Validate interface contract and record first contract violation if any
        if (!desc.HasParam("QUERY_TABLE")) {
            desc.contract_error = "missing required parameter 'QUERY_TABLE'";
        } else if (!desc.HasParam("FIELDS")) {
            desc.contract_error = "missing required table parameter 'FIELDS'";
        } else if (!desc.HasParam("OPTIONS")) {
            desc.contract_error = "missing required table parameter 'OPTIONS'";
        } else if (!desc.HasParam("ROWSKIPS")) {
            desc.contract_error = "missing required parameter 'ROWSKIPS'";
        } else if (!desc.HasParam("ROWCOUNT")) {
            desc.contract_error = "missing required parameter 'ROWCOUNT'";
        } else if (desc.result_path.empty()) {
            desc.contract_error = "no supported tabular output parameter (DATA, ET_DATA, or TBLOUT*)";
        }

        return desc;
    }

    void RfcReadTableBindData::EnsureReadTableDescriptor(std::shared_ptr<RfcConnection> connection)
    {
        std::string fn;
        std::string src;
        {
            std::lock_guard<std::mutex> guard(fallback_selection_lock);
            if (read_table_descriptor) {
                return;
            }
            fn = read_table_function;
            src = read_table_function_source;
        }
        if (!connection || !connection->handle) {
            throw InvalidInputException("Cannot inspect RFC read table function '%s': invalid or null connection",
                                        SanitizeForErrorMessage(fn));
        }
        // Inspect outside the lock to avoid holding the mutex during remote network I/O
        auto desc = ReadTableFunctionDescriptor::Inspect(connection, fn);
        desc.ValidateContract(src);
        std::lock_guard<std::mutex> guard(fallback_selection_lock);
        if (!read_table_descriptor) {
            read_table_descriptor = std::make_shared<const ReadTableFunctionDescriptor>(std::move(desc));
        }
    }

    bool RfcReadTableBindData::SupportsEtDataSwitch(std::shared_ptr<RfcConnection> connection)
    {
        EnsureReadTableDescriptor(connection);
        return GetReadTableDescriptor()->supports_et_data_switch;
    }

    bool RfcReadTableBindData::TrySelectFallbackReadTableFunction(std::shared_ptr<RfcConnection> connection)
    {
        if (!allow_fallback) {
            return false;
        }

        std::lock_guard<std::mutex> guard(fallback_selection_lock);
        fallback_selection_done = true;
        fallback_selection_succeeded = false;
        return false;
    }

    bool RfcReadTableBindData::ReadTableHasParam(const std::string &param_name)
    {
        std::lock_guard<std::mutex> guard(fallback_selection_lock);
        if (!read_table_descriptor) {
            throw InternalException("RfcReadTableBindData: read_table_descriptor not initialized before checking parameter");
        }
        return read_table_descriptor->HasParam(param_name);
    }

    void RfcReadTableBindData::InitOptionsFromWhereClause(std::string &where_clause)
    {
        options.clear();
        AddOptionsFromWhereClause(where_clause);
    }

    std::vector<std::string> RfcReadTableBindData::ChunkWhereClause(const std::string &where_clause,
                                                                    idx_t max_len)
    {
        std::vector<std::string> parts;
        if (where_clause.empty()) {
            return parts;
        }

        // Mark every position that sits inside a quoted literal.  ABAP escapes an
        // apostrophe by doubling it, and a naive flip-on-every-quote scan handles that
        // for free: the pair flips the state twice and nets out.
        std::vector<bool> in_literal(where_clause.size(), false);
        bool inside = false;
        for (idx_t i = 0; i < where_clause.size(); i++) {
            if (where_clause[i] == '\'') {
                inside = ! inside;
                in_literal[i] = true;
            } else {
                in_literal[i] = inside;
            }
        }

        idx_t start = 0;
        while (start < where_clause.size()) {
            if (where_clause.size() - start <= max_len) {
                parts.push_back(where_clause.substr(start));
                break;
            }

            // Walk back from the hard limit to the last whitespace that is NOT inside a
            // literal.  Breaking inside one -- which the previous whitespace-only rule
            // did whenever a literal contained a space -- leaves an unbalanced
            // apostrophe on both lines and a syntax error on the ABAP side.
            idx_t split = start + max_len;
            while (split > start &&
                   ! (std::isspace(static_cast<unsigned char>(where_clause[split])) && ! in_literal[split])) {
                --split;
            }

            if (split == start) {
                throw std::runtime_error("Could not split WHERE clause into options, "
                                         "the maximal length of a single part of the "
                                         "clause is 70 characters.");
            }

            parts.push_back(where_clause.substr(start, split - start));
            start = split;
        }

        return parts;
    }

    void RfcReadTableBindData::AddOptionsFromWhereClause(std::string &where_clause)
    {
        for (auto &part : ChunkWhereClause(where_clause, MAX_OPTION_LEN)) {
            options.push_back(part);
        }
    }

    void RfcReadTableBindData::InitAndVerifyFields(std::vector<std::string> req_fields)
    {
        if (read_table_function.empty()) {
            read_table_function = "RFC_READ_TABLE";
        }
        duckdb::ValidateReadTableFunctionName(read_table_function);

        auto connection = OpenNewConnection();
        auto available_fields = GetTableFieldMetas(connection, table_name);
        auto req_field_metas = std::map<std::string, Value>();

        if (req_fields.empty()) {
            req_fields = std::vector<std::string>();

            std::transform(available_fields.begin(), available_fields.end(), std::back_inserter(req_fields),
                           [](auto& fm) { return ValueHelper(fm)["FIELDNAME"].ToString(); });
        }

        for (auto &req_field : req_fields)
        {
            auto req_field_it = std::find_if(available_fields.begin(), available_fields.end(),
                                             [&req_field](auto &fm) {
                                                 auto fm_helper = ValueHelper(fm);
                                                 auto field_name = fm_helper["FIELDNAME"].ToString();
                                                 return field_name == req_field;
                                             });
            if (req_field_it == available_fields.end()) {
                throw std::runtime_error(StringUtil::Format("Could not find field %s in table %s", req_field, table_name));
            }

            req_field_metas[req_field] = *req_field_it;
        }

        column_names.clear();
        column_names = req_fields;

        auto output_width = [](Value &fm) -> unsigned int {
            auto helper = ValueHelper(fm);
            auto leng = helper["LENG"].GetValue<unsigned int>();
            unsigned int outputlen = 0;
            try {
                outputlen = helper["OUTPUTLEN"].GetValue<unsigned int>();
            } catch (...) {
            }
            return std::max(leng, outputlen);
        };

        // The key the per-column reads are aligned by (RfcReadRowAlignment). The client
        // is the same on every row of one read, so it is left out.
        align_key_fields.clear();
        align_key_types.clear();
        align_key_width = 0;
        for (auto &fm : available_fields) {
            auto helper = ValueHelper(fm);
            if (helper["KEYFLAG"].ToString() != "X" || helper["DATATYPE"].ToString() == "CLNT") {
                continue;
            }
            align_key_fields.push_back(helper["FIELDNAME"].ToString());
            align_key_types.push_back(GetRfcTypeForFieldMeta(fm));
            align_key_width += output_width(fm) + 1;
        }

        column_types.clear();
        column_widths.clear();
        client_columns.clear();
        for (auto &req_field : req_fields) {
            auto fm = req_field_metas[req_field];
            auto rfc_type = GetRfcTypeForFieldMeta(fm);
            column_types.push_back(rfc_type);
            column_widths.push_back(output_width(fm));

            // The client is implicit in the RFC call itself, and RFC_READ_TABLE's parser
            // rejects any OPTIONS clause that names the client field ("The client field
            // ... "). A join on MANDT produces exactly such a predicate, so remember
            // which columns are CLNT and keep them out of the generated WHERE.
            // DATATYPE is the only place this is visible -- RfcType maps CLNT onto
            // RFCTYPE_CHAR, so by then it is indistinguishable from an ordinary CHAR.
            if (ValueHelper(fm)["DATATYPE"].ToString() == "CLNT") {
                client_columns.insert(req_field);
            }
        }

        EnsureReadTableDescriptor(connection);

        if (!read_table_delimiter.empty() && !ReadTableHasParam("DELIMITER")) {
            std::string del_info = read_table_delimiter_source.empty() ? "" :
                StringUtil::Format(" (configured via %s)", read_table_delimiter_source);
            throw InvalidInputException(
                "RFC function '%s' has no DELIMITER parameter, so READ_TABLE_DELIMITER%s cannot be used. "
                "Drop READ_TABLE_DELIMITER, or pick a reader that declares DELIMITER (e.g. /SAPDS/RFC_READ_TABLE2).",
                SanitizeForErrorMessage(read_table_function), del_info);
        }

        column_state_machines = CreateReadColumnStateMachines();
    }

    std::vector<RfcReadColumnStateMachine> RfcReadTableBindData::CreateReadColumnStateMachines()
    {
        auto ret = std::vector<RfcReadColumnStateMachine>();
        for (idx_t i = 0; i < column_names.size(); i++) {
            ret.push_back(RfcReadColumnStateMachine(this, i, limit));
        }
        return ret;
    }

    void RfcReadTableBindData::ActivateColumns(vector<column_t> &column_ids)
    {
        for (auto &sm : column_state_machines) {
            sm.SetInactive();
        }

        // Record the projection as plain data as well as in the state machines.  The
        // map is what GetProjectedColumnName() reads, so filter pushdown no longer
        // depends on the state machines being reachable from the bind data -- a
        // partitioned scan owns them per worker.  Built once here, read-only after.
        projected_to_rfc_column.assign(column_ids.size(), (idx_t)DConstants::INVALID_INDEX);

        for (idx_t i = 0; i < column_ids.size(); i++) {
            auto is_row_id = IsRowIdColumnId(column_ids[i]);
            auto column_id = is_row_id ? 0 : column_ids[i];
            column_state_machines[column_id].SetActive(i);
            if (is_row_id) {
                column_state_machines[column_id].SetRowIdColumnId();
            }
            projected_to_rfc_column[i] = column_id;
        }

        // Align by key (RfcReadRowAlignment) only if EVERY projected column can carry the
        // key: an aligned batch is put into key order, so a column read without the key
        // next to it would be zipped against a different order. Only readers with
        // RFC_READ_TABLE's DATA layout qualify: their rows are fixed-width, every field
        // padded to its length at the OFFSET FIELDS reports. The TBLOUTxxxx readers
        // (/SAPDS/...) join the fields without padding (AS4USER 'SAP' + DCLNAME reads
        // 'SAPDEMO_...'), so FIELDS' offsets do not locate anything; ET_DATA rows are not
        // cut at offsets either.
        //
        // What DATA cannot carry -- RAW and STRING, a signed integer's extreme values, FLTP's
        // digits, or a column that with the key has more than 512 characters -- needs
        // RfcExtendedOutput. It spells RAW and number keys differently from DATA, so every
        // column of the scan goes through it, except an integer or FLTP with a conversion
        // exit, which only DATA has as stored: its rows are matched by keys that both
        // outputs spell alike, and where that is not possible the scan fails. A single column
        // needs no matching.
        // If a column's type cannot go through it, as DECFLOAT and UTCLONG, the scan is not
        // aligned; with only the key RAW or an integer, DATA and the cut key it is.
        // A cut integer then fails loudly when it is converted; in the key it makes rows look
        // alike, which DuplicateKeyMessage says, and whole rows do without telling them apart.
        // A view without a key is not aligned at all. A STRING
        // in the key is not in DATA at all: SAP leaves it out without a message.
        align_rows = false;
        extended_rows = false;
        data_columns.clear();
        auto desc = read_table_descriptor;
        if (align_key_fields.empty() || !desc || desc->result_path != "/DATA") {
            return;
        }
        idx_t data_column_count = 0;
        bool data_carries = true;
        // Whether ET_DATA would carry everything, did it not apply conversion exits.
        bool extended_carries = RfcExtendedOutput::IsAvailable(*desc);
        bool data_cuts = false;
        bool keys_spelled_alike = true;
        std::string converted_key;
        std::string other_key;
        std::vector<idx_t> converted_columns;
        auto look_at = [&](const RfcType &type) {
            auto plain = type;
            if (RfcExtendedOutput::ShowsConverted(type)) {
                plain = RfcType::FromTypeName("CHAR", 1, 0);
            }
            data_cuts |= RfcExtendedOutput::CutInData(plain);
            extended_carries &= RfcExtendedOutput::Carries(plain);
        };
        for (idx_t k = 0; k < align_key_types.size(); k++) {
            auto &type = align_key_types[k];
            data_carries &= !type.IsStringType();
            look_at(type);
            if (RfcExtendedOutput::ShowsConverted(type)) {
                converted_key = align_key_fields[k];
            }
            if (!RfcExtendedOutput::SpellsKeyAsData(type)) {
                keys_spelled_alike = false;
                other_key = align_key_fields[k];
            }
        }
        for (auto &column_id : column_ids) {
            if (IsRowIdColumnId(column_id)) {
                continue;
            }
            data_column_count++;
            auto &type = column_types[column_id];
            data_carries &= !type.IsStringType() && type.GetTypeId() != RFCTYPE_BYTE &&
                            column_widths[column_id] + 1 + align_key_width <= RfcReadRowAlignment::MAX_DATA_WIDTH;
            look_at(type);
            if (RfcExtendedOutput::ShowsConverted(type)) {
                converted_columns.push_back(column_id);
            }
        }
        if (data_column_count == 0) {
            return;
        }
        bool wants_extended = extended_carries && (!data_carries || data_cuts);
        // A column with an exit comes from DATA, with the key next to it.
        idx_t too_wide = DConstants::INVALID_INDEX;
        for (auto column_id : converted_columns) {
            if (column_widths[column_id] + 1 + align_key_width > RfcReadRowAlignment::MAX_DATA_WIDTH) {
                too_wide = column_id;
            }
        }
        if (converted_key.empty() && converted_columns.empty()) {
            extended_rows = wants_extended;
        } else if (data_column_count == 1) {
            // Nothing to match it with: read alone, each column takes the output it needs.
        } else if (wants_extended && converted_key.empty() && keys_spelled_alike &&
                   too_wide == DConstants::INVALID_INDEX) {
            extended_rows = true;
            data_columns.insert(converted_columns.begin(), converted_columns.end());
        } else if (wants_extended && !data_carries) {
            static constexpr const char *NEEDS_ET_DATA =
                "a STRING or RAW column, or one with more than 512 characters together with the key";
            if (!converted_key.empty()) {
                throw InvalidInputException(
                    "sap_read_table('%s'): key column '%s' has a conversion exit, and only RFC_READ_TABLE's first "
                    "output has it as stored. That output cannot carry %s, so the rows of the column reads cannot "
                    "be matched. Leave such columns out.",
                    SanitizeForErrorMessage(table_name), SanitizeForErrorMessage(converted_key), NEEDS_ET_DATA);
            }
            auto name = SanitizeForErrorMessage(column_names[converted_columns.front()]);
            if (keys_spelled_alike) {
                throw InvalidInputException(
                    "sap_read_table('%s'): column '%s' has a conversion exit and comes from RFC_READ_TABLE's first "
                    "output, where together with the key it has more than 512 characters. Read it on its own, or "
                    "leave it out.",
                    SanitizeForErrorMessage(table_name),
                    SanitizeForErrorMessage(column_names[too_wide]));
            }
            throw InvalidInputException(
                "sap_read_table('%s'): column '%s' has a conversion exit and comes from RFC_READ_TABLE's first "
                "output, but key column '%s' is spelled differently there than in the second, which this query "
                "needs for %s. The rows cannot be matched. Leave out '%s' or those columns.",
                SanitizeForErrorMessage(table_name), name, SanitizeForErrorMessage(other_key), NEEDS_ET_DATA, name);
        }
        align_rows = extended_rows || data_carries;
    }

    // Evaluate one filter against one already-materialised value.
    //
    // Only ever used for predicates that could NOT be handed to SAP.  Row-at-a-time is
    // slow, but this path is the difference between right and wrong answers, and it
    // only runs for the residue.
    using DynamicComparison = std::optional<std::pair<ExpressionType, Value>>;
    struct ResidualFilterState {
        std::unordered_map<const TableFilter *, unique_ptr<ExpressionExecutor>> executors;
        std::unordered_map<const TableFilter *, DynamicComparison> dynamic_snapshots;
    };

    static bool IsResidualFilterEvaluable(const TableFilter &filter) {
        if (duckdb_compat::FilterKind::BLOOM_FILTER &&
            filter.filter_type == *duckdb_compat::FilterKind::BLOOM_FILTER) {
            return true; // A Bloom filter is only an optional pruning hint.
        }
        switch (filter.filter_type) {
        case duckdb_compat::FilterKind::CONSTANT_COMPARISON:
        case duckdb_compat::FilterKind::IS_NULL:
        case duckdb_compat::FilterKind::IS_NOT_NULL:
        case duckdb_compat::FilterKind::IN_FILTER:
        case duckdb_compat::FilterKind::DYNAMIC_FILTER:
        case TableFilterType::EXPRESSION_FILTER:
            return true;
        case duckdb_compat::FilterKind::OPTIONAL_FILTER:
            return true;
        case duckdb_compat::FilterKind::CONJUNCTION_AND:
        case duckdb_compat::FilterKind::CONJUNCTION_OR: {
            const auto &children = filter.filter_type == duckdb_compat::FilterKind::CONJUNCTION_AND
                ? filter.Cast<duckdb_compat::ConjunctionAndFilter>().child_filters
                : filter.Cast<duckdb_compat::ConjunctionOrFilter>().child_filters;
            for (auto &child : children) {
                if (!IsResidualFilterEvaluable(*child)) return false;
            }
            return true;
        }
        case duckdb_compat::FilterKind::STRUCT_EXTRACT:
            return IsResidualFilterEvaluable(*filter.Cast<duckdb_compat::StructFilter>().child_filter);
        default:
            return false;
        }
    }

    static void PrepareResidualFilter(const TableFilter &filter, ClientContext &context,
                                      ResidualFilterState &state) {
        switch (filter.filter_type) {
        case TableFilterType::EXPRESSION_FILTER:
            state.executors.emplace(&filter, make_uniq<ExpressionExecutor>(context, *filter.Cast<ExpressionFilter>().expr));
            break;
        case duckdb_compat::FilterKind::DYNAMIC_FILTER: {
            const auto &dynamic_filter = filter.Cast<duckdb_compat::DynamicFilter>();
            DynamicComparison comparison;
            if (dynamic_filter.filter_data) {
                // The lock is a std::mutex before 2.0 and an annotated_shared_mutex
                // (a std::shared_mutex) in 2.0; lock_guard on its own type fits both.
                auto &filter_lock = dynamic_filter.filter_data->lock;
                std::lock_guard<typename std::decay<decltype(filter_lock)>::type> guard(filter_lock);
                comparison = duckdb_compat::DynamicSnapshot(*dynamic_filter.filter_data);
            }
            state.dynamic_snapshots.emplace(&filter, std::move(comparison));
            break;
        }
        case duckdb_compat::FilterKind::CONJUNCTION_AND:
            for (auto &child : filter.Cast<duckdb_compat::ConjunctionAndFilter>().child_filters)
                PrepareResidualFilter(*child, context, state);
            break;
        case duckdb_compat::FilterKind::CONJUNCTION_OR:
            for (auto &child : filter.Cast<duckdb_compat::ConjunctionOrFilter>().child_filters)
                PrepareResidualFilter(*child, context, state);
            break;
        case duckdb_compat::FilterKind::OPTIONAL_FILTER: {
            auto &child = filter.Cast<duckdb_compat::OptionalFilter>().child_filter;
            if (child && IsResidualFilterEvaluable(*child)) PrepareResidualFilter(*child, context, state);
            break;
        }
        case duckdb_compat::FilterKind::STRUCT_EXTRACT:
            PrepareResidualFilter(*filter.Cast<duckdb_compat::StructFilter>().child_filter, context, state);
            break;
        default:
            break;
        }
    }

    static bool FilterMatchesValue(const TableFilter &filter, const Value &val,
                                   ResidualFilterState &state)
    {
        if (duckdb_compat::FilterKind::BLOOM_FILTER &&
            filter.filter_type == *duckdb_compat::FilterKind::BLOOM_FILTER) return true;
        switch (filter.filter_type) {
            case duckdb_compat::FilterKind::CONSTANT_COMPARISON: {
                auto &const_filter = filter.Cast<duckdb_compat::ConstantFilter>();
                // SQL three-valued logic: a comparison against NULL is never true.
                return val.IsNull() ? false : duckdb_compat::MatchesConstantFilter(const_filter, val);
            }
            case duckdb_compat::FilterKind::IS_NULL:
                return val.IsNull();
            case duckdb_compat::FilterKind::IS_NOT_NULL:
                return ! val.IsNull();
            case duckdb_compat::FilterKind::CONJUNCTION_AND: {
                auto &conj = filter.Cast<duckdb_compat::ConjunctionAndFilter>();
                for (auto &child : conj.child_filters) {
                    if (! FilterMatchesValue(*child, val, state)) {
                        return false;
                    }
                }
                return true;
            }
            case duckdb_compat::FilterKind::CONJUNCTION_OR: {
                auto &conj = filter.Cast<duckdb_compat::ConjunctionOrFilter>();
                for (auto &child : conj.child_filters) {
                    if (FilterMatchesValue(*child, val, state)) {
                        return true;
                    }
                }
                return false;
            }
            case duckdb_compat::FilterKind::IN_FILTER: {
                auto &in_filter = filter.Cast<duckdb_compat::InFilter>();
                if (val.IsNull()) {
                    return false;
                }
                for (auto &v : in_filter.values) {
                    if (! v.IsNull() && v.type() == val.type() && v == val) {
                        return true;
                    }
                }
                return false;
            }
            case duckdb_compat::FilterKind::DYNAMIC_FILTER: {
                auto &comparison = state.dynamic_snapshots.at(&filter);
                if (!comparison) {
                    return true;
                }
                duckdb_compat::ConstantFilter constant_filter(comparison->first, comparison->second);
                return !val.IsNull() && duckdb_compat::MatchesConstantFilter(constant_filter, val);
            }
            case duckdb_compat::FilterKind::OPTIONAL_FILTER: {
                // Enforced, not skipped.  DuckDB's own OptionalFilter::FilterSelection is
                // a no-op, but that is a performance choice rather than a statement that
                // the predicate may be violated: CheckStatistics delegates to the child
                // for zone-map pruning, and table_scan.cpp feeds the child into index-scan
                // comparison extraction.  Both eliminate rows, so the predicate is implied
                // by the query.  DuckDB can afford to skip the exact check because
                // something downstream re-applies it; here the filter was removed from the
                // plan, so nothing would.
                auto &optional_filter = filter.Cast<duckdb_compat::OptionalFilter>();
                return optional_filter.child_filter == nullptr ||
                       !IsResidualFilterEvaluable(*optional_filter.child_filter) ||
                       FilterMatchesValue(*optional_filter.child_filter, val, state);
            }
            case duckdb_compat::FilterKind::STRUCT_EXTRACT: {
                auto &struct_filter = filter.Cast<duckdb_compat::StructFilter>();
                if (val.IsNull()) {
                    return false;
                }
                auto &children = StructValue::GetChildren(val);
                if (struct_filter.child_idx >= children.size()) {
                    return true;
                }
                return FilterMatchesValue(*struct_filter.child_filter, children[struct_filter.child_idx], state);
            }
            case TableFilterType::EXPRESSION_FILTER: {
                auto &expression_filter = filter.Cast<ExpressionFilter>();
                return expression_filter.EvaluateWithConstant(*state.executors.at(&filter), val);
            }
            default:
                // The plan has no filter above a scan that advertises pushdown.
                // Failing closed here prevents a new filter kind from silently
                // changing query results when DuckDB adds one.
                throw NotImplementedException("sap_read_table cannot evaluate table filter type %d",
                                              static_cast<int>(filter.filter_type));
        }
    }

    // DuckDB removes a pushed-down filter from the plan entirely -- TableFunction's
    // `filter_pushdown` is documented as "if NOT supported a filter will be added",
    // so setting it true makes the scan solely responsible for every predicate it is
    // handed.  erpl pushed what RFC_READ_TABLE could express and silently ignored the
    // rest, so a predicate that did not translate returned unfiltered rows.  Confirmed
    // against the trial: `WHERE SEATS_MAX > 350` returned all 40 rows of /DMO/FLIGHT
    // instead of 14, and EXPLAIN shows no FILTER operator above SAP_READ_TABLE.
    //
    // Everything that could not be pushed is therefore applied here instead.
    void RfcReadTableBindData::ApplyResidualFilters(ClientContext &context, DataChunk &output)
    {
        if (residual_filters.empty() || output.size() == 0) {
            return;
        }

        // 2.0 sends ordinary predicates as ExpressionFilter.  Keep one executor per
        // filter and batch; constructing it for each row is prohibitively expensive
        // on catalog tables that span hundreds of batches.
        ResidualFilterState state;
        for (auto &entry : residual_filters) {
            PrepareResidualFilter(*entry.second, context, state);
        }

        SelectionVector sel(STANDARD_VECTOR_SIZE);
        idx_t kept = 0;
        for (idx_t row = 0; row < output.size(); row++) {
            bool matches = true;
            for (idx_t filter_idx = 0; filter_idx < residual_filters.size(); filter_idx++) {
                auto &entry = residual_filters[filter_idx];
                auto val = output.GetValue(entry.first, row);
                if (! FilterMatchesValue(*entry.second, val, state)) {
                    matches = false;
                    break;
                }
            }
            if (matches) {
                sel.set_index(kept++, row);
            }
        }

        if (kept != output.size()) {
            output.Slice(sel, kept);
        }
    }

    void RfcReadTableBindData::AddOptionsFromFilters(duckdb::optional_ptr<duckdb::TableFilterSet> filter_set)
    {
        residual_filters.clear();
        if (filter_set == nullptr) {
            return;
        }
        duckdb_compat::ForEachFilter(*filter_set, [](idx_t, const TableFilter &filter) {
            if (!IsResidualFilterEvaluable(filter)) {
                throw NotImplementedException("sap_read_table cannot evaluate table filter type %d",
                                              static_cast<int>(filter.filter_type));
            }
        });
        if (duckdb_compat::FilterCount(*filter_set) == 0) {
            // A future 2.0 planner may send only multi-column filters.  The
            // iterator rejects those; never silently skip the entire set.
            duckdb_compat::ForEachFilter(*filter_set, [](idx_t, const TableFilter &) {});
            return;
        }

        // The kill switch only stops predicates reaching SAP; it must not stop them being
        // applied, or turning it off would change the answer rather than just the speed.
        if (! GetRfcPushdownFilters()) {
            ERPL_TRACE_DEBUG("sap_rfc", "Filter pushdown disabled by erpl_rfc_pushdown_filters");
            duckdb_compat::ForEachFilter(*filter_set, [&](idx_t projected_column_idx, const TableFilter &filter) {
                residual_filters.emplace_back(projected_column_idx, duckdb_compat::CopyFilter(filter));
            });
            return;
        }

        vector<std::string> filter_entries;
        bool pushed_filters = false;
        bool skipped_filters = false;
        duckdb_compat::ForEachFilter(*filter_set, [&](idx_t projected_column_idx, const TableFilter &filter) {
            auto column_name = GetProjectedColumnName(projected_column_idx);
            // Never generate a predicate on the client field; SAP refuses the whole
            // clause if one appears.  DuckDB still needs the filter applied, so it goes
            // to the residual path rather than being dropped.
            auto transformed = client_columns.count(column_name) > 0
                             ? std::string()
                             : TransformFilter(column_name, filter);
            if (!transformed.empty()) {
                filter_entries.push_back(transformed);
                pushed_filters = true;
            } else {
                skipped_filters = true;
                // Not expressible in ABAP -- so it has to be applied on this side.
                residual_filters.emplace_back(projected_column_idx, duckdb_compat::CopyFilter(filter));
            }
        });

        if (!pushed_filters) {
            ERPL_TRACE_DEBUG("sap_rfc", "Skipping filter pushdown; RFC_READ_TABLE cannot represent any conditions");
            // residual_filters already holds every one of them.
            return;
        }

        // Log if we skipped some filters but still have some to push down
        if (skipped_filters) {
            ERPL_TRACE_INFO("sap_rfc", "Partial filter pushdown: some predicates not supported by RFC_READ_TABLE");
        }

        auto filter_string = StringUtil::Join(filter_entries, " AND ");

        if (! options.empty()) {
            filter_string = " AND " + filter_string;
        }

        AddOptionsFromWhereClause(filter_string);
        ERPL_TRACE_DEBUG_DATA("sap_rfc", "Filter pushdown applied", filter_string);
    }

    std::string RfcReadTableBindData::TransformFilter(std::string &column_name, const TableFilter &filter)
    {
        if (filter.filter_type == TableFilterType::EXPRESSION_FILTER) {
            // 2.0 delivers normal scan predicates as ExpressionFilter.  The legacy
            // switch below cannot see those comparisons.  The compatibility helper
            // only accepts a single-column tree of comparisons and null checks;
            // everything else stays in the local residual evaluator.
            auto tree = duckdb_compat::SimpleExpressionTree(filter);
            if (!tree) {
                return std::string();
            }
            std::function<std::string(const duckdb_compat::FilterExpressionNode &)> render;
            render = [&](const duckdb_compat::FilterExpressionNode &node) -> std::string {
                using Kind = duckdb_compat::FilterExpressionNode::Kind;
                if (node.kind == Kind::COMPARISON) {
                    auto literal = TransformLiteral(node.constant);
                    if (literal.empty() || literal.size() > MAX_OPTION_LEN) {
                        return std::string();
                    }
                    return column_name + " " + TransformComparision(node.comparison_type) + " " + literal;
                }
                if (node.kind == Kind::IS_NULL || node.kind == Kind::IS_NOT_NULL) {
                    return std::string();
                }
                const auto separator = node.kind == Kind::CONJUNCTION_AND ? " AND " : " OR ";
                std::string result;
                for (auto &child : node.children) {
                    auto part = render(child);
                    if (part.empty()) {
                        return std::string();
                    }
                    if (!result.empty()) {
                        result += separator;
                    }
                    result += part;
                    if (result.size() > MAX_PUSHDOWN_CLAUSE_LEN) {
                        return std::string();
                    }
                }
                return result.empty() ? std::string() : "( " + result + " )";
            };
            return render(*tree);
        }
        switch(filter.filter_type)
        {
            // DuckDB expresses `BETWEEN a AND b` on one column as a CONJUNCTION_AND of
            // two ConstantFilters, so without this a range window reaches the server as
            // nothing at all and the full column crosses the wire.
            //
            // All-or-nothing on purpose.  Dropping one arm of an AND widens the
            // predicate (harmless -- DuckDB re-filters), but dropping one arm of an OR
            // *narrows* it and would silently lose rows.  Rather than encode two
            // different rules, neither is pushed partially.
            case duckdb_compat::FilterKind::CONJUNCTION_AND: {
                auto &conj = filter.Cast<duckdb_compat::ConjunctionAndFilter>();
                return TransformConjunction(column_name, conj.child_filters, "AND");
            }
            case duckdb_compat::FilterKind::CONJUNCTION_OR: {
                auto &conj = filter.Cast<duckdb_compat::ConjunctionOrFilter>();
                return TransformConjunction(column_name, conj.child_filters, "OR");
            }
            case duckdb_compat::FilterKind::CONSTANT_COMPARISON: {
                auto &const_filter = filter.Cast<duckdb_compat::ConstantFilter>();

                // TransformComparision maps all six comparison operators; ranges are
                // exactly the shape a date-window extract uses, and leaving them to
                // DuckDB means transferring the whole column first.
                std::string operator_string;
                switch (const_filter.comparison_type) {
                    case ExpressionType::COMPARE_EQUAL:
                    case ExpressionType::COMPARE_NOTEQUAL:
                    case ExpressionType::COMPARE_LESSTHAN:
                    case ExpressionType::COMPARE_GREATERTHAN:
                    case ExpressionType::COMPARE_LESSTHANOREQUALTO:
                    case ExpressionType::COMPARE_GREATERTHANOREQUALTO:
                        operator_string = TransformComparision(const_filter.comparison_type);
                        break;
                    default:
                        return std::string();
                }

                // TransformLiteral doubles embedded apostrophes.  The previous
                // StringUtil::Format("'%s'", ...) did not, so a value like O'Brien
                // closed the literal early and changed what the predicate meant.
                auto constant_string = TransformLiteral(const_filter.constant);
                if (constant_string.empty()) {
                    return std::string();
                }

                // A literal that cannot fit on one 70-char OPTIONS line cannot be sent
                // at all, and the chunker would have to fail on it later.  Decline here,
                // where declining is still free.
                if (constant_string.size() > MAX_OPTION_LEN) {
                    return std::string();
                }

                return StringUtil::Format("%s %s %s", column_name, operator_string, constant_string);
            }
            case duckdb_compat::FilterKind::OPTIONAL_FILTER: {
                auto &optional_filter = filter.Cast<duckdb_compat::OptionalFilter>();
		        return TransformFilter(column_name, *optional_filter.child_filter);
            }
            case duckdb_compat::FilterKind::STRUCT_EXTRACT: {
                auto &struct_filter = filter.Cast<duckdb_compat::StructFilter>();
                auto child_name = KeywordHelper::WriteQuoted(duckdb_compat::Str(struct_filter.child_name), '\"');
                auto new_name = "(" + column_name + ")." + child_name;
                return TransformFilter(new_name, *struct_filter.child_filter);
	        }
            case duckdb_compat::FilterKind::IN_FILTER: {
                auto &in_filter = filter.Cast<duckdb_compat::InFilter>();
                if (in_filter.values.empty()) {
                    return std::string();
                }

                // The old cap was an arbitrary five values, which sent anything wider
                // across the wire in full.  The real constraint is the length of the
                // generated clause, so that is what is checked -- and when it is
                // exceeded the whole list is dropped rather than truncated, because a
                // truncated IN list is a different, narrower predicate.
                string in_list;
                for (auto &val : in_filter.values) {
                    auto literal = TransformLiteral(val);
                    if (literal.empty() || literal.size() > MAX_OPTION_LEN) {
                        return std::string();
                    }
                    if (! in_list.empty()) {
                        in_list += ", ";
                    }
                    in_list += literal;
                    if (in_list.size() > MAX_PUSHDOWN_CLAUSE_LEN) {
                        return std::string();
                    }
                }

                // Spaces inside the parentheses are deliberate: they give the 70-char
                // chunker somewhere legal to break a long list.
                return column_name + " IN ( " + in_list + " )";
            }
            case duckdb_compat::FilterKind::DYNAMIC_FILTER: {
                return std::string();
            }
            case duckdb_compat::FilterKind::IS_NOT_NULL: {
                // Not supported in RFC_READ_TABLE OPTIONS; skip pushdown
                return std::string();
            }
            case duckdb_compat::FilterKind::IS_NULL: {
                // Not supported in RFC_READ_TABLE OPTIONS; skip pushdown
                return std::string();
            }
            default: {
                // Any other filter is evaluated locally by ApplyResidualFilters.
                return std::string();
            }
        }
    }

    // Render a constant the way ABAP's dynamic WHERE expects it, or return "" to
    // decline pushing the predicate at all.
    //
    // The DDIC validates every literal against the field's own type, so a value
    // rendered in DuckDB's spelling is rejected outright: a DATE arrives as
    // '2020-01-01' and the server answers "is not a valid value for D(8,0)" --
    // breaking a query that previously worked, merely because it was never pushed
    // before.  Verified against the trial: quoted CHAR, quoted integers and quoted
    // decimals are all accepted, and DATS wants YYYYMMDD.
    //
    // Anything whose ABAP spelling is not established here is declined rather than
    // guessed.  Declining costs throughput; guessing wrong costs correctness.
    std::string RfcReadTableBindData::TransformLiteral(const Value &val) {
        if (val.IsNull()) {
            return std::string();
        }

        switch (val.type().id()) {
            case LogicalTypeId::VARCHAR:
                return KeywordHelper::WriteQuoted(val.ToString());

            // Quoted numerics are accepted for NUMC/INT/CURR/QUAN/DEC alike, and
            // quoting sidesteps any difference in how ABAP parses a bare number.
            case LogicalTypeId::TINYINT:
            case LogicalTypeId::SMALLINT:
            case LogicalTypeId::INTEGER:
            case LogicalTypeId::BIGINT:
            case LogicalTypeId::HUGEINT:
            case LogicalTypeId::UTINYINT:
            case LogicalTypeId::USMALLINT:
            case LogicalTypeId::UINTEGER:
            case LogicalTypeId::UBIGINT:
            case LogicalTypeId::DECIMAL:
                return KeywordHelper::WriteQuoted(val.ToString());

            case LogicalTypeId::DATE: {
                int32_t year, month, day;
                Date::Convert(DateValue::Get(val), year, month, day);
                return StringUtil::Format("'%04d%02d%02d'", year, month, day);
            }

            case LogicalTypeId::TIME: {
                int32_t hour, minute, second, micros;
                Time::Convert(TimeValue::Get(val), hour, minute, second, micros);

                // SAP TIMS is second-precision; DuckDB TIME is not.  Truncating the
                // fraction changes the predicate rather than approximating it:
                // `t < TIME '09:05:03.500'` must keep a row stored as 09:05:03, but
                // `t < '090503'` rejects it.  `>=` fails the mirror-image way.  Rounding
                // correctly would have to depend on the comparison operator, which this
                // function cannot see -- so decline and let the residual path handle it.
                if (micros != 0) {
                    return std::string();
                }
                return StringUtil::Format("'%02d%02d%02d'", hour, minute, second);
            }

            // Deliberately not pushed:
            //  - TIMESTAMP: SAP splits date and time across two fields, and UTCLONG
            //    is not ISO, so there is no single correct spelling here.
            //  - BLOB: TransformBlob emits Postgres' '\xAB'::BYTEA, which is not ABAP.
            //  - FLOAT/DOUBLE: round-tripping a binary float through a decimal
            //    literal can select a different set of rows than DuckDB would.
            //  - BOOLEAN and everything else: no established ABAP spelling.
            default:
                return std::string();
        }
    }

    std::string RfcReadTableBindData::TransformBlob(const string &val) {
        char const HEX_DIGITS[] = "0123456789ABCDEF";

        string result = "'\\x";
        for(idx_t i = 0; i < val.size(); i++) {
            uint8_t byte_val = static_cast<uint8_t>(val[i]);
            result += HEX_DIGITS[(byte_val >> 4) & 0xf];
            result += HEX_DIGITS[byte_val & 0xf];
        }
        result += "'::BYTEA";
        return result;
    }

    std::string RfcReadTableBindData::TransformConjunction(std::string &column_name,
                                                          const vector<unique_ptr<TableFilter>> &children,
                                                          const std::string &op)
    {
        if (children.empty()) {
            return std::string();
        }

        std::string result;
        for (auto &child : children) {
            auto transformed = TransformFilter(column_name, *child);
            // One unrepresentable arm poisons the whole conjunction -- see the
            // all-or-nothing note at the call site.
            if (transformed.empty()) {
                return std::string();
            }
            if (! result.empty()) {
                result += " " + op + " ";
            }
            result += transformed;
            if (result.size() > MAX_PUSHDOWN_CLAUSE_LEN) {
                return std::string();
            }
        }

        // Explicit parentheses: this subtree may itself be an arm of an enclosing
        // conjunction, and ABAP's precedence is not worth relying on.
        return "( " + result + " )";
    }

    std::string RfcReadTableBindData::CreateExpression(string &column_name, const vector<unique_ptr<TableFilter>> &filters, string op)
    {
        auto filter_strings = std::vector<std::string>();
        for (auto &filter : filters) {
            auto transformed = RfcReadTableBindData::TransformFilter(column_name, *filter);
            if (!transformed.empty()) {
                filter_strings.push_back(transformed);
            }
        }

        if (filter_strings.empty()) {
            return std::string();
        }

        return StringUtil::Join(filter_strings, filter_strings.size(), op, [](auto &s) { return s; });
    }

    std::string RfcReadTableBindData::TransformComparision(ExpressionType type) {
        switch (type) {
            case ExpressionType::COMPARE_EQUAL:
                return "=";
            case ExpressionType::COMPARE_NOTEQUAL:
                // ABAP's dynamic WHERE does not accept '!='.
                return "<>";
            case ExpressionType::COMPARE_LESSTHAN:
                return "<";
            case ExpressionType::COMPARE_GREATERTHAN:
                return ">";
            case ExpressionType::COMPARE_LESSTHANOREQUALTO:
                return "<=";
            case ExpressionType::COMPARE_GREATERTHANOREQUALTO:
                return ">=";
            default:
                throw NotImplementedException("Unsupported expression type");
        }
    }

    std::vector<Value> RfcReadTableBindData::GetTableFieldMetas(std::shared_ptr<RfcConnection> connection, std::string table_name)
    {
        auto args = ArgBuilder().Add("TABNAME", Value(table_name));
        auto func = std::make_shared<RfcFunction>(connection, "DDIF_FIELDINFO_GET");
        auto func_args = args.BuildArgList();
        auto invocation = func->BeginInvocation(func_args);
        auto result_set = invocation->Invoke();

        auto all_field_metas = ListValue::GetChildren(result_set->GetResultValue("/DFIES_TAB"));

        // Filter out non-data fields (e.g., NODE entries from CDS view compositions)
        std::vector<Value> field_metas;
        for (auto &fm : all_field_metas) {
            auto type_name = ValueHelper(fm)["DATATYPE"].ToString();
            if (type_name == "NODE") {
                continue;
            }
            field_metas.push_back(fm);
        }

        return field_metas;
    }

    RfcType RfcReadTableBindData::GetRfcTypeForFieldMeta(Value &DFIES_entry)
    {
        auto entry_helper = ValueHelper(DFIES_entry);
        auto type_name = entry_helper["DATATYPE"].ToString();
        auto length = entry_helper["LENG"].GetValue<unsigned int>();
        auto decimals = entry_helper["DECIMALS"].GetValue<unsigned int>();

        auto type = RfcType::FromTypeName(type_name, length, decimals);
        if (!entry_helper["CONVEXIT"].ToString().empty()) {
            type.SetConversionExit();
        }
        return type;
    }

    RfcRowWindowScheduler::RfcRowWindowScheduler(idx_t window_size_p, idx_t batch_size_p, idx_t max_rows_p,
                                                 idx_t start_rowskips_p)
        : batch_size(batch_size_p == 0 || batch_size_p > (idx_t)std::numeric_limits<int32_t>::max()
                         ? (idx_t)STANDARD_VECTOR_SIZE
                         : batch_size_p),
          max_rows(max_rows_p),
          start_rowskips(start_rowskips_p)
    {
        // Clamp before rounding.  erpl_rfc_partition_window_rows is a UBIGINT the user
        // sets, and rounding a near-max value UP wraps -- a window_size of 0 would make
        // Claim() hand the same offset to every worker forever, which is duplicated
        // rows rather than an error.  Nothing above INT32_MAX is useful anyway: ROWSKIPS
        // is an ABAP INT4, so no window can start beyond it.
        auto requested = window_size_p == 0 ? batch_size : window_size_p;
        auto ceiling = (idx_t)std::numeric_limits<int32_t>::max();
        if (requested > ceiling) {
            requested = ceiling;
        }

        // Round DOWN to a whole number of batches -- rounding down cannot overflow, and
        // every offset stays a multiple of batch_size, which is what keeps
        // ROWSKIPS % ROWCOUNT == 0 for every call this scheduler will ever produce.
        auto batches = requested / batch_size;
        if (batches == 0) {
            batches = 1;
        }
        window_size = batches * batch_size;

        if (start_rowskips > ceiling) {
            start_overflow = true;
            return;
        }

        if (max_rows > 0) {
            has_raw_end = true;
            if (start_rowskips > std::numeric_limits<idx_t>::max() - max_rows) {
                raw_end = std::numeric_limits<idx_t>::max();
            } else {
                raw_end = start_rowskips + max_rows;
            }
        }

        if (start_rowskips == 0) {
            next_offset.store(0, std::memory_order_relaxed);
            initial_window_pending.store(false, std::memory_order_relaxed);
        } else if (start_rowskips < batch_size) {
            // Small skip below the main batch size: hand out one initial "bridge"
            // window starting at a positive aligned offset <= start_rowskips (with
            // warmup up to batch_size) covering [start_rowskips, min(batch_size, raw_end)),
            // then resume full-size parallel windows at batch_size.
            idx_t target = (max_rows > 0 && max_rows < batch_size) ? max_rows : batch_size;
            idx_t bridge_batch = std::min(target, start_rowskips);
            if (bridge_batch == 0) {
                bridge_batch = 1;
            }
            idx_t aligned = (start_rowskips / bridge_batch) * bridge_batch;
            idx_t discard = start_rowskips - aligned;
            idx_t main_start = batch_size;
            idx_t bridge_end = (has_raw_end && raw_end < main_start) ? raw_end : main_start;

            initial_claim.offset = aligned;
            initial_claim.count = bridge_end - start_rowskips;
            initial_claim.batch_size = bridge_batch;
            initial_claim.head_discard = discard;
            initial_claim.allow_warmup = true;
            initial_window_pending.store(true, std::memory_order_relaxed);
            next_offset.store(main_start, std::memory_order_relaxed);
        } else {
            // start_rowskips >= batch_size: align down to a multiple of batch_size,
            // discard the small head remainder inside the first window only, and hand
            // out subsequent full-size windows starting at aligned + window_size.
            idx_t aligned = (start_rowskips / batch_size) * batch_size;
            idx_t discard = start_rowskips - aligned;
            idx_t first_end = aligned + window_size;
            idx_t logical_end = (has_raw_end && raw_end < first_end) ? raw_end : first_end;

            initial_claim.offset = aligned;
            initial_claim.count = logical_end - start_rowskips;
            initial_claim.batch_size = batch_size;
            initial_claim.head_discard = discard;
            initial_claim.allow_warmup = false;
            initial_window_pending.store(true, std::memory_order_relaxed);
            next_offset.store(first_end, std::memory_order_relaxed);
        }
    }

    RfcRowWindowScheduler::ClaimResult RfcRowWindowScheduler::Claim(WindowClaim &out)
    {
        if (exhausted.load(std::memory_order_acquire)) {
            return ClaimResult::EXHAUSTED;
        }

        if (start_overflow) {
            if (!exhausted.exchange(true, std::memory_order_acq_rel)) {
                return ClaimResult::ADDRESS_LIMIT;
            }
            return ClaimResult::EXHAUSTED;
        }

        if (initial_window_pending.exchange(false, std::memory_order_acq_rel)) {
            out = initial_claim;
            return ClaimResult::CLAIMED;
        }

        auto claimed = next_offset.fetch_add(window_size, std::memory_order_relaxed);

        // Check MAX_ROWS termination BEFORE the INT32_MAX ceiling: if earlier windows
        // already satisfied raw_end (e.g. a bounded scan ending near INT32_MAX), this
        // worker has nothing left to read and must retire as EXHAUSTED, not error.
        if (has_raw_end && claimed >= raw_end) {
            return ClaimResult::EXHAUSTED;
        }

        // ROWSKIPS is an ABAP INT4, so a window can never legitimately start beyond
        // INT32_MAX.  Stopping here also keeps next_offset from ever wrapping, which
        // would start handing out offsets that have already been read -- duplicated
        // rows rather than an error.
        //
        // This is reported apart from EXHAUSTED and never as an empty chunk: DuckDB
        // reads an empty chunk as end-of-scan, so collapsing the two would answer a
        // 2.1-billion-row scan with a silently truncated prefix -- trading the
        // duplicate-rows failure this guard prevents for a missing-rows one, which is
        // no better and is what API_REFERENCE promises we do not do.
        //
        // The bound is `claimed > INT32_MAX`, not `> INT32_MAX - window_size`:
        // next_offset is 64-bit so subtracting the window buys no wrap protection, and
        // every individual ROWSKIPS inside the last window is already range-checked
        // loudly in CreateFunctionArguments.  The old bound refused the last legal
        // window start (2,147,450,880 at a 32768 window).
        if (claimed > (idx_t)std::numeric_limits<int32_t>::max()) {
            exhausted.store(true, std::memory_order_release);
            return ClaimResult::ADDRESS_LIMIT;
        }

        idx_t count = window_size;
        if (has_raw_end) {
            // The last window under MAX_ROWS is short.  Only the LOGICAL count
            // shrinks; the caller still requests whole batches from SAP and clips,
            // because a non-aligned ROWCOUNT is rejected server-side.
            auto remaining = raw_end - claimed;
            count = remaining < window_size ? remaining : window_size;
        }

        out.offset = claimed;
        out.count = count;
        out.batch_size = batch_size;
        out.head_discard = 0;
        out.allow_warmup = false;
        return ClaimResult::CLAIMED;
    }

    RfcRowWindowScheduler::ClaimResult RfcRowWindowScheduler::Claim(idx_t &offset, idx_t &count)
    {
        WindowClaim claim;
        auto res = Claim(claim);
        if (res == ClaimResult::CLAIMED) {
            offset = claim.offset;
            count = claim.count;
        }
        return res;
    }

    void RfcRowWindowScheduler::ReportExhausted()
    {
        exhausted.store(true, std::memory_order_release);
    }

    bool RfcRowWindowScheduler::IsExhausted() const
    {
        return exhausted.load(std::memory_order_acquire);
    }

    void RfcReadColumnStateMachine::SetWindow(idx_t offset, unsigned int batch_size,
                                             unsigned int rows_in_window,
                                             unsigned int head_discard,
                                             bool allow_warmup,
                                             unsigned int max_batch_size)
    {
        window_offset = offset;
        desired_batch_size = batch_size;
        fixed_batch_size = !allow_warmup;
        head_discard_remaining = head_discard;
        max_warmup_batch_size = max_batch_size;

        // `limit` does double duty here: for a partitioned window it bounds the
        // logical rows emitted by this window (always > 0), and for a serial scan
        // with ROWSKIPS it carries the query's MAX_ROWS (0 = unlimited).
        limit = rows_in_window;

        fetched_rows = 0;
        batch_row_offset = 0;
        last_actual_batch_size = 0;
        total_rows = 0;
        pending_records = 0;
        batch_count = 0;
        duck_count = 0;
        cardinality = 0;
        has_last_key = false;
        current_invocation = nullptr;
        current_table_handle = nullptr;
        current_batch_rows = 0;
        current_state = ReadTableStates::INIT;
    }

    idx_t RfcReadTableBindData::GetPartitionWindowRows() const
    {
        return GetRfcPartitionWindowRows();
    }

    void RfcReadTableBindData::ResolveEffectiveMaxBatchSize()
    {
        unsigned int active = 0;
        for (auto &sm : column_state_machines) {
            if (sm.Active()) {
                active++;
            }
        }

        // erpl_rfc_fetch_size bounds (columns x batch) for ONE reader.  Each partition
        // worker owns its own state machines and therefore its own SDK result buffers,
        // so without dividing here the budget would be per worker and peak memory would
        // scale with the partition count -- the opposite of what a budget is for.
        //
        // Narrow scans are the point of partitioning, so they must feel this division
        // too -- see MaxBatchSizeForColumnCount, which no longer exempts a single column.
        auto budget = EffectiveFetchSize();
        auto workers = ConcurrentCalls(client_context, GetPartitionCount());
        if (workers > 1 && budget > 0) {
            budget = (unsigned int)std::max<idx_t>(1, (idx_t)budget / workers);
        }

        effective_max_batch_size = RfcReadColumnStateMachine::MaxBatchSizeForColumnCount(
            active, budget);
    }

    bool RfcReadTableBindData::HasMoreResults(std::vector<RfcReadColumnStateMachine> &machines)
    {
        for (auto &sm : machines) {
            if (sm.Active() && !sm.Finished()) {
                return true;
            }
        }

        return false;
    }

    std::vector<RfcReadColumnStateMachine> RfcReadTableBindData::CreateWindowStateMachines()
    {
        auto machines = CreateReadColumnStateMachines();
        for (auto &sm : machines) {
            sm.SetInactive();
        }
        // Re-apply the projection recorded by ActivateColumns(), so a worker's set is
        // activated identically to the bind-owned one.
        for (idx_t projected = 0; projected < projected_to_rfc_column.size(); projected++) {
            auto rfc_col = projected_to_rfc_column[projected];
            if (rfc_col == (idx_t)DConstants::INVALID_INDEX) {
                continue;
            }
            machines[rfc_col].SetActive(projected);
        }
        // The synthetic rowid column is flagged on the bind-owned set; mirror it.
        for (idx_t i = 0; i < column_state_machines.size() && i < machines.size(); i++) {
            if (column_state_machines[i].IsRowIdColumnId()) {
                machines[i].SetRowIdColumnId();
            }
        }
        return machines;
    }

    void RfcReadTableBindData::StepWindow(ClientContext &context, DataChunk &output,
                                          std::vector<RfcReadColumnStateMachine> &machines)
    {
        auto &scheduler = TaskScheduler::GetScheduler(context);

        // One column at a time.  A partitioned scan already has one RFC call in flight
        // per worker; fanning out per column inside each worker would make the
        // concurrent-call count workers x columns, which nothing bounds.  Row
        // parallelism and column parallelism are alternatives here, not a product.
        unsigned int cardinality = 0;
        bool first = true;
        for (auto &sm : machines) {
            if (! sm.Active()) {
                continue;
            }
            TaskExecutor executor(scheduler);
            auto task = sm.CreateTaskForNextStep(executor, output.data[sm.GetProjectedColumnIndex()]);
            executor.ScheduleTask(std::move(task));
            executor.WorkOnTasks();

            if (first) {
                cardinality = sm.GetCardinality();
                first = false;
            } else if (sm.GetCardinality() != cardinality) {
                throw InvalidInputException(
                    RfcReadRowAlignment::CardinalityMessage(table_name, cardinality, sm.GetCardinality()));
            }
        }
        VerifyRowAlignment(machines);

        duckdb_compat::SetChildCardinality(output, cardinality);
    }

    void RfcReadTableBindData::Step(ClientContext &context, DataChunk &output,
                                   std::vector<RfcReadColumnStateMachine> &machines)
    {
        auto &scheduler = TaskScheduler::GetScheduler(context);

        // Snapshot the active state machines so we can throttle scheduling
        // without iterating the machine set twice.
        std::vector<RfcReadColumnStateMachine *> active;
        active.reserve(machines.size());
        for (auto &sm : machines) {
            if (sm.Active()) {
                active.push_back(&sm);
            }
        }

        // Bound the SAP SDK result buffer on wide scans by capping the warm-up
        // batch size to the active column count (issue #69).  Computed here —
        // outside any per-state-machine lock — and read locklessly by the
        // tasks scheduled below; the active set is fixed for the whole scan.
        effective_max_batch_size = RfcReadColumnStateMachine::MaxBatchSizeForColumnCount(
            (unsigned int)active.size(), EffectiveFetchSize());

        // At most ConcurrentCalls() RFC calls at once: schedule that many tasks, wait
        // for all of them (WorkOnTasks), schedule the next ones.
        //
        // We deliberately do NOT call scheduler.SetThreads(): that mutates
        // the global TaskScheduler::requested_thread_count, which gets
        // applied at end-of-query via ClientContext::CleanupInternal ->
        // RelaunchThreads, leaking the per-query setting into the rest of
        // the session.
        idx_t batch_size = ConcurrentCalls(context, active.size());
        if (in_luw) {
            // One session for the whole transaction: its calls are serial anyway.
            batch_size = 1;
        }
        if (batch_size == 0) {
            batch_size = 1;
        }

        for (idx_t start = 0; start < active.size(); start += batch_size) {
            TaskExecutor executor(scheduler);
            idx_t end = std::min<idx_t>(start + batch_size, active.size());
            for (idx_t i = start; i < end; i++) {
                auto &sm = *active[i];
                auto task = sm.CreateTaskForNextStep(executor, output.data[sm.GetProjectedColumnIndex()]);
                executor.ScheduleTask(std::move(task));
            }
            executor.WorkOnTasks();
        }

        if (! AreActiveStateMachineCaridnalitiesEqual(machines)) {
            unsigned int min_rows = std::numeric_limits<unsigned int>::max();
            unsigned int max_rows = 0;
            for (auto &sm : machines) {
                if (sm.Active()) {
                    min_rows = std::min(min_rows, sm.GetCardinality());
                    max_rows = std::max(max_rows, sm.GetCardinality());
                }
            }
            throw InvalidInputException(RfcReadRowAlignment::CardinalityMessage(table_name, min_rows, max_rows));
        }
        VerifyRowAlignment(machines);

        auto cardinality = FirstActiveStateMachineCardinality(machines);
        duckdb_compat::SetChildCardinality(output, cardinality);
    }

    unsigned int RfcReadTableBindData::NActiveStateMachines()
    {
        return std::count_if(column_state_machines.begin(), column_state_machines.end(),
                             [](auto &sm) { return sm.Active(); });
    }


    unsigned int RfcReadTableBindData::FirstActiveStateMachineCardinality(
        std::vector<RfcReadColumnStateMachine> &machines)
    {
        for (auto &sm : machines) {
            if (sm.Active()) {
                return sm.GetCardinality();
            }
        }
        throw std::runtime_error("No active state machine found. This should not happen.");
    }


    bool RfcReadTableBindData::AreActiveStateMachineCaridnalitiesEqual(
        std::vector<RfcReadColumnStateMachine> &machines)
    {
        if (machines.empty()) {
            return false;
        }

        auto ref_state_machine = std::find_if(machines.begin(), machines.end(),
                                                       [](auto &sm) { return sm.Active(); });
        if (ref_state_machine == machines.end()) {
            throw std::runtime_error("No active state machine found. This should not happen.");
        }

        for (auto &sm : machines) {
            if (! sm.Active()) {
                continue;
            }
            if (sm.GetCardinality() != ref_state_machine->GetCardinality()) {
                return false;
            }
        }

        return true;
    }

    std::string RfcReadTableBindData::ToString()
    {
        return StringUtil::Format("BindData(\n\ttable_name=%s, \n\toptions=%s, \n\tcolumn_names=%s, \n\tcolumn_types=%s\n)\n",
                                    table_name, StringUtil::Join(options, options.size(), ", ", [](auto &o) { return o; }),
                                    StringUtil::Join(column_names, column_names.size(), ", ", [](auto &o) { return o; }),
                                    StringUtil::Join(column_types, column_types.size(), ", ", [](auto &o) { return o.GetName(); }));
    }

    double RfcReadTableBindData::GetProgress()
    {
        auto batch_sum = std::accumulate(column_state_machines.begin(), column_state_machines.end(), 0,
                                         [](auto &acc, auto &sm) { return acc + sm.GetBatchCount(); });
        auto progress = (int)(batch_sum / column_state_machines.size()) % 100;
        return progress * 1.0;
    }

    // --------------------------------------------------------------------------------------------

    bool IsRetryableRfcError(const std::string &error_message)
    {
        // Errors from RfcInvocation::Invoke() include the RFC_RC on the first line
        if (error_message.find("RFC_COMMUNICATION_FAILURE") != std::string::npos) {
            return true;
        }

        if (error_message.find("RFC_ABAP_EXCEPTION") != std::string::npos) {
            ERPL_TRACE_WARN_DATA("sap_rfc", "ABAP exception during sap_read_table", error_message);
        }

        return false;
    }

    bool IsSortRefusedError(const std::string &error_message)
    {
        // The parser's message is cut off at 50 characters, in English after "ORDER BY PRIMARY
        // K" and in German before the K.
        return error_message.find("OPTION_NOT_VALID") != std::string::npos &&
               error_message.find("ORDER BY") != std::string::npos;
    }

    RfcReadColumnStateMachine::RfcReadColumnStateMachine(RfcReadTableBindData* bind_data, idx_t column_idx, unsigned int limit)
        : limit(limit), column_idx(column_idx), bind_data(bind_data)
    {
        // When an explicit MAX_ROWS limit is supplied, fit it into a single
        // batch whenever the SAP-side cap allows — that keeps ROWSKIPS=0,
        // ROWCOUNT=limit on the only call, so the server-side
        // ROWSKIPS % ROWCOUNT == 0 invariant is satisfied trivially.  For
        // limits larger than MAX_BATCH_SIZE we keep the warm-up start and
        // rely on the divisibility-aware trim in CreateFunctionArguments.
        if (limit > 0 && limit <= RfcReadColumnStateMachine::MAX_BATCH_SIZE) {
            desired_batch_size = limit;
        }
    }

    RfcReadColumnStateMachine::RfcReadColumnStateMachine(const RfcReadColumnStateMachine& other)
        : active(other.active),
          row_id_column_id(other.row_id_column_id),
          desired_batch_size(other.desired_batch_size),
          window_offset(other.window_offset),
          fixed_batch_size(other.fixed_batch_size),
          fetched_rows(other.fetched_rows),
          head_discard_remaining(other.head_discard_remaining),
          batch_row_offset(other.batch_row_offset),
          last_actual_batch_size(other.last_actual_batch_size),
          max_warmup_batch_size(other.max_warmup_batch_size),
          pending_records(other.pending_records),
          cardinality(other.cardinality),
          batch_count(other.batch_count),
          duck_count(other.duck_count),
          total_rows(other.total_rows),
          limit(other.limit),
          column_idx(other.column_idx),
          projected_column_idx(other.projected_column_idx),
          bind_data(other.bind_data),
          current_state(other.current_state)
    {}

    RfcReadColumnStateMachine::~RfcReadColumnStateMachine()
    {}

    bool RfcReadColumnStateMachine::Active()
    {
        std::lock_guard<mutex> t(thread_lock);
        return active;
    }

    void RfcReadColumnStateMachine::SetInactive()
    {
        std::lock_guard<mutex> t(thread_lock);
        active = false;
    }

    void RfcReadColumnStateMachine::SetActive(idx_t col_idx)
    {
        std::lock_guard<mutex> t(thread_lock);
        active = true;
        projected_column_idx = col_idx;
    }

    bool RfcReadColumnStateMachine::Finished()
    {
        std::lock_guard<mutex> t(thread_lock);
        return current_state == ReadTableStates::FINISHED;
    }

    duckdb::unique_ptr<RfcReadColumnTask> RfcReadColumnStateMachine::CreateTaskForNextStep(duckdb::TaskExecutor &executor, duckdb::Vector &column_output)
    {
        std::lock_guard<mutex> t(thread_lock);

        auto task = duckdb::make_uniq<RfcReadColumnTask>(this, executor, column_output);

        return task;
    }

    unsigned int RfcReadColumnStateMachine::GetRfcColumnIndex()
    {
        std::lock_guard<mutex> t(thread_lock);
        return column_idx;
    }

    unsigned int RfcReadColumnStateMachine::GetProjectedColumnIndex()
    {
        std::lock_guard<mutex> t(thread_lock);
        return projected_column_idx;
    }

    bool RfcReadColumnStateMachine::IsRowIdColumnId()
    {
        std::lock_guard<mutex> t(thread_lock);
        return row_id_column_id;
    }

    void RfcReadColumnStateMachine::SetRowIdColumnId()
    {
        std::lock_guard<mutex> t(thread_lock);
        row_id_column_id = true;
    }

    unsigned int RfcReadColumnStateMachine::GetCardinality()
    {
        std::lock_guard<mutex> t(thread_lock);
        return cardinality;
    }

    unsigned int RfcReadColumnStateMachine::GetBatchCount()
    {
        std::lock_guard<mutex> t(thread_lock);
        return batch_count;
    }

    unsigned int RfcReadColumnStateMachine::GetDesiredBatchSize()
    {
        std::lock_guard<mutex> t(thread_lock);
        return desired_batch_size;
    }

    unsigned int RfcReadColumnStateMachine::NextDesiredBatchSize(unsigned int current,
                                                                 idx_t total_rows_after,
                                                                 unsigned int max_batch_size)
    {
        if (current >= max_batch_size) {
            return current;
        }
        unsigned int next_size = current * 2u;
        if (next_size > max_batch_size) {
            next_size = max_batch_size;
        }
        return (total_rows_after % (idx_t)next_size == 0) ? next_size : current;
    }

    unsigned int RfcReadColumnStateMachine::MaxBatchSizeForColumnCount(unsigned int num_columns,
                                                                       unsigned int concurrent_row_budget)
    {
        // Cap the SAP SDK-side RFC_READ_TABLE result buffer (issue #69).  Each
        // result row carries a fixed-width CHAR work area inside libsapnwrfc,
        // and every projected column reads in parallel and holds its batch
        // resident across all of its LOAD steps — so the peak SDK buffer
        // scales as (columns x batch_size).  Keep that product within the
        // concurrent-row budget, floored to a power of two in
        // [STANDARD_VECTOR_SIZE, MAX_BATCH_SIZE] so the doubling warm-up still
        // reaches the cap cleanly and ROWSKIPS % ROWCOUNT stays valid.
        // A zero budget disables the cap, and a scan with no projected column has
        // nothing to bound. Note that num_columns == 1 is NOT exempt: it used to be,
        // on the reasoning that a narrow scan is already under any sane budget -- but
        // ResolveEffectiveMaxBatchSize divides the budget by the partition count, and
        // a narrow scan is precisely what partitioning is for. Exempting it meant
        // erpl_rfc_fetch_size and partitions silently did nothing to the batch for the
        // one scan shape that most needed them (heaptrack showed 32768-row batches on
        // every worker at partitions=8).
        if (num_columns == 0 || concurrent_row_budget == 0) {
            return MAX_BATCH_SIZE;
        }
        unsigned int per_col = concurrent_row_budget / num_columns;
        unsigned int cap = STANDARD_VECTOR_SIZE;
        while (cap * 2u <= per_col && cap * 2u <= MAX_BATCH_SIZE) {
            cap *= 2u;
        }
        return cap;
    }

    void RfcReadTableBindData::SetRowSkips(unsigned int n)
    {
        if (n > static_cast<unsigned int>(std::numeric_limits<int32_t>::max())) {
            throw InvalidInputException(
                "sap_read_table: ROWSKIPS (%u) exceeds the SAP RFC_READ_TABLE 32-bit integer limit (%d).",
                n, std::numeric_limits<int32_t>::max());
        }
        rowskips = n;
    }

    RfcReadSkipPlan RfcReadColumnStateMachine::PlanInitialSkip(idx_t rowskips, unsigned int limit,
                                                               unsigned int max_batch_size)
    {
        const auto ceiling = static_cast<idx_t>(std::numeric_limits<int32_t>::max());
        if (rowskips > ceiling) {
            throw InvalidInputException(
                "sap_read_table: ROWSKIPS (%llu) exceeds the SAP RFC_READ_TABLE 32-bit integer limit (%d).",
                (unsigned long long)rowskips, std::numeric_limits<int32_t>::max());
        }

        RfcReadSkipPlan plan;
        if (rowskips == 0) {
            plan.aligned_skip = 0;
            plan.head_discard = 0;
            plan.batch_size = (limit > 0 && limit <= MAX_BATCH_SIZE)
                                  ? limit
                                  : static_cast<unsigned int>(STANDARD_VECTOR_SIZE);
            return plan;
        }

        unsigned int cap = (max_batch_size == 0 || max_batch_size > MAX_BATCH_SIZE)
                               ? MAX_BATCH_SIZE
                               : max_batch_size;
        unsigned int target = (limit > 0)
                                  ? std::min(limit, cap)
                                  : std::min<unsigned int>(static_cast<unsigned int>(STANDARD_VECTOR_SIZE), cap);
        unsigned int batch = static_cast<unsigned int>(std::min<idx_t>(static_cast<idx_t>(target), rowskips));
        if (batch == 0) {
            batch = 1;
        }
        idx_t aligned = (rowskips / static_cast<idx_t>(batch)) * static_cast<idx_t>(batch);
        plan.aligned_skip = aligned;
        plan.batch_size = batch;
        plan.head_discard = static_cast<unsigned int>(rowskips - aligned);
        return plan;
    }

    unsigned int RfcReadColumnStateMachine::TrimmedActualBatchSizeForOffset(unsigned int desired,
                                                                            idx_t sap_offset,
                                                                            idx_t raw_remaining)
    {
        if (raw_remaining == 0 || raw_remaining >= static_cast<idx_t>(desired)) {
            return desired;
        }
        if (sap_offset == 0 || (sap_offset % raw_remaining) == 0) {
            return static_cast<unsigned int>(raw_remaining);
        }
        return desired;
    }

    RfcReadBatchRequest RfcReadColumnStateMachine::NextRfcBatchRequest(const std::string &table_name) const
    {
        auto skip = window_offset + fetched_rows;
        if (skip > static_cast<idx_t>(std::numeric_limits<int32_t>::max())) {
            throw std::runtime_error(StringUtil::Format(
                "sap_read_table cannot read past row %d of '%s': RFC_READ_TABLE's "
                "ROWSKIPS is a 32-bit integer. Narrow the read with a WHERE clause "
                "or MAX_ROWS.",
                std::numeric_limits<int32_t>::max(), SanitizeForErrorMessage(table_name)));
        }

        unsigned int actual_batch_size = desired_batch_size;
        if (!fixed_batch_size && limit > 0) {
            idx_t emitted_remaining = (limit > total_rows) ? static_cast<idx_t>(limit - total_rows) : 0;
            idx_t raw_remaining = static_cast<idx_t>(head_discard_remaining) + emitted_remaining;
            actual_batch_size = TrimmedActualBatchSizeForOffset(desired_batch_size, skip, raw_remaining);
        }

        if (actual_batch_size == 0 || (skip % static_cast<idx_t>(actual_batch_size)) != 0) {
            throw InternalException(
                "sap_read_table internal error: unaligned ROWSKIPS=%llu / ROWCOUNT=%u",
                (unsigned long long)skip, actual_batch_size);
        }

        return {static_cast<int32_t>(skip), static_cast<int32_t>(actual_batch_size)};
    }

    void RfcReadColumnStateMachine::ApplyExtractedBatch(unsigned int extracted_from_sap,
                                                        unsigned int actual_batch_size)
    {
        batch_count += 1;
        duck_count = 0;
        current_batch_rows = extracted_from_sap;
        fetched_rows += extracted_from_sap;

        unsigned int discard_now = std::min(extracted_from_sap, head_discard_remaining);
        head_discard_remaining -= discard_now;
        batch_row_offset = discard_now;
        unsigned int usable = extracted_from_sap - discard_now;
        pending_records += usable;

        bool short_read = (extracted_from_sap < actual_batch_size);
        bool reached_limit = (limit > 0 && (static_cast<idx_t>(total_rows) + static_cast<idx_t>(usable) >= static_cast<idx_t>(limit)));

        if (short_read || reached_limit) {
            current_state = ReadTableStates::FINAL_LOAD_TO_DUCKDB;
        } else if (usable == 0) {
            current_state = ReadTableStates::EXTRACT_FROM_SAP;
        } else {
            current_state = ReadTableStates::LOAD_TO_DUCKDB;
        }

        if (!fixed_batch_size && current_state != ReadTableStates::FINAL_LOAD_TO_DUCKDB) {
            unsigned int max_batch = max_warmup_batch_size > 0
                                         ? max_warmup_batch_size
                                         : (bind_data ? bind_data->GetEffectiveMaxBatchSize() : MAX_BATCH_SIZE);
            unsigned int cap = max_batch;
            if (limit > 0) {
                idx_t emitted_after = static_cast<idx_t>(total_rows) + static_cast<idx_t>(usable);
                idx_t raw_rem = static_cast<idx_t>(head_discard_remaining) +
                                (limit > emitted_after ? static_cast<idx_t>(limit) - emitted_after : 0);
                if (raw_rem < static_cast<idx_t>(cap)) {
                    cap = static_cast<unsigned int>(raw_rem);
                }
            }
            if (cap > desired_batch_size) {
                desired_batch_size = NextDesiredBatchSize(desired_batch_size,
                                                          window_offset + fetched_rows, cap);
            }
        }
    }

    bool RfcReadColumnStateMachine::NextEmitRange(idx_t &batch_start, idx_t &batch_end) const
    {
        if (current_batch_rows == 0) {
            return false;
        }
        batch_start = static_cast<idx_t>(batch_row_offset) + static_cast<idx_t>(duck_count) * STANDARD_VECTOR_SIZE;
        if (batch_start >= static_cast<idx_t>(current_batch_rows)) {
            return false;
        }
        batch_end = std::min<idx_t>(batch_start + STANDARD_VECTOR_SIZE, static_cast<idx_t>(current_batch_rows));
        if (limit > 0 && static_cast<idx_t>(total_rows) + (batch_end - batch_start) > static_cast<idx_t>(limit)) {
            idx_t remaining = (limit > total_rows) ? static_cast<idx_t>(limit - total_rows) : 0;
            batch_end = batch_start + remaining;
        }
        return batch_end > batch_start;
    }

    void RfcReadColumnStateMachine::AdvanceEmittedChunk(unsigned int emitted_rows)
    {
        cardinality = emitted_rows;
        duck_count += 1;
        pending_records = (pending_records >= emitted_rows) ? (pending_records - emitted_rows) : 0;
        total_rows += emitted_rows;

        if (limit > 0 && total_rows >= limit) {
            pending_records = 0;
            current_state = ReadTableStates::FINISHED;
            return;
        }

        if (current_state == ReadTableStates::FINAL_LOAD_TO_DUCKDB) {
            current_state = (pending_records > 0) ? ReadTableStates::FINAL_LOAD_TO_DUCKDB : ReadTableStates::FINISHED;
        } else {
            current_state = (pending_records > 0) ? ReadTableStates::LOAD_TO_DUCKDB : ReadTableStates::EXTRACT_FROM_SAP;
        }
    }

    unsigned int RfcReadColumnStateMachine::TrimmedActualBatchSize(unsigned int desired,
                                                                   unsigned int total_rows,
                                                                   unsigned int limit)
    {
        if (limit == 0 || total_rows >= limit) {
            return desired;
        }
        return TrimmedActualBatchSizeForOffset(desired, static_cast<idx_t>(total_rows),
                                               static_cast<idx_t>(limit - total_rows));
    }

    std::shared_ptr<RfcConnection> RfcReadColumnStateMachine::AcquireConnection()
    {
        // Caller already holds thread_lock (we only get here from ExecuteTask).
        // In a transaction every call borrows the transaction's SAP session; there is
        // nothing to cache, and no slot to reserve.
        if (!GetRfcPersistentConnections() || bind_data->InLuw()) {
            return bind_data->OpenNewConnection();
        }
        // On first use, ask the bind-data budget whether this state machine
        // is allowed to cache a connection.  Wide-table scans (BSEG, ACDOCA)
        // have more columns than realistic SAP-side resources can serve in
        // parallel — state machines past the cap fall back to per-batch
        // open/close, which is correct (just slower) for the overflow.
        if (persistent_decision == PersistentDecision::UNDECIDED) {
            persistent_decision = bind_data->TryReservePersistentSlot()
                                      ? PersistentDecision::APPROVED
                                      : PersistentDecision::DENIED;
        }
        if (persistent_decision == PersistentDecision::DENIED) {
            return bind_data->OpenNewConnection();
        }
        auto self = std::this_thread::get_id();
        if (cached_connection && cached_connection->handle != NULL &&
            cached_connection_thread.has_value() && *cached_connection_thread == self) {
            return cached_connection;
        }
        // Stale handle, different worker thread, or no cache yet — drop any
        // existing cache (re-using a connection across threads violates the
        // SDK contract) and open a fresh one for this thread.
        InvalidateCachedConnection();
        cached_connection = bind_data->OpenNewConnection();
        cached_connection_thread = self;
        return cached_connection;
    }

    std::shared_ptr<RfcFunction> RfcReadColumnStateMachine::AcquireFunction(
        std::shared_ptr<RfcConnection> connection, const std::string &function_name)
    {
        // Caller already holds thread_lock and has just called AcquireConnection
        // — `connection` is the live handle to use for this batch.  Only state
        // machines that won the persistent-slot reservation cache the
        // RfcFunction descriptor; the others build a transient one bound to
        // the per-batch connection the caller will close.
        const bool persistent = GetRfcPersistentConnections() &&
                                persistent_decision == PersistentDecision::APPROVED;
        if (!persistent) {
            return std::make_shared<RfcFunction>(connection, function_name);
        }
        if (cached_function && cached_function_name == function_name &&
            cached_connection && cached_connection->handle != NULL) {
            return cached_function;
        }
        cached_function = std::make_shared<RfcFunction>(connection, function_name);
        cached_function_name = function_name;
        return cached_function;
    }

    void RfcReadColumnStateMachine::InvalidateCachedConnection()
    {
        // Caller already holds thread_lock.
        cached_function.reset();
        cached_function_name.clear();
        // The slot is a lease on a live cached connection. Dropping the connection
        // returns it, so a partitioned worker that finishes a window does not keep the
        // budget reserved for a connection it no longer holds, and the next window (or
        // another machine) can win it.
        if (persistent_decision == PersistentDecision::APPROVED && bind_data != nullptr) {
            bind_data->ReleasePersistentSlot();
            persistent_decision = PersistentDecision::UNDECIDED;
        }
        if (cached_connection) {
            try {
                cached_connection->Close();
            } catch (...) {
                // Close on a broken connection may itself fail; best-effort.
            }
            cached_connection.reset();
        }
        cached_connection_thread.reset();
    }

    std::string RfcReadColumnStateMachine::ToString()
    {
        return StringUtil::Format("ReadColumn(\n\tcolumn_idx=%d, \n\tcurrent_state=%s, \n\tdesired_batch_size=%d, \n\tpending_records=%d, \n\tcardinality=%d, \n\tbatch_count=%d, \n\tduck_count=%d\n)\n",
                                    column_idx,
                                    ReadTableStatesToString(current_state).c_str(),
                                    desired_batch_size,
                                    pending_records,
                                    cardinality,
                                    batch_count,
                                    duck_count);
    }

    // --------------------------------------------------------------------------------------------

    // Note: PhysicalOperator constructor has changed in DuckDB v1.4.0
    // This dummy operator is no longer needed or should be handled differently
    // static const duckdb::PhysicalOperator DUMMY_OPERATOR(duckdb::PhysicalOperatorType::INVALID, vector<LogicalType>(), 0, 0);

    RfcReadColumnTask::RfcReadColumnTask(RfcReadColumnStateMachine *owning_state_machine, duckdb::TaskExecutor &executor, duckdb::Vector &current_column_output)
        :  duckdb::BaseExecutorTask(executor), owning_state_machine(owning_state_machine), current_column_output(current_column_output)
    { }

    void RfcReadColumnTask::ExecuteTask()
    {
        std::lock_guard<mutex> t(owning_state_machine->thread_lock);

        auto &current_state = owning_state_machine->current_state;
        auto &cardinality = owning_state_machine->cardinality;

        cardinality = 0;
        bool return_control_to_duck = false;
        while (return_control_to_duck == false) {
            switch(current_state)
            {
                case ReadTableStates::INIT: {
                    current_state = ReadTableStates::EXTRACT_FROM_SAP;
                    break;
                }
                case ReadTableStates::EXTRACT_FROM_SAP: {
                    auto extracted_from_sap = ExecuteNextTableReadForColumn();
                    owning_state_machine->ApplyExtractedBatch(
                        extracted_from_sap, owning_state_machine->last_actual_batch_size);
                    break;
                }
                case ReadTableStates::LOAD_TO_DUCKDB:
                case ReadTableStates::FINAL_LOAD_TO_DUCKDB: {
                    auto emitted = LoadNextBatchToDuckDBColumn();
                    owning_state_machine->AdvanceEmittedChunk(emitted);

                    if (current_state == ReadTableStates::FINISHED) {
                        // No more batches will run on this state machine — release
                        // the cached RFC connection so we don't hold a SAP work
                        // process reservation until query teardown, and drop the
                        // last batch's SDK result buffer now (#69).
                        owning_state_machine->InvalidateCachedConnection();
                        owning_state_machine->current_invocation.reset();
                        owning_state_machine->current_table_handle = nullptr;
                        owning_state_machine->current_batch_rows = 0;
                    }

                    return_control_to_duck = true;
                    break;
                }
                case ReadTableStates::FINISHED: {
                    // Never actually reached / called,
                    // as the Finished() method will return true;
                    break;
                }
            }
        }

        //printf("[%lu] %s\n", owning_state_machine->column_idx, owning_state_machine->ToString().c_str());
    }


    unsigned int RfcReadColumnTask::ExecuteNextTableReadForColumn()
    {
        auto bind_data = owning_state_machine->bind_data;
        auto rfc_type = bind_data->GetColumnType(owning_state_machine->column_idx);
        std::string data_path;
        bool use_et_data = false;

        int attempt = 0;
        int max_attempts = 5;
        int initial_delay = 10000; // milliseconds
        while (attempt < max_attempts) {
            data_path.clear();
            use_et_data = false;
            std::shared_ptr<RfcConnection> connection;
            // Whether this batch's connection is owned by the state machine
            // (don't close on success) vs. per-batch (close on success).
            // Decided after AcquireConnection() so we observe the live
            // persistent_decision — the bind-data slot reservation only
            // resolves on first AcquireConnection() call.
            bool persistent_for_this_batch = false;
            try {
                connection = owning_state_machine->AcquireConnection();
                persistent_for_this_batch =
                    GetRfcPersistentConnections() &&
                    owning_state_machine->HasApprovedPersistentSlot();

                auto read_table_function = bind_data->GetReadTableFunctionName();
                auto read_table_delimiter = bind_data->GetReadTableDelimiter();
                bind_data->EnsureReadTableDescriptor(connection);

                if (rfc_type.IsStringType() && read_table_function == "RFC_READ_TABLE") {
                    if (!bind_data->SupportsEtDataSwitch(connection)) {
                        if (bind_data->AllowsFallback() && bind_data->TrySelectFallbackReadTableFunction(connection)) {
                            read_table_function = bind_data->GetReadTableFunctionName();
                        } else {
                            auto col_name = bind_data->GetRfcColumnNames()[owning_state_machine->column_idx];
                            throw InvalidInputException(
                                "Cannot read string/xstring column '%s' from table '%s'. "
                                "RFC_READ_TABLE does not support USE_ET_DATA_4_RETURN/ET_DATA on this system. "
                                "Apply SAP Note 2246160 or configure a custom reader function that supports ET_DATA.",
                                SanitizeForErrorMessage(col_name), SanitizeForErrorMessage(bind_data->table_name));
                        }
                    }
                }

                auto desc_snapshot = bind_data->GetReadTableDescriptor();
                auto col_name = bind_data->GetRfcColumnNames()[owning_state_machine->column_idx];
                // count(*) reads the first column only to count its rows: half a GUID will do.
                auto plan_type = owning_state_machine->row_id_column_id && rfc_type.GetTypeId() == RFCTYPE_BYTE
                                     ? RfcType::FromTypeName("CHAR", 1, 0) : rfc_type;
                auto plan = PlanReadCall(*desc_snapshot, plan_type, read_table_delimiter,
                                         col_name, bind_data->table_name, bind_data->GetReadTableFunctionSource(),
                                         bind_data->ReadsExtended(owning_state_machine->column_idx) &&
                                             !owning_state_machine->row_id_column_id);
                use_et_data = plan.use_et_data;
                data_path = plan.data_path;
                read_table_function = plan.function_name;
                read_table_delimiter = plan.delimiter;
                // Read alone, an empty text comes back as just the separator.
                owning_state_machine->empty_text =
                    rfc_type.IsStringType() && use_et_data && RfcExtendedOutput::IsAvailable(*desc_snapshot)
                        ? read_table_delimiter : std::string();

                auto func = owning_state_machine->AcquireFunction(connection, read_table_function);
                auto func_args = CreateFunctionArguments(*desc_snapshot, read_table_delimiter, use_et_data);
                auto invocation = func->BeginInvocation(func_args);
                // Execute the RFC call but do NOT materialise the result as a
                // duckdb::Value tree (issue #69 — that layer drove ~95% of all
                // heap allocations).  Resolve the SDK result-table handle
                // instead and stream rows straight into the output Vector
                // during LoadNextBatchToDuckDBColumn.
                invocation->Execute();
                auto extracted = ResolveResultTable(invocation, data_path);

                if (!persistent_for_this_batch) {
                    // Per-batch open/close — either the user disabled the
                    // cache, or this state machine didn't win a persistent
                    // slot from the bind-data budget (wide-table overflow).
                    // Safe to close now: the response data lives in the
                    // function handle (kept alive via current_invocation),
                    // not the connection.
                    connection->Close();
                }
                return extracted;
            }
            catch (std::exception &e) {
                // Drop the cached connection / function on any error so the
                // next attempt opens a clean one.  This also handles the
                // RfcGetFunctionDesc failure case where the cached descriptor
                // could be stale on the next batch.
                owning_state_machine->InvalidateCachedConnection();
                if (!persistent_for_this_batch && connection) {
                    try { connection->Close(); } catch (...) {}
                }
                std::string err_msg(e.what());
                if (!IsRetryableRfcError(err_msg)) {
                    if (rfc_type.IsStringType() && err_msg.find("TABLE_WITHOUT_DATA") != std::string::npos) {
                        // Retry only if this attempt actually CHANGED the function we
                        // call. TrySelectFallbackReadTableFunction returns a cached
                        // success once the switch has happened, and this branch does not
                        // increment `attempt` and does not sleep -- so retrying on a
                        // cached success is an unbounded tight loop hammering SAP, once
                        // per partition worker. Switching is a one-way move, so a second
                        // TABLE_WITHOUT_DATA from the fallback is a real failure.
                        auto before = bind_data->GetReadTableFunctionName();
                        auto fallback_connection = bind_data->OpenNewConnection();
                        try {
                            bind_data->TrySelectFallbackReadTableFunction(fallback_connection);
                            fallback_connection->Close();
                        } catch (...) {
                            try { fallback_connection->Close(); } catch (...) {}
                            throw;
                        }
                        if (bind_data->GetReadTableFunctionName() != before) {
                            // retry immediately with the newly selected function
                            continue;
                        }
                    }
                    if (IsSortRefusedError(err_msg)) {
                        bind_data->SetSortRefused();
                        throw InvalidInputException(
                            "sap_read_table('%s'): SAP cannot sort this view by its key, or it has none. It can only be "
                            "read in one call: without ROWSKIPS and WHOLE_ROWS = false, and without combining a "
                            "DECFLOAT or UTCLONG column with a STRING or RAW one.",
                            SanitizeForErrorMessage(bind_data->table_name));
                    }
                    throw;
                }

                if (bind_data->InLuw()) {
                    // A retry would reuse the transaction's one SAP session -- the one
                    // that just failed. Fail the statement; the transaction rolls back.
                    throw;
                }
                int delay = initial_delay * std::pow(2, attempt);
                ERPL_TRACE_WARN_DATA("sap_rfc", StringUtil::Format("Warning during fetching next batch. Attempt: %d, Delay: %ds", attempt + 1, (int)(delay / 1000.)), err_msg);
                std::this_thread::sleep_for(std::chrono::milliseconds(delay));
                attempt++;
            }
        }

        throw std::runtime_error(StringUtil::Format("Could not complete read task after %d attempts.", max_attempts));
    }

    std::vector<Value> RfcReadColumnTask::CreateFunctionArguments(const ReadTableFunctionDescriptor &desc, const std::string &delimiter, bool use_et_data)
    {
        auto bind_data = owning_state_machine->bind_data;
        auto table_name = bind_data->table_name;
        auto options = bind_data->GetOptions();
        // Two or more columns: carry the key fields so the batches can be aligned
        // (RfcReadRowAlignment; see ActivateColumns for when a scan is aligned).
        owning_state_machine->batch_aligned =
            bind_data->AlignsRows() &&
            use_et_data == bind_data->ReadsExtended(owning_state_machine->column_idx) &&
            !owning_state_machine->row_id_column_id;
        owning_state_machine->batch_extended = owning_state_machine->batch_aligned && use_et_data;
        auto fields = bind_data->GetRfcReadFields((unsigned int)owning_state_machine->column_idx,
                                                  owning_state_machine->batch_aligned);
        owning_state_machine->batch_field_count = fields.size();

        if (!bind_data->options.empty()) {
            auto options_str = StringUtil::Join(bind_data->options, bind_data->options.size(), " | ", [](auto &o) { return o; });
            ERPL_TRACE_DEBUG_DATA("sap_rfc", StringUtil::Format("sap_read_table('%s') options", table_name.c_str()), options_str);
        }

        auto args = ArgBuilder();
        args.Add("QUERY_TABLE", Value(table_name));

        // RFC_READ_TABLE requires ROWSKIPS % ROWCOUNT == 0 server-side and ROWSKIPS
        // is an ABAP INT4. NextRfcBatchRequest computes the aligned (ROWSKIPS, ROWCOUNT)
        // pair and guards the 32-bit integer ceiling loudly.
        auto req = owning_state_machine->NextRfcBatchRequest(table_name);
        // A MAX_ROWS read of one batch gets one row more, which is not returned: its key
        // shows whether the last row is the only one with its key. Row 0 is the one start
        // SAP accepts any ROWCOUNT for.
        if (owning_state_machine->batch_aligned && !owning_state_machine->fixed_batch_size && req.rowskips == 0 &&
            (idx_t)req.rowcount == owning_state_machine->limit) {
            req.rowcount++;
        }
        owning_state_machine->last_actual_batch_size = static_cast<unsigned int>(req.rowcount);
        args.Add("ROWSKIPS", Value::CreateValue<int32_t>(req.rowskips));
        args.Add("ROWCOUNT", Value::CreateValue<int32_t>(req.rowcount));
        ERPL_TRACE_DEBUG("sap_rfc", StringUtil::Format(
            "sap_read_table('%s') RFC call: ROWSKIPS=%d ROWCOUNT=%d",
            table_name.c_str(), req.rowskips, req.rowcount));

        if (desc.HasParam("GET_SORTED")) {
            args.Add("GET_SORTED", Value("X"));
        }
        args.Add("FIELDS", fields);

        if (!delimiter.empty() && desc.HasParam("DELIMITER")) {
            args.Add("DELIMITER", Value(delimiter));
        }
        if (use_et_data && desc.HasParam("USE_ET_DATA_4_RETURN")) {
            args.Add("USE_ET_DATA_4_RETURN", Value("X"));
        }

        if (!options.empty()) {
            args.Add("OPTIONS", options);
        }

        return args.BuildArgList();
    }

    unsigned int RfcReadColumnTask::ResolveResultTable(std::shared_ptr<RfcInvocation> invocation, std::string data_path)
    {
        auto sm = owning_state_machine;
        // Keep the invocation alive: it owns the SDK function handle, and the
        // result-table handle resolved below points into that handle's
        // memory.  It must outlive every LoadNextBatchToDuckDBColumn call for
        // this batch.
        sm->current_invocation = invocation;
        sm->current_table_handle = nullptr;
        sm->current_batch_rows = 0;

        auto func = invocation->GetFunction();
        auto fh = invocation->GetFunctionHandle();
        RFC_ERROR_INFO error_info;

        auto strip_slash = [](const std::string &path) -> std::string {
            auto pos = path.find_first_not_of('/');
            return (pos == std::string::npos) ? std::string() : path.substr(pos);
        };
        auto resolve = [&](const std::string &path, RFC_TABLE_HANDLE &out_tbl, unsigned int &out_rows) -> bool {
            auto param = strip_slash(path);
            if (param.empty()) {
                return false;
            }
            RFC_TABLE_HANDLE tbl = nullptr;
            auto rc = RfcGetTable(fh, std2uc(param).get(), &tbl, &error_info);
            if (rc != RFC_OK || tbl == nullptr) {
                return false;
            }
            unsigned int rows = 0;
            rc = RfcGetRowCount(tbl, &rows, &error_info);
            if (rc != RFC_OK) {
                return false;
            }
            out_tbl = tbl;
            out_rows = rows;
            return true;
        };

        std::string chosen_path = data_path;
        RFC_TABLE_HANDLE tbl = nullptr;
        unsigned int rows = 0;
        if (!resolve(data_path, tbl, rows)) {
            return 0;
        }

        // A wrapper that declares USE_ET_DATA_4_RETURN without passing it on returns
        // its rows in the other table: not the same as having none.
        auto desc = sm->bind_data->GetReadTableDescriptor();
        if (rows == 0 && data_path == "/ET_DATA" && desc && desc->result_path != data_path &&
            desc->HasParam("USE_ET_DATA_4_RETURN")) {
            RFC_TABLE_HANDLE other_tbl = nullptr;
            unsigned int other_rows = 0;
            if (resolve(desc->result_path, other_tbl, other_rows) && other_rows > 0) {
                throw InvalidInputException(RfcExtendedOutput::IgnoredSwitchMessage(sm->bind_data->table_name,
                                                                                    desc->function_name));
            }
        }

        // /SAPDS/RFC_READ_TABLE2 and /BODS/RFC_READ_TABLE2 distribute rows
        // across multiple TBLOUTxxxx output tables based on the projected row
        // width — the SMALLEST TBLOUTxxxx that fits gets populated, the others
        // stay empty.  ResolveReadTableResultPath picks one path at bind time,
        // but the right size depends on this batch's columns.  If our chosen
        // path is empty, probe the other TBLOUTxxxx on the SAME function
        // handle (no extra round-trip) and use whichever has rows.
        if (rows == 0 && data_path.rfind("/TBLOUT", 0) == 0) {
            static const std::vector<std::string> alt_paths = {
                "/TBLOUT128", "/TBLOUT512", "/TBLOUT2048", "/TBLOUT8192", "/TBLOUT30000"
            };
            for (auto &alt : alt_paths) {
                if (alt == data_path) {
                    continue;
                }
                RFC_TABLE_HANDLE alt_tbl = nullptr;
                unsigned int alt_rows = 0;
                if (resolve(alt, alt_tbl, alt_rows) && alt_rows > 0) {
                    chosen_path = alt;
                    tbl = alt_tbl;
                    rows = alt_rows;
                    break;
                }
            }
        }

        // The result row carries the requested column's CSV payload in a
        // single field (e.g. "WA").  Resolve its name + SDK type once from the
        // chosen table param's line structure so the per-row read in
        // LoadNextBatchToDuckDBColumn reuses the exact same conversion the
        // old RfcResultSet path applied.
        auto result_info = func->GetResultInfo(strip_slash(chosen_path));
        auto field_infos = result_info.GetRfcType()->GetFieldInfos();
        if (field_infos.empty()) {
            return 0;
        }
        sm->wa_field_name = field_infos[0].GetName();
        sm->wa_field_type = field_infos[0].GetRfcType();
        sm->current_table_handle = tbl;
        sm->current_batch_rows = rows;
        sm->batch_keys.clear();
        sm->batch_order.clear();
        if (sm->batch_aligned) {
            ResolveRowAlignment(fh, rows);
        }
        return rows;
    }

    // One row of the batch, split into its cells: the column's own, then the keys'.
    std::vector<std::string> RfcReadColumnTask::ReadExtendedRow(unsigned int row_number)
    {
        auto sm = owning_state_machine;
        RFC_ERROR_INFO error_info;
        if (RfcMoveTo(sm->current_table_handle, row_number, &error_info) != RFC_OK) {
            throw std::runtime_error(StringUtil::Format("Failed to move to row %d: %s: %s", (int)row_number,
                                                        rfcrc2std(error_info.code), uc2std(error_info.message)));
        }
        auto row = RfcGetCurrentRow(sm->current_table_handle, &error_info);
        auto line = sm->wa_field_type->ConvertRfcValueFromContainer(row, sm->wa_field_name);
        std::vector<std::string> cells;
        // Only the keys come after the column, so a separator inside its value does no harm.
        if (!RfcExtendedOutput::Split(line.IsNull() ? std::string() : line.ToString(), sm->batch_field_count, cells,
                                      true)) {
            throw InvalidInputException(RfcExtendedOutput::SeparatorMessage(sm->bind_data->table_name));
        }
        return cells;
    }

    void RfcReadColumnTask::ReadExtendedKeys(unsigned int rows)
    {
        auto sm = owning_state_machine;
        auto column_name = sm->bind_data->GetRfcColumnNames()[sm->column_idx];
        auto &key_fields = sm->bind_data->GetAlignKeyFields();
        auto &key_types = sm->bind_data->GetAlignKeyTypes();
        sm->batch_keys.reserve(rows);
        for (unsigned int i = 0; i < rows; i++) {
            auto cells = ReadExtendedRow(i);
            std::string key;
            // The order GetRfcReadFields asked for: a key that is the column itself is not repeated.
            idx_t next = 1;
            for (idx_t k = 0; k < key_fields.size(); k++) {
                auto &cell = key_fields[k] == column_name ? cells[0] : cells[next++];
                if (!RfcExtendedOutput::AppendKey(key, key_types[k], cell)) {
                    break;
                }
            }
            sm->batch_keys.push_back(std::move(key));
        }
    }

    // Cuts every row's key out of the batch, orders the batch by it, and refuses a key
    // that repeats.
    void RfcReadColumnTask::ResolveRowAlignment(RFC_FUNCTION_HANDLE fh, unsigned int rows)
    {
        auto sm = owning_state_machine;
        auto bind_data = sm->bind_data;
        auto &table_name = bind_data->table_name;

        bool key_cut = false;
        if (sm->batch_extended) {
            ReadExtendedKeys(rows);
        } else {
            key_cut = ReadFixedWidthKeys(fh, rows);
        }
        sm->batch_order = RfcReadRowAlignment::KeyOrder(sm->batch_keys);
        // Without RfcExtendedOutput only half of a RAW key is there, and halves repeat
        // although the keys do not. SAP sorted the rows by the whole key, and KeyOrder is
        // stable, so rows with equal halves keep that order in every column.
        if (rows == 0 || (key_cut && bind_data->ReadTableHasParam("GET_SORTED"))) {
            return;
        }
        auto duplicate = RfcReadRowAlignment::FirstDuplicate(sm->batch_keys, sm->batch_order);
        if (duplicate != DConstants::INVALID_INDEX) {
            sm->repeated_key = true;
            throw InvalidInputException(RfcReadRowAlignment::DuplicateKeyMessage(
                table_name, sm->batch_keys[sm->batch_order[duplicate]]));
        }
        // The same across the boundary to the batch before.
        auto &first_key = sm->batch_keys[sm->batch_order.front()];
        if (!sm->has_last_key) {
            sm->first_key = first_key;
        } else if (sm->last_key == first_key) {
            sm->repeated_key = true;
            throw InvalidInputException(RfcReadRowAlignment::DuplicateKeyMessage(table_name, first_key));
        }
        sm->last_key = sm->batch_keys[sm->batch_order.back()];
        sm->has_last_key = true;
    }

    std::vector<std::pair<unsigned int, unsigned int>> ReadFieldSlices(RfcInvocation &invocation,
                                                                       const std::vector<std::string> &names,
                                                                       const std::string &table_name)
    {
        RFC_ERROR_INFO error_info;
        // The FIELDS row's own types (FIELDNAME CHAR, OFFSET/LENGTH NUMC in RFC_DB_FLD),
        // converted the same way every other result field is.
        std::map<std::string, std::shared_ptr<RfcType>> fields_row_types;
        try {
            auto fields_param = invocation.GetFunction()->GetResultInfo("FIELDS");
            for (auto &field : fields_param.GetRfcType()->GetFieldInfos()) {
                fields_row_types[field.GetName()] = field.GetRfcType();
            }
        } catch (...) {
        }
        auto get_text = [&](RFC_STRUCTURE_HANDLE row, const std::string &name) -> std::string {
            auto it = fields_row_types.find(name);
            if (it == fields_row_types.end()) {
                return std::string();
            }
            auto value = it->second->ConvertRfcValueFromContainer(row, name);
            if (value.IsNull()) {
                return std::string();
            }
            auto text = value.ToString();
            erpl_text::Trim(text);
            return text;
        };

        RFC_TABLE_HANDLE fields = nullptr;
        unsigned int field_count = 0;
        if (RfcGetTable(invocation.GetFunctionHandle(), std2uc("FIELDS").get(), &fields, &error_info) != RFC_OK ||
            fields == nullptr || RfcGetRowCount(fields, &field_count, &error_info) != RFC_OK) {
            throw InvalidInputException("sap_read_table('%s'): the reader returned no FIELDS table, so its "
                                        "rows cannot be taken apart.", SanitizeForErrorMessage(table_name));
        }
        std::map<std::string, std::pair<unsigned int, unsigned int>> slices;
        for (unsigned int i = 0; i < field_count; i++) {
            if (RfcMoveTo(fields, i, &error_info) != RFC_OK) {
                break;
            }
            auto row = RfcGetCurrentRow(fields, &error_info);
            auto name = StringUtil::Upper(get_text(row, "FIELDNAME"));
            auto offset = get_text(row, "OFFSET");
            auto length = get_text(row, "LENGTH");
            if (name.empty() || offset.empty() || length.empty()) {
                continue;
            }
            try {
                slices[name] = {(unsigned int)std::stoul(offset), (unsigned int)std::stoul(length)};
            } catch (...) {
            }
        }

        std::vector<std::pair<unsigned int, unsigned int>> result;
        for (auto &name : names) {
            auto it = slices.find(StringUtil::Upper(name));
            if (it == slices.end()) {
                throw InvalidInputException("sap_read_table('%s'): the reader did not report where field '%s' is "
                                            "in its result row, so its rows cannot be taken apart.",
                                            SanitizeForErrorMessage(table_name), SanitizeForErrorMessage(name));
            }
            result.push_back(it->second);
        }
        return result;
    }

    // Cuts every row's key out of the batch.
    bool RfcReadColumnTask::ReadFixedWidthKeys(RFC_FUNCTION_HANDLE fh, unsigned int rows)
    {
        auto sm = owning_state_machine;
        auto bind_data = sm->bind_data;
        auto &table_name = bind_data->table_name;
        RFC_ERROR_INFO error_info;

        if (!sm->wa_field_type || sm->wa_field_type->GetCompatibleDuckDbType() != LogicalTypeId::VARCHAR ||
            sm->wa_field_type->IsStringType()) {
            throw InvalidInputException("sap_read_table('%s'): the reader's result row is not a fixed-width "
                                        "character field, so the column reads cannot be aligned by key.",
                                        SanitizeForErrorMessage(table_name));
        }

        auto &key_fields = bind_data->GetAlignKeyFields();
        std::vector<std::string> names = {bind_data->GetRfcColumnNames()[sm->column_idx]};
        names.insert(names.end(), key_fields.begin(), key_fields.end());
        auto slices = ReadFieldSlices(*sm->current_invocation, names, table_name);
        sm->value_offset = slices[0].first;
        sm->value_length = slices[0].second;
        sm->key_slices.assign(slices.begin() + 1, slices.end());
        bool key_cut = false;
        auto &key_types = bind_data->GetAlignKeyTypes();
        for (idx_t i = 0; i < key_fields.size(); i++) {
            // A RAW field's hex text needs two characters per byte.
            key_cut |= key_types[i].GetTypeId() == RFCTYPE_BYTE &&
                       sm->key_slices[i].second < 2 * key_types[i].GetLength();
        }

        auto wa_len = sm->wa_field_type->GetLength();
        auto wa_name = std2uc(sm->wa_field_name);
        std::vector<SAP_UC> buf(wa_len + 1);
        sm->batch_keys.reserve(rows);
        for (unsigned int i = 0; i < rows; i++) {
            if (RfcMoveTo(sm->current_table_handle, i, &error_info) != RFC_OK) {
                throw std::runtime_error(StringUtil::Format("Failed to move to row %d: %s: %s", (int)i,
                                                            rfcrc2std(error_info.code), uc2std(error_info.message)));
            }
            auto row = RfcGetCurrentRow(sm->current_table_handle, &error_info);
            if (RfcGetChars(row, wa_name.get(), buf.data(), wa_len, &error_info) != RFC_OK) {
                throw std::runtime_error(StringUtil::Format("Failed to read row %d: %s: %s", (int)i,
                                                            rfcrc2std(error_info.code), uc2std(error_info.message)));
            }
            std::string key;
            for (idx_t k = 0; k < sm->key_slices.size(); k++) {
                auto &slice = sm->key_slices[k];
                std::string cell;
                if (slice.first < wa_len) {
                    auto len = std::min(slice.second, wa_len - slice.first);
                    cell = uc2std(buf.data() + slice.first, len, true);
                }
                if (!RfcExtendedOutput::AppendKey(key, key_types[k], cell)) {
                    break;
                }
            }
            sm->batch_keys.push_back(std::move(key));
        }
        return key_cut;
    }

    unsigned int RfcReadColumnTask::LoadNextBatchToDuckDBColumn()
    {
        auto sm = owning_state_machine;
        sm->chunk_keys.clear();

        auto table_handle = sm->current_table_handle;
        if (sm->current_batch_rows == 0 || table_handle == nullptr) {
            return 0;
        }

        idx_t batch_start = 0, batch_end = 0;
        if (!sm->NextEmitRange(batch_start, batch_end)) {
            return 0;
        }

        // Hoist per-cell lookups out of the loop.  rfc_type is the column's
        // real DDIC type (drives DATE/TIME/BCD parsing in ConvertCsvValue);
        // wa_type/wa_name name the SDK result field carrying the CSV payload.
        const auto rfc_type = sm->bind_data->GetColumnType(sm->column_idx);
        auto wa_type = sm->wa_field_type;
        const auto wa_name = sm->wa_field_name;
        const bool is_row_id = sm->row_id_column_id;

        RFC_ERROR_INFO error_info;
        idx_t row_idx = 0;
        if (sm->batch_extended && !is_row_id) {
            for (idx_t i = batch_start; i < batch_end; ++i, ++row_idx) {
                auto sdk_row = sm->batch_order[i];
                auto cell = RfcExtendedOutput::CellText(rfc_type, ReadExtendedRow(sdk_row)[0]);
                current_column_output.SetValue(row_idx, ParseCsvValue(rfc_type, Value(cell)));
                sm->chunk_keys.push_back(sm->batch_keys[sdk_row]);
            }
            return row_idx;
        }
        if (sm->batch_aligned && !is_row_id) {
            // Key-aligned batch (RfcReadRowAlignment): rows in key order, the value cut
            // out of the row at the offset the reader reported.
            auto wa_len = wa_type->GetLength();
            auto wa_uc_name = std2uc(wa_name);
            std::vector<SAP_UC> buf(wa_len + 1);
            for (idx_t i = batch_start; i < batch_end; ++i, ++row_idx) {
                auto sdk_row = sm->batch_order[i];
                if (RfcMoveTo(table_handle, sdk_row, &error_info) != RFC_OK) {
                    throw std::runtime_error(StringUtil::Format("Failed to move to row %d: %s: %s", (int)sdk_row,
                                                                rfcrc2std(error_info.code), uc2std(error_info.message)));
                }
                auto row_handle = RfcGetCurrentRow(table_handle, &error_info);
                if (RfcGetChars(row_handle, wa_uc_name.get(), buf.data(), wa_len, &error_info) != RFC_OK) {
                    throw std::runtime_error(StringUtil::Format("Failed to read row %d: %s: %s", (int)sdk_row,
                                                                rfcrc2std(error_info.code), uc2std(error_info.message)));
                }
                Value cell = Value("");
                if (sm->value_offset < wa_len) {
                    auto len = std::min(sm->value_length, wa_len - sm->value_offset);
                    cell = rfc2duck(buf.data() + sm->value_offset, len, true);
                }
                current_column_output.SetValue(row_idx, ParseCsvValue(rfc_type, cell));
                sm->chunk_keys.push_back(sm->batch_keys[sdk_row]);
            }
            return row_idx;
        }
        for (idx_t i = batch_start; i < batch_end; ++i, ++row_idx) {
            if (is_row_id) {
                // Synthetic rowid column — no SAP payload to read.
                current_column_output.SetValue(row_idx, Value::BIGINT(42));
                continue;
            }
            auto rc = RfcMoveTo(table_handle, (unsigned int)i, &error_info);
            if (rc != RFC_OK) {
                throw std::runtime_error(StringUtil::Format("Failed to move to row %d: %s: %s",
                                                            (int)i, rfcrc2std(error_info.code), uc2std(error_info.message)));
            }
            auto row_handle = RfcGetCurrentRow(table_handle, &error_info);
            // Stream straight from the SDK handle: read the CSV field, parse
            // it to the column's type, write into the output Vector.  No
            // whole-batch duckdb::Value materialisation (issue #69).
            auto wa_value = wa_type->ConvertRfcValueFromContainer(row_handle, wa_name);
            if (!sm->empty_text.empty() && !wa_value.IsNull() && wa_value.ToString() == sm->empty_text) {
                wa_value = Value("");
            }
            current_column_output.SetValue(row_idx, ParseCsvValue(rfc_type, wa_value));
        }
        return row_idx;
    }

    Value RfcReadColumnTask::ParseCsvValue(const RfcType &rfc_type, const Value &orig) const
    {
        if (owning_state_machine->row_id_column_id) {
            return Value::BIGINT(42);
        }
        return rfc_type.ConvertCsvValue(orig);
    }

    // --------------------------------------------------------------------------------------------
    std::string ReadTableStatesToString(ReadTableStates &state)
    {
        switch (state) {
            case ReadTableStates::INIT: return "INIT";
            case ReadTableStates::EXTRACT_FROM_SAP: return "EXTRACT_FROM_SAP";
            case ReadTableStates::LOAD_TO_DUCKDB: return "LOAD_TO_DUCKDB";
            case ReadTableStates::FINAL_LOAD_TO_DUCKDB: return "FINAL_LOAD_TO_DUCKDB";
            case ReadTableStates::FINISHED: return "FINISHED";
            default: return "UNKNOWN";
        }
    }

} // namespace duckdb
