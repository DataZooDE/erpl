"""Example 06: SAP data in Python through DuckDB and erpl.

Reads the flight table SFLIGHT and the BAPI BAPI_FLIGHT_GETLIST into Python, and checks that both agree.
The SAP logon comes from the environment, never from the code:

    ERPL_SAP_ASHOST, ERPL_SAP_SYSNR, ERPL_SAP_CLIENT, ERPL_SAP_USER, ERPL_SAP_PASSWORD, ERPL_SAP_LANG

Run (the duckdb package must be a version erpl is built for, see the README's Binary Selection):

    uv run --no-project --with duckdb==1.5.6 python flights.py

DUCKDB_EXTENSION_DIRECTORY, if set, is where DuckDB installs erpl (default: ~/.duckdb/extensions).
"""
import os
import sys

import duckdb


def sql_string(value):
    return "'" + value.replace("'", "''") + "'"


config = {"allow_unsigned_extensions": "true"}
if os.environ.get("DUCKDB_EXTENSION_DIRECTORY"):
    config["extension_directory"] = os.environ["DUCKDB_EXTENSION_DIRECTORY"]
con = duckdb.connect(config=config)
con.execute("INSTALL erpl FROM 'https://get.erpl.io'")
con.execute("LOAD erpl")

# CREATE SECRET takes no query parameters, so the values are quoted here.
fields = {name: os.environ[f"ERPL_SAP_{name}"] for name in ("ASHOST", "SYSNR", "CLIENT", "USER", "PASSWORD", "LANG")}
con.execute(f"""
    CREATE SECRET my_sap (
        TYPE sap_rfc,
        ASHOST {sql_string(fields['ASHOST'])}, SYSNR {sql_string(fields['SYSNR'])},
        CLIENT {sql_string(fields['CLIENT'])}, USER {sql_string(fields['USER'])},
        PASSWD {sql_string(fields['PASSWORD'])}, LANG {sql_string(fields['LANG'])}
    )""")

# A table read; parameters bind like any DuckDB query.
rows = con.execute("""
    SELECT CARRID, count(*) AS flights, sum(SEATSOCC) AS seats_occupied
    FROM sap_read_table('SFLIGHT')
    WHERE CARRID IN (?, ?)
    GROUP BY ALL
    ORDER BY ALL""", ["LH", "AA"]).fetchall()
for carrier, flights, seats in rows:
    print(f"{carrier}: {flights} flights, {seats} seats occupied")

# A BAPI call; path picks the table parameter to return.
bapi_flights = con.execute("""
    SELECT count(*) FROM sap_rfc_invoke('BAPI_FLIGHT_GETLIST', {'AIRLINE': 'LH'}, path = '/FLIGHT_LIST')
    """).fetchone()[0]
table_flights = dict((carrier, flights) for carrier, flights, _ in rows).get("LH", 0)
print(f"BAPI_FLIGHT_GETLIST: {bapi_flights} Lufthansa flights")

if table_flights == 0 or bapi_flights != table_flights:
    sys.exit(f"FAIL SFLIGHT has {table_flights} Lufthansa flights, BAPI_FLIGHT_GETLIST {bapi_flights}")
print("PASS the table read and the BAPI agree")
