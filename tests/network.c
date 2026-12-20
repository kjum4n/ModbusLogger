#include <stdio.h>
#include <ctype.h>
#include <string.h>
#include <stdbool.h>
#include <assert.h>
#include <stdint.h>
#include "network_generated.h"
int main(void){
    assert(!network_valid(&net));
    strcpy(net.ssid,"Lab");strcpy(net.host,"192.168.1.31");
    assert(network_valid(&net));
    strcpy(net.psk,"short");assert(!network_valid(&net));
    strcpy(net.psk,"12345678");assert(network_valid(&net));
    net.port=65536;assert(!network_valid(&net));net.port=8883;
    strcpy(net.host,"mqtt://example");assert(!network_valid(&net));
    strcpy(net.host,"mqtt.local");net.tls=true;assert(network_valid(&net));
    strcpy(net.topic,"bad/+");assert(!network_valid(&net));
    puts("PASS: empty setup, SSID, port, broker host, PSK and MQTT topic validation");
}
