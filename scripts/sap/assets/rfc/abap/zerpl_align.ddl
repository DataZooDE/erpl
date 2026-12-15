@EndUserText.label : 'erpl sap_read_table row alignment fixture'
@AbapCatalog.enhancement.category : #NOT_EXTENSIBLE
@AbapCatalog.tableCategory : #TRANSPARENT
@AbapCatalog.deliveryClass : #A
@AbapCatalog.dataMaintenance : #RESTRICTED
define table zerpl_align {
  key client : abap.clnt not null;
  key k      : abap.numc(6) not null;
  val_a      : abap.char(10);
  val_b      : abap.char(10);
}
