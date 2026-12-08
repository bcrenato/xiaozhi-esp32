#include "radio_screen.h"

#include <array>
#include <cstdio>
#include <string>

#include <esp_log.h>
#include <esp_random.h>
#include <lvgl.h>

#include "application.h"
#include "board.h"
#include "display.h"

#define TAG "RadioScreen"

// ---- Ajustes ---------------------------------------------------------------
static constexpr int kBars = 18;               // quantidade de barras
static constexpr int kBarW = 9;                // largura de cada barra
static constexpr int kGap = 3;                 // espaco entre barras
static constexpr int kMaxH = 90;               // altura maxima das barras
static constexpr int kBottomMargin = 14;       // margem de baixo
static constexpr int kTickMs = 80;             // velocidade da animacao
static constexpr int kMaxShowMs = 35 * 60 * 1000;  // limite de seguranca
static constexpr int kAfterSpeechMs = 1500;    // fecha depois de parar de tocar
static constexpr int kNameMaxChars = 18;
// ----------------------------------------------------------------------------

struct Bar {
    lv_obj_t* bar;
    lv_obj_t* peak;
    float h;
    float target;
    float peak_h;
};

static std::array<Bar, kBars> bars;
static lv_obj_t* overlay = nullptr;
static lv_timer_t* timer = nullptr;
static uint32_t shown_at = 0;
static uint32_t not_speaking_since = 0;
static bool heard_speaking = false;
static int tick = 0;
static int base_y = 0;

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

static void Close() {
    if (overlay) {
        lv_obj_delete(overlay);
        overlay = nullptr;
    }
    if (timer) {
        lv_timer_t* t = timer;
        timer = nullptr;
        lv_timer_delete(t);
    }
}

static uint32_t BarColor(float h) {
    float f = h / kMaxH;
    if (f < 0.55f) return 0x2ECC40;  // verde
    if (f < 0.80f) return 0xFFDC00;  // amarelo
    return 0xFF4136;                 // vermelho
}

// Roda a cada kTickMs: anima as barras e confere se a radio ainda esta tocando.
static void Tick(lv_timer_t*) {
    bool speaking = Application::GetInstance().GetDeviceState() == kDeviceStateSpeaking;
    uint32_t elapsed = lv_tick_elaps(shown_at);
    if (speaking) {
        heard_speaking = true;
        not_speaking_since = 0;
    } else if (not_speaking_since == 0) {
        not_speaking_since = lv_tick_get();
    }
    bool stopped = !speaking && not_speaking_since != 0 &&
                   lv_tick_elaps(not_speaking_since) > kAfterSpeechMs;
    if (elapsed > kMaxShowMs || (heard_speaking && stopped) || (!heard_speaking && elapsed > 8000)) {
        Close();
        return;
    }

    tick++;
    for (int i = 0; i < kBars; i++) {
        Bar& b = bars[i];
        if ((tick + i) % 4 == 0) {
            float weight = 1.0f - 0.35f * i / kBars;  // graves um pouco mais altos
            float r = (esp_random() % 1000) / 1000.0f;
            b.target = 8 + r * (kMaxH - 8) * weight;
        }
        float d = b.target - b.h;
        b.h += d * (d > 0 ? 0.6f : 0.35f);  // sobe rapido, desce mais devagar
        if (b.h > b.peak_h) {
            b.peak_h = b.h;
        } else {
            b.peak_h = b.peak_h - 1.5f;
            if (b.peak_h < b.h) b.peak_h = b.h;
        }
        int hp = static_cast<int>(b.h);
        if (hp < 3) hp = 3;
        lv_obj_set_height(b.bar, hp);
        lv_obj_set_y(b.bar, base_y - hp);
        lv_obj_set_style_bg_color(b.bar, lv_color_hex(BarColor(b.h)), 0);
        lv_obj_set_y(b.peak, base_y - static_cast<int>(b.peak_h) - 6);
    }
}

static lv_obj_t* Rect(lv_obj_t* parent, int x, int y, int w, int h, int radius, uint32_t color) {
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

static void Build(const std::string& station) {
    auto display = Board::GetInstance().GetDisplay();
    DisplayLockGuard lock(display);

    Close();

    // Fonte do projeto (a mesma da conversa), para aceitar acentos.
    const lv_font_t* font = lv_obj_get_style_text_font(lv_screen_active(), LV_PART_MAIN);

    overlay = lv_obj_create(lv_layer_top());
    lv_obj_set_size(overlay, LV_PCT(100), LV_PCT(100));
    lv_obj_set_pos(overlay, 0, 0);
    lv_obj_set_style_bg_color(overlay, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(overlay, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(overlay, 0, 0);
    lv_obj_set_style_radius(overlay, 0, 0);
    lv_obj_set_style_pad_all(overlay, 0, 0);
    lv_obj_remove_flag(overlay, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_update_layout(overlay);
    int w = lv_obj_get_width(overlay);
    int h = lv_obj_get_height(overlay);

    // "TOCANDO AGORA"
    lv_obj_t* title = lv_label_create(overlay);
    lv_label_set_text(title, "TOCANDO AGORA");
    lv_obj_set_style_text_color(title, lv_color_hex(0xB0B0B0), 0);
    lv_obj_set_style_text_font(title, font, 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, h * 7 / 100);

    // Nome da radio (ampliado)
    std::string name = TruncateUtf8(station, kNameMaxChars);
    lv_obj_t* lbl = lv_label_create(overlay);
    lv_obj_set_width(lbl, 150);
    lv_label_set_text(lbl, name.c_str());
    lv_obj_set_style_text_color(lbl, lv_color_white(), 0);
    lv_obj_set_style_text_font(lbl, font, 0);
    lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_transform_scale(lbl, 360, 0);  // 256 = tamanho normal
    lv_obj_set_style_transform_pivot_x(lbl, 75, 0);
    lv_obj_set_style_transform_pivot_y(lbl, 8, 0);
    lv_obj_align(lbl, LV_ALIGN_TOP_MID, 0, h * 25 / 100);

    // "ao vivo"
    lv_obj_t* sub = lv_label_create(overlay);
    lv_label_set_text(sub, "ao vivo");
    lv_obj_set_style_text_color(sub, lv_color_hex(0x909090), 0);
    lv_obj_set_style_text_font(sub, font, 0);
    lv_obj_align(sub, LV_ALIGN_TOP_MID, 0, h * 45 / 100);

    // Barras
    base_y = h - kBottomMargin;
    int total = kBars * (kBarW + kGap) - kGap;
    int x0 = (w - total) / 2;
    for (int i = 0; i < kBars; i++) {
        int x = x0 + i * (kBarW + kGap);
        bars[i].bar = Rect(overlay, x, base_y - 4, kBarW, 4, 2, 0x2ECC40);
        bars[i].peak = Rect(overlay, x, base_y - 10, kBarW, 3, 1, 0xFFDC00);
        bars[i].h = 4;
        bars[i].target = 4;
        bars[i].peak_h = 4;
    }

    shown_at = lv_tick_get();
    not_speaking_since = 0;
    tick = 0;
    heard_speaking = Application::GetInstance().GetDeviceState() == kDeviceStateSpeaking;
    timer = lv_timer_create(Tick, kTickMs, nullptr);
    ESP_LOGI(TAG, "Tela de radio: %s", name.c_str());
}

void RadioScreen_Show(const char* station) {
    std::string name = station ? station : "";
    Application::GetInstance().Schedule([name]() { Build(name); });
}
