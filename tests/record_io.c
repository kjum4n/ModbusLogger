#include <stdlib.h>
#include <assert.h>
#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <inttypes.h>
#include <sys/time.h>
#include <sys/stat.h>
#include "live_generated.h"
typedef unsigned TickType_t;
typedef int esp_err_t;
typedef struct {int unused;} httpd_req_t;
#define ESP_OK 0
#define ESP_FAIL -1
#define portMAX_DELAY 100
#define pdTRUE 1
#define USB_MOUNT "."
static int take(void){return 1;}
#define xSemaphoreTake(a,b) take()
#define xSemaphoreGive(a) ((void)0)
#define pdMS_TO_TICKS(t) (t)
#define xTaskGetTickCount() 0
#define vTaskDelayUntil(t,p) (*(t)+=(p))
#define vTaskDelay(t) ((void)0)
#define esp_timer_get_time() 1234000
#define json_reply(req,body,code) ((void)(req),(code))
#define httpd_resp_set_type(req,type) ((void)0)
#define httpd_resp_set_hdr(req,a,b) ((void)0)
#define httpd_resp_send_chunk(req,bytes,count) (ESP_OK)
#define storage_selected(s,n,p) strcpy(s,"usb")
static live_item_t live[LIVE_MAX];
static unsigned revision=1,live_count=LIVE_MAX;
static bool acquisition_enabled=true,msc_guard=true,usb_mounted=true,usb_test_ok=true;
#include "recorder.inc"
int main(void){
 (void)recorder_task;
 rec=calloc(1,sizeof(*rec));
 for(unsigned i=0;i<live_count;i++){
  live[i]=(live_item_t){.fc=3,.valid=true,.addr=i,.ah_on=true,.alarm_high=100};
  strcpy(live[i].name,"Ток");strcpy(live[i].unit,"А");
 }
 for(int i=0;i<=180;i++){
  for(unsigned j=0;j<live_count;j++)live[j].stamp_ms=i*1000;
  live[0].value=i==120?101:1;sample_frame(rec,1000000+i*1000,i*1000);
 }
 assert(rec->ready);assert(save_event_usb());assert(!save_event_usb());
 FILE *f=fopen(rec->saved,"rb");assert(f);
 int n=0;char line[512];while(fgets(line,sizeof(line),f))n++;
 fclose(f);assert(n==181*160+1);
 httpd_req_t req={0};assert(event_get(&req)==0);assert(event_reset(NULL)==200&&!rec->ready);
 free(rec);puts("PASS: event CSV, 28960 rows, no overwrite, reset");
}
