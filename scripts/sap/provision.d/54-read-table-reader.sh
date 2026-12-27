# sap_read_table fixtures for what a reader function or a RAW column can do wrong
# (sap_read_table_float.test).
#
# ZERPL_RAWLEN has one row with RAW(127) and RAW(128): the first is the longest RAW
# RFC_READ_TABLE returns whole. Z_ERPL_READ_TABLE_NOSWITCH (function group
# ZERPL_RTALIGN) is RFC_READ_TABLE but does not pass USE_ET_DATA_4_RETURN on.
# ZCL_ERPL_READER_SETUP seeds the table and creates the function module; re-running
# reseeds and leaves an existing module alone.

_READER_AB="$HERE/assets/rfc/abap"

if [ "$PROVISION_MODE" = check ]; then
    say "would create ZERPL_RAWLEN (1 row) and the reader Z_ERPL_READ_TABLE_NOSWITCH"
    return 0
fi

tabl ZERPL_RAWLEN "$_READER_AB/zerpl_rawlen.ddl" "erpl sap_read_table RAW lengths" || return 1
adt object create --type FUGR/F --name ZERPL_RTALIGN --package '$TMP' \
    --description "erpl sap_read_table alignment reader" >/dev/null 2>&1 || true
cls ZCL_ERPL_READER_SETUP "$_READER_AB/zcl_erpl_reader_setup.abap" "seed ZERPL_RAWLEN + reader FM" || return 1

_reader_out="$(adt object run ZCL_ERPL_READER_SETUP 2>&1)"
case "$_reader_out" in
    *"ZERPL_RAWLEN rows=1"*"tfdir subrc=0"*)
        ok "ZERPL_RAWLEN seeded, Z_ERPL_READ_TABLE_NOSWITCH present"
        return 0 ;;
    *)
        fail "ZERPL_RAWLEN / Z_ERPL_READ_TABLE_NOSWITCH"
        printf '%s\n' "$_reader_out" | tail -6 | sed 's/^/       /'
        return 1 ;;
esac
