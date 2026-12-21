#include <assert.h>
#include <string.h>
#include <stdio.h>
#define CONFIG_LOGGER_RGB_GPIO 48
#include "sp3485.h"
typedef int nvs_handle_t;
typedef int esp_err_t;
enum {ESP_OK, NVS_READONLY};
static int absent,missing;
static serial_hw_t saved;
static int nvs_open(const char *name,int mode,int *h){
    assert(!strcmp(name,"logger")&&mode==NVS_READONLY);*h=1;return absent;
}
static int nvs_get_blob(int h,const char *k,void *v,size_t *n){
    assert(h==1&&!strcmp(k,"serial_hw")&&*n==sizeof(saved));
    memcpy(v,&saved,*n);return missing;
}
static void nvs_close(int h){assert(h==1);}
#include "load_hw.h"
static void check(serial_hw_t expected){
    load_serial_hw();
    assert(!memcmp(&active_hw,&expected,sizeof(expected)));
}
int main(void){
    serial_hw_t def={1,17,18,16};
    saved=(serial_hw_t){0,10,11,12};
    absent=1;check(def);absent=0;missing=1;check(def);missing=0;
    saved.tx=11;check(def);
    saved.tx=10;check(saved);
    active_hw=def;saved.enabled=1;check(saved);
    puts("PASS: first boot SP3485EEN, saved FTDI and UART pins, invalid record");
}
