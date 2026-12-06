CLASS zcl_erpl_acp_daemon DEFINITION PUBLIC FINAL CREATE PUBLIC.
  PUBLIC SECTION.
    INTERFACES if_oo_adt_classrun.
ENDCLASS.

CLASS zcl_erpl_acp_daemon IMPLEMENTATION.
  METHOD if_oo_adt_classrun~main.
    " The DHCDC ACP daemon runs the ABAP Pipeline Engine extractions erpl_ape reads. SAP's
    " health check (/1DH/CDC_HEALTH_CHECK) restarts it only by raising event
    " SAP_DHCDC_RT_START_ACP_DAEMON, so a job must wait for that event with the client as
    " parameter (CL_DHCDC_RT_ACP_DAEMON_FACADE=>IS_DAEMON_JOB_SCHEDULED). A rolled-back a4h has
    " neither job nor daemon: every APE read then times out after 900 s. Idempotent; prints
    " JOB=ok|created|ERROR and DAEMON=<instance id>|ERROR.
    CONSTANTS c_event TYPE btceventid VALUE 'SAP_DHCDC_RT_START_ACP_DAEMON'.
    DATA: jobcount TYPE tbtcjob-jobcount,
          jobs     TYPE STANDARD TABLE OF tbtcjob.

    DATA(parm) = CONV btcevtparm( sy-mandt ).
    CALL FUNCTION 'BP_JOB_SELECT'
      EXPORTING  jobselect_dialog = 'N'
                 jobsel_param_in  = VALUE btcselect( jobname = '*' username = '*'
                                                     eventid = c_event eventparm = parm
                                                     schedul = 'X' running = 'X'
                                                     from_date = '19701010' to_date = '29991231' )
      TABLES     jobselect_joblist = jobs
      EXCEPTIONS OTHERS = 1.
    IF line_exists( jobs[ eventid = c_event eventparm = parm ] ).
      out->write( `JOB=ok` ).
    ELSE.
      CALL FUNCTION 'JOB_OPEN'
        EXPORTING  jobname  = CONV btcjob( c_event )
        IMPORTING  jobcount = jobcount
        EXCEPTIONS OTHERS   = 1.
      IF sy-subrc = 0.
        SUBMIT dhcdcr_rt_start_acp_daemon VIA JOB c_event NUMBER jobcount AND RETURN.
        CALL FUNCTION 'JOB_CLOSE'
          EXPORTING  jobcount       = jobcount
                     jobname        = CONV btcjob( c_event )
                     event_id       = c_event
                     event_param    = parm
                     event_periodic = 'X'
          EXCEPTIONS OTHERS         = 1.
      ENDIF.
      out->write( COND string( WHEN sy-subrc = 0 THEN `JOB=created` ELSE |JOB=ERROR { sy-subrc }| ) ).
    ENDIF.

    TRY.
        DATA(id) = cl_dhcdc_rt_acp_daemon_facade=>check_and_start_daemon( ).
        out->write( |DAEMON={ id }| ).
      CATCH cx_root INTO DATA(lx).
        out->write( |DAEMON=ERROR { lx->get_text( ) }| ).
    ENDTRY.
  ENDMETHOD.
ENDCLASS.
