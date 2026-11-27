#include "websocket_control_server.h"
#include "mcp_server.h"
#include "application.h"
#include "board.h"
#include "audio_codec.h"
#include "device_identity_presets.h"
#include "direct_ai_config.h"
#include "log_buffer.h"
#include "ota.h"
#include "otto_course_units.h"
#include "otto_music_player.h"
#include "otto_web_control.h"
#include "speak_lesson.h"
#include "system_info.h"
#include <esp_log.h>
#include <esp_http_server.h>
#include <esp_idf_version.h>
#include <esp_ota_ops.h>
#include <esp_app_desc.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/idf_additions.h>
#include <nvs.h>
#include <sys/param.h>
#include <cstring>
#include <cstdlib>
#include <cctype>
#include <map>
#include <mutex>
#include <string>
#include <algorithm>

static const char* TAG = "WSControl";

#include "boards/otto-robot/speak_embed.inc"

static const char kOfficialFirmwareUrl[] =
    "https://github.com/haryken/wirepodxiaozhi/releases/download/robot/xiaozhi.bin";

static std::mutex s_fw_check_mutex;
static bool s_fw_check_running = false;
static std::string s_fw_check_json = "{\"state\":\"idle\"}";

#define OTTO_NVS_NS "otto"
#define WIFI_NVS_NS "wifi"
#define NVS_KEY_STUDENT_NAME "student_name"
#define NVS_KEY_PRESET_MAC "preset_mac"
#define NVS_KEY_UNITS_PREFIX "units_"
#define NVS_KEY_YI_SUB "yi_sub"
#define NVS_KEY_YI_UNIT_PREFIX "yi_u"
#define NVS_KEY_EX_SUB "ex_sub"
#define NVS_KEY_EX_UNIT_PREFIX "ex_u"
#define NVS_KEY_FL_SUB "fl_sub"
#define NVS_KEY_FL_UNIT_PREFIX "fl_u"
#define DEFAULT_UNITS "1"
#define EXPLORERS_IDX 1
#define YOUNG_INNOVATORS_IDX 2
#define FUTURE_LEADERS_IDX 3
#define EXPLORERS_SUB_COUNT 5
#define YI_SUB_COUNT 3
#define FL_SUB_COUNT 1

extern const char self_control_html_start[] asm("_binary_self_control_html_start");
extern const char self_control_html_end[] asm("_binary_self_control_html_end");
extern const uint8_t trim_guide_png_start[] asm("_binary_trim_guide_png_start");
extern const uint8_t trim_guide_png_end[] asm("_binary_trim_guide_png_end");

WebSocketControlServer* WebSocketControlServer::instance_ = nullptr;

WebSocketControlServer::WebSocketControlServer() : server_handle_(nullptr) {
    instance_ = this;
}

WebSocketControlServer::~WebSocketControlServer() {
    Stop();
    instance_ = nullptr;
}

esp_err_t WebSocketControlServer::ws_handler(httpd_req_t *req) {
    if (instance_ == nullptr) {
        return ESP_FAIL;
    }
    
    if (req->method == HTTP_GET) {
        ESP_LOGI(TAG, "Handshake done, the new connection was opened");
        instance_->AddClient(req);
        return ESP_OK;
    }
    
    httpd_ws_frame_t ws_pkt;
    uint8_t *buf = NULL;
    memset(&ws_pkt, 0, sizeof(httpd_ws_frame_t));
    ws_pkt.type = HTTPD_WS_TYPE_TEXT;
    
    /* Set max_len = 0 to get the frame len */
    esp_err_t ret = httpd_ws_recv_frame(req, &ws_pkt, 0);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "httpd_ws_recv_frame failed to get frame len with %d", ret);
        return ret;
    }
    ESP_LOGI(TAG, "frame len is %d", ws_pkt.len);
    
    if (ws_pkt.len) {
        /* ws_pkt.len + 1 is for NULL termination as we are expecting a string */
        buf = (uint8_t*)calloc(1, ws_pkt.len + 1);
        if (buf == NULL) {
            ESP_LOGE(TAG, "Failed to calloc memory for buf");
            return ESP_ERR_NO_MEM;
        }
        ws_pkt.payload = buf;
        /* Set max_len = ws_pkt.len to get the frame payload */
        ret = httpd_ws_recv_frame(req, &ws_pkt, ws_pkt.len);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "httpd_ws_recv_frame failed with %d", ret);
            free(buf);
            return ret;
        }
        ESP_LOGI(TAG, "Got packet with message: %s", ws_pkt.payload);
    }
    
    ESP_LOGI(TAG, "Packet type: %d", ws_pkt.type);
    
    if (ws_pkt.type == HTTPD_WS_TYPE_CLOSE) {
        ESP_LOGI(TAG, "WebSocket close frame received");
        instance_->RemoveClient(req);
        free(buf);
        return ESP_OK;
    }
    
    if (ws_pkt.type == HTTPD_WS_TYPE_TEXT) {
        if (ws_pkt.len > 0 && buf != nullptr) {
            buf[ws_pkt.len] = '\0';
            instance_->HandleMessage(req, (const char*)buf, ws_pkt.len);
        }
    } else {
        ESP_LOGW(TAG, "Unsupported frame type: %d", ws_pkt.type);
    }
    
    free(buf);
    return ESP_OK;
}

// ========== NVS Helpers ==========

std::string WebSocketControlServer::GetStudentName() {
    nvs_handle_t nvs;
    if (nvs_open(OTTO_NVS_NS, NVS_READONLY, &nvs) != ESP_OK) return "";
    size_t len = 0;
    if (nvs_get_str(nvs, NVS_KEY_STUDENT_NAME, nullptr, &len) != ESP_OK || len == 0) {
        nvs_close(nvs);
        return "";
    }
    char* buf = (char*)malloc(len);
    nvs_get_str(nvs, NVS_KEY_STUDENT_NAME, buf, &len);
    std::string name(buf);
    free(buf);
    nvs_close(nvs);
    return name;
}

int WebSocketControlServer::GetPresetMacIdx() {
    nvs_handle_t nvs;
    if (nvs_open(WIFI_NVS_NS, NVS_READONLY, &nvs) != ESP_OK) return 1;
    int32_t idx = 1;
    nvs_get_i32(nvs, NVS_KEY_PRESET_MAC, &idx);
    nvs_close(nvs);
    if (idx < 0 || idx > 7) return 1;
    return (int)idx;
}

static bool IsValidMacString(const char* mac) {
    if (mac == nullptr || mac[0] == '\0') return false;
    unsigned int b[6];
    char extra = 0;
    if (sscanf(mac, "%02x:%02x:%02x:%02x:%02x:%02x%c",
               &b[0], &b[1], &b[2], &b[3], &b[4], &b[5], &extra) != 6) {
        return false;
    }
    return true;
}

static std::string NormalizeMacString(const char* mac) {
    if (mac == nullptr) return "";
    std::string out;
    out.reserve(17);
    for (const char* p = mac; *p; ++p) {
        char c = *p;
        if (c == '-' || c == ' ') c = ':';
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        out.push_back(c);
    }
    return out;
}

static std::string GetCustomMacFromNvs() {
    char buf[CUSTOM_MAC_STR_MAX] = {0};
    if (!ReadCustomMacFromNvs(buf, sizeof(buf))) return "";
    return std::string(buf);
}

static void SaveCustomMacToWifiNvs(const char* mac) {
    WriteCustomMacToNvs(mac ? mac : "");
}

int WebSocketControlServer::GetYoungInnovatorsSubIdx() {
    nvs_handle_t nvs;
    if (nvs_open(OTTO_NVS_NS, NVS_READONLY, &nvs) != ESP_OK) return 0;
    int32_t idx = 0;
    nvs_get_i32(nvs, NVS_KEY_YI_SUB, &idx);
    nvs_close(nvs);
    if (idx < 0 || idx >= YI_SUB_COUNT) return 0;
    return (int)idx;
}

std::string WebSocketControlServer::GetYoungInnovatorsUnit(int sub_idx) {
    if (sub_idx < 0 || sub_idx >= YI_SUB_COUNT) sub_idx = 0;
    nvs_handle_t nvs;
    if (nvs_open(OTTO_NVS_NS, NVS_READONLY, &nvs) != ESP_OK) return DEFAULT_UNITS;
    char key[16];
    snprintf(key, sizeof(key), "%s%d", NVS_KEY_YI_UNIT_PREFIX, sub_idx);
    size_t len = 0;
    if (nvs_get_str(nvs, key, nullptr, &len) != ESP_OK || len == 0) {
        nvs_close(nvs);
        return DEFAULT_UNITS;
    }
    char* buf = (char*)malloc(len);
    nvs_get_str(nvs, key, buf, &len);
    std::string units(buf);
    free(buf);
    nvs_close(nvs);
    return units.empty() ? DEFAULT_UNITS : units;
}

static void SaveYoungInnovatorsSubIdx(int idx) {
    if (idx < 0 || idx >= YI_SUB_COUNT) return;
    nvs_handle_t nvs;
    if (nvs_open(OTTO_NVS_NS, NVS_READWRITE, &nvs) != ESP_OK) return;
    nvs_set_i32(nvs, NVS_KEY_YI_SUB, (int32_t)idx);
    nvs_commit(nvs);
    nvs_close(nvs);
}

static void SaveYoungInnovatorsUnit(int sub_idx, const char* units) {
    if (sub_idx < 0 || sub_idx >= YI_SUB_COUNT || units == nullptr) return;
    nvs_handle_t nvs;
    if (nvs_open(OTTO_NVS_NS, NVS_READWRITE, &nvs) != ESP_OK) return;
    char key[16];
    snprintf(key, sizeof(key), "%s%d", NVS_KEY_YI_UNIT_PREFIX, sub_idx);
    nvs_set_str(nvs, key, units);
    nvs_commit(nvs);
    nvs_close(nvs);
}

int WebSocketControlServer::GetExplorersSubIdx() {
    nvs_handle_t nvs;
    if (nvs_open(OTTO_NVS_NS, NVS_READONLY, &nvs) != ESP_OK) return 0;
    int32_t idx = 0;
    nvs_get_i32(nvs, NVS_KEY_EX_SUB, &idx);
    nvs_close(nvs);
    if (idx < 0 || idx >= EXPLORERS_SUB_COUNT) return 0;
    return (int)idx;
}

std::string WebSocketControlServer::GetExplorersUnit(int sub_idx) {
    if (sub_idx < 0 || sub_idx >= EXPLORERS_SUB_COUNT) sub_idx = 0;
    nvs_handle_t nvs;
    if (nvs_open(OTTO_NVS_NS, NVS_READONLY, &nvs) != ESP_OK) return DEFAULT_UNITS;
    char key[16];
    snprintf(key, sizeof(key), "%s%d", NVS_KEY_EX_UNIT_PREFIX, sub_idx);
    size_t len = 0;
    if (nvs_get_str(nvs, key, nullptr, &len) != ESP_OK || len == 0) {
        nvs_close(nvs);
        return DEFAULT_UNITS;
    }
    char* buf = (char*)malloc(len);
    nvs_get_str(nvs, key, buf, &len);
    std::string units(buf);
    free(buf);
    nvs_close(nvs);
    return units.empty() ? DEFAULT_UNITS : units;
}

static void SaveExplorersSubIdx(int idx) {
    if (idx < 0 || idx >= EXPLORERS_SUB_COUNT) return;
    nvs_handle_t nvs;
    if (nvs_open(OTTO_NVS_NS, NVS_READWRITE, &nvs) != ESP_OK) return;
    nvs_set_i32(nvs, NVS_KEY_EX_SUB, (int32_t)idx);
    nvs_commit(nvs);
    nvs_close(nvs);
}

static void SaveExplorersUnit(int sub_idx, const char* units) {
    if (sub_idx < 0 || sub_idx >= EXPLORERS_SUB_COUNT || units == nullptr) return;
    nvs_handle_t nvs;
    if (nvs_open(OTTO_NVS_NS, NVS_READWRITE, &nvs) != ESP_OK) return;
    char key[16];
    snprintf(key, sizeof(key), "%s%d", NVS_KEY_EX_UNIT_PREFIX, sub_idx);
    nvs_set_str(nvs, key, units);
    nvs_commit(nvs);
    nvs_close(nvs);
}

int WebSocketControlServer::GetFutureLeadersSubIdx() {
    nvs_handle_t nvs;
    if (nvs_open(OTTO_NVS_NS, NVS_READONLY, &nvs) != ESP_OK) return 0;
    int32_t idx = 0;
    nvs_get_i32(nvs, NVS_KEY_FL_SUB, &idx);
    nvs_close(nvs);
    if (idx < 0 || idx >= FL_SUB_COUNT) return 0;
    return (int)idx;
}

std::string WebSocketControlServer::GetFutureLeadersUnit(int sub_idx) {
    if (sub_idx < 0 || sub_idx >= FL_SUB_COUNT) sub_idx = 0;
    nvs_handle_t nvs;
    if (nvs_open(OTTO_NVS_NS, NVS_READONLY, &nvs) != ESP_OK) return DEFAULT_UNITS;
    char key[16];
    snprintf(key, sizeof(key), "%s%d", NVS_KEY_FL_UNIT_PREFIX, sub_idx);
    size_t len = 0;
    if (nvs_get_str(nvs, key, nullptr, &len) != ESP_OK || len == 0) {
        nvs_close(nvs);
        return DEFAULT_UNITS;
    }
    char* buf = (char*)malloc(len);
    nvs_get_str(nvs, key, buf, &len);
    std::string units(buf);
    free(buf);
    nvs_close(nvs);
    return units.empty() ? DEFAULT_UNITS : units;
}

static void SaveFutureLeadersSubIdx(int idx) {
    if (idx < 0 || idx >= FL_SUB_COUNT) return;
    nvs_handle_t nvs;
    if (nvs_open(OTTO_NVS_NS, NVS_READWRITE, &nvs) != ESP_OK) return;
    nvs_set_i32(nvs, NVS_KEY_FL_SUB, (int32_t)idx);
    nvs_commit(nvs);
    nvs_close(nvs);
}

static void SaveFutureLeadersUnit(int sub_idx, const char* units) {
    if (sub_idx < 0 || sub_idx >= FL_SUB_COUNT || units == nullptr) return;
    nvs_handle_t nvs;
    if (nvs_open(OTTO_NVS_NS, NVS_READWRITE, &nvs) != ESP_OK) return;
    char key[16];
    snprintf(key, sizeof(key), "%s%d", NVS_KEY_FL_UNIT_PREFIX, sub_idx);
    nvs_set_str(nvs, key, units);
    nvs_commit(nvs);
    nvs_close(nvs);
}

static void SaveUnitsForCourse(int course_idx, const char* units) {
    if (course_idx < 1 || course_idx > 5) return;
    nvs_handle_t nvs;
    if (nvs_open(OTTO_NVS_NS, NVS_READWRITE, &nvs) != ESP_OK) return;
    char key[16];
    snprintf(key, sizeof(key), "%s%d", NVS_KEY_UNITS_PREFIX, course_idx);
    nvs_set_str(nvs, key, units);
    nvs_commit(nvs);
    nvs_close(nvs);
}

int WebSocketControlServer::GetActiveSubIdx(int course_idx) {
    if (course_idx == EXPLORERS_IDX) return GetExplorersSubIdx();
    if (course_idx == YOUNG_INNOVATORS_IDX) return GetYoungInnovatorsSubIdx();
    if (course_idx == FUTURE_LEADERS_IDX) return GetFutureLeadersSubIdx();
    return 0;
}

std::string WebSocketControlServer::GetActiveUnitSelection(int course_idx) {
    if (course_idx == EXPLORERS_IDX) {
        return GetExplorersUnit(GetExplorersSubIdx());
    }
    if (course_idx == YOUNG_INNOVATORS_IDX) {
        return GetYoungInnovatorsUnit(GetYoungInnovatorsSubIdx());
    }
    if (course_idx == FUTURE_LEADERS_IDX) {
        return GetFutureLeadersUnit(GetFutureLeadersSubIdx());
    }
    return GetUnitsForCourse(course_idx);
}

std::string WebSocketControlServer::ShiftActiveUnit(int delta) {
    cJSON* root = cJSON_CreateObject();
    auto finish = [&](bool ok) -> std::string {
        cJSON_AddBoolToObject(root, "success", ok);
        char* printed = cJSON_PrintUnformatted(root);
        std::string out = printed ? printed : "{}";
        if (printed) {
            cJSON_free(printed);
        }
        cJSON_Delete(root);
        return out;
    };

    int course_idx = GetPresetMacIdx();
    if (course_idx < 1 || course_idx > 5) {
        cJSON_AddStringToObject(root, "error",
                                "Khóa hiện tại không có danh sách unit (chỉ Explorers/YI/FL/IELTS/TOEIC)");
        return finish(false);
    }

    int sub_idx = GetActiveSubIdx(course_idx);
    const OttoUnitList* list = GetOttoActiveUnitList(course_idx, sub_idx);
    if (list == nullptr || list->unit_count <= 0) {
        cJSON_AddStringToObject(root, "error", "Không có danh sách unit cho khóa này");
        return finish(false);
    }

    std::string selected = GetActiveUnitSelection(course_idx);
    int n = atoi(selected.c_str());
    if (n < 1 || n > list->unit_count) {
        n = 1;
    }

    int next = n + delta;
    if (next < 1) {
        cJSON_AddNumberToObject(root, "unit_index", n);
        cJSON_AddStringToObject(root, "unit_name", list->units[n - 1]);
        cJSON_AddStringToObject(root, "message", "Đã ở unit đầu tiên, không lùi thêm được");
        return finish(false);
    }
    if (next > list->unit_count) {
        cJSON_AddNumberToObject(root, "unit_index", n);
        cJSON_AddStringToObject(root, "unit_name", list->units[n - 1]);
        cJSON_AddStringToObject(root, "message", "Đã ở unit cuối, không tiến thêm được");
        return finish(false);
    }

    char buf[16];
    snprintf(buf, sizeof(buf), "%d", next);
    if (course_idx == EXPLORERS_IDX) {
        SaveExplorersUnit(sub_idx, buf);
    } else if (course_idx == YOUNG_INNOVATORS_IDX) {
        SaveYoungInnovatorsUnit(sub_idx, buf);
    } else if (course_idx == FUTURE_LEADERS_IDX) {
        SaveFutureLeadersUnit(sub_idx, buf);
    } else {
        SaveUnitsForCourse(course_idx, buf);
    }

    ESP_LOGI(TAG, "ShiftActiveUnit delta=%d course=%d sub=%d %d -> %d (%s)",
             delta, course_idx, sub_idx, n, next, list->units[next - 1]);

    cJSON_AddNumberToObject(root, "course_idx", course_idx);
    cJSON_AddNumberToObject(root, "sub_idx", sub_idx);
    cJSON_AddNumberToObject(root, "unit_index", next);
    cJSON_AddStringToObject(root, "unit_name", list->units[next - 1]);
    cJSON_AddStringToObject(root, "message",
                            delta > 0 ? "Đã chuyển unit tiếp theo và lưu" : "Đã chuyển unit trước và lưu");
    return finish(true);
}

std::string WebSocketControlServer::GetUnitsForCourse(int course_idx) {
    if (course_idx < 1 || course_idx > 5) return "";
    nvs_handle_t nvs;
    if (nvs_open(OTTO_NVS_NS, NVS_READONLY, &nvs) != ESP_OK) return DEFAULT_UNITS;
    char key[16];
    snprintf(key, sizeof(key), "%s%d", NVS_KEY_UNITS_PREFIX, course_idx);
    size_t len = 0;
    if (nvs_get_str(nvs, key, nullptr, &len) != ESP_OK || len == 0) {
        nvs_close(nvs);
        return DEFAULT_UNITS;
    }
    char* buf = (char*)malloc(len);
    nvs_get_str(nvs, key, buf, &len);
    std::string units(buf);
    free(buf);
    nvs_close(nvs);
    return units;
}

static void SaveStudentName(const char* name) {
    nvs_handle_t nvs;
    if (nvs_open(OTTO_NVS_NS, NVS_READWRITE, &nvs) != ESP_OK) return;
    nvs_set_str(nvs, NVS_KEY_STUDENT_NAME, name);
    nvs_commit(nvs);
    nvs_close(nvs);
}

static void SavePresetMacIdx(int idx) {
    nvs_handle_t nvs;
    if (nvs_open(WIFI_NVS_NS, NVS_READWRITE, &nvs) != ESP_OK) return;
    nvs_set_i32(nvs, NVS_KEY_PRESET_MAC, (int32_t)idx);
    nvs_commit(nvs);
    nvs_close(nvs);
}

// ========== HTTP Handlers ==========

static void OttoHttpCommonHeaders(httpd_req_t *req) {
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Connection", "close");
}

esp_err_t WebSocketControlServer::self_control_page_handler(httpd_req_t *req) {
    httpd_resp_set_type(req, "text/html");
    OttoHttpCommonHeaders(req);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    const size_t html_len = self_control_html_end - self_control_html_start;
    httpd_resp_send(req, self_control_html_start, html_len);
    return ESP_OK;
}

esp_err_t WebSocketControlServer::trim_guide_handler(httpd_req_t *req) {
    httpd_resp_set_type(req, "image/png");
    OttoHttpCommonHeaders(req);
    httpd_resp_set_hdr(req, "Cache-Control", "public, max-age=86400");
    const size_t len = trim_guide_png_end - trim_guide_png_start;
    httpd_resp_send(req, reinterpret_cast<const char*>(trim_guide_png_start), len);
    return ESP_OK;
}

esp_err_t WebSocketControlServer::speak_file_handler(httpd_req_t *req) {
    std::string uri = req->uri;
    auto q = uri.find('?');
    if (q != std::string::npos) {
        uri.resize(q);
    }
    for (size_t i = 0; i < kSpeakEmbedFileCount; ++i) {
        if (uri == kSpeakEmbedFiles[i].uri) {
            httpd_resp_set_type(req, kSpeakEmbedFiles[i].mime);
            OttoHttpCommonHeaders(req);
            httpd_resp_set_hdr(req, "Cache-Control", "public, max-age=86400");
            const size_t len = kSpeakEmbedFiles[i].end - kSpeakEmbedFiles[i].start;
            httpd_resp_send(req, kSpeakEmbedFiles[i].start, len);
            return ESP_OK;
        }
    }
    OttoHttpCommonHeaders(req);
    httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Not found");
    return ESP_OK;
}

esp_err_t WebSocketControlServer::api_config_get_handler(httpd_req_t *req) {
    httpd_resp_set_type(req, "application/json");
    OttoHttpCommonHeaders(req);

    int idx = GetPresetMacIdx();
    std::string name = GetStudentName();

    cJSON* root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "preset_mac_idx", idx);
    cJSON_AddStringToObject(root, "student_name", name.c_str());
    std::string device_id = SystemInfo::GetMacAddress();
    cJSON_AddStringToObject(root, "device_id", device_id.c_str());
    std::string custom_mac = GetCustomMacFromNvs();
    cJSON_AddStringToObject(root, "custom_mac", custom_mac.c_str());

    cJSON* preset_macs = cJSON_CreateObject();
    for (int i = 1; i <= kDeviceIdentityPresetCount; i++) {
        char key[4];
        snprintf(key, sizeof(key), "%d", i);
        const char* mac = GetPresetMacByIndex(static_cast<uint8_t>(i));
        cJSON_AddStringToObject(preset_macs, key, mac ? mac : "");
    }
    cJSON_AddItemToObject(root, "preset_macs", preset_macs);

    cJSON* all_units = cJSON_CreateObject();
    for (int i = 1; i <= 5; i++) {
        std::string units = GetUnitsForCourse(i);
        char key[4];
        snprintf(key, sizeof(key), "%d", i);
        cJSON_AddStringToObject(all_units, key, units.c_str());
    }
    cJSON_AddItemToObject(root, "all_units", all_units);

    cJSON_AddNumberToObject(root, "yi_sub", GetYoungInnovatorsSubIdx());
    cJSON_AddNumberToObject(root, "yi_voice", ReadYiVoiceFromNvs());
    cJSON* yi_units = cJSON_CreateObject();
    for (int i = 0; i < YI_SUB_COUNT; i++) {
        char key[4];
        snprintf(key, sizeof(key), "%d", i);
        std::string u = GetYoungInnovatorsUnit(i);
        cJSON_AddStringToObject(yi_units, key, u.c_str());
    }
    cJSON_AddItemToObject(root, "yi_units", yi_units);

    cJSON_AddNumberToObject(root, "ex_sub", GetExplorersSubIdx());
    cJSON_AddNumberToObject(root, "ex_voice", ReadExplorersVoiceFromNvs());
    cJSON* ex_units = cJSON_CreateObject();
    for (int i = 0; i < EXPLORERS_SUB_COUNT; i++) {
        char key[4];
        snprintf(key, sizeof(key), "%d", i);
        std::string u = GetExplorersUnit(i);
        cJSON_AddStringToObject(ex_units, key, u.c_str());
    }
    cJSON_AddItemToObject(root, "ex_units", ex_units);

    cJSON_AddNumberToObject(root, "fl_sub", GetFutureLeadersSubIdx());
    cJSON_AddNumberToObject(root, "fl_voice", ReadFlVoiceFromNvs());
    cJSON* fl_units = cJSON_CreateObject();
    for (int i = 0; i < FL_SUB_COUNT; i++) {
        char key[4];
        snprintf(key, sizeof(key), "%d", i);
        std::string u = GetFutureLeadersUnit(i);
        cJSON_AddStringToObject(fl_units, key, u.c_str());
    }
    cJSON_AddItemToObject(root, "fl_units", fl_units);

    cJSON_AddNumberToObject(root, "ielts_voice", ReadIeltsVoiceFromNvs());
    cJSON_AddNumberToObject(root, "toeic_voice", ReadToeicVoiceFromNvs());

    char* json_str = cJSON_PrintUnformatted(root);
    httpd_resp_sendstr(req, json_str);
    free(json_str);
    cJSON_Delete(root);
    return ESP_OK;
}

esp_err_t WebSocketControlServer::api_config_post_handler(httpd_req_t *req) {
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");

    int total_len = req->content_len;
    if (total_len > 4096) {
        httpd_resp_sendstr(req, "{\"success\":false,\"error\":\"Too large\"}");
        return ESP_OK;
    }

    char* buf = (char*)malloc(total_len + 1);
    if (!buf) {
        httpd_resp_sendstr(req, "{\"success\":false,\"error\":\"OOM\"}");
        return ESP_OK;
    }

    int received = 0;
    while (received < total_len) {
        int ret = httpd_req_recv(req, buf + received, total_len - received);
        if (ret <= 0) { free(buf); return ESP_FAIL; }
        received += ret;
    }
    buf[total_len] = '\0';

    cJSON* root = cJSON_Parse(buf);
    free(buf);
    if (!root) {
        httpd_resp_sendstr(req, "{\"success\":false,\"error\":\"Invalid JSON\"}");
        return ESP_OK;
    }

    int old_idx = GetPresetMacIdx();
    std::string old_mac = SystemInfo::GetMacAddress();
    const uint8_t old_ex_voice = ReadExplorersVoiceFromNvs();
    const uint8_t old_yi_voice = ReadYiVoiceFromNvs();
    const uint8_t old_fl_voice = ReadFlVoiceFromNvs();
    const uint8_t old_ielts_voice = ReadIeltsVoiceFromNvs();
    const uint8_t old_toeic_voice = ReadToeicVoiceFromNvs();
    bool course_changed = false;
    bool identity_changed = false;
    bool explorers_voice_changed = false;
    bool yi_voice_changed = false;
    bool fl_voice_changed = false;
    bool ielts_voice_changed = false;
    bool toeic_voice_changed = false;

    cJSON* name_item = cJSON_GetObjectItem(root, "student_name");
    if (name_item && cJSON_IsString(name_item)) {
        SaveStudentName(name_item->valuestring);
        ESP_LOGI(TAG, "Saved student name: %s", name_item->valuestring);
    }

    int new_idx = old_idx;
    cJSON* idx_item = cJSON_GetObjectItem(root, "preset_mac_idx");
    if (idx_item && cJSON_IsNumber(idx_item)) {
        int idx = idx_item->valueint;
        if (idx >= 0 && idx <= 7) {
            new_idx = idx;
            if (idx != old_idx) {
                course_changed = true;
            }
            SavePresetMacIdx(idx);
            ESP_LOGI(TAG, "Saved preset_mac_idx: %d (was %d)", idx, old_idx);
        }
    }

    cJSON* custom_mac_item = cJSON_GetObjectItem(root, "custom_mac");
    if (custom_mac_item && cJSON_IsString(custom_mac_item)) {
        std::string mac = NormalizeMacString(custom_mac_item->valuestring);
        if (new_idx == kManualCustomMacIndex) {
            if (!IsValidMacString(mac.c_str())) {
                cJSON_Delete(root);
                httpd_resp_sendstr(req, "{\"success\":false,\"error\":\"Invalid MAC\"}");
                return ESP_OK;
            }
            SaveCustomMacToWifiNvs(mac.c_str());
            ESP_LOGI(TAG, "Saved custom_mac: %s", mac.c_str());
        } else if (new_idx == 0) {
            // Tự cấu hình: để trống = chip. Không giữ MAC pool khóa cũ (vd. ba:53:…fe:19).
            if (mac.empty() || IsMacInAnyCoursePool(mac.c_str())) {
                SaveCustomMacToWifiNvs("");
                ESP_LOGI(TAG, "idx=0 → clear custom_mac (chip MAC)%s",
                         mac.empty() ? "" : " — ignored pool leftover");
            } else if (IsValidMacString(mac.c_str())) {
                SaveCustomMacToWifiNvs(mac.c_str());
                ESP_LOGI(TAG, "Saved custom_mac (custom course): %s", mac.c_str());
            }
        }
    }

    cJSON* ex_voice_item = cJSON_GetObjectItem(root, "ex_voice");
    if (ex_voice_item && cJSON_IsNumber(ex_voice_item)) {
        uint8_t voice = static_cast<uint8_t>(ex_voice_item->valueint);
        if (voice != kExplorersVoiceEnglish) {
            voice = kExplorersVoiceBilingual;
        }
        if (voice != old_ex_voice) {
            explorers_voice_changed = true;
        }
        WriteExplorersVoiceToNvs(voice);
        ESP_LOGI(TAG, "Saved ex_voice: %u (was %u)", (unsigned)voice, (unsigned)old_ex_voice);
    }

    cJSON* yi_voice_item = cJSON_GetObjectItem(root, "yi_voice");
    if (yi_voice_item && cJSON_IsNumber(yi_voice_item)) {
        uint8_t voice = static_cast<uint8_t>(yi_voice_item->valueint);
        if (voice != kYiVoiceEnglish) {
            voice = kYiVoiceVietnamese;
        }
        if (voice != old_yi_voice) {
            yi_voice_changed = true;
        }
        WriteYiVoiceToNvs(voice);
        ESP_LOGI(TAG, "Saved yi_voice: %u (was %u)", (unsigned)voice, (unsigned)old_yi_voice);
    }

    cJSON* fl_voice_item = cJSON_GetObjectItem(root, "fl_voice");
    if (fl_voice_item && cJSON_IsNumber(fl_voice_item)) {
        uint8_t voice = static_cast<uint8_t>(fl_voice_item->valueint);
        if (voice != kFlVoiceEnglish) {
            voice = kFlVoiceVietnamese;
        }
        if (voice != old_fl_voice) {
            fl_voice_changed = true;
        }
        WriteFlVoiceToNvs(voice);
        ESP_LOGI(TAG, "Saved fl_voice: %u (was %u)", (unsigned)voice, (unsigned)old_fl_voice);
    }

    cJSON* ielts_voice_item = cJSON_GetObjectItem(root, "ielts_voice");
    if (ielts_voice_item && cJSON_IsNumber(ielts_voice_item)) {
        uint8_t voice = static_cast<uint8_t>(ielts_voice_item->valueint);
        if (voice != kIeltsVoiceEnglish) {
            voice = kIeltsVoiceVietnamese;
        }
        if (voice != old_ielts_voice) {
            ielts_voice_changed = true;
        }
        WriteIeltsVoiceToNvs(voice);
        ESP_LOGI(TAG, "Saved ielts_voice: %u (was %u)", (unsigned)voice, (unsigned)old_ielts_voice);
    }

    cJSON* toeic_voice_item = cJSON_GetObjectItem(root, "toeic_voice");
    if (toeic_voice_item && cJSON_IsNumber(toeic_voice_item)) {
        uint8_t voice = static_cast<uint8_t>(toeic_voice_item->valueint);
        if (voice != kToeicVoiceEnglish) {
            voice = kToeicVoiceVietnamese;
        }
        if (voice != old_toeic_voice) {
            toeic_voice_changed = true;
        }
        WriteToeicVoiceToNvs(voice);
        ESP_LOGI(TAG, "Saved toeic_voice: %u (was %u)", (unsigned)voice, (unsigned)old_toeic_voice);
    }

    if ((course_changed && CourseUsesMacPool(static_cast<uint8_t>(new_idx))) ||
        (new_idx == static_cast<int>(kDefaultPresetMacIndex) && explorers_voice_changed) ||
        (new_idx == static_cast<int>(kYoungInnovatorsPresetMacIndex) && yi_voice_changed) ||
        (new_idx == static_cast<int>(kFutureLeadersPresetMacIndex) && fl_voice_changed) ||
        (new_idx == static_cast<int>(kIeltsPresetMacIndex) && ielts_voice_changed) ||
        (new_idx == static_cast<int>(kToeicPresetMacIndex) && toeic_voice_changed)) {
        const char* picked = PickAndSaveMacPoolForCourse(static_cast<uint8_t>(new_idx));
        ESP_LOGI(TAG, "MAC pool course %d picked: %s", new_idx, picked ? picked : "(none)");
    }

    // Saving World Edu / old Daily / old Custom leaves new-English style so
    // Hi Jason uses that course Device-Id instead of teaching / new-daily MAC.
    SpeakLesson::Get().Disarm();

    std::string new_mac = SystemInfo::GetMacAddress();
    if (course_changed || new_mac != old_mac ||
        (new_idx == static_cast<int>(kDefaultPresetMacIndex) && explorers_voice_changed) ||
        (new_idx == static_cast<int>(kYoungInnovatorsPresetMacIndex) && yi_voice_changed) ||
        (new_idx == static_cast<int>(kFutureLeadersPresetMacIndex) && fl_voice_changed) ||
        (new_idx == static_cast<int>(kIeltsPresetMacIndex) && ielts_voice_changed) ||
        (new_idx == static_cast<int>(kToeicPresetMacIndex) && toeic_voice_changed)) {
        identity_changed = true;
    }

    cJSON* all_units = cJSON_GetObjectItem(root, "all_units");
    if (all_units && cJSON_IsObject(all_units)) {
        for (int i = 1; i <= 5; i++) {
            char key[4];
            snprintf(key, sizeof(key), "%d", i);
            cJSON* u = cJSON_GetObjectItem(all_units, key);
            if (u && cJSON_IsString(u)) {
                SaveUnitsForCourse(i, u->valuestring);
                ESP_LOGI(TAG, "Saved units_%d: %s", i, u->valuestring);
            }
        }
    }

    cJSON* yi_sub = cJSON_GetObjectItem(root, "yi_sub");
    if (yi_sub && cJSON_IsNumber(yi_sub)) {
        SaveYoungInnovatorsSubIdx(yi_sub->valueint);
        ESP_LOGI(TAG, "Saved yi_sub: %d", yi_sub->valueint);
    }

    cJSON* yi_units = cJSON_GetObjectItem(root, "yi_units");
    if (yi_units && cJSON_IsObject(yi_units)) {
        for (int i = 0; i < YI_SUB_COUNT; i++) {
            char key[4];
            snprintf(key, sizeof(key), "%d", i);
            cJSON* u = cJSON_GetObjectItem(yi_units, key);
            if (u && cJSON_IsString(u)) {
                SaveYoungInnovatorsUnit(i, u->valuestring);
                ESP_LOGI(TAG, "Saved yi_u%d: %s", i, u->valuestring);
            }
        }
    }

    cJSON* ex_sub = cJSON_GetObjectItem(root, "ex_sub");
    if (ex_sub && cJSON_IsNumber(ex_sub)) {
        SaveExplorersSubIdx(ex_sub->valueint);
        ESP_LOGI(TAG, "Saved ex_sub: %d", ex_sub->valueint);
    }

    cJSON* ex_units = cJSON_GetObjectItem(root, "ex_units");
    if (ex_units && cJSON_IsObject(ex_units)) {
        for (int i = 0; i < EXPLORERS_SUB_COUNT; i++) {
            char key[4];
            snprintf(key, sizeof(key), "%d", i);
            cJSON* u = cJSON_GetObjectItem(ex_units, key);
            if (u && cJSON_IsString(u)) {
                SaveExplorersUnit(i, u->valuestring);
                ESP_LOGI(TAG, "Saved ex_u%d: %s", i, u->valuestring);
            }
        }
    }

    cJSON* fl_sub = cJSON_GetObjectItem(root, "fl_sub");
    if (fl_sub && cJSON_IsNumber(fl_sub)) {
        SaveFutureLeadersSubIdx(fl_sub->valueint);
        ESP_LOGI(TAG, "Saved fl_sub: %d", fl_sub->valueint);
    }

    cJSON* fl_units = cJSON_GetObjectItem(root, "fl_units");
    if (fl_units && cJSON_IsObject(fl_units)) {
        for (int i = 0; i < FL_SUB_COUNT; i++) {
            char key[4];
            snprintf(key, sizeof(key), "%d", i);
            cJSON* u = cJSON_GetObjectItem(fl_units, key);
            if (u && cJSON_IsString(u)) {
                SaveFutureLeadersUnit(i, u->valuestring);
                ESP_LOGI(TAG, "Saved fl_u%d: %s", i, u->valuestring);
            }
        }
    }

    cJSON_Delete(root);
    httpd_resp_sendstr(req, "{\"success\":true}");
    if (identity_changed) {
        Application::GetInstance().ApplyDeviceIdentity();
    }
    return ESP_OK;
}

esp_err_t WebSocketControlServer::api_robot_get_handler(httpd_req_t *req) {
    httpd_resp_set_type(req, "application/json");
    OttoHttpCommonHeaders(req);

    auto& board = Board::GetInstance();
    cJSON* root = cJSON_CreateObject();
    int volume = 70;
    auto* codec = board.GetAudioCodec();
    if (codec) {
        volume = codec->output_volume();
    }
    cJSON_AddNumberToObject(root, "volume", volume);

    auto* backlight = board.GetBacklight();
    if (backlight) {
        cJSON_AddNumberToObject(root, "brightness", backlight->brightness());
        cJSON_AddBoolToObject(root, "has_brightness", true);
    } else {
        cJSON_AddBoolToObject(root, "has_brightness", false);
    }
    cJSON_AddBoolToObject(root, "motors_on_demand", OttoWebGetMotorsOnDemand());
    cJSON_AddNumberToObject(root, "silence_sec", Application::GetInstance().SilencePromptSec());

    char* json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!json) {
        httpd_resp_sendstr(req, "{\"volume\":70,\"has_brightness\":false}");
        return ESP_OK;
    }
    httpd_resp_sendstr(req, json);
    free(json);
    return ESP_OK;
}

esp_err_t WebSocketControlServer::api_robot_post_handler(httpd_req_t *req) {
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");

    int total_len = req->content_len;
    if (total_len <= 0 || total_len > 1024) {
        httpd_resp_sendstr(req, "{\"success\":false,\"error\":\"Bad body\"}");
        return ESP_OK;
    }
    char* buf = (char*)malloc(total_len + 1);
    if (!buf) {
        httpd_resp_sendstr(req, "{\"success\":false,\"error\":\"OOM\"}");
        return ESP_OK;
    }
    int received = 0;
    while (received < total_len) {
        int ret = httpd_req_recv(req, buf + received, total_len - received);
        if (ret <= 0) {
            free(buf);
            return ESP_FAIL;
        }
        received += ret;
    }
    buf[total_len] = '\0';

    cJSON* root = cJSON_Parse(buf);
    free(buf);
    if (!root) {
        httpd_resp_sendstr(req, "{\"success\":false,\"error\":\"Invalid JSON\"}");
        return ESP_OK;
    }

    auto& board = Board::GetInstance();
    cJSON* vol = cJSON_GetObjectItem(root, "volume");
    if (vol && cJSON_IsNumber(vol)) {
        int v = vol->valueint;
        v = std::max(0, std::min(100, v));
        auto* codec = board.GetAudioCodec();
        if (codec) {
            codec->SetOutputVolume(v);
            ESP_LOGI(TAG, "Robot volume set to %d", v);
        }
    }
    cJSON* bri = cJSON_GetObjectItem(root, "brightness");
    if (bri && cJSON_IsNumber(bri)) {
        int b = bri->valueint;
        b = std::max(0, std::min(100, b));
        auto* backlight = board.GetBacklight();
        if (backlight) {
            backlight->SetBrightness(static_cast<uint8_t>(b), true);
            ESP_LOGI(TAG, "Robot brightness set to %d", b);
        }
    }
    cJSON* motor = cJSON_GetObjectItem(root, "motors_on_demand");
    if (motor && (cJSON_IsBool(motor) || cJSON_IsNumber(motor))) {
        bool on_demand = cJSON_IsTrue(motor) || (cJSON_IsNumber(motor) && motor->valueint != 0);
        OttoWebSetMotorsOnDemand(on_demand);
    }
    cJSON* slp = cJSON_GetObjectItem(root, "silence_sec");
    if (slp && cJSON_IsNumber(slp)) {
        Application::GetInstance().SetSilencePromptSec(slp->valueint);
    }
    cJSON_Delete(root);

    httpd_resp_sendstr(req, "{\"success\":true}");
    return ESP_OK;
}

esp_err_t WebSocketControlServer::api_ota_get_handler(httpd_req_t *req) {
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    std::string json = Application::GetInstance().GetWebOtaStatusJson();
    httpd_resp_sendstr(req, json.c_str());
    return ESP_OK;
}

esp_err_t WebSocketControlServer::api_ota_post_handler(httpd_req_t *req) {
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");

    if (Application::GetInstance().IsWebOtaBusy()) {
        httpd_resp_sendstr(req, "{\"success\":false,\"error\":\"OTA đang chạy\"}");
        return ESP_OK;
    }

    int total_len = req->content_len;
    if (total_len <= 0 || total_len > 2048) {
        httpd_resp_sendstr(req, "{\"success\":false,\"error\":\"Body không hợp lệ\"}");
        return ESP_OK;
    }
    char* buf = (char*)malloc(total_len + 1);
    if (!buf) {
        httpd_resp_sendstr(req, "{\"success\":false,\"error\":\"OOM\"}");
        return ESP_OK;
    }
    int received = 0;
    while (received < total_len) {
        int ret = httpd_req_recv(req, buf + received, total_len - received);
        if (ret <= 0) {
            free(buf);
            return ESP_FAIL;
        }
        received += ret;
    }
    buf[total_len] = '\0';

    cJSON* root = cJSON_Parse(buf);
    free(buf);
    if (!root) {
        httpd_resp_sendstr(req, "{\"success\":false,\"error\":\"Invalid JSON\"}");
        return ESP_OK;
    }
    cJSON* url_item = cJSON_GetObjectItem(root, "url");
    if (!url_item || !cJSON_IsString(url_item) || !url_item->valuestring) {
        cJSON_Delete(root);
        httpd_resp_sendstr(req, "{\"success\":false,\"error\":\"Thiếu url\"}");
        return ESP_OK;
    }
    std::string url = url_item->valuestring;
    cJSON_Delete(root);

    bool ok = Application::GetInstance().StartWebOta(url);
    if (!ok) {
        httpd_resp_sendstr(req,
            "{\"success\":false,\"error\":\"Không bắt đầu được OTA (URL/busy)\"}");
        return ESP_OK;
    }
    httpd_resp_sendstr(req, "{\"success\":true,\"message\":\"Đã bắt đầu cập nhật\"}");
    return ESP_OK;
}

esp_err_t WebSocketControlServer::api_ota_upload_handler(httpd_req_t *req) {
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Connection", "close");

    auto drain_body = [req]() {
        char tmp[512];
        int left = req->content_len;
        while (left > 0) {
            int chunk = left > (int)sizeof(tmp) ? (int)sizeof(tmp) : left;
            int r = httpd_req_recv(req, tmp, chunk);
            if (r <= 0) break;
            left -= r;
        }
    };

    if (Application::GetInstance().IsWebOtaBusy()) {
        drain_body();
        httpd_resp_sendstr(req, "{\"success\":false,\"error\":\"OTA đang chạy\"}");
        return ESP_OK;
    }

    int total_len = req->content_len;
    if (total_len <= 0) {
        httpd_resp_sendstr(req, "{\"success\":false,\"error\":\"Thiếu Content-Length (cần raw .bin)\"}");
        return ESP_OK;
    }

    const esp_partition_t* part = esp_ota_get_next_update_partition(NULL);
    if (!part) {
        drain_body();
        httpd_resp_sendstr(req, "{\"success\":false,\"error\":\"Không có phân vùng OTA\"}");
        return ESP_OK;
    }
    if (static_cast<size_t>(total_len) > part->size) {
        drain_body();
        httpd_resp_sendstr(req, "{\"success\":false,\"error\":\"File lớn hơn phân vùng OTA\"}");
        return ESP_OK;
    }
    if (total_len < 64 * 1024) {
        drain_body();
        httpd_resp_sendstr(req, "{\"success\":false,\"error\":\"File quá nhỏ (không phải firmware?)\"}");
        return ESP_OK;
    }

    ESP_LOGI(TAG, "OTA upload start: %d bytes", total_len);

    size_t received = 0;
    bool ok = Application::GetInstance().RunWebOtaUpload(
        static_cast<size_t>(total_len),
        [req, total_len, &received](char* buf, size_t max_len) -> int {
            size_t remaining = static_cast<size_t>(total_len) - received;
            if (remaining == 0) {
                return 0;
            }
            size_t want = max_len < remaining ? max_len : remaining;
            int ret = httpd_req_recv(req, buf, want);
            if (ret == HTTPD_SOCK_ERR_TIMEOUT) {
                ret = httpd_req_recv(req, buf, want);
            }
            if (ret <= 0) {
                return -1;
            }
            received += static_cast<size_t>(ret);
            return ret;
        });

    if (!ok) {
        httpd_resp_sendstr(req,
            "{\"success\":false,\"error\":\"Upload/ghi flash thất bại — giữ firmware cũ\"}");
        return ESP_OK;
    }

    httpd_resp_sendstr(req, "{\"success\":true,\"message\":\"Cập nhật OK — đang reboot\"}");
    vTaskDelay(pdMS_TO_TICKS(800));
    Application::GetInstance().Reboot();
    return ESP_OK;
}

static void FirmwareCheckTask(void*) {
    FirmwareProbe probe;
    bool reachable = Ota::ProbeFirmware(kOfficialFirmwareUrl, &probe);
    bool exists = reachable && (probe.http_status == 200 || probe.http_status == 206);
    const esp_app_desc_t* cur = esp_app_get_description();
    const esp_partition_t* part = esp_ota_get_next_update_partition(NULL);

    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "state", "done");
    cJSON_AddStringToObject(root, "url", kOfficialFirmwareUrl);
    cJSON_AddBoolToObject(root, "reachable", reachable);
    cJSON_AddNumberToObject(root, "http_status", probe.http_status);
    cJSON_AddBoolToObject(root, "exists", exists);
    cJSON_AddBoolToObject(root, "valid", probe.valid);
    cJSON_AddBoolToObject(root, "same", probe.same_as_running);
    cJSON_AddBoolToObject(root, "too_big", part && probe.size > part->size);
    cJSON_AddNumberToObject(root, "size", static_cast<double>(probe.size));
    cJSON_AddStringToObject(root, "version", probe.version.c_str());
    cJSON_AddStringToObject(root, "date", probe.date.c_str());
    cJSON_AddStringToObject(root, "time", probe.time.c_str());
    cJSON_AddStringToObject(root, "current_version", cur->version);
    cJSON_AddStringToObject(root, "current_date", cur->date);
    cJSON_AddStringToObject(root, "current_time", cur->time);
    char* printed = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);

    ESP_LOGI(TAG, "Firmware check: status=%d valid=%d same=%d size=%u",
             probe.http_status, probe.valid, probe.same_as_running, (unsigned)probe.size);
    {
        std::lock_guard<std::mutex> lock(s_fw_check_mutex);
        s_fw_check_json = printed ? printed : "{\"state\":\"done\",\"reachable\":false}";
        s_fw_check_running = false;
    }
    if (printed) {
        cJSON_free(printed);
    }
    vTaskDeleteWithCaps(NULL);
}

esp_err_t WebSocketControlServer::api_ota_check_handler(httpd_req_t *req) {
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");

    std::lock_guard<std::mutex> lock(s_fw_check_mutex);
    if (req->method == HTTP_POST && !s_fw_check_running) {
        s_fw_check_running = true;
        s_fw_check_json = "{\"state\":\"checking\"}";
        // TLS handshake needs more stack than the httpd task has; nothing here touches flash.
        if (xTaskCreatePinnedToCoreWithCaps(FirmwareCheckTask, "fw_check", 8192, nullptr, 3,
                                            nullptr, tskNO_AFFINITY, MALLOC_CAP_SPIRAM) != pdPASS) {
            s_fw_check_running = false;
            s_fw_check_json = "{\"state\":\"done\",\"reachable\":false,\"error\":\"task\"}";
        }
    }
    httpd_resp_sendstr(req, s_fw_check_json.c_str());
    return ESP_OK;
}

esp_err_t WebSocketControlServer::api_action_post_handler(httpd_req_t *req) {
    httpd_resp_set_type(req, "application/json");
    OttoHttpCommonHeaders(req);

    int total_len = req->content_len;
    if (total_len <= 0 || total_len > 512) {
        httpd_resp_sendstr(req, "{\"success\":false,\"error\":\"Bad body\"}");
        return ESP_OK;
    }
    char* buf = (char*)malloc(total_len + 1);
    if (!buf) {
        httpd_resp_sendstr(req, "{\"success\":false,\"error\":\"OOM\"}");
        return ESP_OK;
    }
    int received = 0;
    while (received < total_len) {
        int ret = httpd_req_recv(req, buf + received, total_len - received);
        if (ret <= 0) {
            free(buf);
            return ESP_FAIL;
        }
        received += ret;
    }
    buf[total_len] = '\0';

    cJSON* root = cJSON_Parse(buf);
    free(buf);
    if (!root) {
        httpd_resp_sendstr(req, "{\"success\":false,\"error\":\"Invalid JSON\"}");
        return ESP_OK;
    }

    cJSON* action = cJSON_GetObjectItem(root, "action");
    if (!action || !cJSON_IsString(action) || !action->valuestring || !action->valuestring[0]) {
        cJSON_Delete(root);
        httpd_resp_sendstr(req, "{\"success\":false,\"error\":\"Thiếu action\"}");
        return ESP_OK;
    }

    const char* act = action->valuestring;
    if (strcmp(act, "music_play") == 0) {
        cJSON* q = cJSON_GetObjectItem(root, "query");
        const char* query = (cJSON_IsString(q) && q->valuestring) ? q->valuestring : "";
        std::string result = OttoMusic::PlayFirstSearchResult(query);
        cJSON_Delete(root);
        httpd_resp_sendstr(req, result.empty() ? "{\"success\":false}" : result.c_str());
        return ESP_OK;
    }
    if (strcmp(act, "music_stop") == 0) {
        OttoMusic::Stop();
        cJSON_Delete(root);
        httpd_resp_sendstr(req, "{\"success\":true}");
        return ESP_OK;
    }

    std::string err = OttoWebControlAction(act);
    cJSON_Delete(root);
    if (!err.empty()) {
        cJSON* out = cJSON_CreateObject();
        cJSON_AddBoolToObject(out, "success", false);
        cJSON_AddStringToObject(out, "error", err.c_str());
        char* printed = cJSON_PrintUnformatted(out);
        cJSON_Delete(out);
        httpd_resp_sendstr(req, printed ? printed : "{\"success\":false}");
        if (printed) {
            cJSON_free(printed);
        }
        return ESP_OK;
    }

    httpd_resp_sendstr(req, "{\"success\":true}");
    return ESP_OK;
}

esp_err_t WebSocketControlServer::api_unit_post_handler(httpd_req_t *req) {
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");

    int total_len = req->content_len;
    if (total_len <= 0 || total_len > 256) {
        httpd_resp_sendstr(req, "{\"success\":false,\"error\":\"Bad body\"}");
        return ESP_OK;
    }
    char* buf = (char*)malloc(total_len + 1);
    if (!buf) {
        httpd_resp_sendstr(req, "{\"success\":false,\"error\":\"OOM\"}");
        return ESP_OK;
    }
    int received = 0;
    while (received < total_len) {
        int ret = httpd_req_recv(req, buf + received, total_len - received);
        if (ret <= 0) {
            free(buf);
            return ESP_FAIL;
        }
        received += ret;
    }
    buf[total_len] = '\0';

    cJSON* root = cJSON_Parse(buf);
    free(buf);
    if (!root) {
        httpd_resp_sendstr(req, "{\"success\":false,\"error\":\"Invalid JSON\"}");
        return ESP_OK;
    }

    int delta = 0;
    cJSON* d = cJSON_GetObjectItem(root, "delta");
    if (d && cJSON_IsNumber(d)) {
        delta = d->valueint;
    }
    cJSON_Delete(root);
    if (delta != 1 && delta != -1) {
        httpd_resp_sendstr(req, "{\"success\":false,\"error\":\"delta phải là 1 hoặc -1\"}");
        return ESP_OK;
    }

    std::string json = WebSocketControlServer::ShiftActiveUnit(delta);
    httpd_resp_sendstr(req, json.c_str());
    return ESP_OK;
}

esp_err_t WebSocketControlServer::api_pose_get_handler(httpd_req_t *req) {
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    std::string json = OttoWebControlGetPoseJson();
    httpd_resp_sendstr(req, json.c_str());
    return ESP_OK;
}

esp_err_t WebSocketControlServer::api_pose_post_handler(httpd_req_t *req) {
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");

    int total_len = req->content_len;
    if (total_len <= 0 || total_len > 512) {
        httpd_resp_sendstr(req, "{\"success\":false,\"error\":\"Bad body\"}");
        return ESP_OK;
    }
    char* buf = (char*)malloc(total_len + 1);
    if (!buf) {
        httpd_resp_sendstr(req, "{\"success\":false,\"error\":\"OOM\"}");
        return ESP_OK;
    }
    int received = 0;
    while (received < total_len) {
        int ret = httpd_req_recv(req, buf + received, total_len - received);
        if (ret <= 0) {
            free(buf);
            return ESP_FAIL;
        }
        received += ret;
    }
    buf[total_len] = '\0';

    cJSON* root = cJSON_Parse(buf);
    free(buf);
    if (!root) {
        httpd_resp_sendstr(req, "{\"success\":false,\"error\":\"Invalid JSON\"}");
        return ESP_OK;
    }

    cJSON* action = cJSON_GetObjectItem(root, "action");
    if (!action || !cJSON_IsString(action) || !action->valuestring) {
        cJSON_Delete(root);
        httpd_resp_sendstr(req, "{\"success\":false,\"error\":\"Thiếu action\"}");
        return ESP_OK;
    }

    std::string act = action->valuestring;
    std::string err;
    if (act == "detach") {
        err = OttoWebControlAction("detach");
    } else if (act == "attach") {
        err = OttoWebControlAction("attach");
    } else if (act == "detach_joint") {
        cJSON* joint = cJSON_GetObjectItem(root, "joint");
        if (!joint || !cJSON_IsString(joint) || !joint->valuestring) {
            cJSON_Delete(root);
            httpd_resp_sendstr(req, "{\"success\":false,\"error\":\"Thiếu joint\"}");
            return ESP_OK;
        }
        err = OttoWebControlDetachJoint(joint->valuestring);
    } else if (act == "set_joint") {
        cJSON* joint = cJSON_GetObjectItem(root, "joint");
        cJSON* angle = cJSON_GetObjectItem(root, "angle");
        if (!joint || !cJSON_IsString(joint) || !joint->valuestring ||
            !angle || !cJSON_IsNumber(angle)) {
            cJSON_Delete(root);
            httpd_resp_sendstr(req, "{\"success\":false,\"error\":\"Thiếu joint/angle\"}");
            return ESP_OK;
        }
        err = OttoWebControlSetJoint(joint->valuestring, angle->valueint);
    } else {
        cJSON_Delete(root);
        httpd_resp_sendstr(req, "{\"success\":false,\"error\":\"action không hỗ trợ\"}");
        return ESP_OK;
    }
    cJSON_Delete(root);

    if (!err.empty()) {
        cJSON* out = cJSON_CreateObject();
        cJSON_AddBoolToObject(out, "success", false);
        cJSON_AddStringToObject(out, "error", err.c_str());
        char* printed = cJSON_PrintUnformatted(out);
        cJSON_Delete(out);
        httpd_resp_sendstr(req, printed ? printed : "{\"success\":false}");
        if (printed) {
            cJSON_free(printed);
        }
        return ESP_OK;
    }

    // Return fresh pose after mutate.
    std::string json = OttoWebControlGetPoseJson();
    httpd_resp_sendstr(req, json.c_str());
    return ESP_OK;
}

esp_err_t WebSocketControlServer::api_trim_get_handler(httpd_req_t *req) {
    httpd_resp_set_type(req, "application/json");
    OttoHttpCommonHeaders(req);
    std::string json = OttoWebControlGetTrimsJson();
    httpd_resp_sendstr(req, json.c_str());
    return ESP_OK;
}

esp_err_t WebSocketControlServer::api_trim_post_handler(httpd_req_t *req) {
    httpd_resp_set_type(req, "application/json");
    OttoHttpCommonHeaders(req);

    int total_len = req->content_len;
    if (total_len <= 0 || total_len > 512) {
        httpd_resp_sendstr(req, "{\"success\":false,\"error\":\"Bad body\"}");
        return ESP_OK;
    }
    char* buf = (char*)malloc(total_len + 1);
    if (!buf) {
        httpd_resp_sendstr(req, "{\"success\":false,\"error\":\"OOM\"}");
        return ESP_OK;
    }
    int received = 0;
    while (received < total_len) {
        int ret = httpd_req_recv(req, buf + received, total_len - received);
        if (ret <= 0) {
            free(buf);
            return ESP_FAIL;
        }
        received += ret;
    }
    buf[total_len] = '\0';
    std::string body(buf);
    free(buf);

    std::string json = OttoWebControlApplyTrimsJson(body);
    httpd_resp_sendstr(req, json.c_str());
    return ESP_OK;
}

// ========== Direct AI (OpenAI / Grok / Gemini) ==========

esp_err_t WebSocketControlServer::api_ai_get_handler(httpd_req_t *req) {
    httpd_resp_set_type(req, "application/json");
    OttoHttpCommonHeaders(req);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    std::string json = DirectAiConfig::ToWebJson();
    httpd_resp_sendstr(req, json.c_str());
    return ESP_OK;
}

esp_err_t WebSocketControlServer::api_ai_post_handler(httpd_req_t *req) {
    httpd_resp_set_type(req, "application/json");
    OttoHttpCommonHeaders(req);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");

    int total_len = req->content_len;
    if (total_len <= 0 || total_len > 4096) {
        httpd_resp_sendstr(req, "{\"success\":false,\"error\":\"Bad body\"}");
        return ESP_OK;
    }
    std::string body(total_len, '\0');
    int received = 0;
    while (received < total_len) {
        int ret = httpd_req_recv(req, body.data() + received, total_len - received);
        if (ret <= 0) {
            return ESP_FAIL;
        }
        received += ret;
    }

    cJSON* root = cJSON_ParseWithLength(body.data(), body.size());
    bool backend_changed = false;
    std::string error;
    const bool ok = root != nullptr && DirectAiConfig::ApplyWebJson(root, &backend_changed, &error);
    cJSON_Delete(root);
    if (!ok) {
        if (error.empty()) {
            error = "Invalid JSON";
        }
        cJSON* reply = cJSON_CreateObject();
        cJSON_AddBoolToObject(reply, "success", false);
        cJSON_AddStringToObject(reply, "error", error.c_str());
        char* printed = cJSON_PrintUnformatted(reply);
        httpd_resp_sendstr(req, printed ? printed : "{\"success\":false}");
        cJSON_free(printed);
        cJSON_Delete(reply);
        return ESP_OK;
    }

    // Xiaozhi <-> direct AI swaps the protocol and boot flow; switching between
    // AI providers applies on the next conversation.
    const DirectAiBackend saved = DirectAiConfig::LoadBackend();
    const DirectAiBackend running = DirectAiConfig::RunningBackend();
    const bool reboot = (saved == DirectAiBackend::kOff) != (running == DirectAiBackend::kOff);
    if (!reboot && saved != DirectAiBackend::kOff) {
        DirectAiConfig::SetRunningBackend(saved);
    }
    httpd_resp_sendstr(req, reboot ? "{\"success\":true,\"reboot\":true}"
                                   : "{\"success\":true,\"reboot\":false}");
    if (reboot) {
        ESP_LOGI(TAG, "AI mode changed, rebooting");
        vTaskDelay(pdMS_TO_TICKS(800));
        Application::GetInstance().Schedule([]() {
            Application::GetInstance().Reboot();
        });
    }
    return ESP_OK;
}

// ========== Device log ==========

// GET /api/log?from=N: log text after byte N; X-Log-Next is the N for the next poll.
esp_err_t WebSocketControlServer::api_log_get_handler(httpd_req_t *req) {
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    OttoHttpCommonHeaders(req);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "Access-Control-Expose-Headers", "X-Log-Next");

    uint64_t from = 0;
    char query[48];
    char value[24];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK &&
        httpd_query_key_value(query, "from", value, sizeof(value)) == ESP_OK) {
        from = strtoull(value, nullptr, 10);
    }
    uint64_t next = 0;
    std::string text = LogBuffer::Read(from, &next);
    // newlib nano printf has no %llu.
    const std::string next_str = std::to_string(next);
    httpd_resp_set_hdr(req, "X-Log-Next", next_str.c_str());
    httpd_resp_send(req, text.data(), text.size());
    return ESP_OK;
}

esp_err_t WebSocketControlServer::api_log_boot_get_handler(httpd_req_t *req) {
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    OttoHttpCommonHeaders(req);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    std::string text = LogBuffer::PreviousBootReport();
    httpd_resp_send(req, text.data(), text.size());
    return ESP_OK;
}

esp_err_t WebSocketControlServer::api_speak_get_handler(httpd_req_t *req) {
    httpd_resp_set_type(req, "application/json");
    OttoHttpCommonHeaders(req);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    std::string json = SpeakLesson::Get().StatusJson();
    httpd_resp_sendstr(req, json.c_str());
    return ESP_OK;
}

esp_err_t WebSocketControlServer::api_speak_post_handler(httpd_req_t *req) {
    httpd_resp_set_type(req, "application/json");
    OttoHttpCommonHeaders(req);
    int total_len = req->content_len;
    if (total_len <= 0 || total_len > 4096) {
        httpd_resp_sendstr(req, "{\"success\":false,\"error\":\"Bad body\"}");
        return ESP_OK;
    }
    std::string body(total_len, 0);
    int received = 0;
    while (received < total_len) {
        int ret = httpd_req_recv(req, body.data() + received, total_len - received);
        if (ret <= 0) {
            return ESP_FAIL;
        }
        received += ret;
    }
    cJSON* root = cJSON_Parse(body.c_str());
    if (!root) {
        httpd_resp_sendstr(req, "{\"success\":false,\"error\":\"JSON\"}");
        return ESP_OK;
    }
    auto str = [&](const char* k, const char* def) {
        cJSON* it = cJSON_GetObjectItem(root, k);
        return cJSON_IsString(it) && it->valuestring ? it->valuestring : def;
    };
    std::string action = str("action", "");
    auto& lesson = SpeakLesson::Get();
    std::string out;
    if (action == "base") {
        const std::string lan = str("lan", "");
        const std::string cloud = str("cloud", "");
        const std::string source = str("source", "");
        const std::string base = str("base", "");
        if (!base.empty() || (lan.empty() && cloud.empty() && source.empty())) {
            lesson.SetBaseUrl(base);
        } else if (!lan.empty() || !cloud.empty() || !source.empty()) {
            lesson.SetCourseSources(lan, cloud, source);
        }
        out = lesson.StatusJson();
    } else if (action == "start") {
        int idx = -1;
        cJSON* i = cJSON_GetObjectItem(root, "index");
        if (cJSON_IsNumber(i)) {
            idx = i->valueint;
        }
        out = lesson.Start(str("level", "a1"), str("unit", "u01"), idx, str("backend", ""), true,
                           str("activity", ""));
    } else if (action == "stop") {
        out = lesson.Stop();
    } else if (action == "reset") {
        out = lesson.ResetUnit();
    } else if (action == "next") {
        const bool skip = cJSON_IsTrue(cJSON_GetObjectItem(root, "skip"));
        out = lesson.Next(skip);
    } else if (action == "show") {
        out = lesson.ShowCurrent();
    } else if (action == "unit") {
        out = lesson.UnitJson();
    } else if (action == "profile") {
        int age = 0;
        cJSON* a = cJSON_GetObjectItem(root, "age");
        if (cJSON_IsNumber(a)) {
            age = a->valueint;
        }
        lesson.SetProfile(age, str("likes", ""), str("dob", ""));
        std::string name = str("name", "");
        if (!name.empty() || cJSON_IsString(cJSON_GetObjectItem(root, "name"))) {
            SaveStudentName(name.c_str());
        }
        out = lesson.StatusJson();
    } else if (action == "identity") {
        bool clear_key = cJSON_IsTrue(cJSON_GetObjectItem(root, "clear_key"));
        std::string instr = lesson.AiInstructions();
        if (cJSON_IsString(cJSON_GetObjectItem(root, "instructions"))) {
            instr = str("instructions", "");
        }
        out = lesson.SetIdentity(
            str("mac", ""),
            str("client_id", ""),
            str("ai_backend", ""),
            str("key", ""),
            clear_key,
            str("model", ""),
            str("voice", ""),
            instr);
        if (cJSON_GetObjectItem(root, "stt_english") || cJSON_GetObjectItem(root, "stt_codes")) {
            bool english = lesson.SttEnglishOnly();
            cJSON* en = cJSON_GetObjectItem(root, "stt_english");
            if (cJSON_IsBool(en)) {
                english = cJSON_IsTrue(en);
            } else if (cJSON_IsNumber(en)) {
                english = en->valuedouble != 0;
            }
            const std::string keep_codes = lesson.SttCodes();
            out = lesson.SetTeachStt(english, str("stt_codes", keep_codes.c_str()));
        }
    } else if (action == "style") {
        bool is_new = strcmp(str("style", "old"), "new") == 0;
        int slot = -1;
        std::string slot_s = str("slot", "");
        if (slot_s == "teach") {
            slot = 0;
        } else if (slot_s == "daily") {
            slot = 1;
        } else if (slot_s == "custom") {
            slot = 2;
        }
        out = lesson.SetEnglishStyle(is_new, slot);
    } else if (action == "new_daily") {
        out = lesson.GoDaily(str("backend", ""));
    } else if (action == "daily_identity") {
        bool clear_key = cJSON_IsTrue(cJSON_GetObjectItem(root, "clear_key"));
        out = lesson.SetDailyIdentity(
            str("mac", ""),
            str("client_id", ""),
            str("ai_backend", ""),
            str("key", ""),
            clear_key,
            str("model", ""),
            str("voice", ""),
            str("instructions", ""));
    } else if (action == "new_custom") {
        out = lesson.SetNewCustom(str("mac", ""), str("client_id", ""));
    } else if (action == "subtitles") {
        bool robot = lesson.ShowRobotSubtitle();
        bool stt = lesson.ShowSttSubtitle();
        cJSON* r = cJSON_GetObjectItem(root, "robot");
        cJSON* u = cJSON_GetObjectItem(root, "stt");
        if (cJSON_IsBool(r)) {
            robot = cJSON_IsTrue(r);
        }
        if (cJSON_IsBool(u)) {
            stt = cJSON_IsTrue(u);
        }
        out = lesson.SetSubtitles(robot, stt);
    } else if (action == "explain") {
        int level = 0;
        std::string lv = str("level", "");
        if (lv == "basic") {
            level = 1;
        } else if (lv == "detailed") {
            level = 2;
        } else if (lv == "off" || lv == "speak" || lv == "minimal") {
            level = 0;
        } else {
            cJSON* n = cJSON_GetObjectItem(root, "level");
            if (cJSON_IsNumber(n)) {
                level = n->valueint;
            }
        }
        out = lesson.SetExplainLevel(level);
    } else if (action == "assessment") {
        out = lesson.SetAssessment(str("mode", str("assessment", "guided")));
    } else if (action == "student") {
        int slot = 0;
        cJSON* sl = cJSON_GetObjectItem(root, "slot");
        if (cJSON_IsNumber(sl)) {
            slot = sl->valueint;
        }
        out = lesson.SetStudent(slot, str("name", ""));
    } else if (action == "phase") {
        out = lesson.SetItemPhase(str("phase", "show"), str("card_id", ""), str("client_event_id", ""));
    } else if (action == "flip_select") {
        out = lesson.FlipSelect(str("card_id", ""), str("client_event_id", ""),
                                str("session_id", ""), str("round_id", ""));
    } else if (action == "evaluate" || action == "heard") {
        out = lesson.Evaluate(str("text", ""), str("verdict", ""), str("source", "ui"));
    } else if (action == "progress") {
        out = lesson.ProgressJson();
    } else {
        out = "{\"success\":false,\"error\":\"action\"}";
    }
    cJSON_Delete(root);
    httpd_resp_sendstr(req, out.c_str());
    return ESP_OK;
}

// ========== Server Start ==========

bool WebSocketControlServer::Start(int port) {
    if (server_handle_ != nullptr) {
        ESP_LOGW(TAG, "Server already running on port %d", port);
        return true;
    }

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = port;
    config.max_open_sockets = 7;
    config.ctrl_port = 32769;
    config.max_uri_handlers = 32;
    config.uri_match_fn = httpd_uri_match_wildcard;
    // Start() fetches HTTPS JSON/JPEG from Pages on this task — default 4KB dies in mbedtls.
    config.stack_size = 24 * 1024;
    config.lru_purge_enable = true;

    httpd_uri_t ws_uri = {
        .uri = "/ws",
        .method = HTTP_GET,
        .handler = ws_handler,
        .user_ctx = nullptr,
        .is_websocket = true
    };

    httpd_uri_t page_uri = {
        .uri = "/",
        .method = HTTP_GET,
        .handler = self_control_page_handler,
        .user_ctx = nullptr,
        .is_websocket = false
    };

    httpd_uri_t trim_guide_uri = {
        .uri = "/trim_guide.png",
        .method = HTTP_GET,
        .handler = trim_guide_handler,
        .user_ctx = nullptr,
        .is_websocket = false
    };

    httpd_uri_t speak_uri = {
        .uri = "/speak/?*",
        .method = HTTP_GET,
        .handler = speak_file_handler,
        .user_ctx = nullptr,
        .is_websocket = false
    };

    httpd_uri_t api_get_uri = {
        .uri = "/api/config",
        .method = HTTP_GET,
        .handler = api_config_get_handler,
        .user_ctx = nullptr,
        .is_websocket = false
    };

    httpd_uri_t api_post_uri = {
        .uri = "/api/config",
        .method = HTTP_POST,
        .handler = api_config_post_handler,
        .user_ctx = nullptr,
        .is_websocket = false
    };

    httpd_uri_t api_robot_get_uri = {
        .uri = "/api/robot",
        .method = HTTP_GET,
        .handler = api_robot_get_handler,
        .user_ctx = nullptr,
        .is_websocket = false
    };

    httpd_uri_t api_robot_post_uri = {
        .uri = "/api/robot",
        .method = HTTP_POST,
        .handler = api_robot_post_handler,
        .user_ctx = nullptr,
        .is_websocket = false
    };

    httpd_uri_t api_ota_get_uri = {
        .uri = "/api/ota",
        .method = HTTP_GET,
        .handler = api_ota_get_handler,
        .user_ctx = nullptr,
        .is_websocket = false
    };

    httpd_uri_t api_ota_post_uri = {
        .uri = "/api/ota",
        .method = HTTP_POST,
        .handler = api_ota_post_handler,
        .user_ctx = nullptr,
        .is_websocket = false
    };

    httpd_uri_t api_ota_upload_uri = {
        .uri = "/api/ota/upload",
        .method = HTTP_POST,
        .handler = api_ota_upload_handler,
        .user_ctx = nullptr,
        .is_websocket = false
    };

    httpd_uri_t api_ota_check_get_uri = {
        .uri = "/api/ota/check",
        .method = HTTP_GET,
        .handler = api_ota_check_handler,
        .user_ctx = nullptr,
        .is_websocket = false
    };

    httpd_uri_t api_ota_check_post_uri = {
        .uri = "/api/ota/check",
        .method = HTTP_POST,
        .handler = api_ota_check_handler,
        .user_ctx = nullptr,
        .is_websocket = false
    };

    httpd_uri_t api_action_post_uri = {
        .uri = "/api/action",
        .method = HTTP_POST,
        .handler = api_action_post_handler,
        .user_ctx = nullptr,
        .is_websocket = false
    };

    httpd_uri_t api_unit_post_uri = {
        .uri = "/api/unit",
        .method = HTTP_POST,
        .handler = api_unit_post_handler,
        .user_ctx = nullptr,
        .is_websocket = false
    };

    httpd_uri_t api_trim_get_uri = {
        .uri = "/api/trim",
        .method = HTTP_GET,
        .handler = api_trim_get_handler,
        .user_ctx = nullptr,
        .is_websocket = false
    };

    httpd_uri_t api_trim_post_uri = {
        .uri = "/api/trim",
        .method = HTTP_POST,
        .handler = api_trim_post_handler,
        .user_ctx = nullptr,
        .is_websocket = false
    };

    httpd_uri_t api_ai_get_uri = {
        .uri = "/api/ai",
        .method = HTTP_GET,
        .handler = api_ai_get_handler,
        .user_ctx = nullptr,
        .is_websocket = false
    };

    httpd_uri_t api_ai_post_uri = {
        .uri = "/api/ai",
        .method = HTTP_POST,
        .handler = api_ai_post_handler,
        .user_ctx = nullptr,
        .is_websocket = false
    };

    httpd_uri_t api_log_get_uri = {
        .uri = "/api/log",
        .method = HTTP_GET,
        .handler = api_log_get_handler,
        .user_ctx = nullptr,
        .is_websocket = false
    };

    httpd_uri_t api_log_boot_get_uri = {
        .uri = "/api/log/boot",
        .method = HTTP_GET,
        .handler = api_log_boot_get_handler,
        .user_ctx = nullptr,
        .is_websocket = false
    };

    httpd_uri_t api_speak_get_uri = {
        .uri = "/api/speak",
        .method = HTTP_GET,
        .handler = api_speak_get_handler,
        .user_ctx = nullptr,
        .is_websocket = false
    };

    httpd_uri_t api_speak_post_uri = {
        .uri = "/api/speak",
        .method = HTTP_POST,
        .handler = api_speak_post_handler,
        .user_ctx = nullptr,
        .is_websocket = false
    };

    if (httpd_start(&server_handle_, &config) == ESP_OK) {
        auto reg = [](httpd_handle_t handle, const httpd_uri_t* uri) {
            esp_err_t err = httpd_register_uri_handler(handle, uri);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "register %s failed: %s", uri->uri, esp_err_to_name(err));
            }
        };
        reg(server_handle_, &ws_uri);
        reg(server_handle_, &page_uri);
        reg(server_handle_, &trim_guide_uri);
        reg(server_handle_, &speak_uri);
        reg(server_handle_, &api_get_uri);
        reg(server_handle_, &api_post_uri);
        reg(server_handle_, &api_robot_get_uri);
        reg(server_handle_, &api_robot_post_uri);
        reg(server_handle_, &api_ota_get_uri);
        reg(server_handle_, &api_ota_post_uri);
        reg(server_handle_, &api_ota_upload_uri);
        reg(server_handle_, &api_ota_check_get_uri);
        reg(server_handle_, &api_ota_check_post_uri);
        reg(server_handle_, &api_action_post_uri);
        reg(server_handle_, &api_unit_post_uri);
        reg(server_handle_, &api_trim_get_uri);
        reg(server_handle_, &api_trim_post_uri);
        reg(server_handle_, &api_ai_get_uri);
        reg(server_handle_, &api_ai_post_uri);
        reg(server_handle_, &api_log_get_uri);
        reg(server_handle_, &api_log_boot_get_uri);
        reg(server_handle_, &api_speak_get_uri);
        reg(server_handle_, &api_speak_post_uri);
        ESP_LOGI(TAG, "WebSocket + Self-Control server started on port %d (lru purge on)", port);
        return true;
    }

    ESP_LOGE(TAG, "Failed to start WebSocket server");
    server_handle_ = nullptr;
    return false;
}

void WebSocketControlServer::Stop() {
    if (server_handle_) {
        httpd_stop(server_handle_);
        server_handle_ = nullptr;
        clients_.clear();
        ESP_LOGI(TAG, "WebSocket server stopped");
    }
}

void WebSocketControlServer::HandleMessage(httpd_req_t *req, const char* data, size_t len) {
    if (data == nullptr || len == 0) {
        ESP_LOGE(TAG, "Invalid message: data is null or len is 0");
        return;
    }
    
    if (len > 4096) {
        ESP_LOGE(TAG, "Message too long: %zu bytes", len);
        return;
    }
    
    char* temp_buf = (char*)malloc(len + 1);
    if (temp_buf == nullptr) {
        ESP_LOGE(TAG, "Failed to allocate memory");
        return;
    }
    memcpy(temp_buf, data, len);
    temp_buf[len] = '\0';
    
    cJSON* root = cJSON_Parse(temp_buf);
    free(temp_buf);
    
    if (root == nullptr) {
        ESP_LOGE(TAG, "Failed to parse JSON");
        return;
    }

    // 支持两种格式：
    // 1. 完整格式：{"type":"mcp","payload":{...}}
    // 2. 简化格式：直接是MCP payload对象
    
    cJSON* payload = nullptr;
    cJSON* type = cJSON_GetObjectItem(root, "type");
    
    if (type && cJSON_IsString(type) && strcmp(type->valuestring, "mcp") == 0) {
        payload = cJSON_GetObjectItem(root, "payload");
        if (payload != nullptr) {
            cJSON_DetachItemViaPointer(root, payload);
            McpServer::GetInstance().ParseMessage(payload);
            cJSON_Delete(payload); 
        }
    } else {
        payload = cJSON_Duplicate(root, 1);
        if (payload != nullptr) {
            McpServer::GetInstance().ParseMessage(payload);
            cJSON_Delete(payload);
        }
    }
    
    if (payload == nullptr) {
        ESP_LOGE(TAG, "Invalid message format or failed to parse");
    }

    cJSON_Delete(root);
}

void WebSocketControlServer::AddClient(httpd_req_t *req) {
    int sock_fd = httpd_req_to_sockfd(req);
    if (clients_.find(sock_fd) == clients_.end()) {
        clients_[sock_fd] = req;
        ESP_LOGI(TAG, "Client connected: %d (total: %zu)", sock_fd, clients_.size());
    }
}

void WebSocketControlServer::RemoveClient(httpd_req_t *req) {
    int sock_fd = httpd_req_to_sockfd(req);
    clients_.erase(sock_fd);
    ESP_LOGI(TAG, "Client disconnected: %d (total: %zu)", sock_fd, clients_.size());
}

size_t WebSocketControlServer::GetClientCount() const {
    return clients_.size();
}
