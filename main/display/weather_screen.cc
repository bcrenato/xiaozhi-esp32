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
static constexpr int kMaxShowMs = 60000;      // limite maximo com a tela aberta
static constexpr int kMinShowMs = 3000;       // tempo minimo na tela
static constexpr int kAfterSpeechMs = 2500;   // fica mais um pouco depois da fala
static constexpr int kPollMs = 300;           // checagem do estado
static constexpr int64_t kCacheUs = 30LL * 60 * 1000000;  // cache de 30 min
static const char* kTitle = "Nilopolis v2";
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
    // Usa o cliente HTTP do proprio projeto (o mesmo que o OTA usa).
    auto network = Board::GetInstance().GetNetwork();
    auto http = network->CreateHttp(0);
    if (!http) return false;

    if (!http->Open("GET", kUrl)) {
        ESP_LOGW(TAG, "Falha ao abrir conexao");
        return false;
    }
    auto status = http->GetStatusCode();  // std::expected<int, NetworkError>
    if (!status || *status != 200) {
        ESP_LOGW(TAG, "HTTP status %d", status ? *status : -1);
        http->Close();
        return false;
    }
    body = http->ReadAll();
    http->Close();
    return !body.empty();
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

// ---- Icones desenhados com formas do LVGL (sem imagens) -----------------------
static constexpr uint32_t kCorSol = 0xFFC107;
static constexpr uint32_t kCorNuvem = 0xD0D7E1;
static constexpr uint32_t kCorNuvemEscura = 0x7A8494;
static constexpr uint32_t kCorGota = 0x4FC3F7;
static constexpr uint32_t kCorRaio = 0xFFEB3B;
static constexpr uint32_t kCorNeblina = 0x9AA3AF;

static lv_obj_t* Shape(lv_obj_t* parent, int x, int y, int w, int h, int radius, uint32_t color) {
    lv_obj_t* o = lv_obj_create(parent);
    lv_obj_set_size(o, w, h);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_style_radius(o, radius, 0);
    lv_obj_set_style_bg_color(o, lv_color_hex(color), 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(o, 0, 0);
    lv_obj_set_style_pad_all(o, 0, 0);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    return o;
}

static void Cloud(lv_obj_t* p, int dx, int dy, uint32_t color) {
    Shape(p, dx + 4, dy + 18, 46, 16, 8, color);
    Shape(p, dx + 8, dy + 10, 20, 20, LV_RADIUS_CIRCLE, color);
    Shape(p, dx + 20, dy + 3, 26, 26, LV_RADIUS_CIRCLE, color);
}

static void Sun(lv_obj_t* p) {
    Shape(p, 15, 12, 26, 26, LV_RADIUS_CIRCLE, kCorSol);
    static const int off[8][2] = {{0, -21}, {15, -15}, {21, 0}, {15, 15},
                                  {0, 21},  {-15, 15}, {-21, 0}, {-15, -15}};
    for (auto& o : off) {
        Shape(p, 28 + o[0] - 2, 25 + o[1] - 2, 5, 5, LV_RADIUS_CIRCLE, kCorSol);
    }
}

static void Drops(lv_obj_t* p, int n, int h) {
    static const int xs[3] = {14, 26, 38};
    for (int i = 0; i < n; i++) {
        Shape(p, xs[i], 38, 4, h, 2, kCorGota);
    }
}

static void Bolt(lv_obj_t* p) {
    static const lv_point_precise_t pts[] = {{33, 26}, {26, 37}, {33, 37}, {27, 50}};
    lv_obj_t* l = lv_line_create(p);
    lv_line_set_points(l, pts, 4);
    lv_obj_set_style_line_width(l, 4, 0);
    lv_obj_set_style_line_color(l, lv_color_hex(kCorRaio), 0);
    lv_obj_set_style_line_rounded(l, true, 0);
}

static void MakeIcon(lv_obj_t* parent, int code) {
    lv_obj_t* box = lv_obj_create(parent);
    lv_obj_set_size(box, 56, 52);
    lv_obj_set_style_bg_opa(box, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(box, 0, 0);
    lv_obj_set_style_pad_all(box, 0, 0);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_align(box, LV_ALIGN_TOP_MID, 0, 24);

    if (code == 0) {
        Sun(box);                                         // ceu limpo
    } else if (code <= 2) {
        Shape(box, 6, 2, 20, 20, LV_RADIUS_CIRCLE, kCorSol);  // sol com nuvem
        Cloud(box, 6, 8, kCorNuvem);
    } else if (code == 3) {
        Cloud(box, 0, 6, kCorNuvem);                      // nublado
    } else if (code == 45 || code == 48) {                // neblina
        Cloud(box, 0, 0, kCorNuvem);
        Shape(box, 6, 38, 44, 3, 1, kCorNeblina);
        Shape(box, 12, 44, 38, 3, 1, kCorNeblina);
    } else if (code >= 51 && code <= 57) {                // garoa
        Cloud(box, 0, 0, kCorNuvem);
        Drops(box, 3, 4);
        Shape(box, 20, 45, 4, 4, 2, kCorGota);
        Shape(box, 32, 45, 4, 4, 2, kCorGota);
    } else if (code >= 61 && code <= 67) {                // chuva
        Cloud(box, 0, 0, kCorNuvemEscura);
        Drops(box, 3, 10);
    } else if (code >= 80 && code <= 82) {                // pancadas
        Cloud(box, 0, 0, kCorNuvemEscura);
        Drops(box, 3, 12);
    } else if (code >= 95) {                              // trovoada
        Cloud(box, 0, 0, kCorNuvemEscura);
        Bolt(box);
        Shape(box, 14, 38, 4, 9, 2, kCorGota);
        Shape(box, 42, 38, 4, 9, 2, kCorGota);
    } else {
        Cloud(box, 0, 6, kCorNuvem);                      // desconhecido
    }
}
// ------------------------------------------------------------------------------

static lv_timer_t* poll_timer = nullptr;
static uint32_t shown_at = 0;
static bool heard_speaking = false;
static uint32_t not_speaking_since = 0;

static void CloseOverlay() {
    if (overlay) {
        lv_obj_delete(overlay);
        overlay = nullptr;
    }
    if (poll_timer) {
        lv_timer_t* t = poll_timer;
        poll_timer = nullptr;
        lv_timer_delete(t);
    }
}

// Fecha quando a placa terminou de falar (ou no limite maximo).
static void PollCb(lv_timer_t*) {
    uint32_t elapsed = lv_tick_elaps(shown_at);
    bool speaking = Application::GetInstance().GetDeviceState() == kDeviceStateSpeaking;

    if (speaking) {
        heard_speaking = true;
        not_speaking_since = 0;
    } else if (heard_speaking && not_speaking_since == 0) {
        not_speaking_since = lv_tick_get();
    }

    bool speech_done = heard_speaking && not_speaking_since != 0 &&
                       lv_tick_elaps(not_speaking_since) > kAfterSpeechMs;
    if ((speech_done && elapsed > kMinShowMs) || elapsed > kMaxShowMs) {
        CloseOverlay();
    }
}

static void ShowOverlay(const Days& days) {
    auto display = Board::GetInstance().GetDisplay();
    DisplayLockGuard lock(display);

    CloseOverlay();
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

        lv_obj_t* nome = lv_label_create(col);
        lv_label_set_text(nome, days[i].name);
        lv_obj_set_style_text_color(nome, lv_color_white(), 0);
        lv_obj_align(nome, LV_ALIGN_TOP_MID, 0, 2);

        ESP_LOGI(TAG, "Dia %d codigo=%d", i, days[i].code);
        MakeIcon(col, days[i].code);

        lv_obj_t* info = lv_label_create(col);
        lv_label_set_text_fmt(info, "%s\n%d/%d\n%d%%", Condition(days[i].code),
                              days[i].tmin, days[i].tmax, days[i].rain);
        lv_obj_set_style_text_color(info, lv_color_white(), 0);
        lv_obj_set_style_text_align(info, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_line_space(info, 4, 0);
        lv_obj_align(info, LV_ALIGN_BOTTOM_MID, 0, -2);
    }

    shown_at = lv_tick_get();
    heard_speaking = false;
    not_speaking_since = 0;
    poll_timer = lv_timer_create(PollCb, kPollMs, nullptr);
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
