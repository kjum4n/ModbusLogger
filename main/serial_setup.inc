// Only changed by a local operator holding BOOT. GPIO assignments take effect at restart.
static serial_hw_t active_hw={.enabled=1,.tx=17,.rx=18,.de=16};
static void load_serial_hw(void){
    nvs_handle_t h;
    if(nvs_open("logger",NVS_READONLY,&h)!=ESP_OK)return;
    serial_hw_t v={0};size_t n=sizeof(v);
    esp_err_t e=nvs_get_blob(h,"serial_hw",&v,&n);
    nvs_close(h);
    if(e==ESP_OK&&n==sizeof(v)&&serial_hw_valid(v))active_hw=v;
}
static esp_err_t serial_setup_get(httpd_req_t *req){
    char out[128];
    snprintf(out,sizeof(out),"{\"enabled\":%u,\"tx\":%u,\"rx\":%u,\"de\":%u}",active_hw.enabled,active_hw.tx,active_hw.rx,active_hw.de);
    return json_reply(req,out,200);
}
static int hw_number(cJSON *j,const char *key){
    cJSON *v=cJSON_GetObjectItemCaseSensitive(j,key);
    return cJSON_IsNumber(v)&&v->valuedouble==v->valueint&&v->valueint>=0&&v->valueint<=18?v->valueint:255;
}
static esp_err_t serial_setup_post(httpd_req_t *req){
    if(acquisition_enabled||poll_in_flight||scan_running||transmitter_mode||transmitter_client||gpio_get_level(GPIO_NUM_0))
        return json_reply(req,"{}",409);
    char buf[128];size_t pos=0;
    if(!req->content_len||req->content_len>=sizeof(buf))return json_reply(req,"{}",400);
    while(pos<req->content_len){
        int n=httpd_req_recv(req,buf+pos,req->content_len-pos);
        if(n<=0)return json_reply(req,"{}",400);
        pos+=n;
    }
    buf[pos]=0;
    cJSON *j=cJSON_Parse(buf);
    if(!j)return json_reply(req,"{}",400);
    serial_hw_t v={hw_number(j,"enabled"),hw_number(j,"tx"),hw_number(j,"rx"),hw_number(j,"de")};
    cJSON_Delete(j);
    if(!serial_hw_valid(v))return json_reply(req,"{}",400);
    if(gpio_get_level(GPIO_NUM_0))return json_reply(req,"{}",409);
    nvs_handle_t h;
    esp_err_t e=nvs_open("logger",NVS_READWRITE,&h);
    if(e==ESP_OK){
        e=nvs_set_blob(h,"serial_hw",&v,sizeof(v));
        if(e==ESP_OK)e=nvs_commit(h);
        nvs_close(h);
    }
    return json_reply(req,"{}",e==ESP_OK?200:503);
}
