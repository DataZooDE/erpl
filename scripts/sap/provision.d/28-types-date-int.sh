# DATN/TIMN and the integer limits of RFC_READ_TABLE's fixed-width output.
#
# ZERPL_TYPES_DN ($TMP) has an INT4 key, DATN, TIMN and UTCLONG, and seven rows: the
# smallest and largest INT4, two negatives whose fixed-width text looks alike, the
# last one that fits, an initial row and a row whose columns are NULL in the database.
#
# Read by rfc/test/sql/sap_read_table_date_time_int_limits.test.

_AD="$HERE/assets/types"

if [ "$PROVISION_MODE" = check ]; then
    say "would deploy ZERPL_TYPES_DN + ZCL_ERPL_TYPES_DN and run it (7 rows)"
    return 0
fi

rc=0
tabl ZERPL_TYPES_DN "$_AD/zerpl_types_dn.ddl" "erpl DATN/TIMN and integer limits" || rc=1
cls ZCL_ERPL_TYPES_DN "$_AD/zcl_erpl_types_dn.abap" "fill ZERPL_TYPES_DN" || rc=1
retry_failed || rc=1
if out="$(adt object run ZCL_ERPL_TYPES_DN 2>&1)"; then
    printf '%s\n' "$out" | sed 's/^/  /'
    printf '%s\n' "$out" | grep -q '7 of 7 rows stored' && ok "ZERPL_TYPES_DN rows" || { fail "ZERPL_TYPES_DN rows"; rc=1; }
else
    fail "ZCL_ERPL_TYPES_DN run"; rc=1
fi
return $rc
