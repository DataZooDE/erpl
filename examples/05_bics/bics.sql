-- ============================================================================
-- Example 05: run a BW query with BICS
-- ============================================================================
-- Find a BW cube, describe it, open it, put a characteristic on the rows,
-- filter, read the result, and close the session. The cube is 0D_NW_C01, the
-- NetWeaver demo cube that the ABAP Platform Trial ships with. Needs the
-- sap_rfc secret my_sap.
--
-- Every section ends with an assertion: a wrong result raises an error, and
-- -bail stops the script there.
--
-- Run: duckdb -unsigned -bail -cmd "LOAD erpl" < bics.sql
-- ============================================================================

.print '--- 1. Find cubes ---'
SELECT technical_name, text FROM sap_bics_show_cubes(search => '0D_NW*') ORDER BY ALL;

SELECT CASE WHEN (SELECT count(*) FROM sap_bics_show_cubes(search => '0D_NW_C01')) = 1
            THEN 'PASS 0D_NW_C01 found'
            ELSE error('FAIL 0D_NW_C01 not found') END AS check;

.print '--- 2. Characteristics and key figures of the cube ---'
SELECT technical_name, text, len(characteristics) AS characteristics, len(keyfigures) AS key_figures
FROM sap_bics_describe('0D_NW_C01');

.print '--- 3. Open the cube with countries on the rows ---'
SELECT state_id, state_version, technical_name FROM sap_bics_begin('0D_NW_C01', id => 'sales', rows => ['0D_NW_CNTRY']);
SELECT state_id, state_version FROM sap_bics_set_char_prop('sales', '0D_NW_CNTRY', 'DISPLAY', 'KEY');

CREATE OR REPLACE TEMP TABLE by_country AS SELECT * FROM sap_bics_result('sales');
SELECT * FROM by_country;

-- The last row is the overall result (its label depends on the logon language), so the
-- largest net value is the sum of all the others.
SELECT CASE WHEN (SELECT count(*) FROM by_country) > 1
             AND abs(2 * (SELECT max("0D_NW_NETV") FROM by_country) - (SELECT sum("0D_NW_NETV") FROM by_country)) < 1
            THEN 'PASS the result row is the sum of the country rows'
            ELSE error('FAIL the result row is not the sum of the country rows') END AS check;

.print '--- 4. Filter on two countries ---'
SELECT state_id, state_version FROM sap_bics_filter('sales', '0D_NW_CNTRY', 'DE', 'US', op => 'SET');
CREATE OR REPLACE TEMP TABLE de_us AS SELECT * FROM sap_bics_result('sales');
SELECT * FROM de_us;

SELECT CASE WHEN (SELECT list("0D_NW_CNTRY" ORDER BY "0D_NW_CNTRY") FROM de_us WHERE "0D_NW_CNTRY" IN ('DE', 'US', 'FR', 'GB'))
                 = ['DE', 'US']
            THEN 'PASS the filter keeps DE and US'
            ELSE error('FAIL the filter did not keep exactly DE and US') END AS check;

.print '--- 5. Close the session ---'
SELECT * FROM sap_bics_end('sales');
