-- ============================================================================
-- Example 01: check the connection to SAP
-- ============================================================================
-- Every erpl function finds its SAP system through a sap_rfc secret. These
-- statements use the one named my_sap; README.md shows how to create it.
--
-- Every section ends with an assertion: a wrong result raises an error, and
-- -bail stops the script there.
--
-- Run: duckdb -unsigned -bail -cmd "LOAD erpl" < connect.sql
-- ============================================================================

.print '--- 1. Which RFC implementation serves the calls ---'
SELECT sap_rfc_backend() AS backend;

SELECT CASE WHEN sap_rfc_backend() IN ('nwrfc', 'proto')
            THEN 'PASS backend is ' || sap_rfc_backend()
            ELSE error('FAIL unknown RFC backend') END AS check;

.print '--- 2. Log on and ping the system ---'
PRAGMA sap_rfc_ping(secret = 'my_sap');

SELECT CASE WHEN (SELECT ok FROM sap_rfc_invoke('RFC_PING', secret = 'my_sap'))
            THEN 'PASS RFC_PING answered'
            ELSE error('FAIL RFC_PING did not answer') END AS check;

.print '--- 3. Which system the secret logs on to ---'
CREATE OR REPLACE TEMP TABLE system_info AS
SELECT RFCSYSID AS system_id, RFCHOST AS host, RFCSAPRL AS release, RFCDBSYS AS database
FROM sap_rfc_invoke('RFC_SYSTEM_INFO', path = '/RFCSI_EXPORT', secret = 'my_sap');
SELECT * FROM system_info;

SELECT CASE WHEN (SELECT count(*) FROM system_info WHERE system_id <> '') = 1
            THEN 'PASS RFC_SYSTEM_INFO returned the system ID'
            ELSE error('FAIL RFC_SYSTEM_INFO returned no system ID') END AS check;

.print '--- 4. Which function modules erpl needs authorizations for (no SAP call) ---'
SELECT extension, duckdb_function, rfc_function_module
FROM sap_rfc_authorizations()
WHERE duckdb_function IN ('sap_read_table', 'sap_rfc_invoke')
ORDER BY ALL;

SELECT CASE WHEN (SELECT count(*) FROM sap_rfc_authorizations() WHERE rfc_function_module = 'RFC_READ_TABLE') > 0
            THEN 'PASS sap_rfc_authorizations lists RFC_READ_TABLE'
            ELSE error('FAIL RFC_READ_TABLE missing from sap_rfc_authorizations') END AS check;
