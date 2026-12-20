#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#include <stdbool.h>
#include <ctype.h>
#include <time.h>
#include <stdint.h>
#include <stdlib.h>
#define INTERNAL_MOUNT "."
#define taskENTER_CRITICAL(x)
#define taskEXIT_CRITICAL(x)
#define esp_log_timestamp() 9999
#define ESP_OK 0
static int usb_mounted,usb_test_ok,usb_storage_fallback_latched;
static char settings[256];
static int esp_spiffs_info(const char *s,size_t *size,size_t *used){
 (void)s;*size=4194304;*used=0;return 0;
}
#include "archive_generated.h"
int main(void){
 char dest[16];unsigned period;
 for(unsigned i=100;i<=1000;i+=100){
  sprintf(settings,"{\"logMs\":%u,\"retentionMB\":3}",i);
  storage_selected(dest,16,&period);assert(period==i);
 }
 assert(archive_file_max_bytes()==3145728);
 strcpy(settings,"{\"storage\":\"usb\"}");
 storage_selected(dest,16,NULL);assert(!strcmp(dest,"internal"));
 usb_mounted=usb_test_ok=1;
 storage_selected(dest,16,NULL);assert(!strcmp(dest,"internal"));
 usb_storage_fallback_latched=0;storage_selected(dest,16,NULL);assert(!strcmp(dest,"usb"));
 const char *file="modbus_20261220_090000_000.csv";
 assert(valid_archive_filename(file));
 FILE *f=fopen(file,"wb");assert(f);fclose(f);assert(!truncate(file,3140728));
 assert(!prune_internal_archive(6140,file));
 assert(prune_internal_archive(6140,"next.csv"));
 assert(!internal_archive_size());
 for(int i=0;i<15;i++){
  char name[64];sprintf(name,"modbus_20261220_090000_%03d.csv",i);
  assert(prune_internal_archive(1048576+4096,name));
  f=fopen(name,"wb");assert(f);fclose(f);assert(!truncate(name,1048576));
  assert(internal_archive_size()<=3145728);
 }
 puts("PASS: 100..1000 ms, USB fallback, SPIFFS pruning with mock capacity");
}
