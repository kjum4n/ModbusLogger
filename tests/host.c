#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <assert.h>
#include <math.h>
#include <stdlib.h>
#include "modbus_codec.h"
// Minimal declarations to run the production plan against libcjson.so.1 on Linux.
typedef struct cJSON {struct cJSON *next,*prev,*child;int type;char *valuestring;int valueint;double valuedouble;char *string;} cJSON;
extern cJSON *cJSON_Parse(const char *),*cJSON_GetObjectItem(const cJSON *,const char *);
extern void cJSON_Delete(cJSON *);
extern int cJSON_IsNumber(const cJSON*),cJSON_IsString(const cJSON*),cJSON_IsTrue(const cJSON*);
#define cJSON_ArrayForEach(x,a) for(x=(a)?(a)->child:NULL;x;x=x->next)
#include "live_generated.h"
#define ESP_ERR_INVALID_CRC 1
#define ESP_ERR_TIMEOUT 2
#define ESP_ERR_NOT_SUPPORTED 3
#define ESP_ERR_NOT_FOUND 4
#define ESP_OK 0
#define pdTRUE 1
#define pdMS_TO_TICKS(n) (n)
#define xSemaphoreTake(a,b) 1
#define xSemaphoreGive(a) ((void)0)
#define taskENTER_CRITICAL(a) ((void)0)
#define taskEXIT_CRITICAL(a) ((void)0)
#define ESP_LOGE(...) ((void)0)
#define SETTINGS_CAP 24576
typedef int esp_err_t;
static live_item_t live[LIVE_MAX];
static size_t live_count;
static bool acquisition_enabled=true,poll_in_flight,poll_task_running;
static unsigned revision=1,poll_success,poll_errors,poll_cycle_count;
static int64_t last_modbus_error_us,last_modbus_ok_us,poll_progress_us;
static char settings[SETTINGS_CAP];
static int64_t esp_timer_get_time(void){return 20000;}
static void ftdi_set_timeout(unsigned i){(void)i;}
static void vTaskDelay(unsigned i){(void)i;}
static int calls,fail;
static int ftdi_modbus_read(int slave,int fc,int addr,unsigned count,int baud,const char *fmt,uint8_t *buf,size_t cap,size_t *n){
 assert(slave==1&&fc==3&&baud==9600&&!strcmp(fmt,"8N2")&&cap>=2*count);
 calls++;
 if(fail==1&&count>1)return ESP_ERR_NOT_SUPPORTED;
 if(fail==2)return ESP_ERR_TIMEOUT;
 for(unsigned j=0;j<count;j++){buf[j*2]=(addr+j)>>8;buf[j*2+1]=addr+j;}
 *n=2*count;
 return ESP_OK;
}
#include "poll.inc"
#include "record_generated.h"
int main(void){
 (void)modbus_poll_task;
 assert(!mb_selftest());uint8_t b[256];
 assert(!mb_build_read(1,3,65535,2,b));
 for(int f=1;f<=4;f++)for(int n=1;n<=(f<=2?2000:125);n++){
 assert(mb_build_read(1,f,0,n,b)==8&&mb_crc16(b,8)==0);
 int m=f<=2?(n+7)/8:2*n;b[2]=m;
 for(int i=0;i<m;i++)b[3+i]=i;
 unsigned c=mb_crc16(b,3+m);b[3+m]=c;b[4+m]=c>>8;
 assert(mb_parse_read(b,5+m,1,f,n,NULL)==MB_OK);b[3]^=1;
 assert(mb_parse_read(b,5+m,1,f,n,NULL)==MB_CRC);
 }
 plan=calloc(1,sizeof(*plan));
 for(int count=1;count<=161;count++){
 int len=sprintf(settings,"{\"groupReads\":true,\"registers\":[");
 for(int i=0;i<count;i++)len+=sprintf(settings+len,"%s{\"id\":\"r%d\",\"slave\":1,\"addr\":%d,\"fc\":3,\"type\":\"UINT16\"}",i?",":"",i,28672+i);
 strcpy(settings+len,"]}");
 cJSON *cfg=cJSON_Parse(settings);assert(cfg);
 assert(build_plan(plan,cfg)==(count<=160));cJSON_Delete(cfg);
 if(count==161)break;
 calls=0;fail=0;
 for(size_t i=0;i<plan->count;){size_t end=block_end(plan,i);read_group(i,end,1);i=end;}
 assert(calls==(count+31)/32);
 for(int i=0;i<count;i++)assert(live[i].value==28672+i);
 if(count==29){
 fail=1;calls=0;read_group(0,29,1);assert(calls==30&&block_end(plan,0)==1);
 fail=2;calls=0;plan->retries=2;read_group(0,1,1);
 assert(calls==3&&!live[0].valid&&!strcmp(live[0].error,"TIMEOUT"));
 }
 }
 rec=calloc(1,sizeof(*rec));live_count=1;
 live[0]=(live_item_t){.valid=true,.ah_on=true,.alarm_high=10,.fc=3};
 for(int i=0;i<=260;i++){
   live[0].stamp_ms=1000*i;live[0].value=i==200?11:1;
   sample_frame(rec,1000000+i*1000,1000*i);
   assert(rec->ready==(i==260));
 }
 assert(rec->used==181&&rec->frames[rec->next].epoch==1080000);
 assert(rec->frames[(rec->next+120)%181].quality[0]=='A');
 assert(rec->frames[(rec->next+180)%181].epoch==1260000);
 free(rec);puts("PASS: event windows -120, 0, +60 seconds");
 free(plan);puts("PASS: 4250 RTU cases, 1..160 points, 161 rejected, fallback and timeout retries");
}
