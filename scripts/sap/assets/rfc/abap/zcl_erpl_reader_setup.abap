CLASS zcl_erpl_reader_setup DEFINITION PUBLIC FINAL CREATE PUBLIC.
  PUBLIC SECTION.
    INTERFACES if_oo_adt_classrun.
ENDCLASS.

CLASS zcl_erpl_reader_setup IMPLEMENTATION.
  METHOD if_oo_adt_classrun~main.
    " 1. ZERPL_RAWLEN: one row, every byte of both RAW fields AB.
    DATA ls_row TYPE zerpl_rawlen.
    ls_row-k = 'ONE'.
    DO 127 TIMES.
      DATA(lv_at) = sy-index - 1.
      ls_row-r127+lv_at(1) = 'AB'.
    ENDDO.
    DO 128 TIMES.
      lv_at = sy-index - 1.
      ls_row-r128+lv_at(1) = 'AB'.
    ENDDO.
    DELETE FROM zerpl_rawlen.
    INSERT zerpl_rawlen FROM @ls_row.
    COMMIT WORK.
    out->write( |ZERPL_RAWLEN rows={ sy-dbcnt }| ).

    " 2. Z_ERPL_READ_TABLE_NOSWITCH: RFC_READ_TABLE's interface, but
    "    USE_ET_DATA_4_RETURN is declared and not passed on, so the rows come back
    "    in DATA although ET_DATA was asked for.
    DATA: lt_imp TYPE TABLE OF rsimp,
          lt_exp TYPE TABLE OF rsexp,
          lt_tbl TYPE TABLE OF rstbl,
          lt_src TYPE TABLE OF rssource,
          lv_name TYPE rs38l-name VALUE 'Z_ERPL_READ_TABLE_NOSWITCH',
          lv_area TYPE rs38l-area VALUE 'ZERPL_RTALIGN',
          lv_text TYPE tftit-stext VALUE 'erpl test: USE_ET_DATA_4_RETURN ignored'.
    lt_imp = VALUE #( ( parameter = 'QUERY_TABLE' typ = 'TABNAME' )
                      ( parameter = 'DELIMITER' typ = 'CHAR1' optional = 'X' )
                      ( parameter = 'NO_DATA' typ = 'CHAR1' optional = 'X' )
                      ( parameter = 'GET_SORTED' typ = 'CHAR1' optional = 'X' )
                      ( parameter = 'ROWSKIPS' typ = 'INT4' optional = 'X' )
                      ( parameter = 'ROWCOUNT' typ = 'INT4' optional = 'X' )
                      ( parameter = 'USE_ET_DATA_4_RETURN' typ = 'BOOLE_D' optional = 'X' ) ).
    lt_exp = VALUE #( ( parameter = 'ET_DATA' typ = 'SDTI_RESULT_TAB' ) ).
    lt_tbl = VALUE #( ( parameter = 'OPTIONS' dbstruct = 'RFC_DB_OPT' optional = 'X' )
                      ( parameter = 'FIELDS' dbstruct = 'RFC_DB_FLD' optional = 'X' )
                      ( parameter = 'DATA' dbstruct = 'TAB512' ) ).
    lt_src = VALUE #(
      ( line = `  CALL FUNCTION 'RFC_READ_TABLE'` )
      ( line = `    EXPORTING query_table = query_table delimiter = delimiter` )
      ( line = `              no_data = no_data rowskips = rowskips` )
      ( line = `              rowcount = rowcount get_sorted = get_sorted` )
      ( line = `    TABLES options = options fields = fields data = data.` ) ).
    CALL FUNCTION 'RS_FUNCTIONMODULE_INSERT'
      EXPORTING
        funcname                = lv_name
        function_pool           = lv_area
        interface_global        = 'X'
        remote_call             = 'R'
        short_text              = lv_text
        save_active             = 'X'
      TABLES
        import_parameter        = lt_imp
        export_parameter        = lt_exp
        tables_parameter        = lt_tbl
        source                  = lt_src
      EXCEPTIONS
        function_already_exists = 1
        OTHERS                  = 2.
    out->write( |{ lv_name } insert subrc={ sy-subrc } [{ sy-msgid }/{ sy-msgno } { sy-msgv1 }]| ).
    SELECT SINGLE funcname, fmode FROM tfdir WHERE funcname = @lv_name INTO @DATA(ls_dir).
    out->write( |{ lv_name } tfdir subrc={ sy-subrc } fmode={ ls_dir-fmode }| ).
  ENDMETHOD.
ENDCLASS.
