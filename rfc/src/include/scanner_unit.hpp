#pragma once

#include "duckdb.hpp"

namespace duckdb {

// sap_rfc_unit_confirm(TABLE): confirms transactional units submitted with
// sap_rfc_invoke(..., unit := ..., confirm := false). See sap_rfc_unit.hpp.
TableFunction CreateRfcUnitConfirmFunction();

} // namespace duckdb
