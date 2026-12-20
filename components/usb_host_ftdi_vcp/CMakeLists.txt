# Modified for ModbusLogger: explicitly link the local CDC driver with the registry disabled.
idf_component_register(SRCS "usb_host_ftdi_vcp.c"
                    INCLUDE_DIRS "include" REQUIRES usb_host_cdc_acm)
