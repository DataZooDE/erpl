# The DHCDC ACP daemon that runs erpl_ape's ABAP Pipeline Engine extractions.
#
# SAP's health check restarts the daemon only by raising event SAP_DHCDC_RT_START_ACP_DAEMON,
# so a background job has to wait for it (report DHCDCR_RT_START_ACP_DAEMON, periodic on the
# event, parameter = client). A rolled-back a4h has neither the job nor a running daemon, and
# every APE read then times out after 900 s ("the pipeline engine produced no data") -- in
# ape/test/sql and in the erpl-ape-cds skill check alike. ZCL_ERPL_ACP_DAEMON schedules the
# job if it is missing and starts the daemon; running it again changes nothing.

_AB="$HERE/assets/ape"

if [ "$PROVISION_MODE" = check ]; then
    say "would schedule the ACP daemon job (event SAP_DHCDC_RT_START_ACP_DAEMON) if missing and start the daemon"
    return 0
fi

rc=0
cls ZCL_ERPL_ACP_DAEMON "$_AB/zcl_erpl_acp_daemon.abap" "erpl_ape: ACP daemon job + start" || rc=1
retry_failed || rc=1
if out="$(adt object run ZCL_ERPL_ACP_DAEMON 2>&1)"; then
    printf '%s\n' "$out" | sed 's/^/  /'
    printf '%s\n' "$out" | grep -qE '^JOB=(ok|created)' && ok "ACP daemon job" || { fail "ACP daemon job"; rc=1; }
    printf '%s\n' "$out" | grep -q '^DAEMON=ERROR' && { fail "ACP daemon start"; rc=1; } || ok "ACP daemon running"
else
    fail "ZCL_ERPL_ACP_DAEMON run"; rc=1
fi
return $rc
