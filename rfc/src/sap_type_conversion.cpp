#include <climits>
#include <codecvt>
#include <regex>
#include <sstream>

#include "duckdb.hpp"
#include "duckdb/common/types/blob.hpp"
#include "sap_type_conversion.hpp"
#include "sap_text.hpp"


namespace duckdb
{
    bool IsValidTime(const int32_t hour, const int32_t minute, const int32_t second);

    /**
     * @brief Converts a SAP_UC string to a std::string.
     * 
     * @param uc_str The SAP_UC string to convert.
     * @param uc_str_len The length of the SAP_UC string.
     * @param rtrim If true, trims trailing spaces from the resulting string.
     * @return The SAP_UC string as a std::string.
     */
    unsigned int UcRtrimLength(const SAP_UC *uc_str, unsigned int uc_str_len)
    {
        // Exactly the characters the UTF-8 trim below removes in the C locale:
        // '\0' and what isspace() accepts there (space, \t \n \v \f \r).
        // Every byte of a multi-byte UTF-8 sequence is >= 0x80, which the C
        // locale's isspace() rejects. A locale that counts more bytes as space
        // still has them removed by the unchanged trim after the conversion.
        auto trimmed = [](SAP_UC u) { return u == 0 || u == 0x20 || (u >= 0x09 && u <= 0x0D); };
        unsigned int n = uc_str_len;
        while (n > 0 && trimmed(uc_str[n - 1])) {
            n--;
        }
        // An unpaired high surrogate right before the cut could convert
        // differently at the end of the input than before a blank: leave
        // that (invalid, rare) string to the convert-then-trim path.
        if (n > 0 && n < uc_str_len && uc_str[n - 1] >= 0xD800 && uc_str[n - 1] <= 0xDBFF) {
            return uc_str_len;
        }
        return n;
    }

    std::string uc2std(SAP_UC *uc_str, unsigned int uc_str_len, bool rtrim) 
    {
        if (uc_str == NULL || uc_str_len == 0) {
            return std::string();
        }

        // A fixed-width field is mostly padding (a CHAR(512) WA row carries a
        // few characters and ~500 blanks), so drop it before converting
        // rather than converting it and trimming the UTF-8 afterwards.
        // Past this length `uc_str_len * 5 + 1` below wraps, the conversion
        // fails, and the result has always been empty. Keep that outcome
        // explicit, so trimming first cannot turn it into a value (~1.7 GB of
        // text; no field is that wide).
        if (uc_str_len > (UINT_MAX - 1) / 5) {
            return std::string();
        }
        if (rtrim) {
            uc_str_len = UcRtrimLength(uc_str, uc_str_len);
            if (uc_str_len == 0) {
                return std::string();
            }
        }

        RFC_RC rc = RFC_OK;
        RFC_ERROR_INFO error_info;
        unsigned int utf8_size;
        unsigned int result_len = 0;
        char *utf8;

        // try with 5 bytes per unicode character (also 3 bytes is possible, but this will also fit.)
        utf8_size = uc_str_len * 5 + 1;
        utf8 = (char *)malloc(utf8_size);
        utf8[0] = '\0';

        rc = RfcSAPUCToUTF8(uc_str, uc_str_len, (RFC_BYTE *)utf8, &utf8_size, &result_len, &error_info);
        if (rc != RFC_OK || result_len <= 0) {
            free(utf8);
            return std::string();
        }

        // trim null bytes or trailing spaces if requested
        if (result_len > 0) {
            int i = result_len - 1;

            while (i >= 0 && (utf8[i] == '\0' || (rtrim && isspace(utf8[i])))) {
                i--;
            }

            // Set null terminator within bounds
            if (i + 1 < static_cast<int>(utf8_size)) {
                utf8[i+1] = '\0';
            }
            result_len = i+1;
        }

        auto ret = std::string(utf8, result_len);
        free(utf8);
        
        return ret;
    }

    /**
     * @brief Converts a SAP_UC string with a given length to a std::string.
     * 
     * @param uc_str The SAP_UC string to convert.
     * @param uc_str_len The length of the SAP_UC string.
     * @return The SAP_UC string as a std::string.
     */
    std::string uc2std(SAP_UC *uc_str, unsigned int uc_str_len) 
    {
        if (uc_str == NULL || uc_str_len == 0) {
            return std::string();
        }
        return uc2std(uc_str, uc_str_len, false);
    }

    /**
     * @brief Converts a SAP_UC string to a std::string.
     * 
     * @param uc_str The SAP_UC string to convert.
     * @return The SAP_UC string as a std::string.
     */
    std::string uc2std(SAP_UC *uc_str) 
    {
        return uc2std(uc_str, strlenU(uc_str), false);
    }

    /**
     * @brief Converts a SAP_UC string to a std::string.
     * 
     * @param uc_str The SAP_UC string to convert.
     * @return The SAP_UC string as a std::string.
     */
    std::string uc2std(const SAP_UC *uc_str) 
    {
        return uc2std((SAP_UC *)uc_str);
    }

    /**
     * @brief Converts a RFCTYPE to a LogicalTypeId.
     * 
     * @param sap_type The RFCTYPE to convert.
     * @return The RFCTYPE as a LogicalTypeId.
     */
    LogicalTypeId rfctype2logicaltype(RFCTYPE sap_type) 
    {
        switch (sap_type) {
            case RFCTYPE_NULL: return LogicalTypeId::SQLNULL;
            // Numeric types
            case RFCTYPE_NUM: return LogicalTypeId::VARCHAR;
            case RFCTYPE_INT: return LogicalTypeId::INTEGER;
            case RFCTYPE_INT1: return LogicalTypeId::UTINYINT;
            case RFCTYPE_INT2: return LogicalTypeId::SMALLINT;
            // RFC_INT8 is an 8-byte signed integer. The natural DuckDB
            // equivalent is BIGINT (also 8 bytes); INTEGER would lose half
            // the range and force callers to add an explicit ::BIGINT cast.
            case RFCTYPE_INT8: return LogicalTypeId::BIGINT;
            case RFCTYPE_FLOAT: return LogicalTypeId::DOUBLE;
            case RFCTYPE_BCD: return LogicalTypeId::DECIMAL;
            case RFCTYPE_DECF16: return LogicalTypeId::DOUBLE;
            case RFCTYPE_DECF34: return LogicalTypeId::DOUBLE;
            // Character types
            case RFCTYPE_CHAR: return LogicalTypeId::VARCHAR;
            case RFCTYPE_STRING: return LogicalTypeId::VARCHAR;
            // RAW byte sequences: read path returns Value::BLOB, so the
            // compatible DuckDB logical type is BLOB (not VARCHAR).
            case RFCTYPE_XSTRING: return LogicalTypeId::BLOB;
            case RFCTYPE_XMLDATA: return LogicalTypeId::VARCHAR;
            // Binary types
            case RFCTYPE_BYTE: return LogicalTypeId::BLOB;
            // Date types
            case RFCTYPE_TIME: return LogicalTypeId::TIME;
            case RFCTYPE_DATE: return LogicalTypeId::DATE;
            case RFCTYPE_UTCLONG: return LogicalTypeId::TIMESTAMP;
            case RFCTYPE_UTCSECOND: return LogicalTypeId::TIMESTAMP;
            case RFCTYPE_UTCMINUTE: return LogicalTypeId::TIMESTAMP;
            case RFCTYPE_DTDAY: return LogicalTypeId::INTEGER;
            case RFCTYPE_DTWEEK: return LogicalTypeId::INTEGER;
            case RFCTYPE_DTMONTH: return LogicalTypeId::INTEGER;
            case RFCTYPE_TSECOND: return LogicalTypeId::INTEGER;
            case RFCTYPE_TMINUTE: return LogicalTypeId::INTEGER;
            case RFCTYPE_CDAY: return LogicalTypeId::INTEGER;
            // Complex types
            case RFCTYPE_ABAPOBJECT: return LogicalTypeId::VARCHAR;
            case RFCTYPE_STRUCTURE: return LogicalTypeId::STRUCT;
            case RFCTYPE_TABLE: return LogicalTypeId::LIST;
            default: return LogicalTypeId::SQLNULL;
        }
    }

    /**
     * @brief Converts a SAP_UC string to a duckdb Value.
     * 
     * @param uc_str The SAP_UC string to convert.
     * @param uc_str_len The length of the SAP_UC string.
     * @param rtrim If true, trims trailing spaces from the resulting string.
     * @return The SAP_UC string as a duckdb Value.
     */
    Value uc2duck(SAP_UC *uc_str, unsigned int uc_str_len, bool rtrim) 
    {
        auto str = uc2std(uc_str, uc_str_len, rtrim);
        if (str.empty()) {
            return Value();
        }
        // NOTE: Value::CreateValue<std::string>() produces a *BLOB*, not a
        // VARCHAR (see duckdb/src/common/types/value.cpp).  Building a BLOB
        // from arbitrary text re-interprets the bytes as a blob literal, so
        // any non-ASCII byte throws ("Invalid byte encountered in STRING ->
        // BLOB conversion") and a literal "\x.." sequence would be silently
        // decoded.  RFCTYPE_STRING is character data — construct a VARCHAR.
        return Value(str);
    }

    /**
     * @brief Converts a SAP_UC string to a duckdb Value.
     * 
     * @param uc_str The SAP_UC string to convert.
     * @param uc_str_len The length of the SAP_UC string.
     * @return The SAP_UC string as a duckdb Value.
     */
    Value uc2duck(SAP_UC *uc_str, unsigned int uc_str_len) 
    {
        return uc2duck(uc_str, uc_str_len, false);
    }

    /**
     * @brief Converts a SAP_UC string to a duckdb Value.
     * 
     * @param uc_str The SAP_UC string to convert.
     * @return The SAP_UC string as a duckdb Value.
     */
    Value uc2duck(SAP_UC *uc_str) 
    {
        if (uc_str == NULL) {
            return Value();
        }
        return uc2duck(uc_str, strlenU(uc_str), false);
    }
    

    /**
     * @brief Converts a std::string to a SAP_UC string.
     * 
     * @param std_str The std::string to convert.
     * @param uc_str The resulting SAP_UC string.
     * @param uc_str_size The size of the resulting SAP_UC string.
     * @throws std::runtime_error if an error occurs during conversion.
     * @note The resulting SAP_UC string must be freed using free().
     */
    void std2uc(string &std_str, SAP_UC *uc_str, unsigned int uc_str_size) 
    {
        RFC_RC rc = RFC_OK;
        RFC_ERROR_INFO error_info;
        unsigned int result_len = 0;

        rc = RfcUTF8ToSAPUC((RFC_BYTE *)std_str.c_str(), std_str.length(), uc_str, &uc_str_size, &result_len, &error_info);
        if (rc != RFC_OK) {
            throw std::runtime_error("Error converting string to SAP_UC");
        }
    }

    /**
     * @brief Converts a std::string to a SAP_UC string.
     * 
     * @param std_str The std::string to convert.
     * @return A unique_ptr to the resulting SAP_UC string.
     * @note The resulting SAP_UC string must be freed using free().
     * @note If an error occurs during conversion, a null unique_ptr is returned.
     */
    unique_ptr<SAP_UC, void (*)(void*)> std2uc(string &std_str) 
    {
        unsigned int uc_str_size = std_str.length() + 1;
        unique_ptr<SAP_UC, void (*)(void*)> uc_str((SAP_UC *)mallocU(uc_str_size), free);
        uc_str.get()[0] = '\0';

        try {
            std2uc(std_str, uc_str.get(), uc_str_size);
        } catch (std::exception &e) {
            return unique_ptr<SAP_UC, void (*)(void*)>(nullptr, free);
        }

        return uc_str;
    }

    /**
     * @brief Converts a std::string to a SAP_UC string.
     * 
     * @param std_str The std::string to convert.
     * @return A unique_ptr to the resulting SAP_UC string.
     * @note The resulting SAP_UC string must not be freed using free(), it is managed by the smart pointer.
     * @note If an error occurs during conversion, a null is returned.
     */
    unique_ptr<SAP_UC, void (*)(void*)> std2uc(const string &std_str) 
    {
        return std2uc((string &)std_str);
    }

    /**
     * @brief Converts a duckdb Value to a SAP_UC string.
     * 
     * @param value The duckdb String Value to convert.
     * @return A unique_ptr to the resulting SAP_UC string.
     * @note The resulting SAP_UC string must not be freed using free(), it is managed by the smart pointer.
     * @note If the input value is null, a null unique_ptr is returned.
     */
    unique_ptr<SAP_UC, void (*)(void*)> duck2uc(Value &value) 
    {
        if (value.IsNull()) {
            return unique_ptr<SAP_UC, void (*)(void*)>(nullptr, free);
        }

        auto str = StringValue::Get(value);
        return std2uc(str);
    }

    /**
     * @brief Converts a SAP date to a DuckDB date.
     * 
     * @param rfc_date The SAP date to convert.
     * @return The SAP date as a DuckDB DATETIME.
     * @note The SAP date is expected to be in the format YYYYMMDD.
     * @note If the date is invalid a default DuckDB date is returned.
     */
    Value rfc2duck(RFC_DATE &rfc_date) 
    {
        auto date_str = uc2std(rfc_date, SAP_DATE_LN);
        return dats2duck(date_str);
    }

    /** 
     * @brief Converts a SAP date '20230901' to a DuckDB date.
     * 
     * @param dats_str The SAP date to convert.
     * @return The SAP date as a DuckDB DATETIME.
     * @note The SAP date is expected to be in the format YYYYMMDD.
     * @note If the date is invalid a default DuckDB date is returned.
    */
    Value dats2duck(std::string &dats_str)
    {
        // Trim trailing whitespace/null bytes the SDK may leave behind.
        auto trimmed = dats_str;
        while (!trimmed.empty() && (trimmed.back() == ' ' || trimmed.back() == '\0')) {
            trimmed.pop_back();
        }
        if (trimmed.empty()) {
            return Value(LogicalType::DATE);
        }
        // ABAP initial value for DATS is all zeros; treat as NULL.
        if (trimmed.find_first_not_of('0') == std::string::npos) {
            return Value(LogicalType::DATE);
        }
        if (trimmed.size() < 8) {
            return Value(LogicalType::DATE);
        }

        int32_t year = 0, month = 0, day = 0;
        try {
            year  = std::stoi(trimmed.substr(0, 4));
            month = std::stoi(trimmed.substr(4, 2));
            day   = std::stoi(trimmed.substr(6, 2));
        } catch (...) {
            return Value(LogicalType::DATE);
        }

        date_t duck_date;
        if (!Date::TryFromDate(year, month, day, duck_date)) {
            return Value(LogicalType::DATE);
        }
        return Value::CreateValue(duck_date);
    }

    /** 
     * @brief Converts a SAP time '235959' to a DuckDB time.
     * 
     * @param tims_str The SAP time to convert.
     * @return The SAP time as a DuckDB DATETIME.
     * @note The SAP time is expected to be in the format HHMMSS.
     * @note If the time is invalid a default DuckDB time is returned.
    */
    Value decfloat2double(std::string dec_str)
    {
        // SAP's text for a DECFLOAT: plain or E-notation, sign leading or trailing.
        erpl_text::Trim(dec_str);
        auto normalized = NormalizeAbapSignedNumeric(std::move(dec_str));
        if (normalized.empty()) {
            return Value(LogicalType::DOUBLE);
        }
        return Value(normalized).DefaultCastAs(LogicalType::DOUBLE);
    }

    Value tims2duck(std::string &tims_str)
    {
        // Trim trailing whitespace/null bytes the SDK may leave behind.
        auto trimmed = tims_str;
        while (!trimmed.empty() && (trimmed.back() == ' ' || trimmed.back() == '\0')) {
            trimmed.pop_back();
        }
        if (trimmed.empty()) {
            return Value(LogicalType::TIME);
        }
        // 000000 is ABAP's initial TIMS and also midnight, a real time: it
        // reads as 00:00:00, not NULL (issue #255 audit, decided). Blank stays
        // NULL, and so does an initial DATS, which is no date at all.
        if (trimmed.size() < 6) {
            return Value(LogicalType::TIME);
        }

        int32_t hour = 0, minute = 0, second = 0;
        try {
            hour   = std::stoi(trimmed.substr(0, 2));
            minute = std::stoi(trimmed.substr(2, 2));
            second = std::stoi(trimmed.substr(4, 2));
        } catch (...) {
            return Value(LogicalType::TIME);
        }
        if (!IsValidTime(hour, minute, second)) {
            return Value(LogicalType::TIME);
        }

        dtime_t duck_time = Time::FromTime(hour, minute, second, 0);
        return Value::CreateValue(duck_time);
    }

    inline void ltrim(std::string &s) {
        s.erase(s.begin(), std::find_if(s.begin(), s.end(), [](unsigned char ch) {
            return !std::isspace(ch);
        }));
    }

    // SAP-side UTCLONG/UTCSECOND/UTCMINUTE serialization.
    //   UTCLONG:   "YYYYMMDDHHMMSS,sssssss"  (14 digits + ',' + 7 digits)
    //   UTCSECOND: "YYYYMMDDHHMMSS"          (14 digits, no fractional)
    //   UTCMINUTE: "YYYYMMDDHHMM"            (12 digits)
    // The SDK normalizes via RfcGetString to one of these. An all-zero
    // string represents an uninitialized timestamp -> NULL.
    Value sap_utc2timestamp(std::string &utc_str)
    {
        // A UTCLONG arrives in one of three spellings (issue #255 audit,
        // measured with SAP's library and on a4h):
        //   YYYY-MM-DDTHH:MM:SS,fffffff  SAP's library (RfcGetString)
        //   YYYY-MM-DD HH:MM:SS.fffffff  RFC_READ_TABLE and the proto shim
        //   YYYYMMDDHHMMSS,fffffff       the compact form
        // and the initial value as all zeros in any of them. Only the compact
        // form used to parse; the others became NULL without an error, so
        // every UTCLONG read as NULL. Now each parses, the fraction is cut to
        // DuckDB's microseconds (truncated, never rounded: .9999999 must not
        // roll 9999-12-31 over into year 10000), and text that is none of
        // them is an error rather than a silent NULL.
        while (!utc_str.empty() && (utc_str.back() == ' ' || utc_str.back() == '\0')) {
            utc_str.pop_back();
        }
        size_t first = utc_str.find_first_not_of(' ');
        if (first == std::string::npos) {
            return Value(LogicalType::TIMESTAMP);
        }
        utc_str = utc_str.substr(first);

        auto is_digit = [&](size_t i) { return i < utc_str.size() && utc_str[i] >= '0' && utc_str[i] <= '9'; };
        std::string date_time, fraction;
        if (utc_str.size() >= 19 && utc_str[4] == '-' && utc_str[7] == '-' &&
            (utc_str[10] == 'T' || utc_str[10] == ' ') && utc_str[13] == ':' && utc_str[16] == ':') {
            date_time = utc_str.substr(0, 10) + " " + utc_str.substr(11, 8);
            if (utc_str.size() > 19) {
                if (utc_str[19] != ',' && utc_str[19] != '.') {
                    throw std::runtime_error("Cannot read SAP UTCLONG '" + utc_str + "'");
                }
                fraction = utc_str.substr(20);
            }
        } else if (utc_str.size() >= 14 && std::all_of(utc_str.begin(), utc_str.begin() + 14, ::isdigit)) {
            date_time = utc_str.substr(0, 4) + "-" + utc_str.substr(4, 2) + "-" + utc_str.substr(6, 2) + " " +
                        utc_str.substr(8, 2) + ":" + utc_str.substr(10, 2) + ":" + utc_str.substr(12, 2);
            if (utc_str.size() > 14) {
                if (utc_str[14] != ',' && utc_str[14] != '.') {
                    throw std::runtime_error("Cannot read SAP UTCLONG '" + utc_str + "'");
                }
                fraction = utc_str.substr(15);
            }
        } else {
            throw std::runtime_error("Cannot read SAP UTCLONG '" + utc_str + "'");
        }
        (void)is_digit;
        if (fraction.find_first_not_of("0123456789") != std::string::npos) {
            throw std::runtime_error("Cannot read SAP UTCLONG '" + utc_str + "'");
        }
        // Validated first, so only a well-formed zero timestamp is the initial
        // value; "garbage0" used to pass as one (codex review).
        if ((date_time + fraction).find_first_not_of("0 -:") == std::string::npos) {
            return Value(LogicalType::TIMESTAMP);
        }
        if (fraction.size() > 6) {
            fraction.resize(6);
        }
        std::string iso = date_time;
        if (!fraction.empty() && fraction.find_first_not_of('0') != std::string::npos) {
            iso += "." + fraction;
        }
        return Value(iso).DefaultCastAs(LogicalType::TIMESTAMP);
    }

    std::string timestamp2sap_utc(const Value &timestamp_value)
    {
        if (timestamp_value.IsNull()) {
            return std::string();
        }
        // SAP's library accepts YYYY-MM-DDTHH:MM:SS,fffffff and refuses the
        // compact YYYYMMDDHHMMSS,fffffff this used to send with
        // RFC_CONVERSION_FAILURE (measured; issue #255 audit). DuckDB's
        // timestamps have six fractional digits; the seventh is zero.
        auto cast_value = timestamp_value.type().id() == LogicalTypeId::TIMESTAMP
            ? timestamp_value
            : timestamp_value.DefaultCastAs(LogicalType::TIMESTAMP);
        // UTCLONG spans 0001-01-01..9999-12-31; infinity and BC dates have no
        // spelling in it, and slicing their text wrote past its end (codex review).
        // The shape check below refuses them ("infinity" is not YYYY-MM-DD ...);
        // Timestamp::IsFinite does not exist on DuckDB 2.0.
        auto iso = cast_value.ToString();   // "YYYY-MM-DD HH:MM:SS[.ffffff]"
        if (iso.size() < 19 || iso[4] != '-' || iso[10] != ' ' || iso.find('(') != std::string::npos) {
            throw InvalidInputException("A UTCLONG cannot hold the timestamp %s", iso);
        }
        std::string date_time = iso.substr(0, 19);
        std::string fraction = iso.size() > 20 ? iso.substr(20) : std::string();
        fraction.resize(7, '0');
        date_time[10] = 'T';
        return date_time + "," + fraction;
    }

    static bool IsUnsignedNumericBody(const std::string &s, size_t len)
    {
        size_t i = 0;
        size_t digits_before = 0;
        while (i < len && s[i] >= '0' && s[i] <= '9') {
            i++;
            digits_before++;
        }
        size_t digits_after = 0;
        if (i < len && s[i] == '.') {
            i++;
            while (i < len && s[i] >= '0' && s[i] <= '9') {
                i++;
                digits_after++;
            }
        }
        if (digits_before == 0 && digits_after == 0) {
            return false;
        }
        if (i < len && (s[i] == 'e' || s[i] == 'E')) {
            i++;
            if (i < len && (s[i] == '+' || s[i] == '-')) {
                i++;
            }
            size_t exp_digits = 0;
            while (i < len && s[i] >= '0' && s[i] <= '9') {
                i++;
                exp_digits++;
            }
            if (exp_digits == 0) {
                return false;
            }
        }
        return i == len;
    }

    std::string NormalizeAbapSignedNumeric(std::string s)
    {
        size_t start = s.find_first_not_of(' ');
        if (start == std::string::npos) {
            return std::string();
        }
        size_t end = s.find_last_not_of(' ');
        s = s.substr(start, end - start + 1);
        // Only relocate a trailing '-' when the preceding text is a well-formed
        // unsigned numeric literal. Malformed or SAP-truncated text such as
        // "-", "--", "+2-", "-2-", or "*768-" stays verbatim so downstream error
        // messages report the exact SAP payload.
        if (s.size() > 1 && s.back() == '-' && IsUnsignedNumericBody(s, s.size() - 1)) {
            s.pop_back();
            s.insert(s.begin(), '-');
        }
        return s;
    }

    Value bcd2duck(std::string &bcd_str, unsigned int length, unsigned int decimals)
    {
        if (bcd_str.empty()) {
            return Value();
        }

        // Remove after terminator from the string
        size_t pos = bcd_str.find('\0');
        if (pos != std::string::npos) {
            bcd_str = bcd_str.substr(0, pos);
        }

        // An all-blank cell is SAP's "no value" for a numeric field; negative
        // values carry a trailing '-'. Invalid forms ("--", "+2-", "-2-") are
        // left unchanged so DefaultCastAs rejects them.
        auto normalized = NormalizeAbapSignedNumeric(std::move(bcd_str));
        if (normalized.empty()) {
            return Value();
        }

        auto str_val = Value(normalized);
        auto dec_typ = LogicalType::DECIMAL(length, decimals);
        auto dec_val = str_val.DefaultCastAs(dec_typ);

        return dec_val;
    }

    /**
     * @brief Decodes the hex text RFC_READ_TABLE uses for RAW columns into bytes.
     *
     * RAW / LRAW / RAWSTRING / RSTR columns cannot travel as characters, so
     * RFC_READ_TABLE spells them out as upper-case hex in its DATA line. The
     * column's DuckDB type is BLOB, so the hex has to be decoded here — writing
     * the text straight into the BLOB stores the spelling instead of the payload
     * and doubles octet_length() (issue #109).
     *
     * @param hex_str The hex text from the DATA line, possibly blank-padded.
     * @return The decoded bytes as a BLOB, or a NULL BLOB when the cell is empty
     *         or is not valid even-length hex. SAP emits the field delimiter for
     *         an empty RAW, which is exactly such a non-hex cell.
     */
    Value hex2blob(const std::string &hex_str)
    {
        auto last = hex_str.find_last_not_of(' ');
        if (last == std::string::npos) {
            return Value(LogicalType::BLOB);
        }

        const auto len = last + 1;
        if (len % 2 != 0) {
            return Value(LogicalType::BLOB);
        }

        std::string bytes;
        bytes.reserve(len / 2);
        for (size_t i = 0; i < len; i += 2) {
            const auto hi = Blob::HEX_MAP[static_cast<unsigned char>(hex_str[i])];
            const auto lo = Blob::HEX_MAP[static_cast<unsigned char>(hex_str[i + 1])];
            if (hi < 0 || lo < 0) {
                return Value(LogicalType::BLOB);
            }
            bytes.push_back(static_cast<char>((hi << 4) | lo));
        }

        // BLOB_RAW takes the string as raw bytes; Value::BLOB would re-parse it
        // as an escaped ASCII literal and reject every byte above 0x7F.
        return Value::BLOB_RAW(bytes);
    }

    /**
     * @brief Converts a SAP date to a DuckDB date.
     *
     * @param rfc_date The SAP date to convert.
     * @return The SAP date as a DuckDB DATETIME.
     * @note The SAP date is expected to be in the format YYYYMMDD.
     * @note If the date is invalid a default DuckDB date is returned.
     */
    Value rfc2duck(const RFC_DATE &rfc_date)
    {
        return rfc2duck((RFC_DATE &)rfc_date);
    }

    /**
     * @brief Checks if a given time is valid.
     * 
     * @param hour The hour component of the time.
     * @param minute The minute component of the time.
     * @param second The second component of the time.
     * @return true if the time is valid, false otherwise.
     */
    bool IsValidTime(const int32_t hour, const int32_t minute, const int32_t second) 
    {
        return hour >= 0 && hour <= 23 && minute >= 0 && minute <= 59 && second >= 0 && second <= 59;
    }

    /**
     * @brief Converts a SAP time to a DuckDB time.
     * 
     * @param rfc_time The SAP time to convert.
     * @return The SAP time as a DuckDB DATETIME.
     * @note The SAP time is expected to be in the format HHMMSS.
     * @note If the input time is invalid, a default time value is returned.
     */
    Value rfc2duck(RFC_TIME &rfc_time)
    {
        auto time_str = uc2std(rfc_time, SAP_TIME_LN);
        return tims2duck(time_str);
    }

    /**
     * @brief Converts a SAP time to a DuckDB time.
     * 
     * @param rfc_time The SAP time to convert.
     * @return The SAP time as a DuckDB DATETIME.
     * @note The SAP time is expected to be in the format HHMMSS.
     * @note If the input time is invalid, a default time value is returned.
     */
    Value rfc2duck(const RFC_TIME &rfc_time) 
    {
        return rfc2duck((RFC_TIME &)rfc_time);
    }

    /**
     * @brief Converts a SAP float to a DuckDB double.
     * 
     * @param rfc_float The SAP float to convert.
     * @return The SAP float as a DuckDB DOUBLE.
     */
    Value rfc2duck(RFC_FLOAT &rfc_float) 
    {
        return Value::DOUBLE((double)rfc_float);
    }

    /**
     * @brief Converts a SAP float to a DuckDB double.
     * 
     * @param rfc_float The SAP float to convert.
     * @return The SAP float as a DuckDB DOUBLE.
     */
    Value rfc2duck(const RFC_FLOAT &rfc_float) 
    {
        return rfc2duck((RFC_FLOAT &)rfc_float);
    }

    /**
     * @brief Converts a SAP integer to a DuckDB integer.
     * 
     * @param rfc_int The SAP integer to convert.
     * @return The SAP integer as a DuckDB INTEGER.
     */
    Value rfc2duck(RFC_INT &rfc_int) 
    {
        return Value::INTEGER((int)rfc_int);
    }

    /**
     * @brief Converts a SAP integer to a DuckDB integer.
     * 
     * @param rfc_int The SAP integer to convert.
     * @return The SAP integer as a DuckDB INTEGER.
     */
    Value rfc2duck(const RFC_INT &rfc_int) 
    {
        return rfc2duck((RFC_INT &)rfc_int);
    }

    /**
     * @brief Converts a SAP integer (1-byte) to a DuckDB integer.
     * 
     * @param rfc_int1 The SAP integer to convert.
     * @return The SAP integer as a DuckDB TINYINT.
     */
    Value rfc2duck(RFC_INT1 &rfc_int1) 
    {
        // ABAP INT1 is unsigned: 255 read through int8_t came back as -1.
        return Value::UTINYINT((uint8_t)rfc_int1);
    }

    /**
     * @brief Converts a SAP integer (1-byte) to a DuckDB integer.
     * 
     * @param rfc_int1 The SAP integer to convert.
     * @return The SAP integer as a DuckDB TINYINT.
     */
    Value rfc2duck(const RFC_INT1 &rfc_int1) 
    {
        return rfc2duck((RFC_INT1 &)rfc_int1);
    }

    /**
     * @brief Converts a SAP integer (2-byte) to a DuckDB integer.
     * 
     * @param rfc_int2 The SAP integer to convert.
     * @return The SAP integer as a DuckDB SMALLINT.
     */
    Value rfc2duck(RFC_INT2 &rfc_int2) 
    {
        return Value::SMALLINT((int16_t)rfc_int2);
    }

    /**
     * @brief Converts a SAP integer (2-byte) to a DuckDB integer.
     * 
     * @param rfc_int2 The SAP integer to convert.
     * @return The SAP integer as a DuckDB SMALLINT.
     */
    Value rfc2duck(const RFC_INT2 &rfc_int2) 
    {
        return rfc2duck((RFC_INT2 &)rfc_int2);
    }

    /**
     * @brief Converts a SAP integer (8-byte) to a DuckDB integer.
     * 
     * @param rfc_int8 The SAP integer to convert.
     * @return The SAP integer as a DuckDB BITGINT.
     */
    Value rfc2duck(RFC_INT8 &rfc_int8) 
    {
        return Value::BIGINT((int64_t)rfc_int8);
    }

    /**
     * @brief Converts a SAP integer (2-byte) to a DuckDB integer.
     * 
     * @param rfc_int2 The SAP integer to convert.
     * @return The SAP integer as a DuckDB BIGINT.
     */
    Value rfc2duck(const RFC_INT8 &rfc_int8) 
    {
        return rfc2duck((RFC_INT8 &)rfc_int8);
    }

    /**
     * @brief Converts a SAP numeric value to a DuckDB value.
     * 
     * @param rfc_num Pointer to the SAP numeric value.
     * @param rfc_num_len Length of the SAP numeric value.
     * @param rtrim If true, the returned string is right-trimmed.
     * @return The SAP numeric value as a DuckDB STRING.
     */
    Value rfc2duck(RFC_NUM *rfc_num, unsigned int rfc_num_len, bool rtrim) 
    {
        auto num_str = uc2std(rfc_num, rfc_num_len, rtrim);
        return Value(num_str);
    }

    /**
     * @brief Converts a SAP NUM (or CHAR) value to a DuckDB value.
     * 
     * @param rfc_num Pointer to the SAP NUM (or CHAR) array.
     * @param rfc_num_len Length of the SAP value array.
     * @param rtrim If true, the returned string is right-trimmed.
     * @return The SAP numeric value as a DuckDB STRING.
     */
    Value rfc2duck(const RFC_NUM *rfc_num, const unsigned int rfc_num_len, const bool rtrim) 
    {
        return rfc2duck((RFC_NUM *)rfc_num, rfc_num_len, rtrim);
    }

    /**
     * @brief Converts a SAP numeric value to a DuckDB value.
     * 
     * @param rfc_num Pointer to the SAP numeric value.
     * @param rfc_num_len Length of the SAP numeric value.
     * @param rtrim If true, the returned string is right-trimmed.
     * @return The SAP numeric value as a DuckDB STRING.
     */
    Value rfc2duck(RFC_NUM *rfc_num, unsigned int rfc_num_len) 
    {
        auto num_str = uc2std(rfc_num, rfc_num_len, false);
        return Value(num_str);
    }

    /**
     * @brief Converts a SAP NUM (or CHAR) value to a DuckDB value.
     * 
     * @param rfc_num Pointer to the SAP NUM (or CHAR) array.
     * @param rfc_num_len Length of the SAP value array.
     * @param rtrim If true, the returned string is right-trimmed.
     * @return The SAP numeric value as a DuckDB STRING.
     */
    Value rfc2duck(const RFC_NUM *rfc_num, const unsigned int rfc_num_len) 
    {
        return rfc2duck((RFC_NUM *)rfc_num, rfc_num_len, false);
    }


    /**
     * @brief Converts a SAP byte array to a DuckDB BLOB value.
     * 
     * @param rfc_byte Pointer to the SAP byte array.
     * @param rfc_byte_len Length of the SAP byte array.
     * @return The SAP byte array as a DuckDB BLOB.
     */
    Value rfc2duck(RFC_BYTE *rfc_byte, unsigned int rfc_byte_len) 
    {
        return Value::BLOB(rfc_byte, rfc_byte_len);
    }

    /**
     * @brief Converts a SAP byte array to a DuckDB BLOB value.
     * 
     * @param rfc_byte Pointer to the SAP byte array.
     * @param rfc_byte_len Length of the SAP byte array.
     * @return The SAP byte array as a DuckDB BLOB.
     */
    Value rfc2duck(const RFC_BYTE *rfc_byte, const unsigned int rfc_byte_len) 
    {
        return rfc2duck((RFC_BYTE *)rfc_byte, rfc_byte_len);
    }

    /**
     * @brief Converts a DuckDB DATE value to a SAP date value.
     * 
     * @param value The DuckDB DATE value to convert.
     * @param rfc_date The SAP date value to store the converted value.
     * @return void
     * 
     * @note The SAP date value is stored in the format YYYYMMDD.
     * @note The DuckDB DATE value is stored in the format YYYY-MM-DD.
     */
    void duck2rfc(Value &value, RFC_DATE &rfc_date) 
    {
        int32_t year, month, day;
        Date::Convert(value.GetValue<date_t>(), year, month, day);

        auto uc_date = std2uc(StringUtil::Format("%04d%02d%02d", year, month, day));
        memcpy((char *)rfc_date, (char *)uc_date.get(), SAP_DATE_LN * 2);
    }

    /**
     * @brief Converts a DuckDB TIME value to a SAP time value.
     * 
     * @param value The DuckDB TIME value to convert.
     * @param rfc_time The SAP time value to store the converted value.
     * @return void
     * 
     * @note The SAP time value is stored in the format HHMMSS.
     * @note The DuckDB TIME value is stored in the format HH:MM:SS:MS.
     */
    void duck2rfc(Value &value, RFC_TIME &rfc_time) 
    {
        int32_t hour, minute, second, ms;
        Time::Convert(value.GetValue<dtime_t>(), hour, minute, second, ms);

        auto uc_time = std2uc(StringUtil::Format("%02d%02d%02d", hour, minute, second));
        memcpy((char *)rfc_time, (char *)uc_time.get(), SAP_TIME_LN * 2);
    }

    /**
     * @brief Converts a DuckDB DOUBLE value to a SAP float value.
     * 
     * @param value The DuckDB DOUBLE value to convert.
     * @param rfc_float The SAP float value to store the converted value.
     * @return void
     */
    void duck2rfc(Value &value, RFC_FLOAT &rfc_float) 
    {
        auto duck_value = value.GetValue<double>();
        rfc_float = (RFC_FLOAT)duck_value;
    }

    /**
     * @brief Converts a DuckDB INTEGER value to a SAP integer value.
     * 
     * @param value The DuckDB INTEGER value to convert.
     * @param rfc_int The SAP integer value to store the converted value.
     * @return void
     */
    void duck2rfc(Value &value, RFC_INT &rfc_int) 
    {
        auto duck_value = value.GetValue<int>();
        rfc_int = (RFC_INT)duck_value;
    }

    /**
     * @brief Converts a DuckDB TINYINT value to a SAP integer 1-byte value.
     * 
     * @param value The DuckDB TINYINT value to convert.
     * @param rfc_int1 The SAP integer 1-byte value to store the converted value.
     * @return void
     */
    void duck2rfc(Value &value, RFC_INT1 &rfc_int1) 
    {
        // 0..255; a value outside it fails the cast with DuckDB's own
        // out-of-range error rather than wrapping.
        auto duck_value = value.DefaultCastAs(LogicalType::UTINYINT).GetValue<uint8_t>();
        rfc_int1 = (RFC_INT1)duck_value;
    }

    /**
     * @brief Converts a DuckDB SMALLINT value to a SAP integer 2-byte value.
     * 
     * @param value The DuckDB SMALLINT value to convert.
     * @param rfc_int1 The SAP integer 2-byte value to store the converted value.
     * @return void
     */
    void duck2rfc(Value &value, RFC_INT2 &rfc_int2) 
    {
        auto duck_value = value.GetValue<int16_t>();
        rfc_int2 = (RFC_INT2)duck_value;
    }

    /**
     * @brief Converts a DuckDB BIGINT value to a SAP integer 8-byte value.
     * 
     * @param value The DuckDB BIGINT value to convert.
     * @param rfc_int1 The SAP integer 8-byte value to store the converted value.
     * @return void
     */
    void duck2rfc(Value &value, RFC_INT8 &rfc_int8) 
    {
        auto duck_value = value.GetValue<int64_t>();
        rfc_int8 = (RFC_INT8)duck_value;
    }

    /**
     * @brief Converts a DuckDB String value to a SAP NUMC value of a given size.
     * 
     * @param value The DuckDB STRING value to convert.
     * @param rfc_num The SAP NUMC value to store the converted value.
     * @param rfc_num_len The length of the SAP NUMC field.
     * @return void
     */
    void duck2rfc(Value &value, RFC_NUM *rfc_num, unsigned int rfc_num_len) 
    {
        auto uc_num = std2uc(value.ToString());
        memcpy((char *)rfc_num, (char *)uc_num.get(), rfc_num_len * 2);
    }

    void duck2rfc(Value &value, RFC_DECF16 &rfc_dec16) 
    {
    }

    void duck2rfc(Value &value, RFC_DECF34 &rfc_dec34) 
    {
    }

    

    /**
     * @brief Converts a SAP RFCTYPE to a std::string.
     * 
     * @param type The SAP RFCTYPE to convert.
     * @param short_name Whether to return the short name of the type (without the RFCTYPE_ prefix).
     * @return std::string The converted std::string.
     */
    std::string rfctype2std(RFCTYPE &type, bool short_name) 
    {
        auto type_uc = RfcGetTypeAsString(type);
        auto type_str = uc2std(type_uc);
        if (short_name) {
            // remove RFCTYPE_ prefix
            return type_str.substr(8);
        }

        return type_str;
    }

    /**
     * @brief Converts a SAP RFCTYPE to a std::string.
     * 
     * @param type The SAP RFCTYPE to convert.
     * @param short_name Whether to return the short name of the type (without the RFCTYPE_ prefix).
     * @return std::string The converted std::string.
     */
    const std::string rfctype2std(const RFCTYPE &type, const bool short_name) 
    {
        return rfctype2std((RFCTYPE &)type, short_name);
    }

    /**
     * @brief Converts a SAP RFC_DIRECTION to a std::string.
     * 
     * @param direction The SAP RFC_DIRECTION to convert.
     * @param short_name Whether to return the short name of the direction (without the RFC_ prefix).
     * @return std::string The converted std::string.
     */
    std::string rfcdirection2std(RFC_DIRECTION &direction, bool short_name) 
    {
        auto direction_uc = RfcGetDirectionAsString(direction);
        auto direction_str = uc2std(direction_uc);
        if (short_name) {
            // remove RFC_ prefix
            return direction_str.substr(4);
        }

        return direction_str;
    }

    /**
     * @brief Converts a SAP RFC_DIRECTION to a std::string.
     * 
     * @param direction The SAP RFC_DIRECTION to convert.
     * @param short_name Whether to return the short name of the direction (without the RFC_ prefix).
     * @return std::string The converted std::string.
     */
    const std::string rfcdirection2std(const RFC_DIRECTION &direction, const bool short_name) 
    {
        return rfcdirection2std((RFC_DIRECTION &)direction, short_name);
    }

    /**
     * @brief Converts a SAP RFC_RC to a std::string.
     */
    std::string rfcrc2std(RFC_RC &rc) 
    {
        auto rc_uc = RfcGetRcAsString(rc);
        return uc2std(rc_uc);
    }

    std::string rfcerrorgroup2std(RFC_ERROR_GROUP &group) 
    {
        switch (group) 
        {
            case OK: return "OK";
            case ABAP_APPLICATION_FAILURE: return "ABAP_APPLICATION_FAILURE - ABAP Exception raised in ABAP function modules";
            case ABAP_RUNTIME_FAILURE: return "ABAP_RUNTIME_FAILURE - ABAP Message raised in ABAP function modules or in ABAP runtime of the backend (e.g Kernel)";
            case LOGON_FAILURE: return "LOGON_FAILURE - Error message raised when logon fails";
            case COMMUNICATION_FAILURE: return "COMMUNICATION_FAILURE - Problems with the network connection (or backend broke down and killed the connection)";
            case EXTERNAL_RUNTIME_FAILURE: return "EXTERNAL_RUNTIME_FAILURE- Problems in the RFC runtime of the external program (i.e \"this\" library)";
            case EXTERNAL_APPLICATION_FAILURE: return "EXTERNAL_APPLICATION_FAILURE - Problems in the external program (e.g in the external server implementation)";
            case EXTERNAL_AUTHORIZATION_FAILURE: return "EXTERNAL_AUTHORIZATION_FAILURE - Problems raised in the authorization check handler provided by the external server implementation";
            case EXTERNAL_AUTHENTICATION_FAILURE: return "EXTERNAL_AUTHENTICATION_FAILURE - Problems raised by the authentication handler (RFC_ON_AUTHENTICATION_CHECK)";
            case CRYPTOLIB_FAILURE: return "CRYPTOLIB_FAILURE - Problems when dealing with functions provided by the cryptolibrary";
            case LOCKING_FAILURE: return "LOCKING_FAILURE - Requesting or freeing critical sections or mutex failed";
            default: return "UNKNOWN";
        }
    }

    std::string rfcerrorinfo2std(RFC_ERROR_INFO &error_info) 
    {
        auto error_code = rfcrc2std(error_info.code);
        auto error_message =  uc2std(error_info.message);

        std::ostringstream oss;

        oss << "--- RFC error info: " << rfcrc2std(error_info.code) << " ---" << std::endl;
        if (strlenU(error_info.message) > 0) {
            oss << "\tMessage: " << error_message << std::endl;
        }
        
        if (strlenU(error_info.key) > 0) {
            oss << "\tKey: " << uc2std(error_info.key) << std::endl;
        }
        
        if (strlenU(error_info.abapMsgClass) > 0) {
            oss << "\tAbapMsgClass: " << uc2std(error_info.abapMsgClass) << std::endl;
        }
        
        if (strlenU(error_info.abapMsgType) > 0) {
            oss << "\tAbapMsgType: " << uc2std(error_info.abapMsgType) << std::endl;
        }
    
        if (strlenU(error_info.abapMsgNumber) > 0) {
            oss << "\tAbapMsgNumber: " << uc2std(error_info.abapMsgNumber) << std::endl;
        }
    
        if (strlenU(error_info.abapMsgV1) > 0) {
            oss << "\tAbapMsgV1: " << uc2std(error_info.abapMsgV1) << std::endl;
        }

        if (strlenU(error_info.abapMsgV2) > 0) {
            oss << "\tAbapMsgV2: " << uc2std(error_info.abapMsgV2) << std::endl;
        }
        
        if (strlenU(error_info.abapMsgV3) > 0) {
            oss << "\tAbapMsgV3: " << uc2std(error_info.abapMsgV3) << std::endl;
        }

        if (strlenU(error_info.abapMsgV4) > 0) {
            oss << "\tAbapMsgV4: " << uc2std(error_info.abapMsgV4) << std::endl;
        }

        oss << "--------------------------" << std::endl;

        return oss.str();
    }

} // namespace duckdb


