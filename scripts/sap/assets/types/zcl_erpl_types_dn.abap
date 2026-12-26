CLASS zcl_erpl_types_dn DEFINITION
  PUBLIC FINAL CREATE PUBLIC.
  PUBLIC SECTION.
    INTERFACES if_oo_adt_classrun.
ENDCLASS.

CLASS zcl_erpl_types_dn IMPLEMENTATION.

  METHOD if_oo_adt_classrun~main.
    " DATN/TIMN and the integer limits, read by
    " rfc/test/sql/sap_read_table_date_time_int_limits.test. Deletes and refills
    " only its own table.
    DATA lt TYPE STANDARD TABLE OF zerpl_types_dn WITH DEFAULT KEY.

    lt = VALUE #(
      ( n = -2147483648 r = 'MIN'  dn = '20240131' tn = '235959'
        ut = CONV utclong( '2024-01-31 23:59:59.1234567' ) )
      " Same last eight digits as MIN, so both keys look equal in the fixed-width output.
      ( n = -1147483648 r = 'TWIN' dn = '20240201' tn = '000001'
        ut = CONV utclong( '2024-02-01 00:00:01.0000000' ) )
      ( n = -1000000000 r = 'M1E9' dn = '20000101' tn = '120000'
        ut = CONV utclong( '2000-01-01 12:00:00.0000000' ) )
      ( n = -999999999  r = 'FITS' dn = '19991231' tn = '010000'
        ut = CONV utclong( '1999-12-31 01:00:00.0000000' ) )
      ( n = 0           r = 'INIT' )
      ( n = 2147483647  r = 'MAX'  dn = '99991231' tn = '235959'
        ut = CONV utclong( '9999-12-31 23:59:59.9999999' ) ) ).

    DELETE FROM zerpl_types_dn.
    INSERT zerpl_types_dn FROM TABLE @lt.
    DATA(lv_ok) = sy-dbcnt.

    " DBNULL: dn, tn and ut are NULL in the database, which Open SQL cannot write.
    TRY.
        lv_ok = lv_ok + NEW cl_sql_statement( )->execute_update(
          |INSERT INTO ZERPL_TYPES_DN ("CLIENT", "N", "R") VALUES ('{ sy-mandt }', 1, 'DBNULL')| ).
      CATCH cx_sql_exception INTO DATA(lx).
        out->write( lx->get_text( ) ).
    ENDTRY.

    COMMIT WORK.
    out->write( |ZERPL_TYPES_DN: { lv_ok } of 7 rows stored| ).
  ENDMETHOD.

ENDCLASS.
