@EndUserText.label : 'erpl: RAW at the length RFC_READ_TABLE can carry'
@AbapCatalog.enhancement.category : #NOT_EXTENSIBLE
@AbapCatalog.tableCategory : #TRANSPARENT
@AbapCatalog.deliveryClass : #A
@AbapCatalog.dataMaintenance : #RESTRICTED
define table zerpl_rawlen {
  key client : abap.clnt not null;
  key k      : abap.char(4) not null;
  r127       : abap.raw(127);
  r128       : abap.raw(128);
}
