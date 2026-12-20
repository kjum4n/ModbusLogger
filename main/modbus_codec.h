#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
typedef enum { MB_OK=0, MB_SHORT, MB_SLAVE, MB_FUNCTION, MB_EXCEPTION, MB_LENGTH, MB_CRC, MB_FORMAT } mb_result_t;
typedef enum { MB_U16, MB_I16, MB_U32, MB_I32, MB_FLOAT32, MB_FLOAT64 } mb_value_type_t;
typedef enum { MB_ABCD, MB_BADC, MB_CDAB, MB_DCBA } mb_order_t;
uint16_t mb_crc16(const uint8_t *data, size_t n);
size_t mb_build_read(uint8_t slave, uint8_t function, uint16_t address, uint16_t count, uint8_t out[8]);
mb_result_t mb_parse_read(const uint8_t *frame,size_t length,uint8_t slave,uint8_t function,uint16_t expected_registers,const uint8_t **data);
mb_result_t mb_decode(const uint8_t *register_bytes,size_t bytes,mb_value_type_t type,mb_order_t order,double multiplier,double offset,double *result);
const char *mb_result_name(mb_result_t code);
int mb_selftest(void);
