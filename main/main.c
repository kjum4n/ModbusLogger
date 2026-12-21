#include "esp_heap_caps.h"
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <stdlib.h>
#include <stdbool.h>
#include <sys/time.h>
#include <time.h>
#include <dirent.h>
#include <ctype.h>
#include <inttypes.h>
#include <math.h>
#include <errno.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <fcntl.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "usb/usb_host.h"
#include "usb/msc_host.h"
#include "usb/msc_host_vfs.h"
#include "esp_vfs_fat.h"
#include "esp_spiffs.h"
#include <sys/stat.h>
#include <unistd.h>
#include "esp_log.h"
#include "esp_err.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "esp_http_server.h"
#include "cJSON.h"
#include "modbus_codec.h"
#include "ftdi_transport.h"
#include "led_strip.h"
#include "sdkconfig.h"

#define FW_VERSION "0.6.0-rc10"
#define AP_SSID_PREFIX "Modbus-Logger"
#define AP_PASSWORD "12345678"
#define SETTINGS_CAP 24576
#define BODY_CAP 24576
static const char *TAG = "MODBUS_LOGGER";
#define USB_MOUNT "/usb"
#define INTERNAL_MOUNT "/archive"
#define INTERNAL_ARCHIVE_MAX_BYTES (3u * 1024u * 1024u)
static bool internal_ready = false;
static SemaphoreHandle_t archive_guard;
static QueueHandle_t msc_events;
static SemaphoreHandle_t msc_guard;
static msc_host_device_handle_t msc_device = NULL;
static msc_host_vfs_handle_t msc_vfs = NULL;
static volatile bool usb_mounted = false;
static volatile bool usb_test_ok = false;
// Once USB fails, stay on SPIFFS until the user explicitly selects USB again.
static volatile bool usb_storage_fallback_latched = false;
static volatile unsigned skipped_csv,write_errors;
static volatile bool csv_status_ok = false;
static volatile unsigned csv_rows_written = 0;
static char usb_state[96] = "USB_HOST_STARTING";

// Bounded RAM log capturing ESP-IDF USB enumeration errors without serial monitor.
// Ring buffer in internal RAM. Reset on reboot; never writes flash on every log line.
#define DIAG_LINES 96
#define DIAG_WIDTH 176
static char diag_lines[DIAG_LINES][DIAG_WIDTH];
static unsigned diag_next = 0, diag_count = 0;
static portMUX_TYPE diag_mux = portMUX_INITIALIZER_UNLOCKED;
static vprintf_like_t original_log_vprintf = NULL;
// Persistent diagnostic log. The printf hook only queues messages; a dedicated task
// handles filesystem access, never from inside the ESP-IDF logging callback.
#define SYSLOG_QUEUE_DEPTH 80
#define SYSLOG_RECORD_LEN 192
#define SYSLOG_INTERNAL_LIMIT (160u*1024u)
#define SYSLOG_USB_LIMIT (1024u*1024u)
typedef struct { char msg[SYSLOG_RECORD_LEN]; } syslog_record_t;
static QueueHandle_t syslog_queue = NULL;
static volatile uint32_t syslog_dropped = 0;
static void syslog_enqueue(const char *msg) {
    if(!syslog_queue || !msg) return;
    syslog_record_t rec = {0};
    snprintf(rec.msg,sizeof(rec.msg),"%s",msg);
    if(xQueueSend(syslog_queue,&rec,0)!=pdPASS) syslog_dropped++;
}

static void diag_add(const char *line) {
    portENTER_CRITICAL(&diag_mux);
    snprintf(diag_lines[diag_next], DIAG_WIDTH, "[%" PRIu32 " ms] %.145s", (uint32_t)esp_log_timestamp(), line);
    diag_next = (diag_next + 1) % DIAG_LINES;
    if (diag_count < DIAG_LINES) diag_count++;
    portEXIT_CRITICAL(&diag_mux);
}
static int diag_printf(const char *fmt, va_list ap) {
    va_list saved;
    va_copy(saved, ap);
    int result = original_log_vprintf ? original_log_vprintf(fmt, ap) : 0;
    char line[DIAG_WIDTH];
    vsnprintf(line, sizeof(line), fmt, saved);
    va_end(saved);
    // Capture USB subsystem messages including low-level USBH / ENUM / EXT_PORT.
    if (strstr(line, "USB") || strstr(line,"usb") || strstr(line,"ENUM") ||
        strstr(line,"PORT") || strstr(line,"MSC") || strstr(line,"HUB")) diag_add(line);
    // Preserve warning/error messages and application/transport milestones.
    // Do not queue all Wi-Fi verbose INFO messages or every Modbus transaction.
    if (strstr(line,"MODBUS_LOGGER:") || strstr(line,"FTDI_RTU:") ||
        strstr(line,"USBH:") || strstr(line,"ENUM:") || strstr(line,"EXT_PORT:") ||
        strstr(line,"Guru Meditation") || strstr(line,"assert failed") ||
        line[0]=='E' || line[0]=='W') syslog_enqueue(line);
    return result;
}
static void diag_install(void) {
    syslog_queue=xQueueCreate(SYSLOG_QUEUE_DEPTH,sizeof(syslog_record_t));
    original_log_vprintf = esp_log_set_vprintf(diag_printf);
    diag_add("USB web diagnostics initialized; buffers reset on reboot");
}


static void usb_host_task(void *arg) {
    const usb_host_config_t cfg = {
        .skip_phy_setup = false,
        .intr_flags = ESP_INTR_FLAG_LEVEL1,
    };
    esp_err_t err = usb_host_install(&cfg);
    if (err != ESP_OK) { ESP_LOGE(TAG,"USB Host: %s", esp_err_to_name(err)); vTaskDelete(NULL); }
    ESP_LOGI(TAG,"USB Host started");
    while (true) {
        uint32_t flags = 0;
        esp_err_t event_result = usb_host_lib_handle_events(pdMS_TO_TICKS(1000), &flags);
        if (event_result != ESP_OK && event_result != ESP_ERR_TIMEOUT) {
            ESP_LOGW(TAG, "USB Host event handling: %s (flags=0x%" PRIX32 ")",
                     esp_err_to_name(event_result), flags);
        }
    }
}

static void usb_msc_event(const msc_host_event_t *event, void *arg) {
    if (msc_events) {
        if (xQueueSend(msc_events, event, 0) != pdTRUE) ESP_LOGW(TAG,"MSC event queue full");
    }
}

static void usb_msc_task(void *arg) {
    // Host library must exist before MSC driver is installed.
    vTaskDelay(pdMS_TO_TICKS(400));
    msc_host_driver_config_t config = {
        .create_backround_task = true,
        .task_priority = 5,
        .stack_size = 4096,
        .callback = usb_msc_event,
        .callback_arg = NULL,
    };
    esp_err_t err = msc_host_install(&config);
    if (err != ESP_OK) { ESP_LOGE(TAG,"MSC driver: %s",esp_err_to_name(err)); snprintf(usb_state,sizeof(usb_state),"MSC_DRIVER_ERROR"); vTaskDelete(NULL); }
    ESP_LOGI(TAG,"MSC driver initialized, awaiting USB drive");
    msc_host_event_t ev;
    while (true) {
        if (xQueueReceive(msc_events, &ev, portMAX_DELAY) != pdTRUE) continue;
        if (ev.event == MSC_DEVICE_CONNECTED) {
            xSemaphoreTake(msc_guard, portMAX_DELAY);
            if (!msc_device) {
                snprintf(usb_state,sizeof(usb_state),"CONNECTING");
                err = msc_host_install_device(ev.device.address, &msc_device);
                if (err == ESP_OK) {
                    const esp_vfs_fat_mount_config_t mount_cfg = {
                        .format_if_mount_failed = false,
                        .max_files = 5,
                        .allocation_unit_size = 4096,
                    };
                    err = msc_host_vfs_register(msc_device, USB_MOUNT, &mount_cfg, &msc_vfs);
                    if (err == ESP_OK) {
                        usb_mounted = true;
                        snprintf(usb_state,sizeof(usb_state),"MOUNTED");
                        ESP_LOGI(TAG,"USB flash drive mounted at %s",USB_MOUNT);
                        usb_test_ok = true; // Device mounted; no test file is created.
                    } else {
                        snprintf(usb_state,sizeof(usb_state),"MOUNT_ERROR_%d",err);
                        ESP_LOGE(TAG,"USB mount: %s",esp_err_to_name(err));
                        msc_host_uninstall_device(msc_device); msc_device=NULL;
                    }
                } else {
                    snprintf(usb_state,sizeof(usb_state),"OPEN_ERROR_%d",err);
                    ESP_LOGE(TAG,"USB drive open: %s",esp_err_to_name(err));
                    msc_device=NULL;
                }
            }
            xSemaphoreGive(msc_guard);
        } else if (ev.event == MSC_DEVICE_DISCONNECTED) {
            xSemaphoreTake(msc_guard, portMAX_DELAY);
            usb_mounted = false;
            usb_test_ok = false;
            usb_storage_fallback_latched = true;
            csv_status_ok = false;
            snprintf(usb_state,sizeof(usb_state),"DISCONNECTED");
            if (msc_vfs) { msc_host_vfs_unregister(msc_vfs); msc_vfs=NULL; }
            if (msc_device) { msc_host_uninstall_device(msc_device); msc_device=NULL; }
            xSemaphoreGive(msc_guard);
            ESP_LOGW(TAG,"USB flash drive disconnected");
        }
    }
}

static void usb_init(void) {
    msc_guard=xSemaphoreCreateMutex();
    msc_events=xQueueCreate(8,sizeof(msc_host_event_t));
    if (!msc_guard || !msc_events) {ESP_LOGE(TAG,"USB allocation failed");return;}
    xTaskCreate(usb_host_task,"usb_host",4096,NULL,6,NULL);
    xTaskCreate(usb_msc_task,"usb_msc",6144,NULL,5,NULL);
}

static char settings[SETTINGS_CAP] = "{\"schema\":1,\"pollMs\":1000,\"logMs\":1000,\"retentionDays\":30,\"retentionMB\":3,\"storage\":\"internal\",\"registers\":[],\"devices\":[],\"templates\":[],\"chartProfiles\":[],\"chartSeconds\":300,\"chartRefreshSeconds\":1}";
static portMUX_TYPE settings_mux = portMUX_INITIALIZER_UNLOCKED;
// Read only the archive settings while holding the settings lock.
// Avoid allocating/parsing a 24 KiB JSON snapshot on every CSV task tick.
// Keys are produced by the web UI JSON serializer, and numbers are validated.
static void storage_selected(char *out, size_t cap, unsigned *period_ms) {
    if (cap == 0 || !out) return;
    snprintf(out, cap, "internal");
    if (period_ms) *period_ms = 5000;
    unsigned parsed_period = 5000;
    taskENTER_CRITICAL(&settings_mux);
    if (period_ms) {
        const char *period_key = strstr(settings, "\"logMs\"");
        if (period_key) {
            const char *v = strchr(period_key + sizeof("\"logMs\"") - 1, ':');
            if (v) {
                ++v;
                while (*v == ' ' || *v == '\t' || *v == '\r' || *v == '\n') ++v;
                // Bounded decimal parsing; invalid values preserve the default.
                unsigned n = 0;
                unsigned digits = 0;
                while (*v >= '0' && *v <= '9' && digits < 7) {
                    n = n * 10u + (unsigned)(*v - '0');
                    ++v;
                    ++digits;
                }
                if (digits > 0 && (*v < '0' || *v > '9') && n >= 100u && n <= 3600000u)
                    parsed_period = n;
            }
        }
    }
    taskEXIT_CRITICAL(&settings_mux);
    // Honour the user-selected primary storage. Fall back only when unavailable.
    char preferred[12]="internal";
    taskENTER_CRITICAL(&settings_mux);
    const char *key=strstr(settings,"\"storage\"");
    if(key){
        const char *v=strchr(key+sizeof("\"storage\"")-1,':');
        if(v){
            ++v;while(*v==' '||*v=='\t')++v;
            if(*v=='\"'){
                ++v;
                if(strncmp(v,"usb\"",4)==0)strcpy(preferred,"usb");
                else if(strncmp(v,"auto\"",5)==0)strcpy(preferred,"auto");
            }
        }
    }
    taskEXIT_CRITICAL(&settings_mux);
    bool usb_ready=usb_mounted && usb_test_ok;
    if(!strcmp(preferred,"usb")) {
        if(!usb_ready && esp_log_timestamp() > 5000u) usb_storage_fallback_latched = true;
        snprintf(out,cap,"%s",(usb_ready && !usb_storage_fallback_latched)?"usb":"internal");
    }
    else if(!strcmp(preferred,"internal"))
        snprintf(out,cap,"internal");
    else snprintf(out,cap,"%s",usb_ready?"usb":"internal");
    if (period_ms) *period_ms = parsed_period;
}

static const char *reset_reason_label(esp_reset_reason_t r) {
    switch(r) {
    case ESP_RST_POWERON: return "POWERON";
    case ESP_RST_EXT: return "EXTERNAL";
    case ESP_RST_SW: return "SOFTWARE";
    case ESP_RST_PANIC: return "PANIC";
    case ESP_RST_INT_WDT: return "INT_WDT";
    case ESP_RST_TASK_WDT: return "TASK_WDT";
    case ESP_RST_WDT: return "OTHER_WDT";
    case ESP_RST_DEEPSLEEP: return "DEEPSLEEP";
    case ESP_RST_BROWNOUT: return "BROWNOUT";
    case ESP_RST_SDIO: return "SDIO";
    default: return "UNKNOWN";
    }
}
// lock order matches archive operations: archive_guard -> msc_guard.
// Never hold either lock while emitting ESP_LOG messages.
static bool syslog_append_lines(const char *lines, size_t len) {
    char selected[12]; storage_selected(selected,sizeof(selected),NULL);
    bool usb=strcmp(selected,"usb")==0;
    if(!archive_guard || xSemaphoreTake(archive_guard,pdMS_TO_TICKS(500))!=pdTRUE) return false;
    bool usb_locked=false,ok=false;
    if(usb) {
        if(!msc_guard || xSemaphoreTake(msc_guard,pdMS_TO_TICKS(200))!=pdTRUE) goto done;
        usb_locked=true;
    }
    if(usb ? !usb_mounted : !internal_ready) goto done;
    const char *root=usb?USB_MOUNT:INTERNAL_MOUNT;
    char current[64],old[64];
    snprintf(current,sizeof(current),"%s/system.log",root);
    snprintf(old,sizeof(old),"%s/system_prev.log",root);
    struct stat st;
    size_t limit=usb?SYSLOG_USB_LIMIT:SYSLOG_INTERNAL_LIMIT;
    if(stat(current,&st)==0 && (size_t)st.st_size+len>limit) {
        unlink(old);
        if(rename(current,old)!=0) goto done;
    }
    FILE *f=fopen(current,"ab");
    if(f) {
        ok=fwrite(lines,1,len,f)==len;
        if(fclose(f)!=0) ok=false;
    }
done:
    if(usb_locked) xSemaphoreGive(msc_guard);
    xSemaphoreGive(archive_guard);
    return ok;
}
static void system_log_task(void *arg) {
    (void)arg;
    // Events from boot may be queued before the selected storage mounts.
    // Unsaved messages are retained in this task's RAM until storage returns.
    char batch[2048]; size_t used=0;
    uint32_t last_heartbeat=0;
    while(true) {
        syslog_record_t rec;
        if(xQueueReceive(syslog_queue,&rec,pdMS_TO_TICKS(1000))==pdTRUE) {
            if(used+SYSLOG_RECORD_LEN+80 >= sizeof(batch)) {
                if(syslog_append_lines(batch,used)) used=0;
            }
            if(used+SYSLOG_RECORD_LEN+80 < sizeof(batch)) {
                time_t now=time(NULL); struct tm tmv={0};
                char prefix[48];
                if(now>1700000000) {
                    localtime_r(&now,&tmv);
                    strftime(prefix,sizeof(prefix),"%Y-%m-%d %H:%M:%S",&tmv);
                } else snprintf(prefix,sizeof(prefix),"uptime=%" PRIu32 "ms",(uint32_t)esp_log_timestamp());
                // Keep log entries single-line; avoid injecting special characters.
                for(size_t i=0;rec.msg[i];i++) if(rec.msg[i]=='\r'||rec.msg[i]=='\n') rec.msg[i]=' ';
                int n=snprintf(batch+used,sizeof(batch)-used,"[%s] %s\n",prefix,rec.msg);
                if(n>0 && (size_t)n<sizeof(batch)-used) used+=(size_t)n;
            } else syslog_dropped++;
        }
        uint32_t now_ms=(uint32_t)esp_log_timestamp();
        if(now_ms-last_heartbeat >= 60000) {
            char heartbeat[SYSLOG_RECORD_LEN];
            char current_storage[12];storage_selected(current_storage,sizeof(current_storage),NULL);
            snprintf(heartbeat,sizeof(heartbeat),"HEARTBEAT uptime=%" PRIu32 "s free_heap=%" PRIu32 " min_free_heap=%" PRIu32 " storage=%s usb_mounted=%d dropped=%" PRIu32,
                     now_ms/1000,(uint32_t)esp_get_free_heap_size(),
                     (uint32_t)esp_get_minimum_free_heap_size(),
                     current_storage,usb_mounted?1:0,syslog_dropped);
            syslog_enqueue(heartbeat); last_heartbeat=now_ms;
        }
        if(used && uxQueueMessagesWaiting(syslog_queue)==0) {
            if(syslog_append_lines(batch,used)) used=0;
        }
    }
}
static esp_err_t json_reply(httpd_req_t *req, const char *body, int status);
static esp_err_t system_log_download_get(httpd_req_t *req) {
    char query[96]={0},which[20]="system.log";
    if(httpd_req_get_url_query_str(req,query,sizeof(query))==ESP_OK)
        httpd_query_key_value(query,"name",which,sizeof(which));
    if(strcmp(which,"system.log") && strcmp(which,"system_prev.log"))
        return json_reply(req,"{\"error\":\"invalid_name\"}",400);
    char selected[12];storage_selected(selected,sizeof(selected),NULL);
    bool usb=strcmp(selected,"usb")==0;
    if(!archive_guard || xSemaphoreTake(archive_guard,pdMS_TO_TICKS(1500))!=pdTRUE)
        return json_reply(req,"{\"error\":\"busy\"}",503);
    bool locked=false;
    if(usb) {
        if(!msc_guard || xSemaphoreTake(msc_guard,pdMS_TO_TICKS(1000))!=pdTRUE) {
            xSemaphoreGive(archive_guard);return json_reply(req,"{\"error\":\"usb_busy\"}",503);
        }
        locked=true;
    }
    FILE *f=NULL;
    if(usb?usb_mounted:internal_ready) {
        char path[80];snprintf(path,sizeof(path),"%s/%s",usb?USB_MOUNT:INTERNAL_MOUNT,which);
        f=fopen(path,"rb");
    }
    if(!f) {
        if(locked)xSemaphoreGive(msc_guard);
        xSemaphoreGive(archive_guard);
        return json_reply(req,"{\"error\":\"log_unavailable\"}",404);
    }
    httpd_resp_set_type(req,"text/plain; charset=utf-8");
    httpd_resp_set_hdr(req,"Cache-Control","no-store");
    char header[90];snprintf(header,sizeof(header),"attachment; filename=\"%s\"",which);
    httpd_resp_set_hdr(req,"Content-Disposition",header);
    char buf[768];size_t got;esp_err_t result=ESP_OK;
    while((got=fread(buf,1,sizeof(buf),f))>0) {
        if(httpd_resp_send_chunk(req,buf,got)!=ESP_OK){result=ESP_FAIL;break;}
    }
    fclose(f);
    if(locked)xSemaphoreGive(msc_guard);
    xSemaphoreGive(archive_guard);
    return result==ESP_OK?httpd_resp_send_chunk(req,NULL,0):result;
}

static void internal_archive_init(void) {
    const esp_vfs_spiffs_conf_t conf = {.base_path=INTERNAL_MOUNT,.partition_label="archive",.max_files=5,.format_if_mount_failed=false};
    esp_err_t err=esp_vfs_spiffs_register(&conf);
    internal_ready=(err==ESP_OK);
    if (internal_ready) ESP_LOGI(TAG,"Internal SPIFFS archive mounted");
    else ESP_LOGE(TAG,"Internal SPIFFS archive mount failed: %s",esp_err_to_name(err));
}
static bool valid_archive_filename(const char *name) {
    // CSV archives: legacy hourly files and size-rotated files.
    if (!name) return false;
    const size_t len = strlen(name);
    if (len == 30 && strncmp(name,"modbus_",7)==0 && name[15]=='_' && name[22]=='_' && strcmp(name+26,".csv")==0){
        for(size_t i=7;i<26;i++)if(i!=15&&i!=22&&!isdigit((unsigned char)name[i]))return false;
        return true;
    }
    if (len == 22 && strncmp(name, "modbus_", 7) == 0 &&
        name[15] == '_' && strcmp(name + 18, ".csv") == 0) {
        for (size_t i=7; i<18; i++) if (i!=15 && !isdigit((unsigned char)name[i])) return false;
        return true;
    }
    if (len == 26 && strncmp(name, "modbus_", 7) == 0 &&
        name[15] == '_' && strcmp(name + 22, ".csv") == 0) {
        for (size_t i=7; i<22; i++) if (i!=15 && !isdigit((unsigned char)name[i])) return false;
        return true;
    }
    if (len == 23 && strncmp(name, "usb_status_", 11) == 0 && strcmp(name+19,".csv")==0) {
        for (size_t i=11; i<19; i++) if (!isdigit((unsigned char)name[i])) return false;
        return true;
    }
    return false;
}
static bool safe_csv_filename(const char *name) {
    if (!name) return false;
    size_t n=strlen(name);
    if(n<5 || n>48 || strcmp(name+n-4,".csv")!=0) return false;
    if(name[0]=='.') return false;
    for(size_t i=0;i<n;i++) {
        unsigned char c=(unsigned char)name[i];
        if(!((c>='A'&&c<='Z')||(c>='a'&&c<='z')||(c>='0'&&c<='9')||c=='_'||c=='-'||c=='.')) return false;
    }
    return true;
}
static unsigned internal_archive_size(void) {
    DIR *d=opendir(INTERNAL_MOUNT); if(!d) return 0;
    struct dirent *e; unsigned total=0;
    while((e=readdir(d))) {
        if(!valid_archive_filename(e->d_name)) continue;
        char path[96];
        /* Reject an oversized directory entry before building its full path. */
        const size_t prefix_len = sizeof(INTERNAL_MOUNT "/") - 1;
        const size_t filename_len = strlen(e->d_name);
        if (filename_len >= sizeof(path) - prefix_len) continue;
        memcpy(path, INTERNAL_MOUNT "/", prefix_len);
        memcpy(path + prefix_len, e->d_name, filename_len + 1);
        struct stat st; if(stat(path,&st)==0 && st.st_size>0) total+=(unsigned)st.st_size;
    }
    closedir(d);return total;
}
static bool prune_internal_archive(unsigned allowance, const char *active_name) {
    // Do not delete the active file; remove older files first.
    for (unsigned attempts=0; attempts<128; attempts++) {
        size_t total=0,used=0;
        if(esp_spiffs_info("archive",&total,&used)!=ESP_OK)return false;
        if (internal_archive_size()+allowance <= INTERNAL_ARCHIVE_MAX_BYTES && used+allowance<total) return true;
        char oldest[64]={0}; DIR *d=opendir(INTERNAL_MOUNT);
        if (!d) return false;
        struct dirent *e;
        while ((e=readdir(d))) {
            if (!valid_archive_filename(e->d_name)) continue;
            if (active_name && strcmp(e->d_name,active_name)==0) continue;
            // Prefer older Modbus measurement files by name.
            // Only process filenames that fit our bounded buffer.
            size_t name_len = strlen(e->d_name);
            if (name_len >= sizeof(oldest)) continue;
            if (!oldest[0] || strcmp(e->d_name,oldest)<0) {
                memcpy(oldest, e->d_name, name_len + 1);
            }
        }
        closedir(d);
        if (!oldest[0]) return false;
        char path[96]; snprintf(path,sizeof(path),"%s/%s",INTERNAL_MOUNT,oldest);
        if (unlink(path)!=0) return false;
    }
    return internal_archive_size()+allowance <= INTERNAL_ARCHIVE_MAX_BYTES;
}
// Archive settings are persisted in the existing settings JSON.
static unsigned archive_setting_uint(const char *key, unsigned fallback, unsigned minval, unsigned maxval) {
    unsigned result=fallback;
    taskENTER_CRITICAL(&settings_mux);
    const char *k=strstr(settings,key);
    if(k){
        const char *v=strchr(k+strlen(key),':');
        if(v){
            ++v;while(*v==' '||*v=='\t')++v;
            unsigned long num=0;unsigned digits=0;
            while(*v>='0'&&*v<='9'&&digits<9){num=num*10u+(unsigned)(*v-'0');v++;digits++;}
            if(digits && num>=minval && num<=maxval)result=(unsigned)num;
        }
    }
    taskEXIT_CRITICAL(&settings_mux);
    return result;
}
static unsigned archive_file_max_bytes(void){
    unsigned mb=archive_setting_uint("\"retentionMB\"",3,1,512);
    return mb*1024u*1024u;
}
static bool modbus_csv_date(const char *name, struct tm *dt){
    // Interpret the date embedded in old hourly as well as new size-rotated files.
    if(!name||strncmp(name,"modbus_",7)||strlen(name)<19||!safe_csv_filename(name))return false;
    for(int i=7;i<15;i++)if(!isdigit((unsigned char)name[i]))return false;
    memset(dt,0,sizeof(*dt));
    dt->tm_year=((name[7]-'0')*1000+(name[8]-'0')*100+(name[9]-'0')*10+name[10]-'0')-1900;
    dt->tm_mon=((name[11]-'0')*10+name[12]-'0')-1;
    dt->tm_mday=(name[13]-'0')*10+name[14]-'0';
    dt->tm_isdst=-1;
    if(dt->tm_year<120||dt->tm_mon<0||dt->tm_mon>11||dt->tm_mday<1||dt->tm_mday>31)return false;
    if(name[15]=='_' && strlen(name)>=18 && isdigit((unsigned char)name[16])&&isdigit((unsigned char)name[17])){
        dt->tm_hour=(name[16]-'0')*10+(name[17]-'0');
        if(strlen(name)>19 && isdigit((unsigned char)name[18])&&isdigit((unsigned char)name[19]))dt->tm_min=(name[18]-'0')*10+(name[19]-'0');
        if(strlen(name)>21 && isdigit((unsigned char)name[20])&&isdigit((unsigned char)name[21]))dt->tm_sec=(name[20]-'0')*10+(name[21]-'0');
    }
    return true;
}
static void cleanup_expired_csv(const char *root, time_t now, unsigned retention_days, const char *active_path){
    if(retention_days==0||now<1600000000)return;
    time_t cutoff=now-(time_t)retention_days*86400;
    DIR *dir=opendir(root);if(!dir)return;
    struct dirent *e;
    while((e=readdir(dir))){
        struct tm dt;
        if(!valid_archive_filename(e->d_name)||!modbus_csv_date(e->d_name,&dt))continue;
        time_t created=mktime(&dt);
        if(created<0||created>=cutoff)continue;
        char path[128];int n=snprintf(path,sizeof(path),"%s/%s",root,e->d_name);
        if(n<=0||(size_t)n>=sizeof(path))continue;
        if(active_path&&strcmp(path,active_path)==0)continue;
        if(unlink(path)==0)ESP_LOGI(TAG,"Expired Modbus archive removed: %s",e->d_name);
    }
    closedir(dir);
}
static bool csv_new_filename(char *dst,size_t cap,const char *root,const struct tm *tmv){
    char base[32];if(!strftime(base,sizeof(base),"modbus_%Y%m%d_%H%M%S",tmv))return false;
    for(unsigned seq=0;seq<=999;seq++){
        int n=snprintf(dst,cap,"%s/%s_%03u.csv",root,base,seq);
        if(n<0||(size_t)n>=cap)return false;
        struct stat st;if(stat(dst,&st)!=0)return true;
    }
    return false;
}
static volatile bool clock_set = false;
extern const unsigned char index_html_start[] asm("_binary_index_html_start");
extern const unsigned char index_html_end[] asm("_binary_index_html_end");

static esp_err_t json_reply(httpd_req_t *req, const char *body, int status) {
    if (status == 400) httpd_resp_set_status(req, "400 Bad Request");
    else if (status == 404) httpd_resp_set_status(req,"404 Not Found");
    else if (status == 409) httpd_resp_set_status(req,"409 Conflict");
    else if (status == 403) httpd_resp_set_status(req,"403 Forbidden");
    else if (status == 502) httpd_resp_set_status(req,"502 Bad Gateway");
    else if (status == 413) httpd_resp_set_status(req, "413 Content Too Large");
    else if (status == 503) httpd_resp_set_status(req, "503 Service Unavailable");
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, body, HTTPD_RESP_USE_STRLEN);
}
static esp_err_t index_get(httpd_req_t *req) {
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store, no-cache, must-revalidate, max-age=0");
    httpd_resp_set_hdr(req, "Pragma", "no-cache");
    ESP_LOGI(TAG,"HTTP GET /");
    esp_err_t sent=httpd_resp_send(req,(const char *)index_html_start,index_html_end-index_html_start);
    if(sent!=ESP_OK)ESP_LOGW(TAG,"HTTP index send failed: %s",esp_err_to_name(sent));
    return sent;
}
static esp_err_t settings_get(httpd_req_t *req) {
    char *snapshot = malloc(SETTINGS_CAP);
    if (!snapshot) return json_reply(req, "{\"error\":\"memory\"}", 503);
    taskENTER_CRITICAL(&settings_mux);
    strcpy(snapshot, settings);
    taskEXIT_CRITICAL(&settings_mux);
    esp_err_t r = json_reply(req, snapshot, 200);
    free(snapshot);
    return r;
}
static bool validate_plan(cJSON *cfg);
static void invalidate_plan(void);
static volatile unsigned revision=1;
static esp_err_t settings_post(httpd_req_t *req) {
    if (req->content_len < 2 || req->content_len >= BODY_CAP) return json_reply(req, "{\"error\":\"invalid_length\"}", 413);
    char *buf = malloc(req->content_len + 1);
    if (!buf) return json_reply(req, "{\"error\":\"memory\"}", 503);
    int off = 0;
    while (off < req->content_len) {
        int n = httpd_req_recv(req, buf + off, req->content_len - off);
        if (n <= 0) {free(buf); return json_reply(req, "{\"error\":\"receive\"}", 400);}
        off += n;
    }
    buf[off] = 0;
    cJSON *j = cJSON_Parse(buf);
    if (!j || !cJSON_IsObject(j)) {cJSON_Delete(j); free(buf); return json_reply(req, "{\"error\":\"invalid_json\"}", 400);}
    const char *keys[]={"logMs","pollMs","retentionMB","retentionDays","timeoutMs","retries"};
    const int low[]={100,200,1,1,100,0},high[]={3600000,3600000,512,36500,5000,3};
    for(unsigned i=0;i<6;i++){
        cJSON *field=cJSON_GetObjectItemCaseSensitive(j,keys[i]);
        if(field&&(!cJSON_IsNumber(field)||field->valueint!=field->valuedouble||field->valueint<low[i]||field->valueint>high[i])){
            cJSON_Delete(j);free(buf);return json_reply(req,"{\"error\":\"setting_range\"}",400);
        }
    }
    cJSON *regs = cJSON_GetObjectItemCaseSensitive(j,"registers");
    cJSON *devs = cJSON_GetObjectItemCaseSensitive(j,"devices");
    cJSON *tpls = cJSON_GetObjectItemCaseSensitive(j,"templates");
    cJSON *charts = cJSON_GetObjectItemCaseSensitive(j,"chartProfiles");
    cJSON *store = cJSON_GetObjectItemCaseSensitive(j,"storage");
    cJSON *serial = cJSON_GetObjectItemCaseSensitive(j,"serialFormat");
    cJSON *baud = cJSON_GetObjectItemCaseSensitive(j,"serialBaud");
    if(baud && (!cJSON_IsNumber(baud) || baud->valuedouble<1200 || baud->valuedouble>115200)) {cJSON_Delete(j);free(buf);return json_reply(req,"{\"error\":\"invalid_baud\"}",400);}
    if(serial && (!cJSON_IsString(serial) ||
        (strcmp(serial->valuestring,"7N1") && strcmp(serial->valuestring,"7N2") && strcmp(serial->valuestring,"7E1") && strcmp(serial->valuestring,"7O1") && strcmp(serial->valuestring,"8N1") && strcmp(serial->valuestring,"8N2") && strcmp(serial->valuestring,"8E1") && strcmp(serial->valuestring,"8O1")))) {
        cJSON_Delete(j);free(buf);return json_reply(req,"{\"error\":\"invalid_serial_format\"}",400);
    }
    if (store && (!cJSON_IsString(store) || (strcmp(store->valuestring,"internal") && strcmp(store->valuestring,"usb") && strcmp(store->valuestring,"auto")))) {cJSON_Delete(j);free(buf);return json_reply(req,"{\"error\":\"invalid_storage\"}",400);}
    if (!cJSON_IsArray(regs) || !cJSON_IsArray(devs) || !cJSON_IsArray(tpls) || !cJSON_IsArray(charts)
        || cJSON_GetArraySize(regs)>160 || cJSON_GetArraySize(devs)>32
        || cJSON_GetArraySize(tpls)>32 || cJSON_GetArraySize(charts)>32) {
        cJSON_Delete(j);free(buf);return json_reply(req,"{\"error\":\"schema_or_limit\"}",400);
    }
    if(!validate_plan(j)){cJSON_Delete(j);free(buf);return json_reply(req,"{\"error\":\"invalid_point_or_memory\"}",400);}
    bool user_selected_usb = store && cJSON_IsString(store) && strcmp(store->valuestring,"usb")==0;
    cJSON_Delete(j);
    nvs_handle_t h;
    esp_err_t err=nvs_open("logger",NVS_READWRITE,&h);
    if(err==ESP_OK){err=nvs_set_blob(h,"cfg_blob",buf,(size_t)off+1);if(err==ESP_OK)err=nvs_commit(h);nvs_close(h);}
    if(err!=ESP_OK){ESP_LOGE(TAG,"NVS blob write failed: %s, bytes=%d",esp_err_to_name(err),off+1);free(buf);return json_reply(req,"{\"error\":\"nvs_write_failed\"}",503);}
    if(user_selected_usb) usb_storage_fallback_latched = false;
    ESP_LOGI(TAG,"Saved configuration: %d bytes",off+1);
    taskENTER_CRITICAL(&settings_mux);
    memcpy(settings,buf,off+1);
    taskEXIT_CRITICAL(&settings_mux);
    invalidate_plan();free(buf);
    return json_reply(req,"{\"saved\":true}",200);
}
static esp_err_t time_post(httpd_req_t *req) {
    if(req->content_len<2 || req->content_len>256)return json_reply(req,"{\"error\":\"bad_size\"}",400);
    char buf[257];int off=0;
    while(off<req->content_len){int n=httpd_req_recv(req,buf+off,req->content_len-off);if(n<=0)return json_reply(req,"{\"error\":\"receive\"}",400);off+=n;}
    buf[off]=0;
    cJSON *j=cJSON_Parse(buf);
    cJSON *v=j?cJSON_GetObjectItemCaseSensitive(j,"epochMs"):NULL;
    if(!cJSON_IsNumber(v) || v->valuedouble<1577836800000.0 || v->valuedouble>4102444800000.0){cJSON_Delete(j);return json_reply(req,"{\"error\":\"invalid_time\"}",400);}
    // Browser provides its current offset east of UTC (including current DST).
    // POSIX TZ uses reversed sign: UTC+7 is expressed as UTC-7.
    cJSON *tzv=cJSON_GetObjectItemCaseSensitive(j,"utcOffsetMinutes");
    if(!cJSON_IsNumber(tzv) || !isfinite(tzv->valuedouble) ||
       tzv->valuedouble < -840 || tzv->valuedouble > 840 ||
       (int)tzv->valuedouble != tzv->valuedouble){
        cJSON_Delete(j);return json_reply(req,"{\"error\":\"invalid_utc_offset\"}",400);
    }
    int offset=(int)tzv->valuedouble;
    int abs_min=abs(offset);
    char tzbuf[32];
    snprintf(tzbuf,sizeof(tzbuf),"LOC%c%d:%02d",offset>=0?'-':'+',abs_min/60,abs_min%60);
    double ms=v->valuedouble;
    struct timeval tv={.tv_sec=(time_t)(ms/1000.0),.tv_usec=((long long)ms%1000)*1000};
    int result=settimeofday(&tv,NULL);
    cJSON_Delete(j);
    if(result!=0)return json_reply(req,"{\"error\":\"settimeofday_failed\"}",503);
    setenv("TZ",tzbuf,1); tzset();
    ESP_LOGI(TAG,"Clock synchronized, timezone offset UTC%+d:%02d",offset/60,abs_min%60);
    clock_set=true;
    return json_reply(req,"{\"synced\":true}",200);
}

static volatile unsigned poll_expected_ms=1000;
#define LIVE_MAX 160
#define LIVE_ID 64
#define LIVE_NAME 112
typedef struct {char id[LIVE_ID],name[LIVE_NAME],unit[24];uint8_t slave,fc;uint16_t addr;double value;double alarm_low,warn_low,warn_high,alarm_high;bool al_on,wl_on,wh_on,ah_on,valid;int64_t stamp_ms;char error[28];} live_item_t;
static live_item_t *live,*csv_copy,*web_copy;
static char (*rows)[256];
static size_t live_count=0;
static SemaphoreHandle_t live_guard;

static volatile bool transmitter_mode=false; // only one owner of FTDI
static volatile bool transmitter_client=false;
// Millisecond timestamps of actual forwarded bytes in the Wi-Fi <-> FTDI bridge.
static volatile uint32_t bridge_last_tx_ms=0,bridge_last_rx_ms=0;
static volatile bool acquisition_enabled=false; // start explicitly from Monitoring; never auto-start after reboot
static void modbus_csv_task(void *arg){
 (void)arg;
 char active_path[128]={0};
 char previous_root[16]={0};
 time_t last_cleanup=0;
 for(;;){
  char selected[12];unsigned period_ms=5000;storage_selected(selected,sizeof(selected),&period_ms);
  bool usb=strcmp(selected,"usb")==0;
  const char *root=usb?USB_MOUNT:INTERNAL_MOUNT;
  unsigned limit=archive_file_max_bytes();
  if(!usb && limit>1048576u)limit=1048576u;
  TickType_t start=xTaskGetTickCount();
  bool saved=false;
  unsigned days=archive_setting_uint("\"retentionDays\"",30,1,36500);
  if(strcmp(previous_root,root)!=0){active_path[0]=0;snprintf(previous_root,sizeof(previous_root),"%s",root);}
  if(clock_set && archive_guard && xSemaphoreTake(archive_guard,pdMS_TO_TICKS(400))==pdTRUE){
   bool locked=!usb || (msc_guard && xSemaphoreTake(msc_guard,pdMS_TO_TICKS(400))==pdTRUE);
   if(locked && (usb?(usb_mounted&&usb_test_ok):internal_ready)){
    struct timeval wall;gettimeofday(&wall,NULL);time_t now=wall.tv_sec;struct tm tmv;
    if(localtime_r(&now,&tmv)&&tmv.tm_year>=120){
     if(last_cleanup==0 || now<last_cleanup || now-last_cleanup>=60){
       // Limit cleanup to archive files. Never remove system.log or system_prev.log.
       cleanup_expired_csv(root,now,days,active_path);
       last_cleanup=now;
     }
     if(acquisition_enabled && live_guard && xSemaphoreTake(live_guard,pdMS_TO_TICKS(500))==pdTRUE){
      size_t count=live_count;
      memcpy(csv_copy,live,count*sizeof(*live));
      xSemaphoreGive(live_guard);
      size_t row_count=0;size_t total_bytes=0;
      for(size_t i=0;i<count && row_count<LIVE_MAX;i++){
       live_item_t *v=&csv_copy[i];
       if(!v->id[0]||v->fc>4)continue;
       bool fresh=v->valid && esp_timer_get_time()/1000-v->stamp_ms<=((int64_t)poll_expected_ms*2+1200);
       const bool alarm=fresh&&((v->al_on&&v->value<v->alarm_low)||(v->ah_on&&v->value>v->alarm_high));
       char value[40]="";
       if(fresh)snprintf(value,sizeof(value),"%.17g",v->value);
       const char *quality=!v->valid?v->error:!fresh?"STALE":alarm?"ALARM":"GOOD";
       int len=snprintf(rows[row_count],sizeof(rows[0]),"%04d-%02d-%02d %02d:%02d:%02d.%03d;%u;%u;%s;%s;%s;%s;%u\n",tmv.tm_year+1900,tmv.tm_mon+1,tmv.tm_mday,tmv.tm_hour,tmv.tm_min,tmv.tm_sec,(int)(wall.tv_usec/1000),v->slave,v->addr,v->name,value,v->unit,quality,v->fc);
       if(len<0||(size_t)len>=sizeof(rows[0])){ESP_LOGW(TAG,"CSV row too long; skipped");continue;}
       total_bytes+=(size_t)len;row_count++;
      }
      if(row_count){
       static const char *header="timestamp;slave;address;id;value;unit;status;fc\n";
       struct stat st;long previous_size=0;
       if(active_path[0] && stat(active_path,&st)==0)previous_size=(long)st.st_size;
       else active_path[0]=0;
       if(active_path[0] && ((uint64_t)previous_size+total_bytes>(uint64_t)limit))active_path[0]=0;
       if(!active_path[0]){
        if(!csv_new_filename(active_path,sizeof(active_path),root,&tmv)){active_path[0]=0;write_errors++;ESP_LOGE(TAG,"Unable to allocate CSV archive filename");}
        previous_size=0;
       }
       if(active_path[0]){
        bool space_ok=usb || prune_internal_archive((unsigned)(total_bytes+strlen(header)+4096),strrchr(active_path,'/')?strrchr(active_path,'/')+1:NULL);
        if(space_ok){
         FILE *out=fopen(active_path,"ab");bool ok=out!=NULL;
         // Excel on Windows may interpret UTF-8 CSV without a BOM as legacy ANSI.
          // Write BOM only once, when the CSV is created.
          if(ok && previous_size==0){
           static const unsigned char utf8_bom[3]={0xEF,0xBB,0xBF};
           if(fwrite(utf8_bom,1,sizeof(utf8_bom),out)!=sizeof(utf8_bom) || fputs(header,out)==EOF)ok=false;
          }
         if(ok){for(size_t i=0;i<row_count;i++)if(fputs(rows[i],out)==EOF){ok=false;break;}}
         if(out && fclose(out)!=0)ok=false;
         saved=ok;if(!ok)write_errors++;
         if(ok)csv_rows_written+=(uint32_t)row_count;
         csv_status_ok=ok;
         if(!ok){ESP_LOGE(TAG,"Modbus CSV write failed: %s",active_path);active_path[0]=0;}
        } else {csv_status_ok=false;active_path[0]=0;write_errors++;}
       }
      }
     }
    }
   }
   if(usb && locked)xSemaphoreGive(msc_guard);
   xSemaphoreGive(archive_guard);
  }
  if(!saved && acquisition_enabled){skipped_csv++;csv_status_ok=false;}
  TickType_t elapsed=xTaskGetTickCount()-start, period=pdMS_TO_TICKS(period_ms);
  TickType_t delay=elapsed<period?period-elapsed:1;
  unsigned current_revision=revision;
  while(delay>0&&current_revision==revision){
   TickType_t slice=delay>pdMS_TO_TICKS(100)?pdMS_TO_TICKS(100):delay;
   vTaskDelay(slice);delay-=slice;
  }
 }
}

static volatile uint32_t poll_success=0,poll_errors=0;
static volatile int64_t last_modbus_ok_us=0,last_modbus_error_us=0;
static volatile bool poll_task_running=false;
static volatile int64_t poll_progress_us=0;
static volatile bool poll_in_flight=false;
static volatile uint32_t poll_cycle_count=0;


// WS2812 RGB indicator. GPIO is board-specific; change in menuconfig.
static led_strip_handle_t rgb_strip=NULL;
static void rgb_led_task(void *arg){
 (void)arg;
 uint32_t prev_tx=0,prev_rx=0;
 uint8_t phase=0;
 uint8_t idle_ticks=0;
 bool idle_on=false;
 // GPIO48: while polling, TX=blue and RX=red from FTDI counters.
 // Outside polling: red=no FTDI, yellow=FTDI only, green=FTDI + USB flash.
 // No USB Host or Modbus transport reset is performed.
 for(;;){
  if(rgb_strip){
   uint32_t tx=0,rx=0;
   ftdi_traffic_counters(&tx,&rx);
   bool tx_pulse=(tx!=prev_tx);
   bool rx_pulse=(rx!=prev_rx);
   prev_tx=tx;prev_rx=rx;
   uint8_t red=0,green=0,blue=0;
   if(acquisition_enabled){
    // Preserve the original TX/RX indication while polling is enabled.
    idle_ticks=0;
    idle_on=false;
    if(tx_pulse && rx_pulse){
     phase^=1;
     if(phase)blue=100;else red=100;
    }else if(tx_pulse){blue=100;}
    else if(rx_pulse){red=100;}
   }else{
    // 500 ms ON / 500 ms OFF, with a 50 ms task period.
    if(++idle_ticks>=10){idle_ticks=0;idle_on=!idle_on;}
    if(idle_on){
     if(!ftdi_adapter_available()){
      red=70;
     }else if(usb_mounted && usb_test_ok){
      green=70;
     }else{
      red=70;
      green=50; // yellow: FTDI connected, USB flash unavailable
     }
    }
   }
   led_strip_set_pixel(rgb_strip,0,red,green,blue);
   led_strip_refresh(rgb_strip);
  }
  vTaskDelay(pdMS_TO_TICKS(50));
 }
}
static void rgb_led_init(void){
 led_strip_config_t led_cfg={
  .strip_gpio_num=CONFIG_LOGGER_RGB_GPIO,
  .max_leds=1,
  .led_model=LED_MODEL_WS2812,
  .color_component_format=LED_STRIP_COLOR_COMPONENT_FMT_GRB,
  .flags={.invert_out=false}
 };
 led_strip_rmt_config_t rmt_cfg={.clk_src=RMT_CLK_SRC_DEFAULT,.resolution_hz=10*1000*1000,.mem_block_symbols=64};
 esp_err_t err=led_strip_new_rmt_device(&led_cfg,&rmt_cfg,&rgb_strip);
 if(err!=ESP_OK){ESP_LOGW(TAG,"RGB LED unavailable on GPIO%d: %s",CONFIG_LOGGER_RGB_GPIO,esp_err_to_name(err));return;}
 led_strip_clear(rgb_strip);
 if(xTaskCreate(rgb_led_task,"rgb_led",3072,NULL,1,NULL)!=pdPASS){ESP_LOGE(TAG,"RGB LED task creation failed");led_strip_del(rgb_strip);rgb_strip=NULL;}
 else ESP_LOGI(TAG,"RGB WS2812 indicator enabled on GPIO%d",CONFIG_LOGGER_RGB_GPIO);
}

#include "poll.inc"
#include "recorder.inc"
static bool validate_plan(cJSON *cfg){
 polling_plan_t *tmp=calloc(1,sizeof(*tmp));
 if(!tmp)return false;
 bool ok=build_plan(tmp,cfg);free(tmp);return ok;
}
static void invalidate_plan(void){
 xSemaphoreTake(live_guard,portMAX_DELAY);revision++;live_count=0;xSemaphoreGive(live_guard);
}
static volatile bool scan_running=false;
static TaskHandle_t poll_handle,csv_handle;
static esp_err_t modbus_control_post(httpd_req_t *req){
 char body[128]={0};
 if(req->content_len<=0 || req->content_len>=(int)sizeof(body))return json_reply(req,"{\"error\":\"invalid_request\"}",400);
 int n=httpd_req_recv(req,body,req->content_len);
 if(n!=req->content_len)return json_reply(req,"{\"error\":\"read_failed\"}",400);
 cJSON *obj=cJSON_Parse(body);
 if(!obj)return json_reply(req,"{\"error\":\"invalid_json\"}",400);
 cJSON *enabled=cJSON_GetObjectItemCaseSensitive(obj,"enabled");
 if(!cJSON_IsBool(enabled)){cJSON_Delete(obj);return json_reply(req,"{\"error\":\"expected_enabled_boolean\"}",400);}
 if((transmitter_mode||transmitter_client) && cJSON_IsTrue(enabled)){cJSON_Delete(obj);return json_reply(req,"{\"error\":\"transmitter_mode\"}",409);}
 if(cJSON_IsTrue(enabled) && !clock_set){cJSON_Delete(obj);return json_reply(req,"{\"error\":\"clock_not_set\"}",409);}
 if(cJSON_IsTrue(enabled) && !ftdi_adapter_available()){cJSON_Delete(obj);return json_reply(req,"{\"error\":\"ftdi_unavailable\"}",503);}
 if(cJSON_IsTrue(enabled) && scan_running){cJSON_Delete(obj);return json_reply(req,"{\"error\":\"scanner_running\"}",409);}
 if(cJSON_IsTrue(enabled)){
     char *snapshot=malloc(SETTINGS_CAP);
     if(!snapshot){cJSON_Delete(obj);return json_reply(req,"{\"error\":\"memory\"}",503);}
     taskENTER_CRITICAL(&settings_mux);memcpy(snapshot,settings,SETTINGS_CAP);taskEXIT_CRITICAL(&settings_mux);
     cJSON *config=cJSON_Parse(snapshot);free(snapshot);
     cJSON *registers=config?cJSON_GetObjectItem(config,"registers"):NULL;
     bool has_readable=false; cJSON *reg=NULL;
     cJSON *devices=config?cJSON_GetObjectItem(config,"devices"):NULL;
     cJSON_ArrayForEach(reg,registers){
         cJSON *fn=cJSON_GetObjectItem(reg,"fc"), *addr=cJSON_GetObjectItem(reg,"addr");
         if(!cJSON_IsNumber(fn)||fn->valueint<1||fn->valueint>4||
            !cJSON_IsNumber(addr)||addr->valuedouble<0||addr->valuedouble>65535)continue;
         cJSON *direct=cJSON_GetObjectItem(reg,"slave");
         int slave=cJSON_IsNumber(direct)?direct->valueint:0;
         cJSON *device_id=cJSON_GetObjectItem(reg,"deviceId");
         if(slave==0 && cJSON_IsString(device_id)){
             cJSON *dev=NULL;
             cJSON_ArrayForEach(dev,devices){
                 cJSON *did=cJSON_GetObjectItem(dev,"id");
                 if(cJSON_IsString(did)&&strcmp(did->valuestring,device_id->valuestring)==0){
                     cJSON *sid=cJSON_GetObjectItem(dev,"slave");
                     if(cJSON_IsNumber(sid))slave=sid->valueint;
                     break;
                 }
             }
         }
         if(slave>=1&&slave<=247){has_readable=true;break;}
     }
     cJSON_Delete(config);
     if(!has_readable){cJSON_Delete(obj);return json_reply(req,"{\"error\":\"no_readable_registers\"}",409);}
 }
 invalidate_plan();acquisition_enabled=cJSON_IsTrue(enabled);
 if(acquisition_enabled){poll_progress_us=esp_timer_get_time();poll_in_flight=false;}
 cJSON_Delete(obj);
 if(!acquisition_enabled)poll_task_running=false;
 return json_reply(req,acquisition_enabled?"{\"enabled\":true}":"{\"enabled\":false}",200);
}
static esp_err_t modbus_live_get(httpd_req_t *req){
 cJSON *root=cJSON_CreateObject(),*arr=cJSON_CreateArray();if(!root||!arr){cJSON_Delete(root);cJSON_Delete(arr);return json_reply(req,"{\"error\":\"memory\"}",503);}
 cJSON_AddBoolToObject(root,"enabled",acquisition_enabled);cJSON_AddStringToObject(root,"transport",ftdi_transport_state());
 int64_t quiet_ms=poll_progress_us>0?(esp_timer_get_time()-poll_progress_us)/1000:0;
 cJSON_AddNumberToObject(root,"pollIdleMs",quiet_ms);
 cJSON_AddBoolToObject(root,"pollInFlight",poll_in_flight);
 cJSON_AddNumberToObject(root,"stackPoll",poll_handle?uxTaskGetStackHighWaterMark(poll_handle):0);
 cJSON_AddNumberToObject(root,"stackCsv",csv_handle?uxTaskGetStackHighWaterMark(csv_handle):0);
 cJSON_AddNumberToObject(root,"stackHttp",uxTaskGetStackHighWaterMark(NULL));
 cJSON_AddNumberToObject(root,"heap",heap_caps_get_free_size(MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT));
 cJSON_AddNumberToObject(root,"heapMin",heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT));
 cJSON_AddNumberToObject(root,"largest",heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT));
 cJSON_AddNumberToObject(root,"psram",heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
 cJSON_AddNumberToObject(root,"cycleMs",cycle_ms);
 cJSON_AddNumberToObject(root,"overruns",overruns);
 cJSON_AddNumberToObject(root,"rxLost",ftdi_lost_bytes());
 cJSON_AddNumberToObject(root,"uptime",esp_timer_get_time()/1000000);
 cJSON_AddNumberToObject(root,"csvSkipped",skipped_csv);
 cJSON_AddNumberToObject(root,"csvErrors",write_errors);
 cJSON_AddBoolToObject(root,"mounted",internal_ready);
#ifdef CONFIG_LOGGER_OTA
 cJSON_AddBoolToObject(root,"ota",true);
#endif
 cJSON_AddNumberToObject(root,"pollCycles",poll_cycle_count);
 cJSON_AddBoolToObject(root,"pollStalled",acquisition_enabled&&poll_task_running&&quiet_ms>(poll_in_flight?5000:(int64_t)poll_expected_ms+10000));cJSON_AddNumberToObject(root,"success",poll_success);cJSON_AddNumberToObject(root,"errors",poll_errors);
 uint32_t tx_packets=0,rx_packets=0;ftdi_traffic_counters(&tx_packets,&rx_packets);cJSON_AddNumberToObject(root,"txPackets",tx_packets);cJSON_AddNumberToObject(root,"rxPackets",rx_packets);
 if(live_guard&&xSemaphoreTake(live_guard,pdMS_TO_TICKS(500))==pdTRUE){
  if(rec)cJSON_AddStringToObject(root,"eventFile",rec->saved);
  cJSON_AddStringToObject(root,"event",!rec?"Недоступен":rec->ready?"Запись готова":rec->trigger?"После аварии":"Ожидание аварии");
  size_t count=live_count;
  memcpy(web_copy,live,count*sizeof(*live));xSemaphoreGive(live_guard);
  for(size_t i=0;i<count;i++){const live_item_t *v=&web_copy[i];cJSON *o=cJSON_CreateObject();
   cJSON_AddStringToObject(o,"id",v->id);cJSON_AddStringToObject(o,"name",v->name);cJSON_AddStringToObject(o,"unit",v->unit);
   cJSON_AddNumberToObject(o,"slave",v->slave);cJSON_AddNumberToObject(o,"address",v->addr);cJSON_AddNumberToObject(o,"reads",slave_good[v->slave]);
   cJSON_AddNumberToObject(o,"failed",slave_bad[v->slave]);
   cJSON_AddNumberToObject(o,"fc",v->fc);
   bool stale=v->valid&&(esp_timer_get_time()/1000-v->stamp_ms>2*(int64_t)poll_expected_ms+1200);
   cJSON_AddBoolToObject(o,"ok",v->valid&&!stale);
   if(stale){cJSON_AddStringToObject(o,"error","STALE");cJSON_AddItemToArray(arr,o);continue;}
   if(v->valid){cJSON_AddNumberToObject(o,"value",v->value);cJSON_AddNumberToObject(o,"ageMs",(esp_timer_get_time()/1000)-v->stamp_ms);
    const char *level="ok";if((v->al_on&&v->value<v->alarm_low)||(v->ah_on&&v->value>v->alarm_high))level="alarm";

    cJSON_AddStringToObject(o,"level",level);
   }else cJSON_AddStringToObject(o,"error",v->error);
   cJSON_AddItemToArray(arr,o);
  }
 }
 cJSON_AddItemToObject(root,"values",arr);char *body=cJSON_PrintUnformatted(root);cJSON_Delete(root);
 if(!body) { return json_reply(req,"{\"error\":\"memory\"}",503); }
 esp_err_t res=json_reply(req,body,200);
 free(body);
 return res;
}
// Read only filenames generated by this firmware; no traversal or arbitrary paths.
#include "download.inc"
static esp_err_t status_get(httpd_req_t *req) {
    time_t now=time(NULL);char choice[12];storage_selected(choice,sizeof(choice),NULL);
    cJSON *root=cJSON_CreateObject();
    if(!root) return json_reply(req,"{\"error\":\"memory\"}",503);
    cJSON_AddStringToObject(root,"version",FW_VERSION);
    cJSON_AddStringToObject(root,"mode",transmitter_mode?"transmitter":"logger");
    cJSON_AddBoolToObject(root,"transmitterConnected",transmitter_client);
    cJSON_AddBoolToObject(root,"clockSet",clock_set);
    cJSON_AddNumberToObject(root,"epoch",(double)now);
    cJSON_AddStringToObject(root,"modbus","USB_FTDI_PROBE_ENABLED");
    cJSON_AddStringToObject(root,"usbStorage",usb_state);
    cJSON_AddStringToObject(root,"storage",choice);
    cJSON_AddStringToObject(root,"storagePolicy","preferred_with_fallback");
    cJSON_AddBoolToObject(root,"internalReady",internal_ready);
    cJSON_AddNumberToObject(root,"internalMaxBytes",INTERNAL_ARCHIVE_MAX_BYTES);
    cJSON_AddBoolToObject(root,"csvStatusOK",csv_status_ok);
    cJSON_AddNumberToObject(root,"csvRowsWritten",csv_rows_written);
    cJSON_AddNumberToObject(root,"freeHeap",esp_get_free_heap_size());
    if(strcmp(choice,"internal")==0 && internal_ready) {
        size_t total=0,used=0;
        if(esp_spiffs_info("archive",&total,&used)==ESP_OK) {
            cJSON_AddNumberToObject(root,"storageTotalBytes",(double)total);
            cJSON_AddNumberToObject(root,"storageUsedBytes",(double)used);
        }
    }
    // USB FAT32 capacity, guarded against removal while collecting statistics.
    if(strcmp(choice,"usb")==0 && usb_mounted && msc_guard &&
       xSemaphoreTake(msc_guard,pdMS_TO_TICKS(200))==pdTRUE) {
        if(usb_mounted) {
            DWORD free_clusters=0;
            FATFS *fs=NULL;
            FRESULT fr=f_getfree("0:",&free_clusters,&fs);
            if(fr==FR_OK && fs!=NULL && fs->n_fatent>=2) {
                const double cluster_bytes=(double)fs->csize*(double)FF_MIN_SS;
                const double capacity=(double)(fs->n_fatent-2)*cluster_bytes;
                const double available=(double)free_clusters*cluster_bytes;
                if(capacity>0 && available<=capacity) {
                    cJSON_AddNumberToObject(root,"storageTotalBytes",capacity);
                    cJSON_AddNumberToObject(root,"storageUsedBytes",capacity-available);
                }
            } else {
                ESP_LOGW(TAG,"USB FAT capacity unavailable: f_getfree=%d",(int)fr);
            }
        }
        xSemaphoreGive(msc_guard);
    }
    char *buf=cJSON_PrintUnformatted(root);cJSON_Delete(root);
    if(!buf)return json_reply(req,"{\"error\":\"memory\"}",503);
    esp_err_t err=json_reply(req,buf,200);free(buf);return err;
}

static esp_err_t archive_files_get(httpd_req_t *req) {
    if(!archive_guard || xSemaphoreTake(archive_guard,pdMS_TO_TICKS(1000))!=pdTRUE)return json_reply(req,"{\"error\":\"ARCHIVE_BUSY\"}",503);
    char choice[12];storage_selected(choice,sizeof(choice),NULL);bool usb=strcmp(choice,"usb")==0;
    if(usb && (!msc_guard || xSemaphoreTake(msc_guard,pdMS_TO_TICKS(1000))!=pdTRUE)){xSemaphoreGive(archive_guard);return json_reply(req,"{\"error\":\"USB_BUSY\"}",503);}
    if(!(usb?usb_mounted:internal_ready)){if (usb) { xSemaphoreGive(msc_guard); }xSemaphoreGive(archive_guard);return json_reply(req,"{\"error\":\"STORAGE_NOT_MOUNTED\"}",503);}
    DIR *d=opendir(usb?USB_MOUNT:INTERNAL_MOUNT);
    if(!d){if (usb) { xSemaphoreGive(msc_guard); }xSemaphoreGive(archive_guard);return json_reply(req,"{\"error\":\"READ_FAILED\"}",503);}
    cJSON *files=cJSON_CreateArray();struct dirent *e;int count=0;
    while((e=readdir(d))!=NULL) {
        if(!safe_csv_filename(e->d_name) && strcmp(e->d_name,"system.log") && strcmp(e->d_name,"system_prev.log")) continue;
        char path[112];
        int n=snprintf(path,sizeof(path),"%s/%s",usb?USB_MOUNT:INTERNAL_MOUNT,e->d_name);
        if(n<0 || (size_t)n>=sizeof(path)) continue;
        struct stat st;if(stat(path,&st)!=0 || !S_ISREG(st.st_mode)) continue;
        cJSON *item=cJSON_CreateObject();if(!item)continue;
        cJSON_AddStringToObject(item,"name",e->d_name);
        cJSON_AddNumberToObject(item,"size",(double)st.st_size);
        if(count>=100){
            int oldest=0,index=0;cJSON *entry;
            const char *smallest=e->d_name;
            cJSON_ArrayForEach(entry,files){
                const char *candidate=string_or(entry,"name","");
                if(strcmp(candidate,smallest)<0){smallest=candidate;oldest=index;}
                index++;
            }
            if(smallest==e->d_name){cJSON_Delete(item);continue;}
            cJSON_DeleteItemFromArray(files,oldest);count--;
        }
        cJSON_AddItemToArray(files,item);count++;
    }
    closedir(d);if (usb) { xSemaphoreGive(msc_guard); }xSemaphoreGive(archive_guard);
    char *result=cJSON_PrintUnformatted(files);cJSON_Delete(files);
    if(!result)return json_reply(req,"{\"error\":\"MEMORY\"}",503);
    esp_err_t err=json_reply(req,result,200);free(result);return err;
}

// File changes are disabled while acquisition is running. Prevent traversal and
// serialize all operations with the writer and USB mount/unmount handlers.
static esp_err_t archive_manage_post(httpd_req_t *req) {
    if(acquisition_enabled) return json_reply(req,"{\"error\":\"stop_polling_first\"}",400);
    if(req->content_len<2 || req->content_len>256) return json_reply(req,"{\"error\":\"invalid_length\"}",400);
    char body[257];int off=0;
    while(off<req->content_len){int n=httpd_req_recv(req,body+off,req->content_len-off);if(n<=0)return json_reply(req,"{\"error\":\"receive\"}",400);off+=n;}
    body[off]=0;
    cJSON *j=cJSON_Parse(body);
    const cJSON *action=cJSON_GetObjectItemCaseSensitive(j,"action");
    const cJSON *name=cJSON_GetObjectItemCaseSensitive(j,"name");
    const cJSON *next=cJSON_GetObjectItemCaseSensitive(j,"newName");
    bool deletion=cJSON_IsString(action)&&strcmp(action->valuestring,"delete")==0;
    bool renaming=cJSON_IsString(action)&&strcmp(action->valuestring,"rename")==0;
    if((!deletion&&!renaming)||!cJSON_IsString(name)||!safe_csv_filename(name->valuestring)||
       (renaming&&(!cJSON_IsString(next)||!safe_csv_filename(next->valuestring)))) {
        cJSON_Delete(j);return json_reply(req,"{\"error\":\"invalid_request\"}",400);
    }
    if(!archive_guard || xSemaphoreTake(archive_guard,pdMS_TO_TICKS(1500))!=pdTRUE){cJSON_Delete(j);return json_reply(req,"{\"error\":\"busy\"}",503);}
    // Recheck after taking lock (a new polling session may have begun).
    if(acquisition_enabled){xSemaphoreGive(archive_guard);cJSON_Delete(j);return json_reply(req,"{\"error\":\"stop_polling_first\"}",400);}
    char choice[12];storage_selected(choice,sizeof(choice),NULL);bool usb=strcmp(choice,"usb")==0;
    if(usb && (!msc_guard || xSemaphoreTake(msc_guard,pdMS_TO_TICKS(1500))!=pdTRUE)){
        xSemaphoreGive(archive_guard);cJSON_Delete(j);return json_reply(req,"{\"error\":\"usb_busy\"}",503);
    }
    if(!(usb?usb_mounted:internal_ready)){
        if (usb) { xSemaphoreGive(msc_guard); }xSemaphoreGive(archive_guard);cJSON_Delete(j);
        return json_reply(req,"{\"error\":\"not_mounted\"}",503);
    }
    const char *root=usb?USB_MOUNT:INTERNAL_MOUNT;
    char src[112],dst[112];
    int n=snprintf(src,sizeof(src),"%s/%s",root,name->valuestring);
    bool paths_ok=n>0&&(size_t)n<sizeof(src);
    if(renaming){n=snprintf(dst,sizeof(dst),"%s/%s",root,next->valuestring);paths_ok=paths_ok&&n>0&&(size_t)n<sizeof(dst);}
    int result=-1;
    if(paths_ok){
        struct stat st;
        if(stat(src,&st)==0 && S_ISREG(st.st_mode)) {
            if(deletion)result=unlink(src);
            else if(stat(dst,&st)!=0) result=rename(src,dst); // Never overwrite.
        }
    }
    if (usb) { xSemaphoreGive(msc_guard); }
    xSemaphoreGive(archive_guard);cJSON_Delete(j);
    return json_reply(req,result==0?"{\"ok\":true}":"{\"error\":\"operation_failed\"}",result==0?200:400);
}

static esp_err_t diag_log_get(httpd_req_t *req) {
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    char header[320];
    snprintf(header,sizeof(header),"ESP32 Modbus Logger v%s | USB: %s | test: %s\nRAM log, last %u USB messages, reboot clears history\n\n", FW_VERSION,usb_state,usb_test_ok?"PASS":"not passed",diag_count);
    if (httpd_resp_send_chunk(req,header,HTTPD_RESP_USE_STRLEN)!=ESP_OK) return ESP_FAIL;
    // Take short critical sections so HTTP does not block the USB Host.
    unsigned count, start;
    portENTER_CRITICAL(&diag_mux);
    count=diag_count;
    start=(diag_next + DIAG_LINES-count)%DIAG_LINES;
    portEXIT_CRITICAL(&diag_mux);
    for(unsigned i=0;i<count;i++) {
        char line[DIAG_WIDTH];
        portENTER_CRITICAL(&diag_mux);
        memcpy(line,diag_lines[(start+i)%DIAG_LINES],sizeof(line));
        portEXIT_CRITICAL(&diag_mux);
        line[DIAG_WIDTH-1]=0;
        if(httpd_resp_send_chunk(req,line,HTTPD_RESP_USE_STRLEN)!=ESP_OK) return ESP_FAIL;
        if(httpd_resp_send_chunk(req,"\n",1)!=ESP_OK) return ESP_FAIL;
    }
    return httpd_resp_send_chunk(req,NULL,0);
}

static esp_err_t modbus_selftest_get(httpd_req_t *req) {
    int fail=mb_selftest();
    char body[150];
    snprintf(body,sizeof(body),"{\"transport\":\"%s\",\"codecSelftest\":\"%s\",\"errorCode\":%d}",ftdi_transport_state(),fail?"FAIL":"PASS",fail);
    return json_reply(req,body,200);
}

// Manual diagnostic Modbus read. Nothing is fabricated or archived on failure.
// GET /api/modbus/read?slave=1&function=3&address=0&count=2&baud=9600
static esp_err_t modbus_read_get(httpd_req_t *req) {
    if(scan_running||acquisition_enabled||transmitter_mode||transmitter_client||poll_in_flight)return json_reply(req,"{}",409);
    char q[240];
    if (httpd_req_get_url_query_str(req,q,sizeof(q))!=ESP_OK) return json_reply(req,"{\"error\":\"missing_query\"}",400);
    struct { const char *key; long min,max,value; } p[] = {
        {"slave",1,247,1},{"function",1,4,3},{"address",0,65535,0},
        {"count",1,32,1},{"baud",1200,115200,9600}
    };
    for(unsigned i=0;i<sizeof(p)/sizeof(p[0]);i++) {
        char v[28];
        if(httpd_query_key_value(q,p[i].key,v,sizeof(v))==ESP_OK) {
            char *e=NULL;long n=strtol(v,&e,10);
            if(!e || *e || n<p[i].min || n>p[i].max) return json_reply(req,"{\"error\":\"invalid_query\"}",400);
            p[i].value=n;
        }
    }
    char format[5]="8N2";
    // An explicit format query overrides the saved format for this diagnostic read.
    char fmt_query[12];
    if(httpd_query_key_value(q,"format",fmt_query,sizeof(fmt_query))==ESP_OK){
        if(strcmp(fmt_query,"7N1") && strcmp(fmt_query,"7N2") && strcmp(fmt_query,"7E1") && strcmp(fmt_query,"7O1") && strcmp(fmt_query,"8N1") && strcmp(fmt_query,"8N2") &&
           strcmp(fmt_query,"8E1") && strcmp(fmt_query,"8O1"))return json_reply(req,"{\"error\":\"invalid_format\"}",400);
        memcpy(format,fmt_query,strlen(fmt_query)+1);
    }else{
        char *snapshot=malloc(SETTINGS_CAP);
        if(snapshot){
            taskENTER_CRITICAL(&settings_mux);
            memcpy(snapshot,settings,SETTINGS_CAP);
            taskEXIT_CRITICAL(&settings_mux);
            cJSON *cfg=cJSON_Parse(snapshot);
            const cJSON *v=cfg?cJSON_GetObjectItemCaseSensitive(cfg,"serialFormat"):NULL;
            if(cJSON_IsString(v) && v->valuestring &&
               (!strcmp(v->valuestring,"7N1") || !strcmp(v->valuestring,"7N2") || !strcmp(v->valuestring,"7E1") || !strcmp(v->valuestring,"7O1") || !strcmp(v->valuestring,"8N1") || !strcmp(v->valuestring,"8N2") || !strcmp(v->valuestring,"8E1") || !strcmp(v->valuestring,"8O1")))
                snprintf(format,sizeof(format),"%s",v->valuestring);
            cJSON_Delete(cfg);free(snapshot);
        }
    }
    if(p[2].value+p[3].value>65536) return json_reply(req,"{\"error\":\"register_range\"}",400);
    uint8_t data[64];size_t len=0;
    esp_err_t e=ftdi_modbus_read((uint8_t)p[0].value,(uint8_t)p[1].value,(uint16_t)p[2].value,
                                  (uint16_t)p[3].value,(uint32_t)p[4].value,format,data,sizeof(data),&len);
    if(e!=ESP_OK) {
        char out[200];snprintf(out,sizeof(out),"{\"ok\":false,\"transport\":\"%s\",\"error\":\"%s\"}",ftdi_transport_state(),esp_err_to_name(e));
        return json_reply(req,out,503);
    }
    cJSON *j=cJSON_CreateObject(),*vals=cJSON_CreateArray();
    cJSON_AddBoolToObject(j,"ok",true);cJSON_AddNumberToObject(j,"slave",p[0].value);
    cJSON_AddStringToObject(j,"format",format);
    cJSON_AddNumberToObject(j,"function",p[1].value);cJSON_AddNumberToObject(j,"address",p[2].value);
    if(p[1].value<=2){
        for(unsigned i=0;i<(unsigned)p[3].value;i++)cJSON_AddItemToArray(vals,cJSON_CreateNumber((data[i/8]>>(i%8))&1));
    }else{
        for(size_t i=0;i+1<len;i+=2)cJSON_AddItemToArray(vals,cJSON_CreateNumber(((unsigned)data[i]<<8)|data[i+1]));
    }
    cJSON_AddItemToObject(j,"registers",vals);
    char *s=cJSON_PrintUnformatted(j);cJSON_Delete(j);
    if(!s)return json_reply(req,"{\"error\":\"memory\"}",503);
    esp_err_t ret=json_reply(req,s,200);free(s);return ret;
}
#include "serial_setup.inc"
static esp_err_t ftdi_status_get(httpd_req_t *req) {
    char out[160];
    if(active_hw.enabled)snprintf(out,sizeof(out),"{\"driver\":\"SP3485EEN UART1\",\"state\":\"%s\"}",ftdi_transport_state());
    else snprintf(out,sizeof(out),"{\"driver\":\"FTDI FT232/FT231\",\"vid\":1027,\"pid\":24577,\"state\":\"%s\"}",ftdi_transport_state());
    return json_reply(req,out,200);
}

// POST /api/modbus/write {"id":"configured_register_id","value":raw_int16}
// Does not accept arbitrary addresses: only explicitly writable FC03 16-bit registers.
static esp_err_t modbus_write_post(httpd_req_t *req){
    if(acquisition_enabled||scan_running||transmitter_mode||transmitter_client||poll_in_flight)return json_reply(req,"{\"error\":\"stop_polling_first\"}",409);
    if(req->content_len<2 || req->content_len>512)return json_reply(req,"{\"error\":\"invalid_length\"}",400);
    char body[513]={0};int received=0;
    while(received<req->content_len){int n=httpd_req_recv(req,body+received,req->content_len-received);if(n<=0)return json_reply(req,"{\"error\":\"receive\"}",400);received+=n;}
    cJSON *j=cJSON_Parse(body);cJSON *id=cJSON_GetObjectItem(j,"id"),*raw=cJSON_GetObjectItem(j,"value");
    if(!cJSON_IsString(id)||!cJSON_IsNumber(raw)||!isfinite(raw->valuedouble)||raw->valuedouble!=(double)raw->valueint||raw->valuedouble<(-32768)||raw->valuedouble>65535){cJSON_Delete(j);return json_reply(req,"{\"error\":\"invalid_payload\"}",400);}
    if(strlen(id->valuestring)>=80){cJSON_Delete(j);return json_reply(req,"{\"error\":\"id_too_long\"}",400);}
    char id_copy[80];strcpy(id_copy,id->valuestring);int raw_val=raw->valueint;cJSON_Delete(j);
    char *snapshot=malloc(SETTINGS_CAP);if(!snapshot)return json_reply(req,"{\"error\":\"memory\"}",503);
    taskENTER_CRITICAL(&settings_mux);strcpy(snapshot,settings);taskEXIT_CRITICAL(&settings_mux);
    cJSON *cfg=cJSON_Parse(snapshot);free(snapshot);if(!cfg)return json_reply(req,"{\"error\":\"config\"}",503);
    cJSON *regs=cJSON_GetObjectItem(cfg,"registers"),*baud_item=cJSON_GetObjectItem(cfg,"serialBaud"),*fmt_item=cJSON_GetObjectItem(cfg,"serialFormat");
    uint32_t baud=cJSON_IsNumber(baud_item)?(uint32_t)baud_item->valuedouble:9600;
    const char *format=cJSON_IsString(fmt_item)?fmt_item->valuestring:"8N2";
    char fmt[8];if(strlen(format)>=sizeof(fmt)){cJSON_Delete(cfg);return json_reply(req,"{\"error\":\"format\"}",400);}
    strcpy(fmt,format);
    int slave=0,addr=-1,write_fn=0;bool allowed=false;
    cJSON *reg=NULL;cJSON_ArrayForEach(reg,regs){
        cJSON *rid=cJSON_GetObjectItem(reg,"id");if(!cJSON_IsString(rid)||strcmp(rid->valuestring,id_copy)!=0)continue;
        cJSON *w=cJSON_GetObjectItem(reg,"writable"),*f=cJSON_GetObjectItem(reg,"fc"),*t=cJSON_GetObjectItem(reg,"type"),*sl=cJSON_GetObjectItem(reg,"slave"),*ad=cJSON_GetObjectItem(reg,"addr");
        if(cJSON_IsNumber(f)&&cJSON_IsString(t)&&cJSON_IsNumber(sl)&&cJSON_IsNumber(ad)&& (cJSON_IsTrue(w)||f->valueint==5||f->valueint==6||f->valueint==15||f->valueint==16)){
            int rfc=f->valueint; write_fn=rfc==1?5:(rfc==3?6:rfc);
            if(!((rfc==1||rfc==5||rfc==15)&&!strcmp(t->valuestring,"BOOL")) && !((rfc==3||rfc==6||rfc==16)&&(!strcmp(t->valuestring,"UINT16")||!strcmp(t->valuestring,"INT16"))))break;
            slave=sl->valueint;addr=ad->valueint;
            allowed=slave>=1&&slave<=247&&addr>=0&&addr<=65535&&((!strcmp(t->valuestring,"BOOL")&&(raw_val==0||raw_val==1))||(!strcmp(t->valuestring,"INT16")&&raw_val>=-32768&&raw_val<=32767)||(!strcmp(t->valuestring,"UINT16")&&raw_val>=0&&raw_val<=65535));
        }
        break;
    }
    cJSON_Delete(cfg);
    if(!allowed)return json_reply(req,"{\"error\":\"register_not_writable\"}",403);
    // A second check prevents a write if polling was restarted during validation.
    if(acquisition_enabled||scan_running||transmitter_mode||transmitter_client||poll_in_flight)return json_reply(req,"{\"error\":\"stop_polling_first\"}",409);
    esp_err_t result=ftdi_modbus_write_point((uint8_t)slave,(uint8_t)write_fn,(uint16_t)addr,(uint16_t)raw_val,baud,fmt);
    if(result!=ESP_OK){ESP_LOGW(TAG,"Modbus write failed: slave=%d addr=%d: %s",slave,addr,esp_err_to_name(result));return json_reply(req,"{\"error\":\"modbus_write_failed\"}",502);}
    ESP_LOGI(TAG,"Modbus write acknowledged: slave=%d address=%d",slave,addr);
    return json_reply(req,"{\"ok\":true}",200);
}

// Exclusive raw FTDI <-> Wi-Fi TCP bridge. Only one TCP client at once.
#define BRIDGE_TCP_PORT 1502
#include "driver/gpio.h"
#include "services.inc"
static void bridge_task(void *arg){
 (void)arg;
 int listener=socket(AF_INET,SOCK_STREAM,IPPROTO_IP);
 if(listener<0){ESP_LOGE(TAG,"bridge socket creation failed");vTaskDelete(NULL);return;}
 int reuse=1;setsockopt(listener,SOL_SOCKET,SO_REUSEADDR,&reuse,sizeof(reuse));
 struct sockaddr_in addr={.sin_family=AF_INET,.sin_port=htons(BRIDGE_TCP_PORT),.sin_addr.s_addr=htonl(INADDR_ANY)};
 if(bind(listener,(struct sockaddr*)&addr,sizeof(addr))<0 || listen(listener,1)<0){ESP_LOGE(TAG,"bridge bind/listen failed");close(listener);vTaskDelete(NULL);return;}
 ESP_LOGI(TAG,"raw FTDI bridge TCP port %d",BRIDGE_TCP_PORT);
 while(1){
  fd_set set;FD_ZERO(&set);FD_SET(listener,&set);struct timeval tm={.tv_sec=1,.tv_usec=0};
  if(select(listener+1,&set,NULL,NULL,&tm)<=0)continue;
  int client=accept(listener,NULL,NULL);if(client<0)continue;
  if(!ap_socket(client)||!transmitter_mode || transmitter_client){close(client);continue;}
  transmitter_client=true;
  int no_delay=1;setsockopt(client,IPPROTO_TCP,TCP_NODELAY,&no_delay,sizeof(no_delay));
  struct timeval tx_timeout={.tv_sec=2,.tv_usec=0};setsockopt(client,SOL_SOCKET,SO_SNDTIMEO,&tx_timeout,sizeof(tx_timeout));
  // Client sends 4-byte 'MBR1' followed by baud as LE uint32 and three ASCII serial chars.
  uint8_t hello[11]={0};size_t used=0;
  struct timeval timeout={.tv_sec=3,.tv_usec=0};setsockopt(client,SOL_SOCKET,SO_RCVTIMEO,&timeout,sizeof(timeout));
  while(used<sizeof(hello)) {int n=recv(client,hello+used,sizeof(hello)-used,0);if(n<=0)break;used+=(size_t)n;}
  uint32_t baud=(uint32_t)hello[4]|((uint32_t)hello[5]<<8)|((uint32_t)hello[6]<<16)|((uint32_t)hello[7]<<24);
  char format[4]={0};memcpy(format,hello+8,3);
  bool valid=used==sizeof(hello)&&memcmp(hello,"MBR1",4)==0&&baud>=1200&&baud<=115200;
  if(valid){valid=(format[0]=='7'||format[0]=='8')&&(format[1]=='N'||format[1]=='E'||format[1]=='O')&&(format[2]=='1'||format[2]=='2')&&!(format[1]!='N'&&format[2]!='1');}
  esp_err_t r=valid?ftdi_bridge_begin(baud,format):ESP_ERR_INVALID_ARG;
  if(r!=ESP_OK){send(client,"NO",2,0);transmitter_client=false;close(client);continue;}
  if(send(client,"OK",2,0)!=2){ftdi_bridge_end();transmitter_client=false;close(client);continue;}
  timeout.tv_sec=0;timeout.tv_usec=20000;setsockopt(client,SOL_SOCKET,SO_RCVTIMEO,&timeout,sizeof(timeout));
  uint8_t buf[256];
  while(transmitter_mode){
   int n=recv(client,buf,sizeof(buf),0);
   if(n>0){if(ftdi_bridge_tx(buf,(size_t)n)!=ESP_OK)break;bridge_last_tx_ms=(uint32_t)(esp_timer_get_time()/1000);}
   else if(n==0)break;
   else if(errno!=EAGAIN && errno!=EWOULDBLOCK && errno!=EINTR)break;
   size_t nr=ftdi_bridge_rx(buf,sizeof(buf),10);
   if(nr>0){bridge_last_rx_ms=(uint32_t)(esp_timer_get_time()/1000);size_t out=0;while(out<nr){int sent=send(client,buf+out,nr-out,0);if(sent<=0){out=nr+1;break;}out+=(size_t)sent;}if(out!=nr)break;}
   if(!ftdi_bridge_connected())break;
  }
  ftdi_bridge_end();shutdown(client,SHUT_RDWR);close(client);transmitter_client=false;
 }
}
static esp_err_t mode_get(httpd_req_t *req){return json_reply(req,transmitter_mode?"{\"mode\":\"transmitter\"}":"{\"mode\":\"logger\"}",200);}
static esp_err_t mode_post(httpd_req_t *req){
 if(scan_running)return json_reply(req,"{}",409);
 char body[80]={0};if(req->content_len<=0||req->content_len>=(int)sizeof(body))return json_reply(req,"{\"error\":\"bad_length\"}",400);
 int off=0;while(off<req->content_len){int n=httpd_req_recv(req,body+off,req->content_len-off);if(n<=0)return json_reply(req,"{\"error\":\"recv\"}",400);off+=n;}
 cJSON *j=cJSON_Parse(body);if(!j)return json_reply(req,"{\"error\":\"json\"}",400);
 cJSON *v=cJSON_GetObjectItemCaseSensitive(j,"mode");bool logger=cJSON_IsString(v)&&strcmp(v->valuestring,"logger")==0;
 bool transmitter=cJSON_IsString(v)&&strcmp(v->valuestring,"transmitter")==0;
 cJSON_Delete(j);if(!logger&&!transmitter)return json_reply(req,"{\"error\":\"invalid_mode\"}",400);
 // Switching ownership stops acquisition and releases existing bridge within the RX timeout.
 acquisition_enabled=false;invalidate_plan();poll_task_running=false;transmitter_mode=transmitter;
 return json_reply(req,transmitter?"{\"mode\":\"transmitter\"}":"{\"mode\":\"logger\"}",200);
}
static esp_err_t modbus_diag_get(httpd_req_t *req){
 ftdi_diag_entry_t *entries=calloc(32,sizeof(ftdi_diag_entry_t));
 if(!entries)return json_reply(req,"{\"error\":\"memory\"}",503);
 size_t n=ftdi_diag_snapshot(entries,32);cJSON *root=cJSON_CreateObject(),*arr=cJSON_CreateArray();
 if(!root||!arr){free(entries);cJSON_Delete(root);cJSON_Delete(arr);return json_reply(req,"{\"error\":\"memory\"}",503);}
 uint32_t tx=0,rx=0;ftdi_traffic_counters(&tx,&rx);cJSON_AddNumberToObject(root,"txPackets",tx);cJSON_AddNumberToObject(root,"rxPackets",rx);
 cJSON_AddStringToObject(root,"transport",ftdi_transport_state());
 for(size_t i=0;i<n;i++){const ftdi_diag_entry_t *d=&entries[i];cJSON *o=cJSON_CreateObject();if(!o)break;
 cJSON_AddNumberToObject(o,"seq",d->seq);cJSON_AddNumberToObject(o,"slave",d->slave);cJSON_AddNumberToObject(o,"fc",d->fc);cJSON_AddNumberToObject(o,"addr",d->addr);cJSON_AddNumberToObject(o,"ms",d->duration_ms);
 cJSON_AddStringToObject(o,"result",d->result);cJSON_AddStringToObject(o,"tx",d->tx);cJSON_AddStringToObject(o,"rx",d->rx);cJSON_AddItemToArray(arr,o);}
 free(entries);cJSON_AddItemToObject(root,"entries",arr);char *body=cJSON_PrintUnformatted(root);cJSON_Delete(root);if(!body)return json_reply(req,"{\"error\":\"memory\"}",503);
 esp_err_t result=json_reply(req,body,200);free(body);return result;
}
static esp_err_t modbus_diag_clear_post(httpd_req_t *req){ftdi_diag_clear();return json_reply(req,"{\"ok\":true}",200);}
static void restart_delayed_task(void *arg) {
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(700));
    ESP_LOGW(TAG,"Reboot requested from Web UI");
    // Allow asynchronous log writer to persist the software-restart marker.
    vTaskDelay(pdMS_TO_TICKS(850));
    esp_restart();
}
static esp_err_t restart_post(httpd_req_t *req) {
    if(xTaskCreate(restart_delayed_task,"web_restart",2048,NULL,4,NULL)!=pdPASS)
        return json_reply(req,"{\"error\":\"restart_task_failed\"}",503);
    return json_reply(req,"{\"ok\":true}",200);
}

// Read-only discovery: find communication settings, then search the complete
// 16-bit address space in pages. Splitting exception pages locates valid addresses.
#define SCAN_HITS_MAX 256
typedef struct {uint8_t slave,fc;uint16_t addr,value;uint32_t baud;char fmt[8];} scan_hit_t;
static SemaphoreHandle_t scan_guard;
static volatile bool scan_cancel=false;
static uint32_t scan_done=0,scan_total=0;
static scan_hit_t scan_hits[SCAN_HITS_MAX];
static unsigned scan_hits_n=0;
static uint32_t scan_failures=0;
static char scan_last_problem[112]="—";
static char scan_stage[72]="Ожидание";
typedef struct {uint8_t from,to;uint16_t reg_from,reg_to;uint32_t baud;char fmt[8];unsigned mask,timeout,retries;bool fast,deep;} scan_cfg_t;
static bool deep_scan;
static bool scan_detected[248];
static unsigned scan_retry;
static void scan_record(uint8_t id,uint8_t fc,uint16_t addr,uint16_t val,uint32_t baud,const char *fmt){
 if(scan_guard && xSemaphoreTake(scan_guard,pdMS_TO_TICKS(100))==pdTRUE){
  for(unsigned i=0;i<scan_hits_n;i++){
   scan_hit_t *h=&scan_hits[i];
   if(h->slave==id&&h->fc==fc&&h->addr==addr){xSemaphoreGive(scan_guard);return;}
  }
  if(scan_hits_n<SCAN_HITS_MAX){scan_hit_t *h=&scan_hits[scan_hits_n++];
   *h=(scan_hit_t){.slave=id,.fc=fc,.addr=addr,.value=val,.baud=baud};
   snprintf(h->fmt,sizeof(h->fmt),"%s",fmt);
  }
  xSemaphoreGive(scan_guard);
 }
}
static esp_err_t scan_attempt(uint8_t id,uint8_t fc,uint16_t addr,uint16_t count,uint32_t baud,const char *fmt,uint8_t *buf,size_t *n){
 esp_err_t r=ftdi_modbus_read(id,fc,addr,count,baud,fmt,buf,64,n);
 if(scan_guard&&xSemaphoreTake(scan_guard,pdMS_TO_TICKS(100))==pdTRUE){
  if(r==ESP_OK||r==ESP_ERR_NOT_SUPPORTED)scan_detected[id]=true;
  scan_done++;if(scan_done>scan_total)scan_total=scan_done;
  if(r!=ESP_OK && r!=ESP_ERR_NOT_SUPPORTED){scan_failures++;
   snprintf(scan_last_problem,sizeof(scan_last_problem),"ID%u FC%u 0x%04X %lu %s: %s",(unsigned)id,(unsigned)fc,(unsigned)addr,(unsigned long)baud,fmt,esp_err_to_name(r));}
  xSemaphoreGive(scan_guard);
 }
 return r;
}
static esp_err_t scan_read(uint8_t id,uint8_t fc,uint16_t addr,uint16_t count,uint32_t baud,const char *fmt,uint8_t *buf,size_t *n){
 esp_err_t r=ESP_ERR_TIMEOUT;
 for(unsigned i=0;i<=scan_retry&&!scan_cancel;i++){
  r=scan_attempt(id,fc,addr,count,baud,fmt,buf,n);
  if(r!=ESP_ERR_TIMEOUT&&r!=ESP_ERR_INVALID_CRC)break;
 }
 return r;
}
// Each Modbus request reads at most 32 registers. An exception may mean
// an invalid address in the page, so divide recursively to identify usable ones.
static void scan_region(uint8_t id,uint8_t fc,uint16_t addr,uint16_t count,uint32_t baud,const char *fmt){
 if(scan_cancel||!ftdi_adapter_available()||acquisition_enabled||transmitter_mode)return;
 uint8_t bytes[64]={0};size_t n=0;
 esp_err_t ret=scan_read(id,fc,addr,count,baud,fmt,bytes,&n);
 if(ret==ESP_OK&&n==(size_t)(fc<=2?(count+7)/8:count*2)){
  for(unsigned i=0;i<count&&!scan_cancel;i++){
   uint16_t val=fc<=2?(uint16_t)((bytes[i/8]>>(i%8))&1):(uint16_t)((bytes[i*2]<<8)|bytes[i*2+1]);
   scan_record(id,fc,(uint16_t)(addr+i),val,baud,fmt);
  }
 }else if((ret==ESP_ERR_NOT_SUPPORTED||(deep_scan&&ret==ESP_ERR_TIMEOUT)) && count>1){
  uint16_t first=count/2;
  scan_region(id,fc,addr,first,baud,fmt);
  scan_region(id,fc,(uint16_t)(addr+first),(uint16_t)(count-first),baud,fmt);
 }
}
static void scan_worker(void *arg){
 scan_cfg_t cfg=*(scan_cfg_t*)arg;free(arg);
 memset(scan_detected,0,sizeof(scan_detected));deep_scan=cfg.deep;scan_retry=cfg.retries;ftdi_set_timeout(cfg.timeout);
 const uint32_t bauds_auto[]={9600,19200,38400,4800,2400,1200,57600,115200};
 const char *fmts_auto[]={"8N2","8N1","8E1","8O1","7E1","7O1","7N2"};
 unsigned nb=cfg.baud?1:sizeof(bauds_auto)/sizeof(bauds_auto[0]);
 unsigned nf=strcmp(cfg.fmt,"AUTO")?1:sizeof(fmts_auto)/sizeof(fmts_auto[0]);
 // Exception reply with valid CRC also confirms a live slave: not a valid register.
 const uint16_t probes[]={0,1,100,0x2000,0x7000,0xFFFF};
 scan_total=(uint32_t)(cfg.to-cfg.from+1)*nb*nf*24;
 for(unsigned b=0;b<nb&&!scan_cancel;b++)for(unsigned f=0;f<nf&&!scan_cancel;f++){
  uint32_t baud=cfg.baud?cfg.baud:bauds_auto[b];
  const char *fmt=strcmp(cfg.fmt,"AUTO")?cfg.fmt:fmts_auto[f];
  for(int id=cfg.from;id<=cfg.to&&!scan_cancel;id++){
   if(transmitter_mode||acquisition_enabled||!ftdi_adapter_available()){scan_cancel=true;break;}
   if(scan_detected[id])continue;
   bool found=false;
   // Probe only addresses inside the user-selected register window.
   uint16_t candidates[8];unsigned n_candidates=0;
   candidates[n_candidates++]=cfg.reg_from;
   if(cfg.reg_to!=cfg.reg_from)candidates[n_candidates++]=cfg.reg_to;
   for(unsigned k=0;k<sizeof(probes)/sizeof(probes[0]);k++){
    uint16_t a=probes[k];if(a<cfg.reg_from||a>cfg.reg_to)continue;
    bool duplicate=false;for(unsigned t=0;t<n_candidates;t++)if(candidates[t]==a)duplicate=true;
    if(!duplicate)candidates[n_candidates++]=a;
   }
   for(uint8_t fc=1;fc<=4&&!found&&!scan_cancel;fc++)for(unsigned k=0;k<n_candidates&&!found&&!scan_cancel;k++){
    if(!(cfg.mask&(1u<<(fc-1))))continue;
    uint16_t probe=candidates[k];uint8_t buf[64];size_t n=0;
    esp_err_t r=scan_read(id,fc,probe,1,baud,fmt,buf,&n);
    if(r==ESP_OK && n==(size_t)(fc<=2?1:2)){scan_record(id,fc,probe,fc<=2?(buf[0]&1):(uint16_t)((buf[0]<<8)|buf[1]),baud,fmt);found=true;}
    else if(r==ESP_ERR_NOT_SUPPORTED)found=true;
    vTaskDelay(pdMS_TO_TICKS(5));
   }
   if(scan_cancel||(!found&&!cfg.deep))continue;

   if(cfg.fast)continue;
   ESP_LOGI(TAG,"Modbus slave %d found %lu %s; scanning FC01-FC04 %u..%u",id,(unsigned long)baud,fmt,(unsigned)cfg.reg_from,(unsigned)cfg.reg_to);
   for(uint8_t fc=1;fc<=4&&!scan_cancel;fc++){
    if(!(cfg.mask&(1u<<(fc-1))))continue;
    for(uint32_t address=cfg.reg_from;address<=(uint32_t)cfg.reg_to&&!scan_cancel;address+=32){
     if(acquisition_enabled||transmitter_mode||!ftdi_adapter_available()){scan_cancel=true;break;}
     if(scan_guard&&xSemaphoreTake(scan_guard,pdMS_TO_TICKS(100))==pdTRUE){
      scan_total++;
      snprintf(scan_stage,sizeof(scan_stage),"ID %d / FC%u / 0x%04lX / %lu / %s",id,(unsigned)fc,(unsigned long)address,(unsigned long)baud,fmt);
      xSemaphoreGive(scan_guard);
     }
     uint16_t block=(uint16_t)(((uint32_t)cfg.reg_to-address+1U)<32U?((uint32_t)cfg.reg_to-address+1U):32U);
     scan_region(id,fc,(uint16_t)address,block,baud,fmt);
     vTaskDelay(pdMS_TO_TICKS(5));
    }
   }
   // Once a slave has replied at this port setting, don't rescan it under
   // unrelated settings and potentially misinterpret line noise as a response.
  }
 }
 if(scan_guard&&xSemaphoreTake(scan_guard,portMAX_DELAY)==pdTRUE){
  snprintf(scan_stage,sizeof(scan_stage),"%s",scan_cancel?"Остановлено":"Завершено");
  scan_total=scan_done;scan_running=false;xSemaphoreGive(scan_guard);
 }
 vTaskDelete(NULL);
}
static esp_err_t scan_start_post(httpd_req_t *req) {
    if(transmitter_mode||transmitter_client||acquisition_enabled||poll_in_flight)return json_reply(req,"{\"error\":\"stop_polling_or_transmitter_first\"}",503);
    if(!clock_set)return json_reply(req,"{\"error\":\"clock_not_set\"}",409);
    if(!ftdi_adapter_available())return json_reply(req,"{\"error\":\"ftdi_unavailable\"}",503);
    if(req->content_len<2 || req->content_len>256)return json_reply(req,"{\"error\":\"bad_request\"}",400);
    char body[257];int pos=0;
    while(pos<req->content_len){int got=httpd_req_recv(req,body+pos,req->content_len-pos);if(got<=0)return json_reply(req,"{\"error\":\"receive\"}",400);pos+=got;}
    body[pos]=0;
    cJSON *j=cJSON_Parse(body);
    cJSON *from=j?cJSON_GetObjectItem(j,"from"):NULL,*to=j?cJSON_GetObjectItem(j,"to"):NULL;
    cJSON *baud=j?cJSON_GetObjectItem(j,"baud"):NULL,*fmt=j?cJSON_GetObjectItem(j,"format"):NULL;
    cJSON *reg_start=j?cJSON_GetObjectItem(j,"regFrom"):NULL,*reg_end=j?cJSON_GetObjectItem(j,"regTo"):NULL;
    int a=cJSON_IsNumber(from)?from->valueint:0,z=cJSON_IsNumber(to)?to->valueint:0;
    int r_start=cJSON_IsNumber(reg_start)?reg_start->valueint:-1,r_end=cJSON_IsNumber(reg_end)?reg_end->valueint:-1;
    unsigned long speed=cJSON_IsNumber(baud)?(unsigned long)baud->valuedouble:0;
    const char *line=cJSON_IsString(fmt)?fmt->valuestring:"";
    if(a<1||z>247||a>z||z-a>49||!cJSON_IsNumber(reg_start)||!cJSON_IsNumber(reg_end)||
       reg_start->valuedouble!=(double)r_start||reg_end->valuedouble!=(double)r_end||r_start<0||r_end>65535||r_start>r_end||(speed!=0&&speed!=1200&&speed!=2400&&speed!=4800&&speed!=9600&&speed!=19200&&speed!=38400&&speed!=57600&&speed!=115200)||
       (strcmp(line,"AUTO")&&strcmp(line,"8N1")&&strcmp(line,"8N2")&&strcmp(line,"8E1")&&strcmp(line,"8O1")&&strcmp(line,"7E1")&&strcmp(line,"7O1")&&strcmp(line,"7N2"))){cJSON_Delete(j);return json_reply(req,"{\"error\":\"invalid_scan_range_or_format\"}",400);}
    bool fast=cJSON_IsTrue(cJSON_GetObjectItem(j,"fast")),deep=cJSON_IsTrue(cJSON_GetObjectItem(j,"deep"));
    unsigned mask=fmin(15,fmax(1,number_or(j,"mask",15))),timeout=fmin(5000,fmax(100,number_or(j,"timeout",1200)));
    unsigned retries=fmin(3,fmax(0,number_or(j,"retries",0)));
    char format_copy[8];
    snprintf(format_copy,sizeof(format_copy),"%s",line);
    cJSON_Delete(j);
    if(!scan_guard||xSemaphoreTake(scan_guard,pdMS_TO_TICKS(200))!=pdTRUE)return json_reply(req,"{\"error\":\"busy\"}",503);
    if(scan_running){xSemaphoreGive(scan_guard);return json_reply(req,"{\"error\":\"already_running\"}",503);}
    scan_cfg_t *cfg=calloc(1,sizeof(*cfg));
    if(!cfg){xSemaphoreGive(scan_guard);return json_reply(req,"{\"error\":\"memory\"}",503);}
    cfg->fast=fast;cfg->deep=deep;cfg->mask=mask;cfg->timeout=timeout;cfg->retries=retries;
    cfg->from=a;cfg->to=z;cfg->reg_from=(uint16_t)r_start;cfg->reg_to=(uint16_t)r_end;cfg->baud=speed;snprintf(cfg->fmt,sizeof(cfg->fmt),"%s",format_copy);
    scan_running=true;scan_cancel=false;scan_done=scan_total=0;scan_hits_n=0;scan_failures=0;snprintf(scan_last_problem,sizeof(scan_last_problem),"—");
    snprintf(scan_stage,sizeof(scan_stage),"Сканирование");
    if(xTaskCreate(scan_worker,"modbus_scan",8192,cfg,2,NULL)!=pdPASS){free(cfg);scan_running=false;xSemaphoreGive(scan_guard);return json_reply(req,"{\"error\":\"task_failed\"}",503);}
    xSemaphoreGive(scan_guard);
    ESP_LOGI(TAG,"Modbus scan started IDs %d-%d registers %d-%d speed=%lu format=%s",a,z,r_start,r_end,speed,format_copy);
    return json_reply(req,"{\"ok\":true}",200);
}
static esp_err_t scan_stop_post(httpd_req_t *req){scan_cancel=true;return json_reply(req,"{\"ok\":true}",200);}
static esp_err_t scan_status_get(httpd_req_t *req){
    if(!scan_guard||xSemaphoreTake(scan_guard,pdMS_TO_TICKS(300))!=pdTRUE)return json_reply(req,"{\"error\":\"busy\"}",503);
    cJSON *j=cJSON_CreateObject(),*hits=cJSON_CreateArray();
    if(!j||!hits){cJSON_Delete(j);cJSON_Delete(hits);xSemaphoreGive(scan_guard);return json_reply(req,"{\"error\":\"memory\"}",503);}
    cJSON *found=cJSON_CreateArray();
    for(unsigned id=1;id<=247;id++)if(scan_detected[id])cJSON_AddItemToArray(found,cJSON_CreateNumber(id));
    cJSON_AddItemToObject(j,"detected",found);
    cJSON_AddBoolToObject(j,"running",scan_running);cJSON_AddNumberToObject(j,"done",scan_done);
    cJSON_AddNumberToObject(j,"total",scan_total);cJSON_AddStringToObject(j,"stage",scan_stage);cJSON_AddNumberToObject(j,"failures",scan_failures);cJSON_AddStringToObject(j,"lastProblem",scan_last_problem);
    for(unsigned i=0;i<scan_hits_n;i++){
        scan_hit_t *h=&scan_hits[i];cJSON *o=cJSON_CreateObject();
        if(!o)continue;
        cJSON_AddNumberToObject(o,"slave",h->slave);cJSON_AddNumberToObject(o,"baud",h->baud);
        cJSON_AddStringToObject(o,"format",h->fmt);cJSON_AddNumberToObject(o,"function",h->fc);
        cJSON_AddNumberToObject(o,"address",h->addr);cJSON_AddNumberToObject(o,"raw",h->value);
        cJSON_AddItemToArray(hits,o);
    }
    cJSON_AddItemToObject(j,"hits",hits);xSemaphoreGive(scan_guard);
    char *out=cJSON_PrintUnformatted(j);cJSON_Delete(j);
    if(!out)return json_reply(req,"{\"error\":\"memory\"}",503);
    esp_err_t result=json_reply(req,out,200);free(out);return result;
}
// Explicit first-use initialization only. Never format on a failed mount.
static esp_err_t initialize_storage(httpd_req_t *req){
 char body[16]={0};
 if(gpio_get_level(GPIO_NUM_0)||internal_ready||acquisition_enabled||req->content_len!=10||httpd_req_recv(req,body,10)!=10||strcmp(body,"INITIALIZE"))
    return json_reply(req,"{}",409);
 if(xSemaphoreTake(archive_guard,pdMS_TO_TICKS(500))!=pdTRUE)return json_reply(req,"{}",503);
 if(esp_spiffs_format("archive")==ESP_OK)internal_archive_init();
 xSemaphoreGive(archive_guard);
 return json_reply(req,"{}",internal_ready?200:503);
}
static esp_err_t web_ping(httpd_req_t *req) {
    httpd_resp_set_type(req,"text/plain; charset=utf-8");
    httpd_resp_set_hdr(req,"Cache-Control","no-store");
    return httpd_resp_sendstr(req,"Modbus Logger " FW_VERSION " OK");
}
static void web_start(void) {
    httpd_config_t cfg=HTTPD_DEFAULT_CONFIG();cfg.max_uri_handlers=40;cfg.stack_size=12288;cfg.max_open_sockets=6;
    httpd_handle_t h=NULL;
    cfg.lru_purge_enable=true;
    cfg.server_port=80;
    ESP_ERROR_CHECK(httpd_start(&h,&cfg));
    httpd_uri_t routes[]={
        {.uri="/api/serial-hw",.method=HTTP_GET,.handler=serial_setup_get},
        {.uri="/api/serial-hw",.method=HTTP_POST,.handler=serial_setup_post},
        {.uri="/ping",.method=HTTP_GET,.handler=web_ping},
        {.uri="/api/event",.method=HTTP_GET,.handler=event_get},
        {.uri="/api/event/reset",.method=HTTP_POST,.handler=event_reset},
#ifdef CONFIG_LOGGER_OTA
        {.uri="/api/ota",.method=HTTP_POST,.handler=ota_post},
        {.uri="/api/confirm",.method=HTTP_POST,.handler=confirm_post},
#endif
        {.uri="/api/initialize",.method=HTTP_POST,.handler=initialize_storage},
        {.uri="/",.method=HTTP_GET,.handler=index_get},
        {.uri="/api/settings",.method=HTTP_GET,.handler=settings_get},
        {.uri="/api/mode",.method=HTTP_GET,.handler=mode_get},
        {.uri="/api/mode",.method=HTTP_POST,.handler=mode_post},
        {.uri="/api/settings",.method=HTTP_POST,.handler=settings_post},
        {.uri="/api/time",.method=HTTP_POST,.handler=time_post},
        {.uri="/api/status",.method=HTTP_GET,.handler=status_get},
        {.uri="/api/restart",.method=HTTP_POST,.handler=restart_post},
        {.uri="/api/modbus/scan/start",.method=HTTP_POST,.handler=scan_start_post},
        {.uri="/api/modbus/scan/stop",.method=HTTP_POST,.handler=scan_stop_post},
        {.uri="/api/modbus/scan/status",.method=HTTP_GET,.handler=scan_status_get},
        {.uri="/api/modbus/selftest",.method=HTTP_GET,.handler=modbus_selftest_get},
        {.uri="/api/modbus/read",.method=HTTP_GET,.handler=modbus_read_get},
        {.uri="/api/modbus/live",.method=HTTP_GET,.handler=modbus_live_get},
        {.uri="/api/modbus/diagnostics",.method=HTTP_GET,.handler=modbus_diag_get},
        {.uri="/api/modbus/diagnostics/clear",.method=HTTP_POST,.handler=modbus_diag_clear_post},
        {.uri="/api/modbus/control",.method=HTTP_POST,.handler=modbus_control_post},
        {.uri="/api/modbus/write",.method=HTTP_POST,.handler=modbus_write_post},
        {.uri="/api/ftdi/status",.method=HTTP_GET,.handler=ftdi_status_get},
        {.uri="/api/usb/files",.method=HTTP_GET,.handler=archive_files_get},
        {.uri="/api/archive/files",.method=HTTP_GET,.handler=archive_files_get},
        {.uri="/api/archive/download",.method=HTTP_GET,.handler=archive_download_get},
        {.uri="/api/archive/manage",.method=HTTP_POST,.handler=archive_manage_post},
        {.uri="/api/usb/log",.method=HTTP_GET,.handler=diag_log_get},
        {.uri="/api/system/log",.method=HTTP_GET,.handler=system_log_download_get},
        {.uri="/api/usb/download",.method=HTTP_GET,.handler=archive_download_get},
    };
    for(size_t i=0;i<sizeof(routes)/sizeof(routes[0]);i++)ESP_ERROR_CHECK(httpd_register_uri_handler(h,&routes[i]));
    ESP_LOGI(TAG,"HTTP ready on 192.168.4.1:80, GET /ping");
}
static void log_ap_client(void *arg,esp_event_base_t base,int32_t id,void *data){
    (void)arg;(void)base;(void)data;
    if(id==WIFI_EVENT_AP_STACONNECTED)ESP_LOGI(TAG,"Wi-Fi AP client connected");
    if(id==WIFI_EVENT_AP_STADISCONNECTED)ESP_LOGI(TAG,"Wi-Fi AP client disconnected");
}
static void wifi_start(void) {
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_ap();
    wifi_init_config_t init=WIFI_INIT_CONFIG_DEFAULT();ESP_ERROR_CHECK(esp_wifi_init(&init));
    wifi_config_t ap={0};
    uint8_t ap_mac[6] = {0};
    ESP_ERROR_CHECK(esp_wifi_get_mac(WIFI_IF_AP, ap_mac));
    char ap_ssid[sizeof(ap.ap.ssid)];
    snprintf(ap_ssid, sizeof(ap_ssid), "%s-%02X", AP_SSID_PREFIX, ap_mac[5]);
    strncpy((char*)ap.ap.ssid, ap_ssid, sizeof(ap.ap.ssid)-1);
    strncpy((char*)ap.ap.password, AP_PASSWORD, sizeof(ap.ap.password)-1);
    ap.ap.ssid_len = strlen(ap_ssid);
    ap.ap.channel=6;ap.ap.max_connection=4;ap.ap.authmode=WIFI_AUTH_WPA2_PSK;
    ESP_LOGI(TAG, "Wi-Fi AP SSID: %s", ap_ssid);
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP,&ap));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT,ESP_EVENT_ANY_ID,log_ap_client,NULL));
    ESP_ERROR_CHECK(esp_wifi_start());
}
void app_main(void) {
#ifndef CONFIG_SPIRAM
    // Control image only. Never attempt to run the logger without its buffers.
    for (;;) {
        ESP_LOGW(TAG,"DIAG %s NO_PSRAM ALIVE uptime_ms=%lld",FW_VERSION,(long long)(esp_timer_get_time()/1000));
        vTaskDelay(pdMS_TO_TICKS(2000));
    }
#endif
    ESP_LOGI(TAG,"LOGGER %s APP_MAIN PSRAM free=%u",FW_VERSION,(unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    live=heap_caps_calloc(LIVE_MAX,sizeof(*live),MALLOC_CAP_SPIRAM);
    csv_copy=heap_caps_calloc(LIVE_MAX,sizeof(*live),MALLOC_CAP_SPIRAM);
    web_copy=heap_caps_calloc(LIVE_MAX,sizeof(*live),MALLOC_CAP_SPIRAM);
    rows=heap_caps_calloc(LIVE_MAX,sizeof(*rows),MALLOC_CAP_SPIRAM);
    plan=heap_caps_calloc(1,sizeof(*plan),MALLOC_CAP_SPIRAM);
    ESP_ERROR_CHECK(live&&csv_copy&&web_copy&&rows&&plan?ESP_OK:ESP_ERR_NO_MEM);
    scan_guard=xSemaphoreCreateMutex();
    diag_install();
    char boot_event[SYSLOG_RECORD_LEN];
    snprintf(boot_event,sizeof(boot_event),"BOOT firmware=%s reset_reason=%s(%d) free_heap=%" PRIu32,
             FW_VERSION,reset_reason_label(esp_reset_reason()),(int)esp_reset_reason(),
             (uint32_t)esp_get_free_heap_size());
    syslog_enqueue(boot_event);
    ESP_LOGI(TAG,"Modbus codec self-test %s",mb_selftest()==0?"PASS":"FAIL");
    esp_err_t r=nvs_flash_init();
    if(r==ESP_ERR_NVS_NO_FREE_PAGES || r==ESP_ERR_NVS_NEW_VERSION_FOUND){ESP_LOGE(TAG,"NVS recovery required; configuration preserved");}
    ESP_ERROR_CHECK(r);
    nvs_handle_t h;
    if(nvs_open("logger",NVS_READONLY,&h)==ESP_OK){
        size_t n = sizeof(settings);
        esp_err_t e = nvs_get_blob(h,"cfg_blob",settings,&n);
        if(e == ESP_ERR_NVS_NOT_FOUND) {
            // Migrate old v0.1 string settings when possible.
            n=sizeof(settings);
            e=nvs_get_str(h,"settings",settings,&n);
            if(e==ESP_OK) ESP_LOGI(TAG,"Loaded legacy NVS settings");
        }
        if(e==ESP_OK && n>0 && n<=sizeof(settings) && settings[n-1]=='\0') {
            ESP_LOGI(TAG,"Loaded settings from NVS: %u bytes",(unsigned)n);
        } else {
            ESP_LOGW(TAG,"No valid saved settings (%s), using defaults",esp_err_to_name(e));
            strcpy(settings,"{\"schema\":1,\"pollMs\":1000,\"logMs\":1000,\"retentionDays\":30,\"retentionMB\":3,\"storage\":\"internal\",\"registers\":[],\"devices\":[],\"templates\":[],\"chartProfiles\":[],\"chartSeconds\":300,\"chartRefreshSeconds\":1}");
        }
        nvs_close(h);
    }
    archive_guard=xSemaphoreCreateMutex();live_guard=xSemaphoreCreateMutex();
    ESP_ERROR_CHECK(live_guard&&archive_guard&&scan_guard?ESP_OK:ESP_ERR_NO_MEM);
    rec=heap_caps_calloc(1,sizeof(*rec),MALLOC_CAP_SPIRAM);
    if(rec&&xTaskCreate(recorder_task,"event_record",8192,NULL,2,NULL)!=pdPASS){free(rec);rec=NULL;}
    rgb_led_init();
    internal_archive_init();
    if(syslog_queue && xTaskCreate(system_log_task,"system_log",6144,NULL,2,NULL)!=pdPASS)
        ESP_LOGE(TAG,"Persistent system log task creation failed");
    gpio_set_direction(GPIO_NUM_0,GPIO_MODE_INPUT);
    gpio_set_pull_mode(GPIO_NUM_0,GPIO_PULLUP_ONLY);
    load_serial_hw(); usb_init(); ftdi_transport_init(active_hw); wifi_start();web_start();
    if(xTaskCreate(bridge_task,"ftdi_bridge",8192,NULL,3,NULL)!=pdPASS)ESP_LOGE(TAG,"TCP bridge task failed");
    if(live_guard && xTaskCreate(modbus_poll_task,"rtu_poll",12288,NULL,3,&poll_handle)!=pdPASS)ESP_LOGE(TAG,"Modbus poll task creation failed");
    // Keep headroom for filesystem / stdio and check task creation.
    if(xTaskCreate(modbus_csv_task,"modbus_csv",8192,NULL,2,&csv_handle)!=pdPASS)ESP_LOGE(TAG,"Measurement CSV task creation failed");
    ESP_LOGI(TAG,"Firmware version: %s",FW_VERSION);
    ESP_LOGW(TAG,"Modbus polling ready (stopped until started in web UI)");
    ESP_LOGI(TAG,"Open http://192.168.4.1/ after connecting to the Modbus-Logger-XX Wi-Fi network");
}
