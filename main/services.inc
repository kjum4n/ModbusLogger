// Optional station publishes telemetry only. Reject incoming control connections on STA.
#include "lwip/inet.h"
static bool ap_socket(int fd){
    struct sockaddr_in a={0};
    socklen_t len=sizeof(a);
    return getsockname(fd,(struct sockaddr*)&a,&len)==0&&
           a.sin_family==AF_INET&&a.sin_addr.s_addr==inet_addr("192.168.4.1");
}
#ifdef CONFIG_LOGGER_STA
#include "mqtt_client.h"
#include "network.inc"
static esp_mqtt_client_handle_t publisher;
static esp_err_t ap_http_only(httpd_handle_t h,int fd){
    (void)h;
    return ap_socket(fd)?ESP_OK:ESP_FAIL;
}
static void station_event(void *ctx,esp_event_base_t base,int32_t id,void *data){
    (void)ctx;(void)data;
    if(base==IP_EVENT&&id==IP_EVENT_STA_GOT_IP)sta_ready=true;
    if(base==WIFI_EVENT&&(id==WIFI_EVENT_STA_START||id==WIFI_EVENT_STA_DISCONNECTED)){
        sta_ready=false;broker_ready=false;
        if(net.ssid[0])esp_wifi_connect();
    }
}
static void start_publisher(void){
    if(!network_valid(&net))return;
    esp_mqtt_client_config_t config={
        .broker.address.hostname=net.host,
        .broker.address.port=net.port,
        .broker.address.transport=net.tls?MQTT_TRANSPORT_OVER_SSL:MQTT_TRANSPORT_OVER_TCP,
        .broker.verification.crt_bundle_attach=net.tls?esp_crt_bundle_attach:NULL,
        .credentials.username=net.user[0]?net.user:NULL,
        .credentials.authentication.password=net.password[0]?net.password:NULL
    };
    publisher=esp_mqtt_client_init(&config);
    if(publisher&&(esp_mqtt_client_register_event(publisher,ESP_EVENT_ANY_ID,broker_event,NULL)!=ESP_OK||
                   esp_mqtt_client_start(publisher)!=ESP_OK)){
        ESP_LOGE(TAG,"MQTT startup failed");
        esp_mqtt_client_destroy(publisher);publisher=NULL;
    }
}
static void publish_task(void *arg){
    (void)arg;
    char *msg=malloc(24576);
    if(!msg){vTaskDelete(NULL);return;}
    while(1){
        vTaskDelay(pdMS_TO_TICKS(1000U*net.seconds));
        if(!publisher||!broker_ready||!acquisition_enabled||xSemaphoreTake(live_guard,pdMS_TO_TICKS(20))!=pdTRUE)continue;
        size_t used=1;msg[0]='[';
        for(size_t i=0;i<live_count;i++){
            live_item_t *v=&live[i];
            if(!v->valid||esp_timer_get_time()/1000-v->stamp_ms>(int64_t)poll_expected_ms*2+1200)continue;
            int n=snprintf(msg+used,24576-used,"%s{\"slave\":%u,\"fc\":%u,\"addr\":%u,\"value\":%.17g}",
                used>1?",":"",v->slave,v->fc,v->addr,v->value);
            if(n<=0||(size_t)n>=24574-used)break;
            used+=n;
        }
        xSemaphoreGive(live_guard);
        msg[used++]=']';msg[used]=0;
        if(used<=2)continue;
        if(esp_mqtt_client_publish(publisher,net.topic,msg,(int)used,0,0)<0)failed_publish++;
        else published++;
    }
}
#endif
#ifdef CONFIG_LOGGER_OTA
#include "esp_ota_ops.h"
#ifndef CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE
#error "Use the supplied OTA sdkconfig.defaults with rollback enabled"
#endif
#include "esp_app_desc.h"
#include "driver/gpio.h"
static esp_err_t ota_post(httpd_req_t *req){
    if(poll_in_flight||acquisition_enabled||scan_running||transmitter_mode||transmitter_client||gpio_get_level(GPIO_NUM_0))
        return json_reply(req,"{}",409);
    const esp_partition_t *next=esp_ota_get_next_update_partition(NULL);
    if(!next||req->content_len>next->size||req->content_len<1024)return json_reply(req,"{}",400);
    esp_ota_handle_t handle;
    if(esp_ota_begin(next,req->content_len,&handle)!=ESP_OK)return json_reply(req,"{}",503);
    size_t left=req->content_len;
    uint8_t buf[1024];
    while(left){
        int n=httpd_req_recv(req,(char*)buf,left>sizeof(buf)?sizeof(buf):left);
        if(n<=0||gpio_get_level(GPIO_NUM_0)||esp_ota_write(handle,buf,n)!=ESP_OK){
            esp_ota_abort(handle);return json_reply(req,"{}",400);
        }
        left-=(size_t)n;
    }
    esp_app_desc_t desc;
    if(esp_ota_end(handle)!=ESP_OK||esp_ota_get_partition_description(next,&desc)!=ESP_OK||
       strncmp(desc.project_name,esp_app_get_description()->project_name,sizeof(desc.project_name))||
       esp_ota_set_boot_partition(next)!=ESP_OK)return json_reply(req,"{}",400);
    return json_reply(req,"{\"restartRequired\":true}",200);
}
static esp_err_t confirm_post(httpd_req_t *req){
    if(gpio_get_level(GPIO_NUM_0)||mb_selftest()!=0)return json_reply(req,"{}",409);
    return json_reply(req,"{}",esp_ota_mark_app_valid_cancel_rollback()==ESP_OK?200:503);
}
#endif
