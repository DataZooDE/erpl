# bgRFC inbound processing (SBGRFCCONF): a supervisor and an inbound destination.
#
# WHY: sap_rfc_invoke(..., unit := 'bgrfc', queue := ...) sends a bgRFC unit of type Q
# (erpl#259). SAP accepts and holds it -- RfcGetUnitState says 'committed' -- but only the
# bgRFC scheduler runs queued units, and a fresh trial has it unconfigured: BGRFC_CUST_*
# are empty. Type T units need none of this (they run while they are submitted), which is
# why only sap_rfc_invoke_bgrfc.test's type Q half depends on this step.
#
# WHAT: the supervisor destination BGRFC_SUPERVISOR with a generated system user
# BGRFC_SUPER and a generated password (SBGRFCCONF's "create user" option: nothing is
# chosen, stored or printed by us), and the inbound destination ZERPL_BGRFC_IN owning the
# queue prefix ZERPL_BG on server group parallel_generators. Tests send type Q units to
# queues starting with ZERPL_BG.
#
# THIS WRITES SECURITY CONFIGURATION on shared infrastructure (an RFC destination with
# stored credentials, a system user). Fine for a disposable trial; read it before running
# it anywhere else. Each half checks first, so re-running is a no-op.

_BGRFC_ABAP="$HERE/assets/rfc/abap/zcl_erpl_bgrfc_inbound.abap"

if [ "$PROVISION_MODE" = check ]; then
    say "would configure the bgRFC supervisor (BGRFC_SUPERVISOR, generated user) and inbound destination ZERPL_BGRFC_IN (prefix ZERPL_BG) if absent"
    return 0
fi

[ -f "$_BGRFC_ABAP" ] || { fail "bgRFC inbound (class source missing)"; return 1; }
cls ZCL_ERPL_BGRFC_INBOUND "$_BGRFC_ABAP" "bgRFC inbound processing for erpl tests" >/dev/null 2>&1

_bgrfc_out="$(adt object run ZCL_ERPL_BGRFC_INBOUND 2>&1)"
case "$_bgrfc_out" in
    *"bgrfc inbound done"*)
        ok "bgRFC inbound: $(printf '%s\n' "$_bgrfc_out" | grep -aE '^(SUPERVISOR|INBOUND_DEST)=' | tr '\n' ' ')"
        return 0 ;;
    *)
        fail "bgRFC inbound is not configured"
        printf '%s\n' "$_bgrfc_out" | grep -aE 'ERROR|^  ' | head -6 | sed 's/^/       /'
        return 1 ;;
esac
