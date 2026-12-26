# Units and value kinds of a BW result (erpl_bics: sap_bics_units.test).
#
# WHY: BW's demo content has amounts in EUR only and no division by zero.
#
# WHAT: ZERPL_UNITS, a CDS cube on SFLIGHT (prices in EUR, USD, SGD, AUD and JPY, which has no decimals), and the
# query ZERPL_UNITS_Q on it with a formula that divides by zero for LH. BW sees them as 2CZERPL_UNITSC / 2CZERPL_UNITSQ.

_UNITS_AB="$HERE/assets/rfc/abap"

if [ "$PROVISION_MODE" = check ]; then
    say "would create the CDS cube ZERPL_UNITS and the query ZERPL_UNITS_Q"
    return 0
fi

_write DDLS/DF ZERPL_UNITS "$_UNITS_AB/zerpl_units.ddls" "erpl: amounts in EUR, USD and JPY" || return 1
_write DDLS/DF ZERPL_UNITS_Q "$_UNITS_AB/zerpl_units_q.ddls" "erpl: JPY and a division by zero" || return 1
