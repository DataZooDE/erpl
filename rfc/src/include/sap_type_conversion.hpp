#pragma once

#include "duckdb.hpp"
#include "sap_rfc_api.hpp"
#include "sap_function.hpp"

#include "duckdb/common/types/time.hpp"

namespace duckdb 
{
    // The length of `str` without the trailing characters uc2std(..., rtrim=true)
    // removes, measured on the UTF-16 units before converting.
    unsigned int UcRtrimLength(const SAP_UC *str, unsigned int len);
    std::string uc2std(SAP_UC *str, unsigned int len, bool rtrim);
    std::string uc2std(SAP_UC *str, unsigned int len);
    std::string uc2std(SAP_UC *str);
    std::string uc2std(const SAP_UC *str);

    Value uc2duck(SAP_UC *uc_str, unsigned int uc_str_len, bool rtrim);
    Value uc2duck(SAP_UC *uc_str, unsigned int uc_str_len);
    Value uc2duck(SAP_UC *uc_str);
    
    void std2uc(string &std_str, SAP_UC *uc_str, unsigned int uc_str_size);
    unique_ptr<SAP_UC, void (*)(void*)> std2uc(string &std_str);
    unique_ptr<SAP_UC, void (*)(void*)> std2uc(const string &std_str);
    unique_ptr<SAP_UC, void (*)(void*)> duck2uc(Value &value);
    Value dats2duck(std::string &dats_str);
    Value tims2duck(std::string &tims_str);
    void ltrim(std::string &s);
    // Trims leading/trailing ASCII spaces and moves a single trailing '-'
    // (ABAP's text form for negative numbers, e.g. '   2-' -> "-2") to the front.
    // Returns empty for empty/all-space input. Leaves invalid forms like "-",
    // "--", "+2-", or "-2-" untouched so downstream casting rejects them.
    std::string NormalizeAbapSignedNumeric(std::string s);
    Value bcd2duck(std::string &bcd_str, unsigned int length, unsigned int decimals);

    // RFC_READ_TABLE renders RAW / LRAW / RAWSTRING / RSTR columns as upper-case
    // hex text inside its character DATA line. Decode that back into the bytes it
    // encodes, so a BLOB column carries the payload rather than its hex spelling.
    // Returns a NULL BLOB for an empty cell or for anything that is not valid
    // even-length hex (SAP emits the delimiter for an empty RAW).
    Value hex2blob(const std::string &hex_str);

    // SAP UTCLONG/UTCSECOND/UTCMINUTE <-> DuckDB TIMESTAMP.
    // SAP-side format: "YYYYMMDDHHMMSS,sssssss" (UTCLONG, comma decimal
    // separator), or shorter forms for UTCSECOND/UTCMINUTE. Empty input
    // (or an all-zero "00000000000000" zero-timestamp) maps to NULL.
    Value sap_utc2timestamp(std::string &utc_str);
    std::string timestamp2sap_utc(const Value &timestamp_value);

    Value rfc2duck(RFC_DATE &rfc_date);
    Value rfc2duck(const RFC_DATE &rfc_date);
    Value rfc2duck(RFC_TIME &rfc_time);
    Value rfc2duck(const RFC_TIME &rfc_time);
    Value rfc2duck(RFC_FLOAT &rfc_float);
    Value rfc2duck(const RFC_FLOAT &rfc_float);
    Value rfc2duck(RFC_INT &rfc_int);
    Value rfc2duck(const RFC_INT &rfc_int);
    Value rfc2duck(RFC_INT1 &rfc_char);
    Value rfc2duck(const RFC_INT1 &rfc_char);
    Value rfc2duck(RFC_INT2 &rfc_short);
    Value rfc2duck(const RFC_INT2 &rfc_short);
    Value rfc2duck(RFC_INT8 &rfc_long);
    Value rfc2duck(const RFC_INT8 &rfc_long);
    Value rfc2duck(RFC_NUM *rfc_num, unsigned int len, bool rtrim);
    Value rfc2duck(const RFC_NUM *rfc_num, const unsigned int len, const bool rtrim);
    Value rfc2duck(RFC_NUM *rfc_num, unsigned int len);
    Value rfc2duck(const RFC_NUM *rfc_num, const unsigned int len);
    Value rfc2duck(RFC_BYTE *rfc_byte, unsigned int len);
    Value rfc2duck(const RFC_BYTE *rfc_byte, const unsigned int len);

    void duck2rfc(Value &duck_value, RFC_DATE &rfc_date);
    void duck2rfc(Value &duck_value, RFC_TIME &rfc_time);
    void duck2rfc(Value &duck_value, RFC_FLOAT &rfc_float);
    void duck2rfc(Value &duck_value, RFC_INT &rfc_int);
    void duck2rfc(Value &duck_value, RFC_INT1 &rfc_char);
    void duck2rfc(Value &duck_value, RFC_INT2 &rfc_short);
    void duck2rfc(Value &duck_value, RFC_INT8 &rfc_long);
    void duck2rfc(Value &duck_value, RFC_NUM *rfc_num, unsigned int len);
    //void duck2rfc(Value &duck_value, RFC_BCD &rfc_bcd);
    void duck2rfc(Value &duck_value, RFC_DECF16 &rfc_dec16);
    void duck2rfc(Value &duck_value, RFC_DECF34 &rfc_dec34);
    
    std::string rfcrc2std(RFC_RC &rc);

    std::string rfctype2std(RFCTYPE &type, bool short_name = false);
    const std::string rfctype2std(const RFCTYPE &type, const bool short_name = false);
    LogicalTypeId rfctype2logicaltype(RFCTYPE rfc_type);
    Value decfloat2double(std::string dec_str);

    std::string rfcdirection2std(RFC_DIRECTION &direction, bool short_name = false);
    const std::string rfcdirection2std(const RFC_DIRECTION &direction, const bool short_name = false);

    std::string rfcerrorgroup2std(RFC_ERROR_GROUP &group);
    std::string rfcerrorinfo2std(RFC_ERROR_INFO &error_info);

} // namespace duckdb
