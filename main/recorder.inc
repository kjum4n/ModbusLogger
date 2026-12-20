// One second cadence independent of the filesystem. Freeze on the first alarm.
#define FRAMES 181
typedef struct {
    int64_t epoch;
    double value[LIVE_MAX];
    char quality[LIVE_MAX];
} record_frame_t;
typedef struct {
    unsigned next,used,count,generation;
    int64_t trigger;
    bool ready,saving;
    char saved[48];
    live_item_t channels[LIVE_MAX];
    record_frame_t frames[FRAMES];
} recorder_t;
static recorder_t *rec;
static void sample_frame(recorder_t *r,int64_t epoch,int64_t uptime){
    if(r->ready)return;
    if(r->generation!=revision){
        if(r->trigger){r->ready=true;return;}
        r->generation=revision;
        r->next=r->used=r->count=0;
    }
    if(!acquisition_enabled||!live_count)return;
    record_frame_t *f=&r->frames[r->next];
    f->epoch=epoch;
    memset(f->quality,0,sizeof(f->quality));
    for(unsigned i=0;i<live_count;i++){
        live_item_t *v=&live[i];
        if(i>=r->count)r->channels[i]=*v;
        if(v->fc>4)continue;
        if(!v->valid||uptime-v->stamp_ms>2*(int64_t)poll_expected_ms+1200){f->quality[i]='X';continue;}
        f->value[i]=v->value;
        bool alarm=(v->ah_on&&v->value>v->alarm_high)||(v->al_on&&v->value<v->alarm_low);
        f->quality[i]=alarm?'A':'G';
        if(alarm&&!r->trigger)r->trigger=epoch;
    }
    r->count=live_count;
    r->next=(r->next+1)%FRAMES;
    if(r->used<FRAMES)r->used++;
    if(r->trigger&&epoch-r->trigger>=60000)r->ready=true;
}
static bool save_event_usb(void);
static void recorder_task(void *arg){
    (void)arg;
    TickType_t tick=xTaskGetTickCount();
    for(;;){
        vTaskDelayUntil(&tick,pdMS_TO_TICKS(1000));
        if(xSemaphoreTake(live_guard,pdMS_TO_TICKS(100))!=pdTRUE)continue;
        struct timeval now;gettimeofday(&now,NULL);
        sample_frame(rec,(int64_t)now.tv_sec*1000+now.tv_usec/1000,esp_timer_get_time()/1000);
        char choice[12];storage_selected(choice,sizeof(choice),NULL);
        bool save=!strcmp(choice,"usb")&&rec->ready&&!rec->saved[0]&&usb_mounted&&usb_test_ok;
        rec->saving=save;
        xSemaphoreGive(live_guard);
        if(save){
            bool ok=save_event_usb();
            xSemaphoreTake(live_guard,portMAX_DELAY);
            rec->saving=false;
            if(!ok)strcpy(rec->saved,"Ошибка USB");
            xSemaphoreGive(live_guard);
        }
    }
}
static esp_err_t event_reset(httpd_req_t *req){
    if(!rec)return json_reply(req,"{}",503);
    xSemaphoreTake(live_guard,portMAX_DELAY);
    if(rec->saving){xSemaphoreGive(live_guard);return json_reply(req,"{}",409);}
    rec->saved[0]=0;
    rec->generation=rec->next=rec->used=rec->count=0;
    rec->ready=false;rec->trigger=0;
    xSemaphoreGive(live_guard);
    return json_reply(req,"{}",200);
}
static esp_err_t emit_event(httpd_req_t *req,const char *path);
static esp_err_t event_get(httpd_req_t *req){
    if(!rec)return json_reply(req,"{}",503);
    xSemaphoreTake(live_guard,portMAX_DELAY);
    bool ready=rec->ready;
    xSemaphoreGive(live_guard);
    // Only event_reset can unfreeze, serialized by the same HTTP server.
    if(!ready)return json_reply(req,"{}",409);
    httpd_resp_set_type(req,"text/csv; charset=utf-8");
    httpd_resp_set_hdr(req,"Content-Disposition","attachment; filename=event.csv");
    return emit_event(req,NULL);
}
static esp_err_t emit_chunk(httpd_req_t *req,const char *path,const char *bytes,size_t count){
    if(req)return httpd_resp_send_chunk(req,bytes,count);
    if(!msc_guard||xSemaphoreTake(archive_guard,pdMS_TO_TICKS(1000))!=pdTRUE)return ESP_FAIL;
    bool locked=xSemaphoreTake(msc_guard,pdMS_TO_TICKS(1000))==pdTRUE;
    FILE *file=locked&&usb_mounted&&usb_test_ok?fopen(path,"ab"):NULL;
    bool ok=file&&fwrite(bytes,1,count,file)==count;
    if(file&&fclose(file)!=0)ok=false;
    if(locked)xSemaphoreGive(msc_guard);
    xSemaphoreGive(archive_guard);
    vTaskDelay(1);
    return ok?ESP_OK:ESP_FAIL;
}
static esp_err_t emit_event(httpd_req_t *req,const char *path){
    static const char header[]="\xEF\xBB\xBF""unix_ms;relative_ms;slave;fc;address;name;value;unit;quality\n";
    if(emit_chunk(req,path,header,sizeof(header)-1)!=ESP_OK)return ESP_FAIL;
    char out[2048];size_t used=0;
    for(unsigned j=0;j<rec->used;j++){
        const record_frame_t *f=&rec->frames[(rec->next+FRAMES-rec->used+j)%FRAMES];
        for(unsigned i=0;i<rec->count;i++){
            const live_item_t *v=&rec->channels[i];
            char quality=f->quality[i],val[40]="";
            if(!quality)continue;
            if(quality!='X')snprintf(val,sizeof(val),"%.17g",f->value[i]);
            if(used>sizeof(out)-320){
                if(emit_chunk(req,path,out,used)!=ESP_OK)return ESP_FAIL;
                used=0;
            }
            int n=snprintf(out+used,sizeof(out)-used,"%" PRId64 ";%" PRId64 ";%u;%u;%u;%s;%s;%s;%c\n",
              f->epoch,f->epoch-rec->trigger,v->slave,v->fc,v->addr,v->name,val,v->unit,quality);
            if(n<=0||(size_t)n>=sizeof(out)-used)return ESP_FAIL;
            used+=(size_t)n;
        }
    }
    if(used&&emit_chunk(req,path,out,used)!=ESP_OK)return ESP_FAIL;
    return req?httpd_resp_send_chunk(req,NULL,0):ESP_OK;
}

static bool save_event_usb(void){
    char name[48],temp[80],final[80];
    snprintf(name,sizeof(name),"event_%" PRId64 ".csv",rec->trigger);
    snprintf(temp,sizeof(temp),USB_MOUNT "/%s.part",name);
    snprintf(final,sizeof(final),USB_MOUNT "/%s",name);
    if(!msc_guard||xSemaphoreTake(msc_guard,pdMS_TO_TICKS(1000))!=pdTRUE)return false;
    struct stat st;
    bool ok=usb_mounted&&stat(temp,&st)!=0&&stat(final,&st)!=0;
    xSemaphoreGive(msc_guard);
    if(!ok||emit_event(NULL,temp)!=ESP_OK)return false;
    if(xSemaphoreTake(msc_guard,pdMS_TO_TICKS(1000))!=pdTRUE)return false;
    ok=usb_mounted&&rename(temp,final)==0;
    xSemaphoreGive(msc_guard);
    if(ok){
        xSemaphoreTake(live_guard,portMAX_DELAY);
        strcpy(rec->saved,name);
        xSemaphoreGive(live_guard);
    }
    return ok;
}
