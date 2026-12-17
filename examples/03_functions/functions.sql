-- ============================================================================
-- Example 03: call function modules and BAPIs
-- ============================================================================
-- Find a function module, read its signature, and call it with
-- sap_rfc_invoke. Only reading functions are called here: a writing BAPI
-- belongs in BEGIN ... COMMIT (see the erpl-rfc-functions skill and
-- API_REFERENCE.md). Needs the sap_rfc secret my_sap.
--
-- Every section ends with an assertion: a wrong result raises an error, and
-- -bail stops the script there.
--
-- Run: duckdb -unsigned -bail -cmd "LOAD erpl" < functions.sql
-- ============================================================================

.print '--- 1. Find function modules by name ---'
SELECT * FROM sap_rfc_show_function(FUNCNAME = 'BAPI_FLIGHT_GET*') ORDER BY ALL;

SELECT CASE WHEN (SELECT count(*) FROM sap_rfc_show_function(FUNCNAME = 'BAPI_FLIGHT_GETLIST')) = 1
            THEN 'PASS BAPI_FLIGHT_GETLIST found'
            ELSE error('FAIL BAPI_FLIGHT_GETLIST not found') END AS check;

.print '--- 2. The signature of a function module ---'
SELECT name, text, function_group, remote_callable,
       [p.name FOR p IN import] AS import_parameters,
       [p.name FOR p IN tables] AS table_parameters
FROM sap_rfc_describe_function('BAPI_FLIGHT_GETLIST');

SELECT CASE WHEN list_contains((SELECT [p.name FOR p IN import] FROM sap_rfc_describe_function('BAPI_FLIGHT_GETLIST')), 'AIRLINE')
             AND list_contains((SELECT [p.name FOR p IN tables] FROM sap_rfc_describe_function('BAPI_FLIGHT_GETLIST')), 'FLIGHT_LIST')
            THEN 'PASS BAPI_FLIGHT_GETLIST takes AIRLINE and returns FLIGHT_LIST'
            ELSE error('FAIL unexpected BAPI_FLIGHT_GETLIST signature') END AS check;

.print '--- 3. Call a function module: scalar parameters in, a row out ---'
SELECT * FROM sap_rfc_invoke('STFC_CONNECTION', {'REQUTEXT': 'Hello SAP'});

SELECT CASE WHEN (SELECT ECHOTEXT FROM sap_rfc_invoke('STFC_CONNECTION', {'REQUTEXT': 'Hello SAP'})) = 'Hello SAP'
            THEN 'PASS STFC_CONNECTION echoes the text'
            ELSE error('FAIL STFC_CONNECTION did not echo the text') END AS check;

.print '--- 4. A BAPI: path selects the table parameter to return as rows ---'
CREATE OR REPLACE TEMP TABLE lh_flights AS
SELECT AIRLINEID, CONNECTID, FLIGHTDATE, CITYFROM, CITYTO, PRICE, CURR
FROM sap_rfc_invoke('BAPI_FLIGHT_GETLIST', {'AIRLINE': 'LH'}, path = '/FLIGHT_LIST');
SELECT * FROM lh_flights ORDER BY ALL LIMIT 5;

-- The BAPI and a table read of SFLIGHT see the same Lufthansa flights.
SELECT CASE WHEN (SELECT count(*) FROM lh_flights) > 0
             AND (SELECT count(*) FROM lh_flights WHERE AIRLINEID <> 'LH') = 0
             AND (SELECT count(*) FROM lh_flights)
               = (SELECT count(*) FROM sap_read_table('SFLIGHT', FILTER = 'CARRID = ''LH'''))
            THEN 'PASS BAPI_FLIGHT_GETLIST returns the Lufthansa flights of SFLIGHT'
            ELSE error('FAIL BAPI_FLIGHT_GETLIST and SFLIGHT disagree') END AS check;

.print '--- 5. The BAPI RETURN messages ---'
SELECT TYPE, ID, NUMBER, MESSAGE
FROM sap_rfc_invoke('BAPI_FLIGHT_GETLIST', {'AIRLINE': 'LH'}, path = '/RETURN');

SELECT CASE WHEN (SELECT count(*) FROM sap_rfc_invoke('BAPI_FLIGHT_GETLIST', {'AIRLINE': 'LH'}, path = '/RETURN')
                  WHERE TYPE IN ('E', 'A')) = 0
            THEN 'PASS no error message in RETURN'
            ELSE error('FAIL BAPI_FLIGHT_GETLIST returned an error') END AS check;
