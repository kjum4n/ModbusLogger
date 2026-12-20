#include "lwip/inet.h"
#include "ap_address.h"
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
