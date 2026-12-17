# 01 Connect

Create the secret every other example uses, and check that it logs on.

## The secret

erpl finds its SAP system through a `sap_rfc` secret. A persistent secret is stored (unencrypted) in
`~/.duckdb/stored_secrets` and is there in every later session. For the ABAP Platform Trial in Docker:

```sql
-- check:skip-live (a persistent secret; the checker creates my_sap itself)
CREATE PERSISTENT SECRET my_sap (
    TYPE sap_rfc,
    ASHOST 'localhost', SYSNR '00', CLIENT '001',
    USER 'DEVELOPER', PASSWD '<password>', LANG 'EN'
);
```

The trial's password is in the documentation of its Docker image. Load balancing, SNC, SAProuter and
WebSocket RFC use other fields: see the `erpl-setup` skill and *Secret Types* in
[API_REFERENCE.md](../../API_REFERENCE.md#secret-types).

## The script

[`connect.sql`](connect.sql):

1. `sap_rfc_backend()`: which RFC implementation serves the calls, SAP's NW RFC SDK (`nwrfc`) or erpl-proto.
2. `PRAGMA sap_rfc_ping` and `RFC_PING`: the logon works.
3. `RFC_SYSTEM_INFO`: which system the secret reaches.
4. `sap_rfc_authorizations()`: which function modules erpl calls, for the `S_RFC` authorization. It needs no SAP
   connection.

```bash
duckdb -unsigned -bail -cmd "LOAD erpl" < connect.sql
```

If the logon fails, stop: repeated failed logons lock the SAP user. `/erpl:connect-check` and
[TROUBLESHOOTING.md](../../TROUBLESHOOTING.md) help find out why.
