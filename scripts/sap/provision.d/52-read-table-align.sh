# sap_read_table row-alignment fixture (sap_read_table_row_alignment.test).
#
# WHY: sap_read_table reads every projected column in its own RFC call and zips the
# results by position. When those calls return the rows in different orders -- a reader
# without GET_SORTED on HANA, or a table changing under the read -- values of different
# rows were stitched together. The test needs that to happen deterministically.
#
# WHAT: table ZERPL_ALIGN (5000 rows whose values spell their key: VAL_A = 'A' && K,
# VAL_B = 'B' && K), function group ZERPL_RTALIGN (not ZERPL_ALIGN: erpl-adt resolves objects by name), and the RFC-enabled reader
# Z_ERPL_READ_TABLE_SHUFFLED: RFC_READ_TABLE's interface, but a read asking for VAL_B
# gets its rows in reverse order. ZCL_ERPL_ALIGN_SETUP seeds the table and creates the
# function module; re-running reseeds and leaves an existing module alone.
# ZERPL_DUPKEY (SQL view ZERPL_DUPKEYV) shows the same rows under a key that repeats,
# ZERPL_NOKEY (ZERPL_NOKEYV) without any key (sap_read_table_whole_rows.test).

_ALIGN_AB="$HERE/assets/rfc/abap"

if [ "$PROVISION_MODE" = check ]; then
    say "would create ZERPL_ALIGN (5000 rows), the views ZERPL_DUPKEY and ZERPL_NOKEY, and the reader Z_ERPL_READ_TABLE_SHUFFLED"
    return 0
fi

tabl ZERPL_ALIGN "$_ALIGN_AB/zerpl_align.ddl" "erpl sap_read_table row alignment fixture" || return 1
_write DDLS/DF ZERPL_DUPKEY "$_ALIGN_AB/zerpl_dupkey.ddls" "erpl: a view whose key repeats" || return 1
_write DDLS/DF ZERPL_NOKEY "$_ALIGN_AB/zerpl_nokey.ddls" "erpl: a view without a key" || return 1
adt object create --type FUGR/F --name ZERPL_RTALIGN --package '$TMP' \
    --description "erpl sap_read_table alignment reader" >/dev/null 2>&1 || true
cls ZCL_ERPL_ALIGN_SETUP "$_ALIGN_AB/zcl_erpl_align_setup.abap" "seed ZERPL_ALIGN + reader FM" || return 1

_align_out="$(adt object run ZCL_ERPL_ALIGN_SETUP 2>&1)"
case "$_align_out" in
    *"ZERPL_ALIGN rows=5000"*"tfdir subrc=0"*)
        ok "ZERPL_ALIGN seeded, Z_ERPL_READ_TABLE_SHUFFLED present"
        return 0 ;;
    *)
        fail "ZERPL_ALIGN / Z_ERPL_READ_TABLE_SHUFFLED"
        printf '%s\n' "$_align_out" | tail -6 | sed 's/^/       /'
        return 1 ;;
esac
