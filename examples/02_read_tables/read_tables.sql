-- ============================================================================
-- Example 02: read SAP tables
-- ============================================================================
-- Find a table, look at its fields, read it with sap_read_table, join it with
-- a local CSV file, and mount the SAP system as a DuckDB catalog with ATTACH.
-- Uses the flight data model (SFLIGHT, SPFLI, /DMO/FLIGHT, /DMO/CARRIER) that
-- the ABAP Platform Trial ships with. Needs the sap_rfc secret my_sap.
--
-- Every section ends with an assertion: a wrong result raises an error, and
-- -bail stops the script there.
--
-- Run from this folder (the join reads WEATHER.csv):
--   duckdb -unsigned -bail -cmd "LOAD erpl" < read_tables.sql
-- ============================================================================

.print '--- 1. Find tables by name ---'
SELECT * FROM sap_show_tables(TABLENAME = 'SFLIGH*') ORDER BY 1 LIMIT 5;

SELECT CASE WHEN (SELECT count(*) FROM sap_show_tables(TABLENAME = 'SFLIGHT')) = 1
            THEN 'PASS sap_show_tables finds SFLIGHT'
            ELSE error('FAIL sap_show_tables did not find SFLIGHT') END AS check;

.print '--- 2. The fields of a table ---'
SELECT pos, is_key, field, text, sap_type, length FROM sap_describe_fields('SFLIGHT') ORDER BY pos;

SELECT CASE WHEN (SELECT list(field ORDER BY pos) FROM sap_describe_fields('SFLIGHT') WHERE is_key = 'X')
                 = ['MANDT', 'CARRID', 'CONNID', 'FLDATE']
            THEN 'PASS SFLIGHT key is MANDT, CARRID, CONNID, FLDATE'
            ELSE error('FAIL unexpected SFLIGHT key') END AS check;

.print '--- 3. Read a table: columns and filters are pushed down to SAP ---'
CREATE OR REPLACE TEMP TABLE flights AS
SELECT CARRID, CONNID, FLDATE, PRICE, CURRENCY, SEATSMAX, SEATSOCC
FROM sap_read_table('SFLIGHT');
SELECT * FROM flights ORDER BY ALL LIMIT 5;

-- The SAP-side FILTER and a DuckDB WHERE give the same rows.
SELECT CASE WHEN (SELECT count(*) FROM flights) > 0
             AND (SELECT count(*) FROM sap_read_table('SFLIGHT', FILTER = 'CARRID = ''LH'''))
               = (SELECT count(*) FROM flights WHERE CARRID = 'LH')
             AND (SELECT count(*) FROM sap_read_table('SFLIGHT') WHERE CARRID = 'LH')
               = (SELECT count(*) FROM flights WHERE CARRID = 'LH')
            THEN 'PASS FILTER, WHERE and a local filter agree'
            ELSE error('FAIL filtered reads disagree') END AS check;

-- SAP types arrive as DuckDB types: DATS -> DATE, CURR -> DECIMAL, INT4 -> BIGINT.
SELECT CASE WHEN (SELECT typeof(FLDATE) FROM flights LIMIT 1) = 'DATE'
             AND (SELECT typeof(PRICE) FROM flights LIMIT 1) LIKE 'DECIMAL%'
            THEN 'PASS DATS reads as DATE, CURR as DECIMAL'
            ELSE error('FAIL unexpected column types') END AS check;

.print '--- 4. Join two SAP tables with a local CSV file ---'
CREATE OR REPLACE TEMP TABLE flight_weather AS
SELECT f.CARRID, f.CONNID, f.FLDATE,
       s.CITYFROM AS city_from, round(w_from.TEMPERATURE, 1) AS temp_from,
       s.CITYTO AS city_to, round(w_to.TEMPERATURE, 1) AS temp_to
FROM sap_read_table('SFLIGHT') AS f
JOIN sap_read_table('SPFLI') AS s
  ON f.MANDT = s.MANDT AND f.CARRID = s.CARRID AND f.CONNID = s.CONNID
JOIN 'WEATHER.csv' AS w_from
  ON f.FLDATE = w_from.FLDATE AND s.COUNTRYFR = w_from.COUNTRY AND s.CITYFROM = w_from.CITY
JOIN 'WEATHER.csv' AS w_to
  ON f.FLDATE = w_to.FLDATE AND s.COUNTRYTO = w_to.COUNTRY AND s.CITYTO = w_to.CITY;
SELECT * FROM flight_weather ORDER BY ALL LIMIT 10;

SELECT CASE WHEN (SELECT count(*) FROM flight_weather) > 0
            THEN 'PASS flights joined with their departure and arrival weather'
            ELSE error('FAIL the join returned no rows') END AS check;

.print '--- 5. ATTACH: SAP tables as a DuckDB catalog ---'
ATTACH '' AS sap (TYPE sap_rfc, SECRET 'my_sap', TABLES '/DMO/FLIGHT,/DMO/CARRIER');

SELECT c.NAME AS airline, count(*) AS flights, min(f.FLIGHT_DATE) AS first_flight, max(f.FLIGHT_DATE) AS last_flight
FROM sap."/DMO/FLIGHT" AS f
JOIN sap."/DMO/CARRIER" AS c ON f.CARRIER_ID = c.CARRIER_ID
GROUP BY ALL
ORDER BY ALL;

SELECT CASE WHEN (SELECT count(*) FROM sap."/DMO/FLIGHT")
               = (SELECT count(*) FROM sap_read_table('/DMO/FLIGHT'))
             AND (SELECT count(*) FROM sap."/DMO/FLIGHT") > 0
            THEN 'PASS the attached table and sap_read_table return the same rows'
            ELSE error('FAIL ATTACH and sap_read_table disagree') END AS check;

DETACH sap;
