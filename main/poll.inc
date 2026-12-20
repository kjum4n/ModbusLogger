// Included by main.c. Only the polling task owns plan and samples.
typedef struct {
    live_item_t item;
    mb_value_type_t type;
    mb_order_t order;
    unsigned words;
    double scale,offset;
    bool separate;
} polling_point_t;
typedef struct {
    polling_point_t points[LIVE_MAX];
    size_t count;
    uint32_t baud,period,timeout,retries;
    char format[4];
    bool group;
} polling_plan_t;
static polling_plan_t *plan;
static volatile uint32_t slave_good[248],slave_bad[248];
static volatile unsigned cycle_ms, overruns;
static double number_or(cJSON *obj,const char *key,double fallback){
    cJSON *v=cJSON_GetObjectItem(obj,key);
    return cJSON_IsNumber(v)&&isfinite(v->valuedouble)?v->valuedouble:fallback;
}
static const char *string_or(cJSON *obj,const char *key,const char *fallback){
    cJSON *v=cJSON_GetObjectItem(obj,key);
    return cJSON_IsString(v)?v->valuestring:fallback;
}
static bool build_plan(polling_plan_t *p,cJSON *cfg){
    memset(p,0,sizeof(*p));
    p->baud=fmin(115200,fmax(1200,number_or(cfg,"serialBaud",9600)));
    p->period=fmin(3600000,fmax(200,number_or(cfg,"pollMs",1000)));
    p->timeout=fmin(5000,fmax(100,number_or(cfg,"timeoutMs",1200)));
    p->retries=fmin(3,fmax(0,number_or(cfg,"retries",0)));
    p->group=cJSON_IsTrue(cJSON_GetObjectItem(cfg,"groupReads"));
    const char *fmt=string_or(cfg,"serialFormat","8N2");
    if(strlen(fmt)!=3)return false;
    memcpy(p->format,fmt,4);
    cJSON *r;
    cJSON_ArrayForEach(r,cJSON_GetObjectItem(cfg,"registers")){
        if(p->count>=LIVE_MAX)return false;
        polling_point_t *q=&p->points[p->count++];
        live_item_t *v=&q->item;
        double id=number_or(r,"slave",0),addr=number_or(r,"addr",-1),fc=number_or(r,"fc",0);
        if(!id){
            cJSON *d;
            cJSON_ArrayForEach(d,cJSON_GetObjectItem(cfg,"devices")){
                if(!strcmp(string_or(d,"id",""),string_or(r,"deviceId","-"))){id=number_or(d,"slave",0);break;}
            }
        }
        if(id<1||id>247||id!=floor(id)||addr<0||addr>65535||addr!=floor(addr)||
           fc!=floor(fc)||!((fc>=1&&fc<=6)||fc==15||fc==16))return false;
        v->slave=id;v->fc=fc;v->addr=addr;
        const char *key=string_or(r,"id",""),*name=string_or(r,"name",key),*unit=string_or(r,"unit","");
        if(!*key||strlen(key)>=sizeof(v->id)||strlen(name)>=sizeof(v->name)||strlen(unit)>=sizeof(v->unit)||
           strpbrk(name,";\r\n")||strpbrk(unit,";\r\n"))return false;
        for(size_t j=0;j+1<p->count;j++)if(!strcmp(p->points[j].item.id,key))return false;
        strcpy(v->id,key);strcpy(v->name,name);strcpy(v->unit,unit);
        const char *types[]={"UINT16","INT16","UINT32","INT32","FLOAT32","FLOAT64","BOOL"};
        const char *orders[]={"ABCD","BADC","CDAB","DCBA"};
        int t=0,o=0;
        while(t<7&&strcmp(types[t],string_or(r,"type","")))t++;
        while(o<4&&strcmp(orders[o],string_or(r,"order","ABCD")))o++;
        if(t==7||o==4)return false;
        q->type=t==6?MB_U16:(mb_value_type_t)t;q->order=(mb_order_t)o;
        q->words=fc<=2||t<=1||t==6?1:t==5?4:2;
        if(addr+q->words>65536)return false;
        q->scale=number_or(r,"scale",1);q->offset=number_or(r,"offset",0);
        const char *keys[]={"alarmLow","warnLow","warnHigh","alarmHigh"};
        bool *flags[]={&v->al_on,&v->wl_on,&v->wh_on,&v->ah_on};
        double *limits[]={&v->alarm_low,&v->warn_low,&v->warn_high,&v->alarm_high};
        for(int j=0;j<4;j++){
            cJSON *limit=cJSON_GetObjectItem(cJSON_GetObjectItem(r,"limits"),keys[j]);
            *flags[j]=cJSON_IsTrue(cJSON_GetObjectItem(limit,"enabled"));
            *limits[j]=number_or(limit,"value",0);
        }
    }
    return true;
}
static size_t block_end(const polling_plan_t *p,size_t start){
    const polling_point_t *first=&p->points[start];
    size_t end=start+1;
    unsigned next=first->item.addr+first->words;
    while(p->group&&!first->separate&&end<p->count){
        const polling_point_t *v=&p->points[end];
        if(v->separate||v->item.fc!=first->item.fc||v->item.slave!=first->item.slave||
           v->item.addr!=next||next+v->words-first->item.addr>32)break;
        next+=v->words;end++;
    }
    return end;
}
static void read_group(size_t start,size_t end,unsigned generation){
    polling_point_t *first=&plan->points[start],*last=&plan->points[end-1];
    unsigned count=last->item.addr+last->words-first->item.addr;
    uint8_t bytes[64]={0};size_t n=0;
    esp_err_t e=ESP_ERR_NOT_SUPPORTED;
    if(first->item.fc<=4){
        for(unsigned attempt=0;attempt<=plan->retries;attempt++){
            if(!acquisition_enabled||generation!=revision)return;
            poll_in_flight=true;poll_progress_us=esp_timer_get_time();
            e=ftdi_modbus_read(first->item.slave,first->item.fc,first->item.addr,count,
                               plan->baud,plan->format,bytes,sizeof(bytes),&n);
            poll_in_flight=false;poll_progress_us=esp_timer_get_time();
            if(e==ESP_OK)slave_good[first->item.slave]++;else slave_bad[first->item.slave]++;
            if(e!=ESP_ERR_TIMEOUT&&e!=ESP_ERR_INVALID_CRC)break;
        }
        if(end>start+1 && (e==ESP_ERR_NOT_SUPPORTED||e==ESP_ERR_TIMEOUT)){
            for(size_t i=start;i<end;i++){plan->points[i].separate=true;read_group(i,i+1,generation);}
            return;
        }
    }
    for(size_t i=start;i<end;i++){
        polling_point_t *q=&plan->points[i];live_item_t *v=&q->item;
        unsigned off=v->addr-first->item.addr;
        v->valid=false;
        if(e==ESP_OK){
            uint8_t bit[2]={0,0};
            if(v->fc<=2)bit[1]=(bytes[off/8]>>(off%8))&1;
            v->valid=mb_decode(v->fc<=2?bit:bytes+2*off,v->fc<=2?2:q->words*2,
                          q->type,q->order,q->scale,q->offset,&v->value)==MB_OK;
        }
        v->stamp_ms=esp_timer_get_time()/1000;
        if(v->valid){poll_success++;last_modbus_ok_us=esp_timer_get_time();v->error[0]=0;}
        else{
            if(v->fc<=4){poll_errors++;last_modbus_error_us=esp_timer_get_time();}
            strcpy(v->error,v->fc>4?"WRITE_ONLY":e==ESP_ERR_TIMEOUT?"TIMEOUT":e==ESP_ERR_NOT_FOUND?"DISCONNECTED":
                   e==ESP_ERR_NOT_SUPPORTED?"EXCEPTION":e==ESP_ERR_INVALID_CRC?"CRC_ERROR":"INVALID_DATA");
        }
    }
    if(xSemaphoreTake(live_guard,pdMS_TO_TICKS(200))==pdTRUE){
        if(generation==revision&&acquisition_enabled){
            for(size_t i=start;i<end;i++)live[i]=plan->points[i].item;
            if(live_count<end)live_count=end;
        }
        xSemaphoreGive(live_guard);
    }
}
static void modbus_poll_task(void *arg){
    (void)arg;
    unsigned loaded=0;
    for(;;){
        if(!acquisition_enabled){poll_task_running=false;vTaskDelay(pdMS_TO_TICKS(50));continue;}
        unsigned generation=revision;
        if(loaded!=generation){
            char *copy=malloc(SETTINGS_CAP);
            if(!copy){vTaskDelay(pdMS_TO_TICKS(500));continue;}
            taskENTER_CRITICAL(&settings_mux);strcpy(copy,settings);taskEXIT_CRITICAL(&settings_mux);
            cJSON *cfg=cJSON_Parse(copy);free(copy);
            bool ok=cfg&&build_plan(plan,cfg);cJSON_Delete(cfg);
            if(!ok){ESP_LOGE(TAG,"Invalid polling plan");acquisition_enabled=false;continue;}
            loaded=generation;poll_expected_ms=plan->period;ftdi_set_timeout(plan->timeout);
        }
        poll_task_running=true;poll_cycle_count++;
        int64_t start=esp_timer_get_time();poll_progress_us=start;
        for(size_t i=0;i<plan->count&&acquisition_enabled&&generation==revision;){
            size_t end=plan->points[i].item.fc>4?i+1:block_end(plan,i);
            read_group(i,end,generation);i=end;
        }
        cycle_ms=(esp_timer_get_time()-start)/1000;
        if(cycle_ms>=plan->period){overruns++;vTaskDelay(1);}
        while(acquisition_enabled&&generation==revision){
            int64_t left=plan->period-(esp_timer_get_time()-start)/1000;
            if(left<=0)break;
            vTaskDelay(pdMS_TO_TICKS(left>50?50:left)+1);
        }
    }
}
