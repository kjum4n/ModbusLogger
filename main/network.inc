// Connection data is stored separately from the exportable register configuration.
#include "esp_crt_bundle.h"
typedef struct {
    char ssid[33],psk[64],host[128],user[65],password[97],topic[129];
    int port,seconds;
    bool tls;
} network_settings_t;
static network_settings_t net={.topic="modbuslogger/values",.port=1883,.seconds=2};
static volatile bool sta_ready,broker_ready;
static volatile uint32_t published,failed_publish;
static bool net_pending;
static bool network_valid(const network_settings_t *v){
    size_t l=strlen(v->psk);
    if(!v->ssid[0]||(l&&l<8)||!v->host[0]||!v->topic[0]||
       strpbrk(v->topic,"#+\r\n")||v->port<1||v->port>65535||
       v->seconds<1||v->seconds>3600||(!v->user[0]&&v->password[0]))return false;
    for(const char *p=v->host;*p;p++)
        if(!isalnum((unsigned char)*p)&&*p!='.'&&*p!='-')return false;
    return true;
}
static void net_load(void){
    nvs_handle_t h;
    if(nvs_open("logger_net",NVS_READONLY,&h)!=ESP_OK)return;
    network_settings_t v={0};size_t size=sizeof(v);
    esp_err_t e=nvs_get_blob(h,"v1",&v,&size);
    nvs_close(h);
    if(e!=ESP_OK||size!=sizeof(v))return;
    v.ssid[32]=v.psk[63]=v.host[127]=v.user[64]=v.password[96]=v.topic[128]=0;
    if(network_valid(&v))net=v;
}
static esp_err_t net_get(httpd_req_t *req){
    cJSON *j=cJSON_CreateObject();
    if(!j)return json_reply(req,"{}",503);
    cJSON_AddStringToObject(j,"ssid",net.ssid);
    cJSON_AddStringToObject(j,"host",net.host);
    cJSON_AddStringToObject(j,"topic",net.topic);
    cJSON_AddStringToObject(j,"user",net.user);
    cJSON_AddNumberToObject(j,"seconds",net.seconds);
    cJSON_AddNumberToObject(j,"port",net.port);
    cJSON_AddBoolToObject(j,"tls",net.tls);
    cJSON_AddBoolToObject(j,"wifi",sta_ready);
    cJSON_AddBoolToObject(j,"connected",broker_ready);
    cJSON_AddBoolToObject(j,"pending",net_pending);
    cJSON_AddNumberToObject(j,"sent",published);
    cJSON_AddNumberToObject(j,"errors",failed_publish);
    char *body=cJSON_PrintUnformatted(j);cJSON_Delete(j);
    if(!body)return json_reply(req,"{}",503);
    esp_err_t ret=json_reply(req,body,200);free(body);return ret;
}
static bool net_string(cJSON *j,const char *key,char *out,size_t size){
    const char *s=string_or(j,key,NULL);
    if(!s||strlen(s)>=size)return false;
    strcpy(out,s);return true;
}
static esp_err_t net_post(httpd_req_t *req){
    if(gpio_get_level(GPIO_NUM_0)||net_pending)return json_reply(req,"{}",409);
    char body[1537];
    if(!req->content_len||req->content_len>=sizeof(body))return json_reply(req,"{}",400);
    size_t off=0;
    while(off<req->content_len){
        int n=httpd_req_recv(req,body+off,req->content_len-off);
        if(n<=0)return json_reply(req,"{}",400);
        off+=n;
    }
    body[off]=0;
    cJSON *j=cJSON_Parse(body);
    if(!j)return json_reply(req,"{}",400);
    network_settings_t v={0};
    double port=number_or(j,"port",0),seconds=number_or(j,"seconds",0);
    bool clear=cJSON_IsTrue(cJSON_GetObjectItem(j,"clear"));
    bool ok=net_string(j,"ssid",v.ssid,sizeof(v.ssid))&&net_string(j,"psk",v.psk,sizeof(v.psk))&&
        net_string(j,"host",v.host,sizeof(v.host))&&net_string(j,"user",v.user,sizeof(v.user))&&
        net_string(j,"password",v.password,sizeof(v.password))&&net_string(j,"topic",v.topic,sizeof(v.topic));
    v.tls=cJSON_IsTrue(cJSON_GetObjectItem(j,"tls"));
    cJSON_Delete(j);
    if(port>=1&&port<=65535&&floor(port)==port)v.port=(int)port;
    if(seconds>=1&&seconds<=3600&&floor(seconds)==seconds)v.seconds=(int)seconds;
    if(!clear&&(!ok||!network_valid(&v)))return json_reply(req,"{}",400);
    if(gpio_get_level(GPIO_NUM_0))return json_reply(req,"{}",409);
    nvs_handle_t h;
    if(nvs_open("logger_net",NVS_READWRITE,&h)!=ESP_OK)return json_reply(req,"{}",503);
    esp_err_t e=clear?nvs_erase_key(h,"v1"):nvs_set_blob(h,"v1",&v,sizeof(v));
    if(clear&&e==ESP_ERR_NVS_NOT_FOUND)e=ESP_OK;
    if(e==ESP_OK)e=nvs_commit(h);
    nvs_close(h);
    net_pending=e==ESP_OK;
    return json_reply(req,"{}",net_pending?200:503);
}
static void broker_event(void *arg,esp_event_base_t base,int32_t id,void *data){
    (void)arg;(void)base;(void)data;
    if(id==MQTT_EVENT_CONNECTED)broker_ready=true;
    if(id==MQTT_EVENT_DISCONNECTED||id==MQTT_EVENT_ERROR)broker_ready=false;
}
