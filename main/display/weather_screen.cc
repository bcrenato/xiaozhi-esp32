#include "weather_screen.h"

#include <array>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>

#include <esp_log.h>
#include <lvgl.h>

#include "application.h"
#include "board.h"
#include "display.h"
#include "settings.h"

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <esp_http_client.h>
#include <esp_crt_bundle.h>
#include <cJSON.h>

#define TAG "Weather"

// ---- Ajustes ---------------------------------------------------------------
static constexpr int kMaxShowMs = 60000;      // limite maximo com a tela aberta
static constexpr int kMinShowMs = 3000;       // tempo minimo na tela
static constexpr int kAfterSpeechMs = 2500;   // fica mais um pouco depois da fala
static constexpr int kPollMs = 1000;           // checagem do estado
static constexpr int kCityMaxChars = 22;
// ----------------------------------------------------------------------------

struct Day {
    char name[12];
    int tmin;
    int tmax;
    int rain;
    int code;
};
using Days = std::array<Day, 3>;

static lv_obj_t* overlay = nullptr;
static lv_obj_t* clock_label = nullptr;
static lv_timer_t* poll_timer = nullptr;
static uint32_t shown_at = 0;
static bool heard_speaking = false;
static uint32_t not_speaking_since = 0;
static bool s_idle_saver_mode = false;
static std::string s_showing_city;  // cidade atualmente em tela (evita recriar igual)

static lv_obj_t* fx_layer = nullptr;
static std::vector<lv_obj_t*> fx_objs;
static std::vector<std::array<lv_point_precise_t, 2>> rain_pts;
static std::vector<std::array<lv_point_precise_t, 4>> bolt_pts;

static Days s_last_days{{
    Day{"HOJE", 20, 30, 20, 0},
    Day{"SEX", 21, 28, 30, 2},
    Day{"SAB", 19, 25, 70, 61},
}};
static std::string s_last_city = "NILÓPOLIS";
static std::string s_idle_city;  // cidade fixa para a protecao de tela (se definida)
static bool s_has_last_weather = false;  // so vira true com dados reais
static bool s_city_loaded = false;

static void EnsureCityLoaded() {
    if (s_city_loaded) return;
    s_city_loaded = true;
    Settings settings("weather", false);
    std::string saved = settings.GetString("city", "");
    if (!saved.empty()) {
        s_last_city = saved;
    }
    // Carrega a cidade fixa da protecao de tela, se houver
    std::string saved_idle = settings.GetString("idle_city", "");
    if (!saved_idle.empty()) {
        s_idle_city = saved_idle;
    }
}

static void SaveCityToNvs(const std::string& city) {
    if (city.empty()) return;
    Settings settings("weather", true);
    settings.SetString("city", city);
    s_city_loaded = true;
}

static void SaveIdleCityToNvs(const std::string& city) {
    if (city.empty()) return;
    Settings settings("weather", true);
    settings.SetString("idle_city", city);
    s_city_loaded = true;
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

static void FillWeekdays(Days& days) {
    static const char* kShortWeekdays[7] = {"DOM", "SEG", "TER", "QUA", "QUI", "SEX", "SAB"};
    snprintf(days[0].name, sizeof(days[0].name), "HOJE");

    time_t now = time(nullptr);
    struct tm tm_info;
    if (now > 1700000000 && localtime_r(&now, &tm_info)) {
        for (int i = 1; i < 3; i++) {
            int wday = (tm_info.tm_wday + i) % 7;
            snprintf(days[i].name, sizeof(days[i].name), "%s", kShortWeekdays[wday]);
        }
    }
}

static std::string TruncateUtf8(const std::string& s, int max_chars) {
    int chars = 0;
    for (size_t i = 0; i < s.size(); i++) {
        if ((static_cast<unsigned char>(s[i]) & 0xC0) != 0x80) {  // inicio de caractere
            if (chars == max_chars) return s.substr(0, i);
            chars++;
        }
    }
    return s;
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
    lv_obj_align(box, LV_ALIGN_TOP_MID, 0, 20);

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
// ---- Tema dinamico e efeitos animados no LVGL ------------------------------
struct WeatherVisualTheme {
    uint32_t bg_color;
    uint32_t card_color;
    uint32_t clock_color;
    uint32_t city_color;
    uint32_t text_color;
    int effect_mode;  // 0=limpo/azul, 1=nuvens, 2=chuva, 3=trovoada, 4=geada
};

static WeatherVisualTheme GetWeatherVisualTheme(const Day& today) {
    if (today.tmin <= 0) {
        return {0x0F2942, 0x1D4363, 0xB3E5FC, 0xE1F5FE, 0xFFFFFF, 4};
    }
    if (today.code >= 95) {
        return {0x091326, 0x152847, 0xFFE066, 0x90E0EF, 0xFFFFFF, 3};
    }
    if (today.code >= 51 && today.code <= 82) {
        return {0x082032, 0x113654, 0x64D8FF, 0xB8E1FF, 0xFFFFFF, 2};
    }
    if (today.code == 0) {
        return {0x0B3954, 0x16557A, 0xFFD166, 0xE0F7FA, 0xFFFFFF, 0};
    }
    return {0x102A43, 0x1E4266, 0x72EFDD, 0xCFE8FF, 0xFFFFFF, 1};
}

static void ClearWeatherEffects() {
    if (fx_layer) {
        lv_anim_delete(fx_layer, nullptr);
    }
    for (lv_obj_t* obj : fx_objs) {
        if (obj) {
            lv_anim_delete(obj, nullptr);
        }
    }
    fx_objs.clear();
    rain_pts.clear();
    bolt_pts.clear();
    fx_layer = nullptr;
}

static void RainAnimYCb(void* var, int32_t v) {
    lv_obj_t* obj = static_cast<lv_obj_t*>(var);
    if (obj) {
        lv_obj_set_y(obj, v);
    }
}

static void CloudAnimXCb(void* var, int32_t v) {
    lv_obj_t* obj = static_cast<lv_obj_t*>(var);
    if (obj) {
        lv_obj_set_x(obj, v);
    }
}

static void BoltAnimOpaCb(void* var, int32_t v) {
    lv_obj_t* obj = static_cast<lv_obj_t*>(var);
    if (obj) {
        lv_obj_set_style_opa(obj, static_cast<lv_opa_t>(v), 0);
    }
}

static void BuildWeatherEffects(lv_obj_t* parent, int mode, int code) {
    ClearWeatherEffects();
    if (!parent) return;

    fx_layer = lv_obj_create(parent);
    lv_obj_set_size(fx_layer, LV_PCT(100), LV_PCT(100));
    lv_obj_set_pos(fx_layer, 0, 0);
    lv_obj_set_style_bg_opa(fx_layer, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(fx_layer, 0, 0);
    lv_obj_set_style_pad_all(fx_layer, 0, 0);
    lv_obj_remove_flag(fx_layer, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(fx_layer, LV_OBJ_FLAG_CLICKABLE);

    if (mode == 2 || mode == 3) {
        // Chuva / Garoa / Pancadas / Trovoada: tracos inclinados caindo
        int drops_count = (code >= 80 || mode == 3) ? 18 : ((code >= 51 && code <= 57) ? 9 : 14);
        int drop_len = (code >= 80 || mode == 3) ? 12 : 9;
        uint32_t duration = (code >= 80 || mode == 3) ? 550 : 850;
        uint32_t drop_color = (mode == 3) ? 0x90E0EF : 0x64D8FF;

        rain_pts.reserve(drops_count);
        fx_objs.reserve(drops_count + 2);

        for (int i = 0; i < drops_count; i++) {
            int x = 8 + ((i * 29) % 216);
            int y0 = -20 - ((i * 19) % 80);
            rain_pts.push_back({{{static_cast<lv_coord_t>(drop_len / 2), 0},
                                 {0, static_cast<lv_coord_t>(drop_len)}}});

            lv_obj_t* line = lv_line_create(fx_layer);
            lv_line_set_points(line, rain_pts.back().data(), 2);
            lv_obj_set_pos(line, x, y0);
            lv_obj_set_style_line_width(line, 2, 0);
            lv_obj_set_style_line_color(line, lv_color_hex(drop_color), 0);
            lv_obj_set_style_line_opa(line, LV_OPA_70, 0);
            lv_obj_set_style_line_rounded(line, true, 0);
            lv_obj_remove_flag(line, LV_OBJ_FLAG_CLICKABLE);
            fx_objs.push_back(line);

            lv_anim_t a;
            lv_anim_init(&a);
            lv_anim_set_var(&a, line);
            lv_anim_set_values(&a, y0, 245);
            lv_anim_set_duration(&a, duration + ((i % 4) * 110));
            lv_anim_set_delay(&a, (i % 6) * 90);
            lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
            lv_anim_set_exec_cb(&a, RainAnimYCb);
            lv_anim_start(&a);
        }

        if (mode == 3) {
            // Raio em zigue-zague para trovoada
            bolt_pts.push_back({{{120, 42}, {108, 62}, {124, 62}, {110, 86}}});
            lv_obj_t* bolt = lv_line_create(fx_layer);
            lv_line_set_points(bolt, bolt_pts.back().data(), 4);
            lv_obj_set_style_line_width(bolt, 3, 0);
            lv_obj_set_style_line_color(bolt, lv_color_hex(0xFFE066), 0);
            lv_obj_set_style_line_rounded(bolt, true, 0);
            lv_obj_remove_flag(bolt, LV_OBJ_FLAG_CLICKABLE);
            fx_objs.push_back(bolt);

            lv_anim_t flash;
            lv_anim_init(&flash);
            lv_anim_set_var(&flash, bolt);
            lv_anim_set_values(&flash, LV_OPA_TRANSP, LV_OPA_COVER);
            lv_anim_set_duration(&flash, 220);
            lv_anim_set_playback_duration(&flash, 260);
            lv_anim_set_repeat_delay(&flash, 1400);
            lv_anim_set_repeat_count(&flash, LV_ANIM_REPEAT_INFINITE);
            lv_anim_set_exec_cb(&flash, BoltAnimOpaCb);
            lv_anim_start(&flash);
        }
    } else if (mode == 1) {
        // Nuvens suaves deslizando
        for (int i = 0; i < 3; i++) {
            int y = 44 + i * 58;
            int x0 = -70 - i * 45;
            lv_obj_t* cloud = lv_obj_create(fx_layer);
            lv_obj_set_size(cloud, 64, 18);
            lv_obj_set_pos(cloud, x0, y);
            lv_obj_set_style_radius(cloud, 9, 0);
            lv_obj_set_style_bg_color(cloud, lv_color_hex(0x90E0EF), 0);
            lv_obj_set_style_bg_opa(cloud, LV_OPA_20, 0);
            lv_obj_set_style_border_width(cloud, 0, 0);
            lv_obj_remove_flag(cloud, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_remove_flag(cloud, LV_OBJ_FLAG_CLICKABLE);
            fx_objs.push_back(cloud);

            lv_anim_t a;
            lv_anim_init(&a);
            lv_anim_set_var(&a, cloud);
            lv_anim_set_values(&a, x0, 250);
            lv_anim_set_duration(&a, 5200 + i * 1300);
            lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
            lv_anim_set_exec_cb(&a, CloudAnimXCb);
            lv_anim_start(&a);
        }
    } else if (mode == 4) {
        // Geada / cristais frios caindo devagar
        for (int i = 0; i < 12; i++) {
            int x = 12 + ((i * 21) % 212);
            int y0 = -16 - ((i * 17) % 70);
            lv_obj_t* frost = lv_obj_create(fx_layer);
            lv_obj_set_size(frost, 6, 6);
            lv_obj_set_pos(frost, x, y0);
            lv_obj_set_style_radius(frost, 2, 0);
            lv_obj_set_style_bg_color(frost, lv_color_hex(0xE0F7FA), 0);
            lv_obj_set_style_bg_opa(frost, LV_OPA_70, 0);
            lv_obj_set_style_border_width(frost, 0, 0);
            lv_obj_remove_flag(frost, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_remove_flag(frost, LV_OBJ_FLAG_CLICKABLE);
            fx_objs.push_back(frost);

            lv_anim_t a;
            lv_anim_init(&a);
            lv_anim_set_var(&a, frost);
            lv_anim_set_values(&a, y0, 245);
            lv_anim_set_duration(&a, 2400 + ((i % 4) * 400));
            lv_anim_set_delay(&a, (i % 5) * 180);
            lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
            lv_anim_set_exec_cb(&a, RainAnimYCb);
            lv_anim_start(&a);
        }
    }
}
// ------------------------------------------------------------------------------




static void CloseOverlay() {
    ClearWeatherEffects();
    if (poll_timer) {
        lv_timer_t* t = poll_timer;
        poll_timer = nullptr;
        lv_timer_delete(t);
    }
    if (overlay) {
        lv_obj_t* o = overlay;
        overlay = nullptr;
        clock_label = nullptr;
        lv_obj_delete(o);
    } else {
        clock_label = nullptr;
    }
    s_showing_city.clear();
}

static void UpdateClockLabel() {
    if (!overlay || !clock_label) return;
    if (lv_obj_has_flag(overlay, LV_OBJ_FLAG_HIDDEN)) return;

    time_t now = time(nullptr);
    struct tm tm_info;
    if (now > 1700000000 && localtime_r(&now, &tm_info)) {
        char time_buf[16];
        strftime(time_buf, sizeof(time_buf), "%H:%M", &tm_info);
        if (strcmp(lv_label_get_text(clock_label), time_buf) != 0) {
            lv_label_set_text(clock_label, time_buf);
        }
    }
}

// Oculta e pausa o timer dentro do PollCb em vez de deletar widgets/timer no meio do tick.
// Oculta e pausa o timer dentro do PollCb em vez de deletar widgets/timer no meio do tick.
static void PollCb(lv_timer_t* timer) {
    if (!overlay) {
        if (timer) {
            lv_timer_pause(timer);
        }
        return;
    }

    auto state = Application::GetInstance().GetDeviceState();

    // Se estava na protecao de tela e saiu do repouso (ex: falou Alexa ou apertou botao), oculta na hora
    if (s_idle_saver_mode && state != kDeviceStateIdle) {
        ESP_LOGI(TAG, "Saindo do repouso (state=%d): ocultando clima", static_cast<int>(state));
        s_idle_saver_mode = false;
        lv_obj_add_flag(overlay, LV_OBJ_FLAG_HIDDEN);
        if (timer) {
            lv_timer_pause(timer);
        }
        return;
    }

    uint32_t elapsed = lv_tick_elaps(shown_at);
    bool speaking = (state == kDeviceStateSpeaking);

    ESP_LOGI(TAG, "Poll: overlay=%p hidden=%d idle_saver=%d speaking=%d",
             overlay,
             overlay ? lv_obj_has_flag(overlay, LV_OBJ_FLAG_HIDDEN) : -1,
             s_idle_saver_mode,
             speaking);

    if (speaking) {
        heard_speaking = true;
        not_speaking_since = 0;
    } else if (heard_speaking && not_speaking_since == 0) {
        not_speaking_since = lv_tick_get();
    }

    UpdateClockLabel();

    bool speech_done = heard_speaking && not_speaking_since != 0 &&
                       lv_tick_elaps(not_speaking_since) > kAfterSpeechMs;
    bool is_idle_state = s_idle_saver_mode || (state == kDeviceStateIdle);
    if (!is_idle_state && ((speech_done && elapsed > kMinShowMs) || elapsed > kMaxShowMs)) {
        ESP_LOGI(TAG, "Ocultando clima (speech_done=%d, elapsed=%lu, state=%d)",
                 speech_done,
                 static_cast<unsigned long>(elapsed),
                 static_cast<int>(state));
        lv_obj_add_flag(overlay, LV_OBJ_FLAG_HIDDEN);
        if (timer) {
            lv_timer_pause(timer);
        }
    }
}

static void ShowOverlay(const Days& days, const std::string& city) {
    // Não recria o overlay se já estiver mostrando a mesma cidade (evita duplicação).
    if (overlay && !lv_obj_has_flag(overlay, LV_OBJ_FLAG_HIDDEN) &&
        s_showing_city == city) {
        ESP_LOGI(TAG, "Clima já em tela para %s, ignorando duplicata", city.c_str());
        return;
    }

    auto display = Board::GetInstance().GetDisplay();
    DisplayLockGuard lock(display);

    if (!lock) {
        ESP_LOGE(TAG, "Falha ao bloquear display para mostrar clima");
        return;
    }

    CloseOverlay();
    // Aberto em repouso = protecao de tela (fecha assim que sair do repouso)
    s_idle_saver_mode = Application::GetInstance().GetDeviceState() == kDeviceStateIdle;
    s_showing_city = city;

    ESP_LOGI(TAG, "ShowOverlay: criando tela de clima para %s", city.c_str());

    Days days_to_show = days;
    FillWeekdays(days_to_show);

    WeatherVisualTheme theme = GetWeatherVisualTheme(days_to_show[0]);

    overlay = lv_obj_create(lv_layer_top());
    lv_obj_set_size(overlay, LV_PCT(100), LV_PCT(100));
    lv_obj_set_pos(overlay, 0, 0);
    lv_obj_set_style_bg_color(overlay, lv_color_hex(theme.bg_color), 0);
    lv_obj_set_style_bg_opa(overlay, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(overlay, 0, 0);
    lv_obj_set_style_radius(overlay, 0, 0);
    lv_obj_set_style_pad_all(overlay, 0, 0);
    lv_obj_remove_flag(overlay, LV_OBJ_FLAG_SCROLLABLE);

    BuildWeatherEffects(overlay, theme.effect_mode, days_to_show[0].code);

    const lv_font_t* font = lv_obj_get_style_text_font(lv_screen_active(), LV_PART_MAIN);
    const lv_font_t* clock_font = &lv_font_montserrat_14;

    // Hora em destaque no topo
    clock_label = lv_label_create(overlay);
    lv_label_set_text(clock_label, "--:--");
    lv_obj_set_style_text_font(clock_label, clock_font, 0);
    lv_obj_set_style_text_color(clock_label, lv_color_hex(theme.clock_color), 0);
    lv_obj_align(clock_label, LV_ALIGN_TOP_MID, 0, 2);
    UpdateClockLabel();

    // Cidade logo abaixo da hora
    lv_obj_t* title = lv_label_create(overlay);
    lv_label_set_text(title, TruncateUtf8(city, kCityMaxChars).c_str());
    lv_obj_set_style_text_font(title, font, 0);
    lv_obj_set_style_text_color(title, lv_color_hex(theme.city_color), 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 26);

    // 3 cartoes de dias
    for (int i = 0; i < 3; i++) {
        lv_obj_t* col = lv_obj_create(overlay);
        lv_obj_set_size(col, 72, 168);
        lv_obj_align(col, LV_ALIGN_LEFT_MID, 6 + i * 78, 26);
        lv_obj_set_style_bg_color(col, lv_color_hex(theme.card_color), 0);
        lv_obj_set_style_bg_opa(col, LV_OPA_80, 0);
        lv_obj_set_style_border_width(col, 0, 0);
        lv_obj_set_style_radius(col, 8, 0);
        lv_obj_set_style_pad_all(col, 2, 0);
        lv_obj_remove_flag(col, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t* nome = lv_label_create(col);
        lv_label_set_text(nome, days_to_show[i].name);
        lv_obj_set_style_text_font(nome, font, 0);
        lv_obj_set_style_text_color(nome, lv_color_hex(theme.text_color), 0);
        lv_obj_align(nome, LV_ALIGN_TOP_MID, 0, 2);

        ESP_LOGI(TAG, "Dia %d codigo=%d", i, days_to_show[i].code);
        MakeIcon(col, days_to_show[i].code);

        lv_obj_t* info = lv_label_create(col);
        lv_label_set_text_fmt(info, "%d°C\n%d°C\n%s",
                              days_to_show[i].tmax, days_to_show[i].tmin,
                              Condition(days_to_show[i].code));
        lv_obj_set_style_text_font(info, font, 0);
        lv_obj_set_style_text_color(info, lv_color_hex(theme.text_color), 0);
        lv_obj_set_style_text_align(info, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_line_space(info, 1, 0);
        lv_obj_align(info, LV_ALIGN_BOTTOM_MID, 0, -2);
    }

    lv_obj_remove_flag(overlay, LV_OBJ_FLAG_HIDDEN);
    shown_at = lv_tick_get();
    heard_speaking = false;
    not_speaking_since = 0;
    if (!poll_timer) {
        poll_timer = lv_timer_create(PollCb, kPollMs, nullptr);
    } else {
        lv_timer_set_period(poll_timer, kPollMs);
        lv_timer_resume(poll_timer);
    }
}

// Converte texto de condicao para codigo Open-Meteo (aceita numeros ou palavras).
static int ParseWeatherCode(const std::string& s) {
    // Se ja eh um numero, usa diretamente
    if (!s.empty() && std::isdigit(static_cast<unsigned char>(s[0]))) {
        return std::atoi(s.c_str());
    }
    std::string c;
    c.reserve(s.size());
    for (unsigned char ch : s) c.push_back(static_cast<char>(std::tolower(ch)));
    if (c.find("trovoada") != std::string::npos || c.find("raio") != std::string::npos ||
        c.find("tempestade") != std::string::npos) return 95;
    if (c.find("pancada") != std::string::npos || c.find("forte") != std::string::npos) return 80;
    if (c.find("garoa") != std::string::npos || c.find("chuvisco") != std::string::npos) return 53;
    if (c.find("chuva") != std::string::npos) return 61;
    if (c.find("neblina") != std::string::npos || c.find("nevoeiro") != std::string::npos) return 45;
    if (c.find("nublado") != std::string::npos || c.find("encoberto") != std::string::npos) return 3;
    if (c.find("parcial") != std::string::npos || c.find("nuvens") != std::string::npos) return 2;
    if (c.find("geada") != std::string::npos || c.find("neve") != std::string::npos ||
        c.find("frio") != std::string::npos || c.find("gelo") != std::string::npos) return 71;
    return 0; // sol / ceu limpo
}

// Formato enviado pelo servidor:
//   Cidade|Hoje,22,31,20,63|Sex,23,33,10,53|Sab,21,28,60,81
//   (nome do dia, minima, maxima, % de chuva, codigo de clima da Open-Meteo)
// Aceita numeros ou palavras (ex: "chuva", "sol") nos campos rain e code.
static bool Parse(const std::string& payload, std::string& city, Days& days) {
    std::vector<std::string> parts;
    size_t start = 0;
    while (true) {
        size_t pos = payload.find('|', start);
        if (pos == std::string::npos) {
            parts.push_back(payload.substr(start));
            break;
        }
        parts.push_back(payload.substr(start, pos - start));
        start = pos + 1;
    }
    if (parts.size() < 4) return false;
    city = parts[0];
    for (int i = 0; i < 3; i++) {
        // Split por virgula
        std::vector<std::string> fields;
        size_t fs = 0;
        while (true) {
            size_t fp = parts[i + 1].find(',', fs);
            if (fp == std::string::npos) {
                fields.push_back(parts[i + 1].substr(fs));
                break;
            }
            fields.push_back(parts[i + 1].substr(fs, fp - fs));
            fs = fp + 1;
        }
        if (fields.size() < 5) return false;

        char name[12] = {0};
        snprintf(name, sizeof(name), "%s", fields[0].c_str());

        int tmin = 0, tmax = 0, rain = 0, code = 0;
        if (!fields[1].empty()) tmin = std::atoi(fields[1].c_str());
        if (!fields[2].empty()) tmax = std::atoi(fields[2].c_str());
        if (!fields[3].empty()) rain = std::atoi(fields[3].c_str());
        code = ParseWeatherCode(fields[4]);

        snprintf(days[i].name, sizeof(days[i].name), "%s", name);
        days[i].tmin = tmin;
        days[i].tmax = tmax;
        days[i].rain = rain;
        days[i].code = code;
    }
    return true;
}

// ============================================================================
// Consulta direta à API Open-Meteo (geocoding + forecast, sem chave de API)
// ============================================================================

static esp_err_t http_event_handler(esp_http_client_event_t* evt) {
    auto* ctx = static_cast<std::string*>(evt->user_data);
    if (evt->event_id == HTTP_EVENT_ON_DATA && ctx) {
        ctx->append(static_cast<const char*>(evt->data), evt->data_len);
    }
    return ESP_OK;
}

static std::string UrlEncode(const std::string& value) {
    std::string encoded;
    encoded.reserve(value.size() * 2);
    for (unsigned char c : value) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            encoded.push_back(static_cast<char>(c));
        } else {
            char buf[4];
            snprintf(buf, sizeof(buf), "%%%02X", c);
            encoded += buf;
        }
    }
    return encoded;
}

static std::string HttpGet(const std::string& url) {
    std::string result;
    esp_http_client_config_t config = {};
    config.url = url.c_str();
    config.crt_bundle_attach = esp_crt_bundle_attach;  // valida o certificado HTTPS
    config.event_handler = http_event_handler;
    config.user_data = &result;
    config.timeout_ms = 10000;
    config.buffer_size = 2048;

    esp_http_client_handle_t client = esp_http_client_init(&config);
    esp_err_t err = esp_http_client_perform(client);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "HTTP GET falhou (%s): %s", esp_err_to_name(err), url.c_str());
    }
    esp_http_client_cleanup(client);
    return result;
}

// Tarefa em segundo plano: faz geocoding + forecast da Open-Meteo e agenda a exibição na task principal.
static void WeatherFetchTask(void* param) {
    std::string* city_ptr = static_cast<std::string*>(param);
    std::string city = *city_ptr;
    delete city_ptr;

    bool ok = false;
    Days days{};
    static const char* kDefaultNames[3] = {"HOJE", "AMANHA", "DEPOIS"};
    for (int i = 0; i < 3; i++) {
        snprintf(days[i].name, sizeof(days[i].name), "%s", kDefaultNames[i]);
        days[i].tmin = 18;
        days[i].tmax = 26;
        days[i].rain = 20;
        days[i].code = 0;
    }

    // 1) Geocoding: nome da cidade -> latitude/longitude
    std::string encoded_city = UrlEncode(city);
    std::string geo_url = "https://geocoding-api.open-meteo.com/v1/search?name=" + encoded_city +
                          "&count=1&language=pt&format=json";
    std::string geo_resp = HttpGet(geo_url);

    double lat = 0.0, lon = 0.0;
    cJSON* geo = cJSON_Parse(geo_resp.c_str());
    if (geo) {
        cJSON* results = cJSON_GetObjectItem(geo, "results");
        if (cJSON_IsArray(results) && cJSON_GetArraySize(results) > 0) {
            cJSON* first = cJSON_GetArrayItem(results, 0);
            cJSON* lat_item = cJSON_GetObjectItem(first, "latitude");
            cJSON* lon_item = cJSON_GetObjectItem(first, "longitude");
            if (cJSON_IsNumber(lat_item)) lat = lat_item->valuedouble;
            if (cJSON_IsNumber(lon_item)) lon = lon_item->valuedouble;
        }
        cJSON_Delete(geo);
    }

    if (lat != 0.0 || lon != 0.0) {
        // 2) Forecast: 3 dias de previsão
        char forecast_url[256];
        snprintf(forecast_url, sizeof(forecast_url),
                 "https://api.open-meteo.com/v1/forecast?latitude=%.4f&longitude=%.4f"
                 "&daily=weathercode,temperature_2m_max,temperature_2m_min,precipitation_probability_max"
                 "&timezone=America/Sao_Paulo&forecast_days=3",
                 lat, lon);

        std::string fc_resp = HttpGet(forecast_url);

        cJSON* fc = cJSON_Parse(fc_resp.c_str());
        if (fc) {
            cJSON* daily = cJSON_GetObjectItem(fc, "daily");
            if (daily) {
                cJSON* codes = cJSON_GetObjectItem(daily, "weathercode");
                cJSON* tmaxs = cJSON_GetObjectItem(daily, "temperature_2m_max");
                cJSON* tmins = cJSON_GetObjectItem(daily, "temperature_2m_min");
                cJSON* rains = cJSON_GetObjectItem(daily, "precipitation_probability_max");

                bool has_codes = codes && cJSON_IsArray(codes);
                bool has_tmaxs = tmaxs && cJSON_IsArray(tmaxs);
                bool has_tmins = tmins && cJSON_IsArray(tmins);
                bool has_rains = rains && cJSON_IsArray(rains);

                if (has_codes || has_tmaxs || has_tmins || has_rains) {
                    ok = true;
                }

                int n = 3;
                for (int i = 0; i < n; i++) {
                    if (has_codes) {
                        cJSON* item = cJSON_GetArrayItem(codes, i);
                        if (cJSON_IsNumber(item)) days[i].code = item->valueint;
                    }
                    if (has_tmaxs) {
                        cJSON* item = cJSON_GetArrayItem(tmaxs, i);
                        if (cJSON_IsNumber(item)) days[i].tmax = item->valueint;
                    }
                    if (has_tmins) {
                        cJSON* item = cJSON_GetArrayItem(tmins, i);
                        if (cJSON_IsNumber(item)) days[i].tmin = item->valueint;
                    }
                    if (has_rains) {
                        cJSON* item = cJSON_GetArrayItem(rains, i);
                        if (cJSON_IsNumber(item)) days[i].rain = item->valueint;
                    }
                }
            }
            cJSON_Delete(fc);
        }
    }

    // Salva apenas se obteve dados válidos
    if (ok) {
        s_last_city = city;
        s_last_days = days;
        s_has_last_weather = true;
        SaveCityToNvs(city);

        Application::GetInstance().Schedule([days, city]() {
            ShowOverlay(days, city);
            ESP_LOGI(TAG, "Clima aberto (Open-Meteo) para %s", city.c_str());
        });
    } else {
        ESP_LOGE(TAG, "Falha ao obter clima da Open-Meteo para %s", city.c_str());
        // Mantem o ultimo clima valido em cache
        // Não mostra overlay: deixa a proteção de tela sem dados
        Application::GetInstance().Schedule([]() {
            ESP_LOGW(TAG, "Nenhum dado de clima válido para exibir");
        });
    }

    vTaskDelete(nullptr);
}

void WeatherScreen_FetchAndShow(const char* city) {
    if (!city || city[0] == '\0') {
        EnsureCityLoaded();
        city = s_last_city.c_str();
        if (city[0] == '\0') {
            city = "NILÓPOLIS";
        }
    }
    std::string* city_ptr = new std::string(city);
    xTaskCreate(WeatherFetchTask, "weather_fetch", 4096 * 4, city_ptr, 5, nullptr);
}

void WeatherScreen_ShowCached() {
    Application::GetInstance().Schedule([]() {
        if (s_has_last_weather) {
            ShowOverlay(s_last_days, s_last_city);
            ESP_LOGI(TAG, "Clima (cache) aberto para %s", s_last_city.c_str());
        } else {
            WeatherScreen_FetchAndShow(nullptr);
        }
    });
}

// ============================================================================

void WeatherScreen_ShowFromServer(const char* payload) {
    std::string p = payload ? payload : "";
    Application::GetInstance().Schedule([p]() {
        std::string city;
        Days days;
        if (!Parse(p, city, days)) {
            ESP_LOGW(TAG, "Dados de clima invalidos: %s", p.c_str());
            return;
        }
        s_last_days = days;
        s_last_city = city;
        s_has_last_weather = true;
        SaveCityToNvs(city);
        ESP_LOGI(TAG, "Clima de %s", city.c_str());
        ShowOverlay(days, city);
    });
}

// Antigo gatilho por palavra-chave: desativado (agora o servidor decide e manda os dados).
void WeatherScreen_MaybeShow(const char*) {}

void WeatherScreen_SetIdleCity(const char* city) {
    if (city && city[0] != '\0') {
        s_idle_city = city;
        SaveIdleCityToNvs(city);
        ESP_LOGI(TAG, "Cidade da protecao de tela definida: %s", s_idle_city.c_str());
    }
}

void WeatherScreen_ShowIdleSaver() {
    Application::GetInstance().Schedule([]() {
        if (Application::GetInstance().GetDeviceState() != kDeviceStateIdle) {
            return;
        }
        EnsureCityLoaded();

        // Cidade da protecao de tela: usa s_idle_city se definida, senao s_last_city, senao NILÓPOLIS
        std::string idle_city = s_idle_city;
        if (idle_city.empty()) {
            idle_city = s_last_city;
        }
        if (idle_city.empty()) {
            idle_city = "NILÓPOLIS";
        }

        if (s_has_last_weather) {
             s_idle_saver_mode = true;
            // Se a cidade do idle for diferente da ultima pesquisada, busca dados dela
            if (s_idle_city.empty() || idle_city == s_last_city) {
                ShowOverlay(s_last_days, s_last_city);
                ESP_LOGI(TAG, "Protecao de tela exibindo clima de %s", s_last_city.c_str());
            } else {
                WeatherScreen_FetchAndShow(idle_city.c_str());
                ESP_LOGI(TAG, "Protecao de tela buscando clima para cidade fixa: %s", idle_city.c_str());
            }
            return;
        }
        // Caso ainda não tenha recebido clima do servidor, busca direto na Open-Meteo
        ESP_LOGI(TAG, "Protecao de tela sem cache: buscando clima direto na Open-Meteo para %s", idle_city.c_str());
        WeatherScreen_FetchAndShow(idle_city.c_str());
    });
}


void WeatherScreen_Close() {
    Application::GetInstance().Schedule([]() {
        auto display = Board::GetInstance().GetDisplay();
        DisplayLockGuard lock(display);

        if (!lock) {
            ESP_LOGE(TAG, "Nao foi possivel bloquear o display para fechar o clima");
            return;
        }

        s_idle_saver_mode = false;
        CloseOverlay();

        ESP_LOGI(TAG, "Tela de clima fechada com seguranca");
    });
}
