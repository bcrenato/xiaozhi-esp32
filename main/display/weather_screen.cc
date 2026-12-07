#include "weather_screen.h"

#include <array>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string>

#include <cJSON.h>
#include <esp_crt_bundle.h>
#include <esp_http_client.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <lvgl.h>

#include "application.h"
#include "board.h"
#include "display.h"

#define TAG "Weather"

// ---- Ajustes ---------------------------------------------------------------
static constexpr int kShowMs = 15000;                 // tempo com a tela de clima
static constexpr int64_t kCacheUs = 30LL * 60 * 1000000;  // cache de 30 min
static const char* kTitle = "Nilopolis";
static const char* kUrl =
    "https://api.open-meteo.com/v1/forecast?latitude=-22.8075&longitude=-43.4136"
    "&daily=weather_code,temperature_2m_max,temperature_2m_min,precipitation_probability_max"
    "&timezone=America%2FSao_Paulo&forecast_days=3";
// ----------------------------------------------------------------------------

struct Day {
    char name[8];
    int tmin;
    int tmax;
    int rain;
    int code;
};
using Days = std::array<Day, 3>;

static std::atomic<bool> busy{false};
static Days cache;
static int64_t cache_time_us = 0;
static lv_obj_t* overlay = nullptr;

static bool Matches(const char* text) {
    std::string t(text);
    for (auto& c : t) c = (char)tolower((unsigned char)c);
    static const char* keys[] = {"clima", "previs", "temperatura", "vai chover", "chuva"};
    for (auto k : keys) {
        if (t.find(k) != std::string::npos) return true;
    }
    return false;
}

static const char* Condition(int code) {
    if (code == 0) return "Sol";
    if (code <= 2) return "Parcial";
    if (code == 3) return "Nublado";
    if (code == 45 || code == 48) return "Neblina";
    if (code >= 51 && code <= 57) return "Garoa";
    if (code >= 61 && code <= 67) return "Chuva";
    if (code >= 80 && code <= 82) return "Pancadas";
    if (code >= 95) return "Trovoada";
    return "Variavel";
}

static bool Download(std::string& body) {
    esp_http_client_config_t cfg = {};
    cfg.url = kUrl;
    cfg.timeout_ms = 5000;
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) return false;

    bool ok = false;
    if (esp_http_client_open(client, 0) == ESP_OK) {
        esp_http_client_fetch_headers(client);
        if (esp_http_client_get_status_code(client) == 200) {
            char buf[512];
            int n;
            while ((n = esp_http_client_read(client, buf, sizeof(buf))) > 0) {
                body.append(buf, n);
                if (body.size() > 6000) break;
            }
            ok = !body.empty();
        } else {
            ESP_LOGW(TAG, "HTTP status %d", esp_http_client_get_status_code(client));
        }
    }
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    return ok;
}

static int NumAt(const cJSON* arr, int i) {
    cJSON* it = cJSON_GetArrayItem(arr, i);
    return cJSON_IsNumber(it) ? (int)lround(it->valuedouble) : 0;
}

static bool Fetch(Days& out) {
    std::string body;
    if (!Download(body)) return false;

    cJSON* root = cJSON_Parse(body.c_str());
    if (!root) return false;
    bool ok = false;
    cJSON* daily = cJSON_GetObjectItem(root, "daily");
    cJSON* time_a = cJSON_GetObjectItem(daily, "time");
    cJSON* code_a = cJSON_GetObjectItem(daily, "weather_code");
    cJSON* max_a = cJSON_GetObjectItem(daily, "temperature_2m_max");
    cJSON* min_a = cJSON_GetObjectItem(daily, "temperature_2m_min");
    cJSON* rain_a = cJSON_GetObjectItem(daily, "precipitation_probability_max");
    if (cJSON_GetArraySize(time_a) >= 3) {
        static const char* wd[] = {"Dom", "Seg", "Ter", "Qua", "Qui", "Sex", "Sab"};
        for (int i = 0; i < 3; i++) {
            Day& d = out[i];
            d.tmin = NumAt(min_a, i);
            d.tmax = NumAt(max_a, i);
            d.rain = NumAt(rain_a, i);
            d.code = NumAt(code_a, i);
            snprintf(d.name, sizeof(d.name), "%s", i == 0 ? "Hoje" : "---");
            cJSON* ts = cJSON_GetArrayItem(time_a, i);
            int y, m, dd;
            if (i > 0 && cJSON_IsString(ts) && sscanf(ts->valuestring, "%d-%d-%d", &y, &m, &dd) == 3) {
                struct tm tmv = {};
                tmv.tm_year = y - 1900;
                tmv.tm_mon = m - 1;
                tmv.tm_mday = dd;
                tmv.tm_hour = 12;
                mktime(&tmv);  // preenche tm_wday
                snprintf(d.name, sizeof(d.name), "%s", wd[tmv.tm_wday]);
            }
        }
        ok = true;
    }
    cJSON_Delete(root);
    return ok;
}

static void CloseCb(lv_timer_t*) {
    // Timer com repeat_count 1: o LVGL apaga o timer sozinho depois desta chamada.
    if (overlay) {
        lv_obj_delete(overlay);
        overlay = nullptr;
    }
}

static void ShowOverlay(const Days& days) {
    auto display = Board::GetInstance().GetDisplay();
    DisplayLockGuard lock(display);

    if (overlay) {
        lv_obj_delete(overlay);
        overlay = nullptr;
    }
    overlay = lv_obj_create(lv_layer_top());
    lv_obj_set_size(overlay, LV_PCT(100), LV_PCT(100));
    lv_obj_set_pos(overlay, 0, 0);
    lv_obj_set_style_bg_color(overlay, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(overlay, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(overlay, 0, 0);
    lv_obj_set_style_radius(overlay, 0, 0);
    lv_obj_set_style_pad_all(overlay, 0, 0);
    lv_obj_remove_flag(overlay, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t* title = lv_label_create(overlay);
    lv_label_set_text(title, kTitle);
    lv_obj_set_style_text_color(title, lv_color_white(), 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 10);

    for (int i = 0; i < 3; i++) {
        lv_obj_t* col = lv_obj_create(overlay);
        lv_obj_set_size(col, 72, 170);
        lv_obj_align(col, LV_ALIGN_LEFT_MID, 6 + i * 78, 14);
        lv_obj_set_style_bg_color(col, lv_color_hex(0x202020), 0);
        lv_obj_set_style_border_width(col, 0, 0);
        lv_obj_set_style_radius(col, 8, 0);
        lv_obj_set_style_pad_all(col, 2, 0);
        lv_obj_remove_flag(col, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t* l = lv_label_create(col);
        lv_label_set_text_fmt(l, "%s\n\n%s\n\n%d/%d\n\n%d%%", days[i].name,
                              Condition(days[i].code), days[i].tmin, days[i].tmax, days[i].rain);
        lv_obj_set_style_text_color(l, lv_color_white(), 0);
        lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_center(l);
    }

    lv_timer_t* t = lv_timer_create(CloseCb, kShowMs, nullptr);
    lv_timer_set_repeat_count(t, 1);
}

static void WeatherTask(void*) {
    Days d;
    bool ok = false;
    int64_t now = esp_timer_get_time();
    if (cache_time_us != 0 && now - cache_time_us < kCacheUs) {
        d = cache;
        ok = true;
    } else if (Fetch(d)) {
        cache = d;
        cache_time_us = now;
        ok = true;
    } else {
        ESP_LOGW(TAG, "Falha ao buscar clima");
    }

    if (ok) {
        Application::GetInstance().Schedule([d]() { ShowOverlay(d); });
    }
    busy = false;
    vTaskDelete(nullptr);
}

void WeatherScreen_MaybeShow(const char* spoken_text) {
    if (!spoken_text || !Matches(spoken_text)) return;
    if (busy.exchange(true)) return;  // ja tem uma busca em andamento
    if (xTaskCreate(WeatherTask, "weather", 10240, nullptr, 3, nullptr) != pdPASS) {
        busy = false;
        ESP_LOGW(TAG, "Sem memoria para a tarefa");
    }
}
