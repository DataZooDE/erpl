@EndUserText.label : 'erpl DATN/TIMN and integer limits'
@AbapCatalog.enhancement.category : #NOT_EXTENSIBLE
@AbapCatalog.tableCategory : #TRANSPARENT
@AbapCatalog.deliveryClass : #A
@AbapCatalog.dataMaintenance : #RESTRICTED
define table zerpl_types_dn {

  key client : abap.clnt not null;
  key n      : abap.int4 not null;
  r          : abap.char(8);
  dn         : abap.datn;
  tn         : abap.timn;
  ut         : abap.utclong;

}
