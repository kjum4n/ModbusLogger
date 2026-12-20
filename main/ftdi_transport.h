#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"
#include "sdkconfig.h"
#include "sp3485.h"
void ftdi_transport_init(serial_hw_t selected);
const char *ftdi_transport_state(void);
bool ftdi_adapter_available(void);
esp_err_t ftdi_modbus_read(uint8_t slave,uint8_t fn,uint16_t addr,uint16_t count,
                          uint32_t baud,const char *format,uint8_t *out,size_t cap,size_t *out_len);

esp_err_t ftdi_modbus_write_single(uint8_t slave,uint16_t addr,uint16_t value,uint32_t baud,const char *format);

esp_err_t ftdi_modbus_write_point(uint8_t slave,uint8_t fn,uint16_t addr,uint16_t value,uint32_t baud,const char *format);

// One bridge connection owns the serial adapter until ftdi_bridge_end().
esp_err_t ftdi_bridge_begin(uint32_t baud,const char *format);
void ftdi_bridge_end(void);
esp_err_t ftdi_bridge_tx(const uint8_t *data,size_t length);
size_t ftdi_bridge_rx(uint8_t *out,size_t cap,uint32_t wait_ms);
bool ftdi_bridge_connected(void);

// Raw transport event counters for Web TX/RX LEDs.
void ftdi_traffic_counters(uint32_t *tx,uint32_t *rx);

// Bounded in-memory RTU diagnostics; last 32 exchanges, no flash writes.
typedef struct { uint32_t seq, duration_ms; uint8_t slave,fc; uint16_t addr; char result[24],tx[64],rx[160]; } ftdi_diag_entry_t;
size_t ftdi_diag_snapshot(ftdi_diag_entry_t *out,size_t cap);
void ftdi_diag_clear(void);

void ftdi_set_timeout(uint32_t ms);
uint32_t ftdi_lost_bytes(void);
