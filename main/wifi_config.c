#include "wifi_config.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "board_oled.h"
#include "cJSON.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "sdkconfig.h"

static const char *TAG = "wifi_config";

#define NVS_NS           "agent_cfg"
#define KEY_SSID         "wifi_ssid"
#define KEY_PASS         "wifi_pass"
#define KEY_DS_TOKEN     "ds_token"
#define KEY_WIFI_CLEARED "wifi_cleared"
#define KEY_DS_REQUIRED  "ds_required"
#define DNS_PORT         53

static volatile bool s_reboot_requested = false;
static volatile bool s_dns_running = false;
static int s_dns_sock = -1;
static char s_ap_ssid[24] = "XLXL-0000";
static bool s_require_ds_token = false;

static void trim_whitespace(char *str)
{
    if (!str) {
        return;
    }
    char *start = str;
    while (*start && isspace((unsigned char)*start)) {
        start++;
    }
    if (start != str) {
        memmove(str, start, strlen(start) + 1);
    }
    size_t len = strlen(str);
    while (len > 0 && isspace((unsigned char)str[len - 1])) {
        str[--len] = '\0';
    }
}

bool wifi_config_load_wifi(char *ssid, size_t ssid_sz, char *pass, size_t pass_sz, bool *from_nvs_out)
{
    if (!ssid || ssid_sz == 0 || !pass || pass_sz == 0) {
        return false;
    }
    ssid[0] = '\0';
    pass[0] = '\0';
    if (from_nvs_out) {
        *from_nvs_out = false;
    }

    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        uint8_t cleared = 0;
        if (nvs_get_u8(h, KEY_WIFI_CLEARED, &cleared) == ESP_OK && cleared != 0) {
            nvs_close(h);
            return false;
        }
        size_t len = ssid_sz;
        if (nvs_get_str(h, KEY_SSID, ssid, &len) == ESP_OK && ssid[0] != '\0') {
            size_t plen = pass_sz;
            if (nvs_get_str(h, KEY_PASS, pass, &plen) != ESP_OK) {
                pass[0] = '\0';
            }
            nvs_close(h);
            if (from_nvs_out) {
                *from_nvs_out = true;
            }
            return true;
        }
        nvs_close(h);
    }

    strncpy(ssid, CONFIG_AGENT_WIFI_SSID, ssid_sz - 1);
    ssid[ssid_sz - 1] = '\0';
    strncpy(pass, CONFIG_AGENT_WIFI_PASSWORD, pass_sz - 1);
    pass[pass_sz - 1] = '\0';
    return ssid[0] != '\0';
}

bool wifi_config_load_deepseek_token(char *token, size_t token_sz)
{
    if (!token || token_sz == 0) {
        return false;
    }
    token[0] = '\0';

    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    size_t len = token_sz;
    esp_err_t err = nvs_get_str(h, KEY_DS_TOKEN, token, &len);
    nvs_close(h);
    if (err != ESP_OK || token[0] == '\0') {
        token[0] = '\0';
        return false;
    }
    return true;
}

bool wifi_config_has_deepseek_token(void)
{
    char tmp[192];
    return wifi_config_load_deepseek_token(tmp, sizeof(tmp));
}

bool wifi_config_is_deepseek_required(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    uint8_t req = 0;
    esp_err_t err = nvs_get_u8(h, KEY_DS_REQUIRED, &req);
    nvs_close(h);
    return (err == ESP_OK && req != 0);
}

esp_err_t wifi_config_save_wifi(const char *ssid, const char *pass)
{
    if (!ssid || ssid[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_str(h, KEY_SSID, ssid);
    if (err == ESP_OK) {
        err = nvs_set_str(h, KEY_PASS, pass ? pass : "");
    }
    if (err == ESP_OK) {
        esp_err_t e2 = nvs_erase_key(h, KEY_WIFI_CLEARED);
        if (e2 != ESP_OK && e2 != ESP_ERR_NVS_NOT_FOUND) {
            err = e2;
        }
    }
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

esp_err_t wifi_config_save_deepseek_token(const char *token)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    if (!token || token[0] == '\0') {
        err = nvs_erase_key(h, KEY_DS_TOKEN);
        if (err == ESP_ERR_NVS_NOT_FOUND) {
            err = ESP_OK;
        }
    } else {
        err = nvs_set_str(h, KEY_DS_TOKEN, token);
        if (err == ESP_OK) {
            esp_err_t e2 = nvs_erase_key(h, KEY_DS_REQUIRED);
            if (e2 != ESP_OK && e2 != ESP_ERR_NVS_NOT_FOUND) {
                err = e2;
            }
        }
    }
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

esp_err_t wifi_config_reset_wifi_only(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    esp_err_t e1 = nvs_erase_key(h, KEY_SSID);
    esp_err_t e2 = nvs_erase_key(h, KEY_PASS);
    esp_err_t e3 = nvs_erase_key(h, KEY_DS_REQUIRED);
    if ((e1 != ESP_OK && e1 != ESP_ERR_NVS_NOT_FOUND) ||
        (e2 != ESP_OK && e2 != ESP_ERR_NVS_NOT_FOUND) ||
        (e3 != ESP_OK && e3 != ESP_ERR_NVS_NOT_FOUND)) {
        nvs_close(h);
        return ESP_FAIL;
    }
    err = nvs_set_u8(h, KEY_WIFI_CLEARED, 1);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

esp_err_t wifi_config_reset_all_for_portal(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    esp_err_t e1 = nvs_erase_key(h, KEY_SSID);
    esp_err_t e2 = nvs_erase_key(h, KEY_PASS);
    esp_err_t e3 = nvs_erase_key(h, KEY_DS_TOKEN);
    if ((e1 != ESP_OK && e1 != ESP_ERR_NVS_NOT_FOUND) ||
        (e2 != ESP_OK && e2 != ESP_ERR_NVS_NOT_FOUND) ||
        (e3 != ESP_OK && e3 != ESP_ERR_NVS_NOT_FOUND)) {
        nvs_close(h);
        return ESP_FAIL;
    }
    err = nvs_set_u8(h, KEY_WIFI_CLEARED, 1);
    if (err == ESP_OK) {
        err = nvs_set_u8(h, KEY_DS_REQUIRED, 1);
    }
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

esp_err_t wifi_config_clear_all(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return (err == ESP_ERR_NVS_NOT_FOUND) ? ESP_OK : err;
    }
    err = nvs_erase_all(h);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

static void dns_server_task(void *arg)
{
    (void)arg;
    struct sockaddr_in server_addr = {
        .sin_family = AF_INET,
        .sin_addr.s_addr = htonl(INADDR_ANY),
        .sin_port = htons(DNS_PORT),
    };

    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        ESP_LOGE(TAG, "DNS socket create failed");
        vTaskDelete(NULL);
        return;
    }

    int opt = 1;
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct timeval tv = { .tv_sec = 0, .tv_usec = 500000 };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    if (bind(sock, (struct sockaddr *)&server_addr, sizeof(server_addr)) < 0) {
        ESP_LOGE(TAG, "DNS bind failed");
        close(sock);
        vTaskDelete(NULL);
        return;
    }

    s_dns_sock = sock;
    uint8_t buf[512];
    struct sockaddr_in client_addr;
    socklen_t client_len = sizeof(client_addr);

    while (s_dns_running) {
        int len = recvfrom(sock, buf, sizeof(buf) - 16, 0,
                           (struct sockaddr *)&client_addr, &client_len);
        if (len < 12) {
            continue;
        }
        if ((buf[2] & 0x80) != 0) {
            continue;
        }

        int idx = 12;
        while (idx < len && buf[idx] != 0) {
            uint8_t label_len = buf[idx];
            if (label_len > 63) {
                idx = len;
                break;
            }
            idx += 1 + (int)label_len;
        }
        if (idx + 5 > len || buf[idx] != 0) {
            continue;
        }
        int q_end = idx + 5;

        buf[2] = (uint8_t)((buf[2] & 0x78) | 0x84);
        buf[3] = 0x00;
        buf[4] = 0x00;
        buf[5] = 0x01;
        buf[6] = 0x00;
        buf[7] = 0x01;
        buf[8] = 0x00;
        buf[9] = 0x00;
        buf[10] = 0x00;
        buf[11] = 0x00;

        static const uint8_t ans[16] = {
            0xC0, 0x0C,
            0x00, 0x01,
            0x00, 0x01,
            0x00, 0x00, 0x00, 0x3C,
            0x00, 0x04,
            192, 168, 4, 1
        };
        memcpy(buf + q_end, ans, sizeof(ans));
        sendto(sock, buf, (size_t)(q_end + 16), 0,
               (struct sockaddr *)&client_addr, client_len);
    }

    s_dns_sock = -1;
    close(sock);
    vTaskDelete(NULL);
}

static const char PORTAL_HTML[] =
"<!DOCTYPE html><html lang='zh-CN'><head><meta charset='UTF-8'>"
"<meta name='viewport' content='width=device-width,initial-scale=1'>"
"<title>ESP32-S3 配网与 DeepSeek Key 配置</title>"
"<style>"
"body{font-family:system-ui,-apple-system,sans-serif;background:#0f172a;color:#e2e8f0;margin:0;padding:16px}"
".card{max-width:440px;margin:16px auto;background:#1e293b;border-radius:14px;padding:20px;box-shadow:0 8px 24px rgba(0,0,0,.35)}"
"h2{margin:0 0 6px;font-size:20px;color:#38bdf8}.sub{font-size:13px;color:#94a3b8;margin-bottom:16px}"
"label{display:block;font-size:13px;margin:12px 0 6px;color:#cbd5e1}"
"input{width:100%;box-sizing:border-box;padding:10px 12px;border-radius:8px;border:1px solid #334155;background:#0f172a;color:#f8fafc;font-size:15px}"
"button{width:100%;padding:11px;border:0;border-radius:8px;font-size:15px;font-weight:600;cursor:pointer;margin-top:14px}"
".btn-p{background:#0284c7;color:#fff}.btn-s{background:#334155;color:#e2e8f0;margin-top:8px;font-size:13px;padding:8px}"
".aps{max-height:150px;overflow-y:auto;margin-top:8px;border:1px solid #334155;border-radius:8px;background:#0f172a}"
".ap{display:flex;justify-content:space-between;padding:8px 10px;border-bottom:1px solid #1e293b;cursor:pointer;font-size:14px}"
".ap:hover{background:#1e293b}.badge{font-size:12px;color:#38bdf8}.req{color:#f87171}.msg{margin-top:12px;font-size:14px;color:#4ade80;min-height:20px}"
".err{color:#f87171}"
"</style></head><body><div class='card'>"
"<h2>ESP32-S3 语音助手配网</h2>"
"<div class='sub' id='meta'>正在读取设备状态...</div>"
"<button class='btn-s' type='button' onclick='scanWifi()'>扫描附近 Wi-Fi</button>"
"<div class='aps' id='aps'><div class='ap'>点击上方按钮扫描 Wi-Fi</div></div>"
"<form onsubmit='return saveCfg(event)'>"
"<label>Wi-Fi 名称 (SSID)</label><input id='ssid' required maxlength='32' placeholder='输入或点击上方 Wi-Fi 填充'>"
"<label>Wi-Fi 密码 (无密码可留空)</label><input id='pass' type='password' maxlength='64' placeholder='输入 Wi-Fi 密码'>"
"<label>DeepSeek API Key <span class='badge' id='dsState'></span></label>"
"<input id='ds' type='password' maxlength='190' placeholder='请输入 DeepSeek API Key'>"
"<button class='btn-p' type='submit'>保存并重启</button>"
"</form><div class='msg' id='msg'></div></div>"
"<script>"
"window._reqDs=false;"
"async function loadInfo(){try{let r=await fetch('/info');let j=await r.json();"
"window._reqDs=!!j.require_ds_token;"
"document.getElementById('meta').textContent='热点: '+j.ap_ssid+(j.saved_ssid?' | 当前SSID: '+j.saved_ssid:'');"
"let st=document.getElementById('dsState'),inp=document.getElementById('ds');"
"if(window._reqDs){st.className='badge req';st.textContent='(必填：已重置，必须配置 DeepSeek Key)';"
"inp.required=true;inp.placeholder='必填：请输入 DeepSeek API Key (sk-...)';}"
"else if(j.has_ds_token){st.className='badge';st.textContent='(已保存，留空沿用旧 Key，输入新值将替换)';"
"inp.required=false;inp.placeholder='留空沿用已保存的 DeepSeek Key，输入新值则替换';}"
"else{st.className='badge';st.textContent='(可选，留空则不保存)';"
"inp.required=false;inp.placeholder='可选：输入 DeepSeek API Key，留空则不保存';}"
"if(j.saved_ssid&&!document.getElementById('ssid').value)document.getElementById('ssid').value=j.saved_ssid;}catch(e){}}"
"async function scanWifi(){let el=document.getElementById('aps');el.innerHTML='<div class=ap>扫描中...</div>';"
"try{let r=await fetch('/scan');let list=await r.json();"
"if(!list.length){el.innerHTML='<div class=ap>未扫到 Wi-Fi</div>';return;}"
"el.innerHTML='';list.forEach(a=>{let d=document.createElement('div');d.className='ap';"
"let s1=document.createElement('span');s1.textContent=a.ssid;"
"let s2=document.createElement('span');s2.textContent=a.rssi+' dBm'+(a.auth?' 🔒':'');"
"d.appendChild(s1);d.appendChild(s2);d.onclick=()=>{document.getElementById('ssid').value=a.ssid;};el.appendChild(d);});"
"}catch(e){el.innerHTML='<div class=ap>扫描失败</div>';}}"
"async function saveCfg(ev){ev.preventDefault();let m=document.getElementById('msg');m.className='msg';m.textContent='保存中...';"
"let payload={ssid:document.getElementById('ssid').value.trim(),password:document.getElementById('pass').value,ds_token:document.getElementById('ds').value.trim()};"
"if(!payload.ssid){m.className='msg err';m.textContent='请输入 Wi-Fi 名称';return false;}"
"if(window._reqDs&&!payload.ds_token){m.className='msg err';m.textContent='重置后必须输入 DeepSeek API Key';return false;}"
"try{let r=await fetch('/save',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify(payload)});"
"let j=await r.json();if(j.ok){m.textContent='保存成功'+(j.ds_saved?' (已更新 DeepSeek Key)':'')+'，设备即将重启...';}"
"else{m.className='msg err';m.textContent=j.error||'保存失败';}}"
"catch(e){m.className='msg err';m.textContent='请求失败: '+e;}return false;}"
"loadInfo();"
"</script></body></html>";

static esp_err_t handle_root_get(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, PORTAL_HTML);
}

static esp_err_t handle_info_get(httpd_req_t *req)
{
    char ssid[33] = {0};
    char pass[65] = {0};
    bool from_nvs = false;
    wifi_config_load_wifi(ssid, sizeof(ssid), pass, sizeof(pass), &from_nvs);

    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "ap_ssid", s_ap_ssid);
    cJSON_AddStringToObject(root, "saved_ssid", ssid);
    cJSON_AddBoolToObject(root, "from_nvs", from_nvs);
    cJSON_AddBoolToObject(root, "has_ds_token", wifi_config_has_deepseek_token());
    cJSON_AddBoolToObject(root, "require_ds_token", s_require_ds_token);

    char *json_str = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!json_str) {
        return httpd_resp_send_500(req);
    }
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_sendstr(req, json_str);
    free(json_str);
    return err;
}

static int cmp_ap_rssi_desc(const void *a, const void *b)
{
    const wifi_ap_record_t *ra = (const wifi_ap_record_t *)a;
    const wifi_ap_record_t *rb = (const wifi_ap_record_t *)b;
    return (int)rb->rssi - (int)ra->rssi;
}

static esp_err_t handle_scan_get(httpd_req_t *req)
{
    uint16_t ap_max = 20;
    wifi_ap_record_t *records = calloc(ap_max, sizeof(wifi_ap_record_t));
    if (!records) {
        return httpd_resp_send_500(req);
    }

    esp_err_t err = esp_wifi_scan_start(NULL, true);
    uint16_t ap_num = ap_max;
    if (err == ESP_OK) {
        err = esp_wifi_scan_get_ap_records(&ap_num, records);
    }
    if (err != ESP_OK) {
        free(records);
        httpd_resp_set_type(req, "application/json; charset=utf-8");
        return httpd_resp_sendstr(req, "[]");
    }

    if (ap_num > 1) {
        qsort(records, ap_num, sizeof(wifi_ap_record_t), cmp_ap_rssi_desc);
    }

    cJSON *arr = cJSON_CreateArray();
    for (uint16_t i = 0; i < ap_num; i++) {
        const char *ssid = (const char *)records[i].ssid;
        if (ssid[0] == '\0') {
            continue;
        }
        bool dup = false;
        int cur_sz = cJSON_GetArraySize(arr);
        for (int j = 0; j < cur_sz; j++) {
            cJSON *item = cJSON_GetArrayItem(arr, j);
            cJSON *s = cJSON_GetObjectItem(item, "ssid");
            if (cJSON_IsString(s) && strcmp(s->valuestring, ssid) == 0) {
                dup = true;
                break;
            }
        }
        if (dup) {
            continue;
        }

        cJSON *obj = cJSON_CreateObject();
        cJSON_AddStringToObject(obj, "ssid", ssid);
        cJSON_AddNumberToObject(obj, "rssi", records[i].rssi);
        cJSON_AddNumberToObject(obj, "auth", (records[i].authmode != WIFI_AUTH_OPEN) ? 1 : 0);
        cJSON_AddItemToArray(arr, obj);
        if (cJSON_GetArraySize(arr) >= 15) {
            break;
        }
    }
    free(records);

    char *json_str = cJSON_PrintUnformatted(arr);
    cJSON_Delete(arr);
    if (!json_str) {
        return httpd_resp_send_500(req);
    }
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t send_err = httpd_resp_sendstr(req, json_str);
    free(json_str);
    return send_err;
}

static esp_err_t handle_save_post(httpd_req_t *req)
{
    int total = req->content_len;
    if (total <= 0 || total > 1024) {
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"invalid body\"}");
    }

    char *body = malloc((size_t)total + 1);
    if (!body) {
        return httpd_resp_send_500(req);
    }
    int received = 0;
    while (received < total) {
        int r = httpd_req_recv(req, body + received, total - received);
        if (r <= 0) {
            free(body);
            return httpd_resp_send_500(req);
        }
        received += r;
    }
    body[received] = '\0';

    cJSON *json = cJSON_Parse(body);
    free(body);
    if (!json) {
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"invalid json\"}");
    }

    cJSON *j_ssid = cJSON_GetObjectItem(json, "ssid");
    cJSON *j_pass = cJSON_GetObjectItem(json, "password");
    cJSON *j_ds = cJSON_GetObjectItem(json, "ds_token");

    char ssid[33] = {0};
    char pass[65] = {0};
    char ds_token[192] = {0};

    if (cJSON_IsString(j_ssid) && j_ssid->valuestring) {
        strncpy(ssid, j_ssid->valuestring, sizeof(ssid) - 1);
        trim_whitespace(ssid);
    }
    if (cJSON_IsString(j_pass) && j_pass->valuestring) {
        strncpy(pass, j_pass->valuestring, sizeof(pass) - 1);
    }
    if (cJSON_IsString(j_ds) && j_ds->valuestring) {
        strncpy(ds_token, j_ds->valuestring, sizeof(ds_token) - 1);
        trim_whitespace(ds_token);
    }
    cJSON_Delete(json);

    if (ssid[0] == '\0') {
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_set_type(req, "application/json; charset=utf-8");
        return httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"SSID 不能为空\"}");
    }

    if (s_require_ds_token && ds_token[0] == '\0') {
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_set_type(req, "application/json; charset=utf-8");
        return httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"重置后必须填写 DeepSeek API Key\"}");
    }

    if (wifi_config_save_wifi(ssid, pass) != ESP_OK) {
        httpd_resp_set_status(req, "500 Internal Server Error");
        httpd_resp_set_type(req, "application/json; charset=utf-8");
        return httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"NVS 保存失败\"}");
    }

    bool ds_saved = false;
    if (ds_token[0] != '\0') {
        if (wifi_config_save_deepseek_token(ds_token) == ESP_OK) {
            ds_saved = true;
        }
    }

    httpd_resp_set_type(req, "application/json; charset=utf-8");
    char resp[64];
    snprintf(resp, sizeof(resp), "{\"ok\":true,\"ds_saved\":%s}", ds_saved ? "true" : "false");
    esp_err_t send_err = httpd_resp_sendstr(req, resp);
    s_reboot_requested = true;
    return send_err;
}

static esp_err_t handle_captive_redirect(httpd_req_t *req)
{
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, "Redirecting to http://192.168.4.1/");
}

void wifi_config_start_portal(bool require_ds_token)
{
    s_require_ds_token = require_ds_token;

    uint8_t mac[6] = {0};
    esp_wifi_get_mac(WIFI_IF_STA, mac);
    snprintf(s_ap_ssid, sizeof(s_ap_ssid), "XLXL-%02X%02X", mac[4], mac[5]);

    esp_wifi_disconnect();
    esp_wifi_stop();

    wifi_config_t ap_cfg = {
        .ap = {
            .ssid_len = (uint8_t)strlen(s_ap_ssid),
            .channel = 1,
            .authmode = WIFI_AUTH_OPEN,
            .max_connection = 4,
        },
    };
    memcpy(ap_cfg.ap.ssid, s_ap_ssid, ap_cfg.ap.ssid_len);

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap_cfg));
    ESP_ERROR_CHECK(esp_wifi_start());

    if (board_oled_is_ready()) {
        char line_ap[32];
        snprintf(line_ap, sizeof(line_ap), "AP:%s", s_ap_ssid);
        board_oled_show_lines("WiFi Config",
                              line_ap,
                              "http://192.168.4.1",
                              require_ds_token ? "WiFi+DeepSeek Req" : "Set WiFi/DeepSeek");
    }

    printf("\r\n[PORTAL] SoftAP started: SSID='%s' (open)\r\n", s_ap_ssid);
    printf("[PORTAL] Connect to '%s' and open http://192.168.4.1 in browser.\r\n", s_ap_ssid);
    if (require_ds_token) {
        printf("[PORTAL] DeepSeek API Key was reset and is REQUIRED in portal.\r\n\r\n");
    } else {
        printf("[PORTAL] Wi-Fi required; DeepSeek API Key optional (leave blank to keep old).\r\n\r\n");
    }

    s_reboot_requested = false;
    s_dns_running = true;
    xTaskCreate(dns_server_task, "dns_portal", 3072, NULL, 3, NULL);

    httpd_handle_t server = NULL;
    httpd_config_t httpd_cfg = HTTPD_DEFAULT_CONFIG();
    httpd_cfg.max_uri_handlers = 8;
    httpd_cfg.uri_match_fn = httpd_uri_match_wildcard;
    httpd_cfg.stack_size = 6144;

    if (httpd_start(&server, &httpd_cfg) == ESP_OK) {
        static const httpd_uri_t uri_root = {
            .uri = "/",
            .method = HTTP_GET,
            .handler = handle_root_get,
        };
        static const httpd_uri_t uri_info = {
            .uri = "/info",
            .method = HTTP_GET,
            .handler = handle_info_get,
        };
        static const httpd_uri_t uri_scan = {
            .uri = "/scan",
            .method = HTTP_GET,
            .handler = handle_scan_get,
        };
        static const httpd_uri_t uri_save = {
            .uri = "/save",
            .method = HTTP_POST,
            .handler = handle_save_post,
        };
        static const httpd_uri_t uri_any = {
            .uri = "/*",
            .method = HTTP_GET,
            .handler = handle_captive_redirect,
        };
        httpd_register_uri_handler(server, &uri_root);
        httpd_register_uri_handler(server, &uri_info);
        httpd_register_uri_handler(server, &uri_scan);
        httpd_register_uri_handler(server, &uri_save);
        httpd_register_uri_handler(server, &uri_any);
    } else {
        ESP_LOGE(TAG, "Failed to start HTTP server");
    }

    while (!s_reboot_requested) {
        vTaskDelay(pdMS_TO_TICKS(100));
    }

    printf("[PORTAL] Configuration saved. Rebooting...\r\n");
    vTaskDelay(pdMS_TO_TICKS(1200));
    s_dns_running = false;
    if (server) {
        httpd_stop(server);
    }
    esp_restart();
}
