#pragma once
#include <stdbool.h>
#include <stdint.h>
typedef struct { uint8_t enabled,tx,rx,de; } serial_hw_t;
static inline bool serial_pin_ok(int pin){
    return pin>=4 && pin<=18 && pin!=CONFIG_LOGGER_RGB_GPIO;
}
static inline bool serial_hw_valid(serial_hw_t h){
    return h.enabled<=1 && serial_pin_ok(h.tx) && serial_pin_ok(h.rx) && serial_pin_ok(h.de) &&
           h.tx!=h.rx && h.tx!=h.de && h.rx!=h.de;
}
