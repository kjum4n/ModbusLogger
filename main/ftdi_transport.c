#include "ftdi_transport.h"
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/stream_buffer.h"
#include "freertos/semphr.h"
#include "usb/cdc_acm_host.h"
#include "usb/vcp_ftdi.h"
#include "modbus_codec.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "driver/uart.h"
#include "driver/gpio.h"
#include <stdio.h>

static const char *TAG="FTDI_RTU";
#define DIAG_CAP 32
static ftdi_diag_entry_t diag_ring[DIAG_CAP];
static uint32_t diag_sequence=0;
static portMUX_TYPE diag_lock=portMUX_INITIALIZER_UNLOCKED;
static void to_hex(const uint8_t *buf,size_t len,char *out,size_t cap){
 size_t at=0;if(!cap)return;out[0]=0;
 for(size_t i=0;i<len && at+4<cap;i++){int n=snprintf(out+at,cap-at,"%02X%s",buf[i],i+1<len?" ":"");if(n<0)break;at+=(size_t)n;}
 if(len && at+4>=cap){out[cap-1]=0;}
}
static void add_diag(uint8_t slave,uint8_t fn,uint16_t addr,const uint8_t *tx,size_t txlen,const uint8_t *rx,size_t rxlen,const char *status,uint32_t ms){
 ftdi_diag_entry_t item={0};item.slave=slave;item.fc=fn;item.addr=addr;item.duration_ms=ms;
 snprintf(item.result,sizeof(item.result),"%s",status);to_hex(tx,txlen,item.tx,sizeof(item.tx));to_hex(rx,rxlen,item.rx,sizeof(item.rx));
 portENTER_CRITICAL(&diag_lock);item.seq=++diag_sequence;diag_ring[(item.seq-1)%DIAG_CAP]=item;portEXIT_CRITICAL(&diag_lock);
}
size_t ftdi_diag_snapshot(ftdi_diag_entry_t *out, size_t cap) {
    if (out == NULL || cap == 0) {
        return 0;
    }

    portENTER_CRITICAL(&diag_lock);
    const uint32_t latest = diag_sequence;
    size_t n = latest < DIAG_CAP ? latest : DIAG_CAP;
    if (n > cap) {
        n = cap;
    }
    for (size_t i = 0; i < n; i++) {
        out[i] = diag_ring[(latest - (uint32_t)i - 1U) % DIAG_CAP];
    }
    portEXIT_CRITICAL(&diag_lock);
    return n;
}
void ftdi_diag_clear(void){portENTER_CRITICAL(&diag_lock);memset(diag_ring,0,sizeof(diag_ring));diag_sequence=0;portEXIT_CRITICAL(&diag_lock);}

static volatile uint32_t dropped,timeout_ms=1200;
uint32_t ftdi_lost_bytes(void){return dropped;}
void ftdi_set_timeout(uint32_t ms){if(ms>=100&&ms<=5000)timeout_ms=ms;}
static bool configured;
static cdc_acm_line_coding_t previous;
static StreamBufferHandle_t rx_bytes;
static SemaphoreHandle_t io_lock;
static cdc_acm_dev_hdl_t port;
static volatile bool disconnected=false;
static volatile uint32_t bus_tx_packets=0,bus_rx_packets=0;
void ftdi_traffic_counters(uint32_t *tx,uint32_t *rx){if(tx)*tx=bus_tx_packets;if(rx)*rx=bus_rx_packets;}
static volatile int state=0; // 0 init, 1 waiting, 2 connected, 3 error
#include "uart_link.inc"
bool ftdi_adapter_available(void) { return state==2 && (hw.enabled || (port!=NULL && !disconnected)); }
const char *ftdi_transport_state(void) {
    switch(state){case 2:return "CONNECTED";case 1:return "WAITING_FTDI";
                  case 3:return "DRIVER_ERROR";default:return "INITIALIZING";}
}
static bool on_rx(const uint8_t *data,size_t size,void *arg){
    (void)arg;
    if(size)bus_rx_packets++;
    if(rx_bytes&&size)dropped+=(uint32_t)(size-xStreamBufferSend(rx_bytes,data,size,0));
    return true;
}
static void on_event(const cdc_acm_host_dev_event_data_t *event,void *arg) {
    (void)arg;
    if(event->type==CDC_ACM_HOST_DEVICE_DISCONNECTED || event->type==CDC_ACM_HOST_ERROR)
        disconnected=true;
}
static void ftdi_task(void *arg){
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(1500)); // Host library startup
    esp_err_t e=cdc_acm_host_install(NULL);
    if(e!=ESP_OK){ESP_LOGE(TAG,"CDC host install: %s",esp_err_to_name(e));state=3;vTaskDelete(NULL);return;}
    state=1;
    const cdc_acm_host_device_config_t cfg={
        .connection_timeout_ms=300,.out_buffer_size=256,.in_buffer_size=0,
        .event_cb=on_event,.data_cb=on_rx,.user_arg=NULL
    };
    for(;;){
        if(xSemaphoreTake(io_lock,pdMS_TO_TICKS(500))==pdTRUE){
            if(disconnected && port){
                cdc_acm_host_close(port);port=NULL;configured=false;disconnected=false;state=1;
            }
            if(!port){
                e=ftdi_vcp_open(FT232_PID,0,&cfg,&port);
                if(e==ESP_OK){state=2;ESP_LOGI(TAG,"FTDI 0403:6001 connected");}
                else if(e!=ESP_ERR_NOT_FOUND && e!=ESP_ERR_TIMEOUT) ESP_LOGD(TAG,"FTDI probe: %s",esp_err_to_name(e));
            }
            xSemaphoreGive(io_lock);
        }
        vTaskDelay(pdMS_TO_TICKS(1500));
    }
}
void ftdi_transport_init(serial_hw_t selected){
    hw=selected;
    if(hw.enabled){
        io_lock=xSemaphoreCreateMutex();
        esp_err_t err=io_lock?start_sp3485():ESP_ERR_NO_MEM;
        state=err==ESP_OK?2:3;
        ESP_LOGI(TAG,"SP3485EEN UART1 TX=%u RX=%u DE=%u: %s",hw.tx,hw.rx,hw.de,esp_err_to_name(err));
        return;
    }
    rx_bytes=xStreamBufferCreate(4096,1);io_lock=xSemaphoreCreateMutex();
    if(!rx_bytes||!io_lock){state=3;return;}
    xTaskCreate(ftdi_task,"ftdi_host",6144,NULL,4,NULL);
}
esp_err_t ftdi_modbus_read(uint8_t slave,uint8_t fn,uint16_t addr,uint16_t count,
                          uint32_t baud,const char *format,uint8_t *out,size_t cap,size_t *out_len){
    if(slave<1||slave>247||(uint32_t)addr+count>65536u||!out||!out_len||count<1||count>32||fn<1||fn>4||cap<(fn<=2?(count+7)/8:count*2)){
        ESP_LOGW(TAG,"READ reject parameters: slave=%u fn=%u addr=0x%04X count=%u cap=%u",(unsigned)slave,(unsigned)fn,(unsigned)addr,(unsigned)count,(unsigned)cap);
        return ESP_ERR_INVALID_ARG;
    }
    if(!io_lock||xSemaphoreTake(io_lock,pdMS_TO_TICKS(1000))!=pdTRUE)return ESP_ERR_TIMEOUT;
    if(!ftdi_adapter_available()){xSemaphoreGive(io_lock);return ESP_ERR_NOT_FOUND;}
    // USB CDC coding: bCharFormat 0=1 stop, 2=2 stops; bParityType 0=N, 1=O, 2=E.
    // FTDI driver translates this into vendor-specific FT232 line configuration.
    uint8_t stops=0, parity=0, bits=8;
    if(!format || strlen(format)!=3 || (format[0]!='7' && format[0]!='8') ||
       (format[1]!='N' && format[1]!='E' && format[1]!='O') ||
       (format[2]!='1' && format[2]!='2') ||
       (format[1]!='N' && format[2]!='1')) {
        ESP_LOGW(TAG,"READ reject serial format: baud=%lu format=%.8s",(unsigned long)baud,format?format:"(null)");
        xSemaphoreGive(io_lock);return ESP_ERR_INVALID_ARG;
    }
    bits=(uint8_t)(format[0]-'0');
    stops=format[2]=='2'?2:0;
    parity=format[1]=='E'?2:(format[1]=='O'?1:0);
    cdc_acm_line_coding_t line={.dwDTERate=baud,.bCharFormat=stops,.bParityType=parity,.bDataBits=bits};
    esp_err_t e=ESP_OK;
    if(!configured||line.dwDTERate!=previous.dwDTERate||line.bCharFormat!=previous.bCharFormat||
       line.bParityType!=previous.bParityType||line.bDataBits!=previous.bDataBits){
        e=link_format(&line);
        configured=e==ESP_OK;previous=line;
    }
    if(e!=ESP_OK){
        ESP_LOGW(TAG,"RS485 line coding rejected: baud=%lu format=%s error=%s",(unsigned long)baud,format,esp_err_to_name(e));
        xSemaphoreGive(io_lock);return e;
    }
    link_flush();
    uint8_t request[8];mb_build_read(slave,fn,addr,count,request);
    uint32_t started_ms=(uint32_t)(esp_timer_get_time()/1000);
    bus_tx_packets++;
    e=link_tx(request,8,500);
    if(e!=ESP_OK){
        ESP_LOGW(TAG,"READ RS485 TX failed: slave=%u fc=%u addr=0x%04X baud=%lu format=%s error=%s",(unsigned)slave,(unsigned)fn,(unsigned)addr,(unsigned long)baud,format,esp_err_to_name(e));
        add_diag(slave,fn,addr,request,8,NULL,0,esp_err_to_name(e),0);xSemaphoreGive(io_lock);return e;
    }
    uint8_t response[80];size_t used=0;
    TickType_t until=xTaskGetTickCount()+pdMS_TO_TICKS(timeout_ms);
    while(used<sizeof(response) && (int32_t)(until-xTaskGetTickCount())>0){
        uint8_t b;
        if(link_rx(&b,1,pdMS_TO_TICKS(20))==pdTRUE){
            response[used++]=b;
            size_t target=(used>=2 && (response[1]&0x80))?5:(size_t)(5+(fn<=2?(count+7)/8:count*2));
            if(used>=target)break;
        }
    }
    const uint8_t *payload=NULL;
    mb_result_t r=mb_parse_read(response,used,slave,fn,count,&payload);
    if(r==MB_OK){size_t nbytes=fn<=2?(count+7)/8:count*2;memcpy(out,payload,nbytes);*out_len=nbytes;}
    add_diag(slave,fn,addr,request,8,response,used,!used?"TIMEOUT":mb_result_name(r),(uint32_t)(esp_timer_get_time()/1000)-started_ms);
    xSemaphoreGive(io_lock);
    if(!used)return ESP_ERR_TIMEOUT;
    if(r==MB_CRC)return ESP_ERR_INVALID_CRC;
    if(r==MB_EXCEPTION)return ESP_ERR_NOT_SUPPORTED;
    if(r!=MB_OK){ESP_LOGW(TAG,"RTU error %s, bytes=%u",mb_result_name(r),(unsigned)used);return ESP_ERR_INVALID_RESPONSE;}
    return ESP_OK;
}

// FC06: single Holding register. Match the eight-byte acknowledgement exactly.
esp_err_t ftdi_modbus_write_single(uint8_t slave,uint16_t addr,uint16_t value,uint32_t baud,const char *format){
    if(slave<1 || slave>247 || baud<1200 || baud>115200)return ESP_ERR_INVALID_ARG;
    if(!io_lock || xSemaphoreTake(io_lock,pdMS_TO_TICKS(1500))!=pdTRUE)return ESP_ERR_TIMEOUT;
    if(!ftdi_adapter_available()){xSemaphoreGive(io_lock);return ESP_ERR_NOT_FOUND;}
    uint8_t stops=0, parity=0, bits=8;
    if(!format || strlen(format)!=3 || (format[0]!='7' && format[0]!='8') ||
       (format[1]!='N' && format[1]!='E' && format[1]!='O') ||
       (format[2]!='1' && format[2]!='2') ||
       (format[1]!='N' && format[2]!='1')) {xSemaphoreGive(io_lock);return ESP_ERR_INVALID_ARG;}
    bits=(uint8_t)(format[0]-'0');
    stops=format[2]=='2'?2:0;
    parity=format[1]=='E'?2:(format[1]=='O'?1:0);
    cdc_acm_line_coding_t line={.dwDTERate=baud,.bCharFormat=stops,.bParityType=parity,.bDataBits=bits};
    configured=false;esp_err_t e=link_format(&line);
    if(e!=ESP_OK){xSemaphoreGive(io_lock);return e;}
    uint8_t frame[8]={slave,6,(uint8_t)(addr>>8),(uint8_t)addr,(uint8_t)(value>>8),(uint8_t)value,0,0};
    uint16_t crc=mb_crc16(frame,6);frame[6]=(uint8_t)crc;frame[7]=(uint8_t)(crc>>8);
    link_flush();
    bus_tx_packets++;
    e=link_tx(frame,8,500);
    if(e!=ESP_OK){xSemaphoreGive(io_lock);return e;}
    uint8_t reply[8];size_t used=0;TickType_t until=xTaskGetTickCount()+pdMS_TO_TICKS(1200);
    while(used<8 && (int32_t)(until-xTaskGetTickCount())>0){
        if(link_rx(&reply[used],1,pdMS_TO_TICKS(20))==pdTRUE){used++;if(used>=5 && (reply[1]&0x80))break;}
    }
    xSemaphoreGive(io_lock);
    if(used!=8 || memcmp(frame,reply,8)!=0)return ESP_ERR_INVALID_RESPONSE;
    return ESP_OK;
}

// FC05/06/15/16, one coil or one 16-bit register. Device echo is CRC-checked.
esp_err_t ftdi_modbus_write_point(uint8_t slave,uint8_t fn,uint16_t addr,uint16_t value,uint32_t baud,const char *format){
    if(fn==6)return ftdi_modbus_write_single(slave,addr,value,baud,format);
    if(fn!=5 && fn!=15 && fn!=16)return ESP_ERR_NOT_SUPPORTED;
    if(fn==5 && value>1)return ESP_ERR_INVALID_ARG;
    if((fn==15 || fn==5) && value>1)return ESP_ERR_INVALID_ARG;
    if(slave<1||slave>247||baud<1200||baud>115200)return ESP_ERR_INVALID_ARG;
    if(!io_lock||xSemaphoreTake(io_lock,pdMS_TO_TICKS(1500))!=pdTRUE)return ESP_ERR_TIMEOUT;
    if(!ftdi_adapter_available()){xSemaphoreGive(io_lock);return ESP_ERR_NOT_FOUND;}
    uint8_t stops=0,parity=0,bits=8;
    if(!format || strlen(format)!=3 || (format[0]!='7' && format[0]!='8') ||
       (format[1]!='N' && format[1]!='E' && format[1]!='O') ||
       (format[2]!='1' && format[2]!='2') ||
       (format[1]!='N' && format[2]!='1')) {xSemaphoreGive(io_lock);return ESP_ERR_INVALID_ARG;}
    bits=(uint8_t)(format[0]-'0');
    stops=format[2]=='2'?2:0;
    parity=format[1]=='E'?2:(format[1]=='O'?1:0);
    cdc_acm_line_coding_t line={.dwDTERate=baud,.bCharFormat=stops,.bParityType=parity,.bDataBits=bits};
    configured=false;esp_err_t e=link_format(&line);
    if(e!=ESP_OK){xSemaphoreGive(io_lock);return e;}
    uint8_t frame[11]={slave,fn,(uint8_t)(addr>>8),(uint8_t)addr,0,0,0,0,0,0,0};
    size_t length=8;
    if(fn==5){frame[4]=value?0xFF:0;frame[5]=0;}
    else {frame[4]=0;frame[5]=1;frame[6]=fn==15?1:2;frame[7]=fn==15?(uint8_t)value:(uint8_t)(value>>8);if(fn==16)frame[8]=(uint8_t)value;length=fn==15?10:11;}
    uint16_t crc=mb_crc16(frame,length-2);frame[length-2]=(uint8_t)crc;frame[length-1]=(uint8_t)(crc>>8);
    link_flush();
    bus_tx_packets++;
    e=link_tx(frame,length,500);
    if(e!=ESP_OK){xSemaphoreGive(io_lock);return e;}
    uint8_t reply[8]={0};size_t used=0;TickType_t until=xTaskGetTickCount()+pdMS_TO_TICKS(1200);
    while(used<8 && (int32_t)(until-xTaskGetTickCount())>0){
        if(link_rx(&reply[used],1,pdMS_TO_TICKS(20))==pdTRUE){used++;if(used>=5 && (reply[1]&0x80))break;}
    }
    xSemaphoreGive(io_lock);
    if(used!=8 || reply[0]!=slave || reply[1]!=fn || mb_crc16(reply,8)!=0)return ESP_ERR_INVALID_RESPONSE;
    if(memcmp(reply,frame,6)!=0)return ESP_ERR_INVALID_RESPONSE;
    return ESP_OK;
}

// Bridge holds io_lock for the full TCP session: Modbus requests cannot interleave.
static volatile bool bridge_active=false;
esp_err_t ftdi_bridge_begin(uint32_t baud,const char *format){
 if(!io_lock || !format || strlen(format)!=3 || (format[0]!='7'&&format[0]!='8') ||
    (format[1]!='N'&&format[1]!='O'&&format[1]!='E') ||
    (format[2]!='1'&&format[2]!='2') || (format[1]!='N'&&format[2]!='1'))return ESP_ERR_INVALID_ARG;
 if(xSemaphoreTake(io_lock,pdMS_TO_TICKS(1500))!=pdTRUE)return ESP_ERR_TIMEOUT;
 if(!ftdi_adapter_available()){xSemaphoreGive(io_lock);return ESP_ERR_NOT_FOUND;}
 cdc_acm_line_coding_t lc={.dwDTERate=baud,.bCharFormat=format[2]=='2'?2:0,
  .bParityType=format[1]=='E'?2:(format[1]=='O'?1:0),.bDataBits=(uint8_t)(format[0]-'0')};
 configured=false;esp_err_t err=link_format(&lc);
 if(err!=ESP_OK){xSemaphoreGive(io_lock);return err;}
 link_flush();bridge_active=true;return ESP_OK;
}
void ftdi_bridge_end(void){if(bridge_active){bridge_active=false;xSemaphoreGive(io_lock);}}
esp_err_t ftdi_bridge_tx(const uint8_t *data,size_t length){
 if(!bridge_active||!ftdi_adapter_available()||!data||length==0)return ESP_ERR_INVALID_STATE;
 bus_tx_packets++;
 bus_tx_packets++;return link_tx((uint8_t*)data,length,1000);
}
size_t ftdi_bridge_rx(uint8_t *out,size_t cap,uint32_t wait_ms){
 if(!bridge_active||!out||cap==0)return 0;
 return link_rx(out,cap,pdMS_TO_TICKS(wait_ms));
}

bool ftdi_bridge_connected(void){return bridge_active && ftdi_adapter_available();}
