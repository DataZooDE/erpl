#pragma once

#include "duckdb.hpp"

namespace duckdb {

// sap_rfc_unit_confirm(TABLE): confirms transactional units submitted with
// sap_rfc_invoke(..., unit := ..., confirm := false). See sap_rfc_unit.hpp.
TableFunction CreateRfcUnitConfirmFunction();

// sap_rfc_unit_state(TABLE): the state SAP reports for bgRFC units (not_found, in_process,
// committed, rolled_back, confirmed).
TableFunction CreateRfcUnitStateFunction();

// sap_rfc_invoke_units(TABLE, function_name, unit := ...): one transactional unit per row.
TableFunction CreateRfcInvokeUnitsFunction();

} // namespace duckdb
