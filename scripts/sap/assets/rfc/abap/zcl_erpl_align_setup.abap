CLASS zcl_erpl_align_setup DEFINITION PUBLIC FINAL CREATE PUBLIC.
  PUBLIC SECTION.
    INTERFACES if_oo_adt_classrun.
ENDCLASS.

CLASS zcl_erpl_align_setup IMPLEMENTATION.
  METHOD if_oo_adt_classrun~main.
    " 1. ZERPL_ALIGN: 5000 rows whose values spell their key, so a row that mixes
    "    values of different rows is visible (VAL_A = 'A' && K, VAL_B = 'B' && K).
    DATA lt_rows TYPE STANDARD TABLE OF zerpl_align WITH EMPTY KEY.
    DO 5000 TIMES.
      DATA(lv_k) = CONV zerpl_align-k( sy-index ).
      APPEND VALUE #( k = lv_k val_a = |A{ lv_k }| val_b = |B{ lv_k }| ) TO lt_rows.
    ENDDO.
    DELETE FROM zerpl_align.
    INSERT zerpl_align FROM TABLE @lt_rows.
    COMMIT WORK.
    out->write( |ZERPL_ALIGN rows={ lines( lt_rows ) }| ).

    " 2. Z_ERPL_READ_TABLE_SHUFFLED: RFC_READ_TABLE's interface, but a read that
    "    asks for VAL_B gets each page in reverse order: two column reads that
    "    disagree on the order of the same rows, made deterministic. (RFC_READ_TABLE
    "    itself refuses ROWSKIPS without GET_SORTED, so GET_SORTED is passed on.)
    DATA: lt_imp TYPE TABLE OF rsimp,
          lt_tbl TYPE TABLE OF rstbl,
          lt_src TYPE TABLE OF rssource,
          lv_name TYPE rs38l-name VALUE 'Z_ERPL_READ_TABLE_SHUFFLED',
          lv_area TYPE rs38l-area VALUE 'ZERPL_RTALIGN',
          lv_text TYPE tftit-stext VALUE 'erpl test: RFC_READ_TABLE, VAL_B reversed'.
    lt_imp = VALUE #( ( parameter = 'QUERY_TABLE' typ = 'TABNAME' )
                      ( parameter = 'DELIMITER' typ = 'CHAR1' optional = 'X' )
                      ( parameter = 'NO_DATA' typ = 'CHAR1' optional = 'X' )
                      ( parameter = 'GET_SORTED' typ = 'CHAR1' optional = 'X' )
                      ( parameter = 'ROWSKIPS' typ = 'INT4' optional = 'X' )
                      ( parameter = 'ROWCOUNT' typ = 'INT4' optional = 'X' ) ).
    lt_tbl = VALUE #( ( parameter = 'OPTIONS' dbstruct = 'RFC_DB_OPT' optional = 'X' )
                      ( parameter = 'FIELDS' dbstruct = 'RFC_DB_FLD' optional = 'X' )
                      ( parameter = 'DATA' dbstruct = 'TAB512' ) ).
    lt_src = VALUE #(
      ( line = `  DATA lt_rev TYPE STANDARD TABLE OF tab512.` )
      ( line = `  CALL FUNCTION 'RFC_READ_TABLE'` )
      ( line = `    EXPORTING query_table = query_table delimiter = delimiter` )
      ( line = `              no_data = no_data rowskips = rowskips` )
      ( line = `              rowcount = rowcount get_sorted = get_sorted` )
      ( line = `    TABLES options = options fields = fields data = data.` )
      ( line = `  READ TABLE fields TRANSPORTING NO FIELDS` )
      ( line = `       WITH KEY fieldname = 'VAL_B'.` )
      ( line = `  IF sy-subrc = 0.` )
      ( line = `    DATA(lv_n) = lines( data ).` )
      ( line = `    WHILE lv_n > 0.` )
      ( line = `      APPEND data[ lv_n ] TO lt_rev.` )
      ( line = `      lv_n = lv_n - 1.` )
      ( line = `    ENDWHILE.` )
      ( line = `    data[] = lt_rev.` )
      ( line = `  ENDIF.` ) ).
    LOOP AT lt_imp ASSIGNING FIELD-SYMBOL(<i>).
      <i>-reference = ' '.
    ENDLOOP.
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
