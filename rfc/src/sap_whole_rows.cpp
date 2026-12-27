#include "sap_whole_rows.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>
#include <thread>

#include "duckdb_argument_helper.hpp"
#include "duckdb_compat.hpp"
#include "sap_function.hpp"
#include "erpl_tracing.hpp"

namespace duckdb
{
    // RfcWholeRowPager ----------------------------------------------------------------

    static std::string ChangedMessage(const std::string &table_name)
    {
        return StringUtil::Format(
            "sap_read_table('%s'): the table changed while it was being read, or a row returned before has the "
            "same key as a later one. Run the query again with WHOLE_ROWS = true, while nothing writes to the "
            "table.", SanitizeForErrorMessage(table_name));
    }

    RfcWholeRowPager::RfcWholeRowPager(std::string table_name_p, Fetch fetch_p, KeyOf key_of_p, Limits limits_p)
        : table_name(std::move(table_name_p)), fetch(std::move(fetch_p)), key_of(std::move(key_of_p)), limits(limits_p)
    {
        if (limits.page_rows == 0) {
            limits.page_rows = STANDARD_VECTOR_SIZE;
        }
    }

    void RfcWholeRowPager::ResumeAfter(idx_t rows, const std::string &key)
    {
        returned = rows;
        if (rows > 0) {
            GoOnAt(rows, key);
        }
    }

    void RfcWholeRowPager::GoOnAt(idx_t row, const std::string &key)
    {
        // SAP accepts only multiples of the page size.
        offset = row / limits.page_rows * limits.page_rows;
        overlap = row - offset;
        done_key = key;
        has_done_key = true;
    }

    std::vector<std::string> RfcWholeRowPager::Next()
    {
        std::vector<std::string> rows;
        while (rows.empty() && !finished) {
            if (returned == 0 && limits.max_rows > 0 && limits.max_rows <= limits.page_rows) {
                // Any rows will do, so one call is all there is.
                rows = fetch(0, limits.max_rows, nullptr);
                finished = true;
            } else if (!key_of) {
                rows = ReadAtOnce();
                finished = true;
            } else if (!limits.can_filter) {
                rows = ReadRestAtOnce();
                finished = true;
            } else {
                rows = ReadPage();
            }
        }
        if (limits.max_rows > 0 && returned + rows.size() >= limits.max_rows) {
            rows.resize(limits.max_rows - returned);
            finished = true;
        }
        returned += rows.size();
        return rows;
    }

    std::vector<std::string> RfcWholeRowPager::ReadAtOnce(const std::string *like)
    {
        const auto most = limits.max_call_rows;
        const auto wanted = limits.max_rows > 0 ? limits.max_rows - returned : 0;
        if (wanted > 0 && (most == 0 || wanted <= most)) {
            // The read ends within these rows, whichever they are.
            return fetch(0, wanted, like);
        }
        auto rows = fetch(0, most == 0 ? 0 : most + 1, like);
        if (most > 0 && rows.size() > most) {
            throw InvalidInputException(
                "sap_read_table('%s'): more than %llu rows %s, and only a single RFC call reads them without losing "
                "or repeating any. Add a FILTER or MAX_ROWS, or raise FETCH_SIZE to at least the number of rows.",
                SanitizeForErrorMessage(table_name), (unsigned long long)most,
                like ? "have the same key" : "have no key that pages can be cut by");
        }
        return rows;
    }

    // No pages: the last key of one could not be asked for. The rows returned before have a
    // key each of their own and are the first in key order.
    std::vector<std::string> RfcWholeRowPager::ReadRestAtOnce()
    {
        const auto before = returned;
        returned = 0;
        auto rows = ReadAtOnce();
        returned = before;
        if (before == 0) {
            return rows;
        }
        if (rows.size() < before || key_of(rows[before - 1]) != done_key ||
            (rows.size() > before && key_of(rows[before]) <= done_key)) {
            throw InvalidInputException(ChangedMessage(table_name));
        }
        rows.erase(rows.begin(), rows.begin() + before);
        return rows;
    }

    std::vector<std::string> RfcWholeRowPager::ReadPage()
    {
        auto rows = fetch(offset, limits.page_rows, nullptr);

        // SAP sorts by key, so the keys ascend. If they do not (a database that sorts text
        // differently), nothing says where a key's rows end, and pages cannot be cut.
        std::string key;
        std::string last_key;
        idx_t last_start = 0;  // the first row of the page's last key
        idx_t done = 0;        // rows returned before
        for (idx_t i = 0; i < rows.size(); i++) {
            key = key_of(rows[i]);
            if (i > 0 && key < last_key) {
                if (returned > 0) {
                    throw InvalidInputException(
                        "sap_read_table('%s'): SAP does not return the rows in key order, so they can only be read "
                        "in one RFC call. Add a FILTER or MAX_ROWS that leaves fewer rows.",
                        SanitizeForErrorMessage(table_name));
                }
                finished = true;
                return ReadAtOnce();
            }
            if (i == 0 || key != last_key) {
                last_start = i;
                last_key = key;
            }
            done += has_done_key && key <= done_key ? 1 : 0;
        }
        if (done != overlap) {
            throw InvalidInputException(ChangedMessage(table_name));
        }
        if (rows.size() < limits.page_rows) {
            finished = true;
            rows.erase(rows.begin(), rows.begin() + done);
            return rows;
        }

        // The last key's rows may go on in the next page: read them all at once.
        auto same_key = ReadAtOnce(&rows.back());
        for (auto &row : same_key) {
            if (key_of(row) != last_key) {
                throw InvalidInputException("sap_read_table('%s'): SAP was asked for the rows of one key and returned "
                                            "another one's.", SanitizeForErrorMessage(table_name));
            }
        }
        GoOnAt(offset + last_start + same_key.size(), last_key);

        rows.resize(last_start);
        rows.erase(rows.begin(), rows.begin() + done);
        rows.insert(rows.end(), std::make_move_iterator(same_key.begin()), std::make_move_iterator(same_key.end()));
        return rows;
    }

    // RfcWholeRowReader ---------------------------------------------------------------

    duckdb::unique_ptr<RfcWholeRowReader> RfcWholeRowReader::Create(RfcReadTableBindData &bind_data,
                                                                    const vector<column_t> &column_ids,
                                                                    std::string &why_not)
    {
        auto desc = bind_data.GetReadTableDescriptor();
        if (desc->result_path != "/DATA") {
            why_not = StringUtil::Format("the reader function %s does not return rows the way RFC_READ_TABLE does",
                                         SanitizeForErrorMessage(desc->function_name));
            return nullptr;
        }

        auto reader = duckdb::unique_ptr<RfcWholeRowReader>(new RfcWholeRowReader(bind_data));
        auto &fields = reader->fields;
        bool data_carries = true;
        bool extended_carries = RfcExtendedOutput::IsAvailable(*desc);
        bool data_cuts = false;
        auto add = [&](const std::string &name, const RfcType &type) {
            fields.push_back({name, type});
            data_carries &= !type.IsStringType() && type.GetTypeId() != RFCTYPE_BYTE;
            data_cuts |= RfcExtendedOutput::CutInData(type);
            extended_carries &= RfcExtendedOutput::Carries(type);
        };
        idx_t width = 0;
        if (!bind_data.IsSortRefused()) {
            auto &key_names = bind_data.GetAlignKeyFields();
            for (idx_t k = 0; k < key_names.size(); k++) {
                add(key_names[k], bind_data.GetAlignKeyTypes()[k]);
            }
            width = bind_data.GetAlignKeyWidth();
        }
        reader->key_count = fields.size();
        auto column_names = bind_data.GetRfcColumnNames();
        for (auto &column_id : column_ids) {
            if (IsRowIdColumnId(column_id)) {
                // Cast: a reference to the constant would define it a second time.
                reader->output_fields.push_back((idx_t)DConstants::INVALID_INDEX);
                continue;
            }
            auto &name = column_names[column_id];
            auto known = std::find_if(fields.begin(), fields.end(), [&](const Field &f) { return f.name == name; });
            reader->output_fields.push_back((idx_t)(known - fields.begin()));
            if (known == fields.end()) {
                add(name, bind_data.GetColumnType((unsigned int)column_id));
                width += bind_data.GetColumnWidth((unsigned int)column_id) + 1;
            }
        }

        if (fields.empty()) {
            // count(*) without a key.
            auto counted = CountedColumn(bind_data);
            add(column_names[counted], bind_data.GetColumnType((unsigned int)counted));
            width = bind_data.GetColumnWidth((unsigned int)counted);
        }

        // DATA when the row fits: it is what the column reads use, on every release.
        data_carries &= width <= RfcReadRowAlignment::MAX_DATA_WIDTH;
        if (!data_carries && !extended_carries) {
            why_not = RfcExtendedOutput::IsAvailable(*desc)
                          ? "a DECFLOAT or UTCLONG column, or an integer or FLTP column with a conversion exit, cannot "
                            "be read in one call with a STRING or RAW column or with more than 512 characters. Leave "
                            "out one or the other"
                          : "with more than 512 characters, a STRING or a RAW column a row can only be read in one call "
                            "after SAP Note 2246160 is applied. Read fewer columns";
            return nullptr;
        }
        reader->extended = !data_carries || (data_cuts && extended_carries);

        RfcWholeRowPager::Limits limits;
        auto fetch_size = bind_data.EffectiveFetchSize();
        limits.page_rows = RfcReadColumnStateMachine::MaxBatchSizeForColumnCount((unsigned int)fields.size(), fetch_size);
        limits.max_rows = bind_data.GetLimit();
        // A small fetch_size must not make a read fail, so only one above the default counts.
        limits.max_call_rows = fetch_size == 0 ? 0 : std::max<idx_t>(fetch_size, MAX_CALL_ROWS);
        auto self = reader.get();
        // SAP rejects GET_SORTED for a view that has no key besides the client, and for some that
        // have one: then this reader is made again without it (IsSortRefused).
        reader->sorted = reader->key_count > 0 && desc->HasParam("GET_SORTED");
        for (idx_t k = 0; k < reader->key_count; k++) {
            limits.can_filter &= RfcExtendedOutput::CanFilter(fields[k].type);
        }
        RfcWholeRowPager::KeyOf key_of;
        if (reader->sorted) {
            key_of = [self](const std::string &row) { return self->SortKey(row); };
        }
        reader->pager = make_uniq<RfcWholeRowPager>(
            bind_data.table_name,
            [self](idx_t skip, idx_t count, const std::string *like) { return self->Fetch(skip, count, like); },
            std::move(key_of), limits);
        return reader;
    }

    bool RfcWholeRowReader::ResumeAfter(idx_t row_count, const std::string &key)
    {
        if (row_count > 0 && !sorted) {
            return false;
        }
        pager->ResumeAfter(row_count, SortKey(key));
        return true;
    }

    idx_t RfcWholeRowReader::CountedColumn(RfcReadTableBindData &bind_data)
    {
        // Any column will do, and one that DATA carries is cheapest.
        auto columns = bind_data.GetRfcColumnNames().size();
        for (idx_t c = 0; c < columns; c++) {
            auto type = bind_data.GetColumnType((unsigned int)c);
            if (!type.IsStringType() && type.GetTypeId() != RFCTYPE_BYTE &&
                bind_data.GetColumnWidth((unsigned int)c) <= RfcReadRowAlignment::MAX_DATA_WIDTH) {
                return c;
            }
        }
        return 0;
    }

    void RfcWholeRowReader::ProbeSort(RfcReadTableBindData &bind_data)
    {
        auto desc = bind_data.GetReadTableDescriptor();
        if (desc->result_path != "/DATA" || !desc->HasParam("GET_SORTED")) {
            return;
        }
        auto column = CountedColumn(bind_data);
        auto type = bind_data.GetColumnType((unsigned int)column);
        RfcWholeRowReader reader(bind_data);
        reader.sorted = true;
        reader.extended = (type.IsStringType() || type.GetTypeId() == RFCTYPE_BYTE) && RfcExtendedOutput::IsAvailable(*desc);
        reader.fields.push_back({bind_data.GetRfcColumnNames()[column], type});
        try {
            reader.Fetch(0, 1, nullptr);
        } catch (...) {
            if (!bind_data.IsSortRefused()) {
                throw;
            }
        }
    }

    std::string RfcWholeRowReader::KeyAt(RfcReadTableBindData &bind_data, idx_t row)
    {
        RfcWholeRowReader reader(bind_data);
        reader.extended = bind_data.ReadsExtended();
        reader.sorted = bind_data.GetReadTableDescriptor()->HasParam("GET_SORTED");
        auto &names = bind_data.GetAlignKeyFields();
        auto &types = bind_data.GetAlignKeyTypes();
        for (idx_t k = 0; k < names.size(); k++) {
            reader.fields.push_back({names[k], types[k]});
        }
        auto rows = reader.Fetch(row, 1, nullptr);
        if (rows.empty()) {
            return std::string();
        }
        std::vector<std::string> cells;
        if (!RfcExtendedOutput::Split(rows[0], names.size(), cells)) {
            throw InvalidInputException(RfcExtendedOutput::SeparatorMessage(bind_data.table_name));
        }
        std::string key;
        for (idx_t k = 0; k < cells.size(); k++) {
            if (!RfcExtendedOutput::AppendKey(key, types[k], cells[k])) {
                break;
            }
        }
        return key;
    }

    void RfcWholeRowReader::Next(DataChunk &output)
    {
        if (next_row >= rows.size()) {
            // Free the page before asking for the next one.
            std::vector<std::string>().swap(rows);
            next_row = 0;
            rows = pager->Next();
        }
        auto count = std::min<idx_t>(rows.size() - next_row, STANDARD_VECTOR_SIZE);
        std::vector<std::string> cells;
        for (idx_t i = 0; i < count; i++) {
            if (!RfcExtendedOutput::Split(rows[next_row + i], fields.size(), cells)) {
                throw InvalidInputException(RfcExtendedOutput::SeparatorMessage(bind_data.table_name));
            }
            for (idx_t c = 0; c < output_fields.size(); c++) {
                if (output_fields[c] == DConstants::INVALID_INDEX) {
                    output.data[c].SetValue(i, Value::BIGINT(42));
                    continue;
                }
                auto &type = fields[output_fields[c]].type;
                auto &cell = cells[output_fields[c]];
                output.data[c].SetValue(
                    i, type.ConvertCsvValue(Value(extended ? RfcExtendedOutput::CellText(type, cell) : cell)));
            }
        }
        next_row += count;
        duckdb_compat::SetChildCardinality(output, count);
    }

    std::string RfcWholeRowReader::SortKey(const std::string &row) const
    {
        std::string key;
        size_t start = 0;
        for (idx_t k = 0; k < key_count; k++) {
            auto end = std::min(row.find(RfcExtendedOutput::SEPARATOR[0], start), row.size());
            if (!RfcExtendedOutput::AppendSortKey(key, fields[k].type, row.substr(start, end - start))) {
                break;
            }
            start = std::min(end + 1, row.size());
        }
        return key;
    }

    std::string RfcWholeRowReader::KeyFilter(const std::string &row) const
    {
        std::vector<std::string> cells;
        if (!RfcExtendedOutput::Split(row, fields.size(), cells)) {
            throw InvalidInputException(RfcExtendedOutput::SeparatorMessage(bind_data.table_name));
        }
        std::string filter;
        for (idx_t k = 0; k < key_count; k++) {
            auto literal = RfcExtendedOutput::FilterLiteral(fields[k].type, cells[k]);
            if (RfcExtendedOutput::IsCutNumber(fields[k].type, cells[k])) {
                throw InvalidInputException(
                    "sap_read_table('%s'): a number in the key does not fit into RFC_READ_TABLE's fixed-width "
                    "output, so its rows cannot be read in pages. Read the table without DECFLOAT and UTCLONG "
                    "columns and without integer or FLTP columns that have a conversion exit (SAP Note 2246160), "
                    "or add a FILTER or MAX_ROWS that leaves fewer rows.",
                    SanitizeForErrorMessage(bind_data.table_name));
            }
            if (literal.empty()) {
                throw InvalidInputException(
                    "sap_read_table('%s'): several rows have the same key, and RFC_READ_TABLE cannot filter by its "
                    "field '%s', which is what reading them needs. Add a FILTER or MAX_ROWS that leaves fewer rows.",
                    SanitizeForErrorMessage(bind_data.table_name), SanitizeForErrorMessage(fields[k].name));
            }
            filter += (k == 0 ? "" : " AND ") + fields[k].name + " = " + literal;
        }
        return filter;
    }

    std::vector<std::string> RfcWholeRowReader::Fetch(idx_t skip, idx_t count, const std::string *like)
    {
        if (skip > (idx_t)std::numeric_limits<int32_t>::max()) {
            throw InvalidInputException(
                "sap_read_table cannot read past row %d of '%s': RFC_READ_TABLE's ROWSKIPS is a 32-bit integer. "
                "Narrow the read with a WHERE clause or MAX_ROWS.",
                std::numeric_limits<int32_t>::max(), SanitizeForErrorMessage(bind_data.table_name));
        }
        auto desc = bind_data.GetReadTableDescriptor();
        duckdb::vector<Value> field_args;
        for (auto &field : fields) {
            field_args.push_back(ArgBuilder().Add("FIELDNAME", Value(field.name)).Build());
        }
        auto options = bind_data.GetOptions();
        if (like) {
            auto line = [](const std::string &text) { return ArgBuilder().Add("TEXT", Value(text)).Build(); };
            auto filter = KeyFilter(*like);
            if (!options.empty()) {
                // The user's FILTER may contain an OR.
                options.insert(options.begin(), line("("));
                filter = ") AND " + filter;
            }
            for (auto &part : RfcReadTableBindData::ChunkWhereClause(filter, RfcReadTableBindData::MAX_OPTION_LEN)) {
                options.push_back(line(part));
            }
        }

        auto args = ArgBuilder();
        args.Add("QUERY_TABLE", Value(bind_data.table_name));
        args.Add("ROWSKIPS", Value::CreateValue<int32_t>((int32_t)skip));
        args.Add("ROWCOUNT", Value::CreateValue<int32_t>(
                                 (int32_t)std::min<idx_t>(count, (idx_t)std::numeric_limits<int32_t>::max())));
        if (sorted) {
            args.Add("GET_SORTED", Value("X"));
        }
        args.Add("FIELDS", field_args);
        if (extended) {
            args.Add("DELIMITER", Value(RfcExtendedOutput::SEPARATOR));
            args.Add("USE_ET_DATA_4_RETURN", Value("X"));
        } else if (!bind_data.GetReadTableDelimiter().empty() && desc->HasParam("DELIMITER")) {
            args.Add("DELIMITER", Value(bind_data.GetReadTableDelimiter()));
        }
        if (!options.empty()) {
            args.Add("OPTIONS", options);
        }
        auto arg_list = args.BuildArgList();

        // A lost connection is retried as the column reads do, except in a transaction:
        // its one session is the one that failed.
        constexpr int max_attempts = 5;
        for (int attempt = 0;; attempt++) {
            try {
                return Call(arg_list);
            } catch (std::exception &e) {
                if (sorted && IsSortRefusedError(e.what())) {
                    bind_data.SetSortRefused();
                }
                if (attempt + 1 >= max_attempts || bind_data.InLuw() || !IsRetryableRfcError(e.what())) {
                    throw;
                }
                auto delay = 10000 * (1 << attempt);
                ERPL_TRACE_WARN_DATA("sap_rfc", StringUtil::Format("sap_read_table: reading whole rows failed. "
                                                                    "Attempt: %d, Delay: %ds", attempt + 1, delay / 1000),
                                     std::string(e.what()));
                std::this_thread::sleep_for(std::chrono::milliseconds(delay));
            }
        }
    }

    std::vector<std::string> RfcWholeRowReader::Call(std::vector<Value> &args)
    {
        auto connection = bind_data.OpenNewConnection();
        auto function = std::make_shared<RfcFunction>(connection, bind_data.GetReadTableFunctionName());
        auto invocation = function->BeginInvocation(args);
        invocation->Execute();

        auto handle = invocation->GetFunctionHandle();
        RFC_ERROR_INFO error_info;
        const std::string result_name = extended ? "ET_DATA" : "DATA";
        RFC_TABLE_HANDLE table = nullptr;
        unsigned int row_count = 0;
        auto check = [&](RFC_RC rc, const char *what) {
            if (rc != RFC_OK) {
                throw std::runtime_error(StringUtil::Format("sap_read_table: %s failed: %s: %s", what,
                                                            rfcrc2std(error_info.code), uc2std(error_info.message)));
            }
        };
        check(RfcGetTable(handle, std2uc(result_name).get(), &table, &error_info), "reading the result");
        check(RfcGetRowCount(table, &row_count, &error_info), "counting the rows");
        if (extended && row_count == 0) {
            RFC_TABLE_HANDLE data = nullptr;
            unsigned int data_rows = 0;
            check(RfcGetTable(handle, std2uc("DATA").get(), &data, &error_info), "reading the result");
            check(RfcGetRowCount(data, &data_rows, &error_info), "counting the rows");
            if (data_rows > 0) {
                throw InvalidInputException(RfcExtendedOutput::IgnoredSwitchMessage(
                    bind_data.table_name, bind_data.GetReadTableFunctionName()));
            }
        }
        auto line_field = function->GetResultInfo(result_name).GetRfcType()->GetFieldInfos().at(0);
        auto line_type = line_field.GetRfcType();
        auto line_name = line_field.GetName();

        std::vector<std::string> result;
        result.reserve(row_count);
        std::vector<std::pair<unsigned int, unsigned int>> slices;
        std::vector<SAP_UC> buffer;
        auto line_uc_name = std2uc(line_name);
        if (!extended) {
            std::vector<std::string> names;
            for (auto &field : fields) {
                names.push_back(field.name);
            }
            slices = ReadFieldSlices(*invocation, names, bind_data.table_name);
            buffer.resize(line_type->GetLength() + 1);
        }
        for (unsigned int i = 0; i < row_count; i++) {
            check(RfcMoveTo(table, i, &error_info), "moving to a row");
            auto row = RfcGetCurrentRow(table, &error_info);
            if (extended) {
                auto line = line_type->ConvertRfcValueFromContainer(row, line_name);
                result.push_back(line.IsNull() ? std::string() : line.ToString());
                continue;
            }
            check(RfcGetChars(row, line_uc_name.get(), buffer.data(), line_type->GetLength(), &error_info),
                  "reading a row");
            std::string line;
            for (idx_t f = 0; f < slices.size(); f++) {
                if (f > 0) {
                    line += RfcExtendedOutput::SEPARATOR;
                }
                if (slices[f].first < line_type->GetLength()) {
                    line += uc2std(buffer.data() + slices[f].first,
                                   std::min(slices[f].second, line_type->GetLength() - slices[f].first), true);
                }
            }
            result.push_back(std::move(line));
        }
        connection->Close();
        return result;
    }

} // namespace duckdb
