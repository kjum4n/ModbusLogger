// Snapshot the end offset. Never hold storage locks while waiting for TCP.
static esp_err_t archive_download_get(httpd_req_t *req){
    char query[160],name[64],arg[24],choice[12],path[96];
    if(httpd_req_get_url_query_str(req,query,sizeof(query))!=ESP_OK||
       httpd_query_key_value(query,"name",name,sizeof(name))!=ESP_OK||
       !safe_csv_filename(name))return json_reply(req,"{}",400);
    storage_selected(choice,sizeof(choice),NULL);
    bool usb=!strcmp(choice,"usb");
    snprintf(path,sizeof(path),"%s/%s",usb?USB_MOUNT:INTERNAL_MOUNT,name);
    long pos=0,end=-1,limit=0;
    if(httpd_query_key_value(query,"offset",arg,sizeof(arg))==ESP_OK)pos=strtol(arg,NULL,10);
    if(httpd_query_key_value(query,"limit",arg,sizeof(arg))==ESP_OK)limit=strtol(arg,NULL,10);
    if(pos<0||limit<0||limit>1048576)return json_reply(req,"{}",400);
    char *buf=malloc(8192);
    if(!buf)return json_reply(req,"{}",503);
    bool sent=false;
    while(end<0||pos<end){
        if(xSemaphoreTake(archive_guard,pdMS_TO_TICKS(1500))!=pdTRUE)goto failed;
        bool locked=!usb||(msc_guard&&xSemaphoreTake(msc_guard,pdMS_TO_TICKS(1500))==pdTRUE);
        FILE *f=(locked&&(usb?usb_mounted:internal_ready))?fopen(path,"rb"):NULL;
        size_t count=0;
        if(f){
            if(end<0&&fseek(f,0,SEEK_END)==0){
                end=ftell(f);
                if(limit&&end-pos>limit)end=pos+limit;
            }
            if(pos<end&&fseek(f,pos,SEEK_SET)==0)count=fread(buf,1,end-pos>8192?8192:end-pos,f);
            fclose(f);
        }
        if(usb&&locked)xSemaphoreGive(msc_guard);
        xSemaphoreGive(archive_guard);
        if(!count)goto failed;
        if(!sent){
            httpd_resp_set_type(req,"text/csv; charset=utf-8");
            httpd_resp_set_hdr(req,"Cache-Control","no-store");
            char disp[100];snprintf(disp,sizeof(disp),"attachment; filename=\"%s\"",name);
            httpd_resp_set_hdr(req,"Content-Disposition",disp);
            if(httpd_resp_send_chunk(req,buf,count)!=ESP_OK){free(buf);return ESP_FAIL;}
            sent=true;
        }else if(httpd_resp_send_chunk(req,buf,count)!=ESP_OK){free(buf);return ESP_FAIL;}
        pos+=(long)count;
    }
    free(buf);return httpd_resp_send_chunk(req,NULL,0);
failed:
    free(buf);return sent?ESP_FAIL:json_reply(req,"{\"error\":\"archive_unavailable\"}",503);
}
