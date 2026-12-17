-- ============================================================================
-- Example 04: extract data through ODP
-- ============================================================================
-- Discover ODP contexts and providers, describe one, preview it, and read it
-- in full. The provider is 0D_FC_C01$F, the facts of the BW demo cube that the
-- ABAP Platform Trial ships with. A full read creates no subscription; a delta
-- read does, so it is left to the erpl-odp-replication skill. Needs the
-- sap_rfc secret my_sap.
--
-- Every section ends with an assertion: a wrong result raises an error, and
-- -bail stops the script there.
--
-- Run: duckdb -unsigned -bail -cmd "LOAD erpl" < odp.sql
-- ============================================================================

.print '--- 1. ODP contexts: where providers come from ---'
SELECT * FROM sap_odp_show_contexts() ORDER BY ALL;

SELECT CASE WHEN (SELECT count(*) FROM sap_odp_show_contexts() WHERE technical_name = 'BW') = 1
            THEN 'PASS the BW context exists'
            ELSE error('FAIL no BW context') END AS check;

.print '--- 2. Find providers in a context ---'
SELECT * FROM sap_odp_show('BW', search => '*0D_FC*') ORDER BY ALL LIMIT 10;

.print '--- 3. Describe a provider: semantics, full/delta support ---'
SELECT technical_name, semantics_text, supports_full, supports_delta
FROM sap_odp_describe('BW', '0D_FC_C01$F');

SELECT CASE WHEN (SELECT supports_full FROM sap_odp_describe('BW', '0D_FC_C01$F'))
            THEN 'PASS 0D_FC_C01$F supports full extraction'
            ELSE error('FAIL 0D_FC_C01$F does not support full extraction') END AS check;

.print '--- 4. Preview: a sample, no subscription ---'
SELECT * FROM sap_odp_preview('BW', '0D_FC_C01$F') LIMIT 5;

.print '--- 5. Full read into a DuckDB table ---'
CREATE OR REPLACE TEMP TABLE fc_c01 AS
SELECT * FROM sap_odp_read_full('BW', '0D_FC_C01$F');

SELECT CALYEAR, count(*) AS records, sum(D_FC_NETSA) AS net_sales
FROM fc_c01
GROUP BY ALL
ORDER BY ALL;

SELECT CASE WHEN (SELECT count(*) FROM fc_c01) > 0
            THEN 'PASS the full read returned records'
            ELSE error('FAIL the full read returned nothing') END AS check;

.print '--- 6. A SAP-side selection returns the matching records ---'
CREATE OR REPLACE TEMP TABLE fc_c01_2007 AS
SELECT * FROM sap_odp_read_full('BW', '0D_FC_C01$F',
    filters => [{'FIELDNAME': 'CALYEAR', 'SIGN': 'I', 'OP': 'EQ', 'LOW': '2007', 'HIGH': ''}]);

SELECT CASE WHEN (SELECT count(*) FROM fc_c01_2007) > 0
             AND (SELECT count(*) FROM fc_c01_2007) = (SELECT count(*) FROM fc_c01 WHERE CALYEAR = '2007')
            THEN 'PASS the SAP-side filter matches a local filter'
            ELSE error('FAIL the SAP-side filter and a local filter disagree') END AS check;
