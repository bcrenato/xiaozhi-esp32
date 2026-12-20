#include "news_screen.h"
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <esp_heap_caps.h>
#include "board.h"
#include "display.h"

// O cache de imagens do LVGL guarda o endereço do descritor; ao trocar o logo é preciso soltá-lo
// para não reaproveitar pixels antigos. O cabeçalho é interno, então só é usado se existir.
#if __has_include(<src/misc/cache/instance/lv_image_cache.h>)
#include <src/misc/cache/instance/lv_image_cache.h>
#define NEWS_DROP_IMAGE_CACHE(dsc) lv_image_cache_drop(dsc)
#else
#define NEWS_DROP_IMAGE_CACHE(dsc) ((void)0)
#endif

namespace {
constexpr int kScreenSize = 240;
constexpr int kCardW = 200;
constexpr int kCardH = 96;
constexpr int kLogoMaxW = 188;
constexpr int kLogoMaxH = 88;
constexpr int kEqH = 30;
constexpr int kBarW = 6;
constexpr int kBarGap = 3;

const lv_color_t kColorMuted() { return lv_color_hex(0x8FA0AE); }
const lv_color_t kColorLive() { return lv_color_hex(0xFF3B30); }
}  // namespace

void NewsScreen::SetText(lv_obj_t* label, const std::string& text) {
    // Só troca se mudou: reatribuir o mesmo texto reiniciaria a rolagem do rótulo
    if (label && text != lv_label_get_text(label)) {
        lv_label_set_text(label, text.c_str());
    }
}

void NewsScreen::Build(lv_obj_t* parent) {
    container_ = lv_obj_create(parent);
    lv_obj_remove_style_all(container_);
    lv_obj_set_size(container_, kScreenSize, kScreenSize);
    lv_obj_set_pos(container_, 0, 0);
    lv_obj_set_style_bg_color(container_, lv_color_hex(0x0B1116), 0);
    lv_obj_set_style_bg_opa(container_, LV_OPA_COVER, 0);
    lv_obj_clear_flag(container_, LV_OBJ_FLAG_SCROLLABLE);

    // Título da tela
    header_ = lv_label_create(container_);
    lv_label_set_text(header_, "NOTÍCIAS DIÁRIAS");
    lv_obj_set_style_text_color(header_, lv_color_hex(0xB8C4CE), 0);
    lv_obj_set_style_text_letter_space(header_, 1, 0);
    lv_obj_align(header_, LV_ALIGN_TOP_MID, 0, 8);

    // Cartão branco do logo (se o logo não vier, mostra o nome da fonte)
    card_ = lv_obj_create(container_);
    lv_obj_remove_style_all(card_);
    lv_obj_set_size(card_, kCardW, kCardH);
    lv_obj_align(card_, LV_ALIGN_TOP_MID, 0, 34);
    lv_obj_set_style_radius(card_, 10, 0);
    lv_obj_set_style_bg_color(card_, lv_color_hex(0xF4F6F8), 0);
    lv_obj_set_style_bg_opa(card_, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(card_, 2, 0);
    lv_obj_set_style_border_color(card_, lv_color_hex(0x2B3640), 0);
    lv_obj_clear_flag(card_, LV_OBJ_FLAG_SCROLLABLE);

    card_text_ = lv_label_create(card_);
    lv_label_set_text(card_text_, "");
    lv_obj_set_width(card_text_, kCardW - 20);
    lv_label_set_long_mode(card_text_, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(card_text_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(card_text_, lv_color_hex(0x14202A), 0);
    lv_obj_align(card_text_, LV_ALIGN_CENTER, 0, 0);

    // Linha: nome da fonte à esquerda, estado à direita
    source_label_ = lv_label_create(container_);
    lv_label_set_text(source_label_, "");
    lv_obj_set_width(source_label_, 104);
    lv_label_set_long_mode(source_label_, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_style_text_color(source_label_, lv_color_hex(0xFFFFFF), 0);
    lv_obj_align(source_label_, LV_ALIGN_TOP_LEFT, 20, 140);

    status_label_ = lv_label_create(container_);
    lv_label_set_text(status_label_, "");
    lv_obj_set_style_text_font(status_label_, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(status_label_, kColorMuted(), 0);
    lv_obj_align(status_label_, LV_ALIGN_TOP_RIGHT, -20, 142);

    status_dot_ = lv_obj_create(container_);
    lv_obj_remove_style_all(status_dot_);
    lv_obj_set_size(status_dot_, 8, 8);
    lv_obj_set_style_radius(status_dot_, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(status_dot_, kColorMuted(), 0);
    lv_obj_set_style_bg_opa(status_dot_, LV_OPA_COVER, 0);

    // Título do episódio
    title_label_ = lv_label_create(container_);
    lv_label_set_text(title_label_, "");
    lv_obj_set_width(title_label_, 204);
    lv_label_set_long_mode(title_label_, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_style_text_align(title_label_, LV_TEXT_ALIGN_LEFT, 0);
    lv_obj_set_style_text_color(title_label_, lv_color_hex(0xD0DAE2), 0);
    lv_obj_align(title_label_, LV_ALIGN_TOP_MID, 0, 168);

    // Barras animadas na base
    eq_container_ = lv_obj_create(container_);
    lv_obj_remove_style_all(eq_container_);
    lv_obj_set_size(eq_container_, 204, kEqH);
    lv_obj_align(eq_container_, LV_ALIGN_BOTTOM_MID, 0, -8);
    lv_obj_clear_flag(eq_container_, LV_OBJ_FLAG_SCROLLABLE);

    const int total_w = kBarCount * kBarW + (kBarCount - 1) * kBarGap;
    const int start_x = (204 - total_w) / 2;
    bars_.assign(kBarCount, Bar{});
    for (int i = 0; i < kBarCount; ++i) {
        lv_obj_t* bar = lv_obj_create(eq_container_);
        lv_obj_remove_style_all(bar);
        lv_obj_set_size(bar, kBarW, 2);
        lv_obj_set_pos(bar, start_x + i * (kBarW + kBarGap), kEqH - 2);
        lv_obj_set_style_radius(bar, 2, 0);
        lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(bar, i < 8 ? lv_color_hex(0x28CD41) : (i < 15 ? lv_color_hex(0x0A84FF) : lv_color_hex(0x30B0C7)), 0);
        bars_[i].obj = bar;
    }

    lv_obj_move_foreground(container_);
    anim_timer_ = lv_timer_create(AnimTimerCb, 120, this);
}

void NewsScreen::Update(lv_obj_t* parent, const NewsStatus& st) {
    if (!container_) {
        Build(parent);
    }
    if (close_timer_) {  // uma nova etapa cancela o fechamento programado
        lv_timer_del(close_timer_);
        close_timer_ = nullptr;
    }

    const std::string name = st.source.empty() ? std::string("Notícias") : st.source;
    if (name != source_name_) {
        source_name_ = name;
        ClearLogo();  // mudou de fonte: o logo antigo não vale mais
    }
    SetText(source_label_, name);
    if (!logo_) SetText(card_text_, name);

    // Título (ou a mensagem, quando ainda não há título ou deu erro)
    std::string line = st.title;
    if (st.state == NewsState::kError || line.empty()) line = st.message;
    SetText(title_label_, line);

    // Estado
    const char* label = "";
    lv_color_t color = kColorMuted();
    switch (st.state) {
        case NewsState::kSearching: label = "BUSCANDO"; break;
        case NewsState::kConnecting: label = "CONECTANDO"; break;
        case NewsState::kPlaying: label = "TOCANDO"; color = kColorLive(); break;
        case NewsState::kEnded: label = "FIM"; break;
        case NewsState::kError: label = "ERRO"; break;
    }
    SetText(status_label_, label);
    lv_obj_set_style_text_color(status_label_, color, 0);
    lv_obj_set_style_bg_color(status_dot_, color, 0);
    lv_obj_update_layout(container_);
    lv_obj_align_to(status_dot_, status_label_, LV_ALIGN_OUT_LEFT_MID, -6, 0);

    playing_ = st.state == NewsState::kPlaying;

    if (st.state == NewsState::kEnded) ScheduleClose(2000);
    if (st.state == NewsState::kError) ScheduleClose(5000);
}

void NewsScreen::ClearLogo() {
    if (logo_) {
        NEWS_DROP_IMAGE_CACHE(&logo_dsc_);
        lv_obj_del(logo_);
        logo_ = nullptr;
    }
    if (logo_buf_) {
        heap_caps_free(logo_buf_);
        logo_buf_ = nullptr;
    }
    if (card_text_) lv_obj_clear_flag(card_text_, LV_OBJ_FLAG_HIDDEN);
}

void NewsScreen::SetLogo(const NewsLogo& logo) {
    if (!container_ || !card_ || !logo.pixels || logo.width == 0 || logo.height == 0) return;

    const size_t bytes = logo.stride * logo.height;
    auto* copy = static_cast<uint8_t*>(heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!copy) copy = static_cast<uint8_t*>(heap_caps_malloc(bytes, MALLOC_CAP_8BIT));
    if (!copy) return;  // sem memória: continua o nome da fonte no cartão
    std::memcpy(copy, logo.pixels, bytes);

    ClearLogo();
    logo_buf_ = copy;
    std::memset(&logo_dsc_, 0, sizeof(logo_dsc_));
    logo_dsc_.header.magic = LV_IMAGE_HEADER_MAGIC;
    logo_dsc_.header.cf = LV_COLOR_FORMAT_RGB565;
    logo_dsc_.header.w = static_cast<uint32_t>(logo.width);
    logo_dsc_.header.h = static_cast<uint32_t>(logo.height);
    logo_dsc_.header.stride = static_cast<uint32_t>(logo.stride);
    logo_dsc_.data_size = static_cast<uint32_t>(bytes);
    logo_dsc_.data = logo_buf_;

    logo_ = lv_image_create(card_);
    lv_image_set_src(logo_, &logo_dsc_);
    // Ajusta ao cartão (reduz ou amplia, no máximo 2x)
    float ratio = std::min(static_cast<float>(kLogoMaxW) / logo.width, static_cast<float>(kLogoMaxH) / logo.height);
    ratio = std::min(ratio, 2.0f);
    if (ratio < 0.99f || ratio > 1.01f) {
        lv_image_set_scale(logo_, static_cast<uint32_t>(ratio * 256.0f));
    }
    lv_obj_align(logo_, LV_ALIGN_CENTER, 0, 0);
    lv_obj_add_flag(card_text_, LV_OBJ_FLAG_HIDDEN);
}

void NewsScreen::ScheduleClose(uint32_t ms) {
    if (close_timer_) lv_timer_del(close_timer_);
    close_timer_ = lv_timer_create(CloseTimerCb, ms, this);
    lv_timer_set_repeat_count(close_timer_, 1);
}

void NewsScreen::CloseTimerCb(lv_timer_t* timer) {
    auto* self = static_cast<NewsScreen*>(lv_timer_get_user_data(timer));
    if (!self) return;
    self->close_timer_ = nullptr;  // o LVGL apaga este timer sozinho depois do callback (repeat_count = 1)
    self->Hide();
}

void NewsScreen::Hide() {
    if (close_timer_) {
        lv_timer_del(close_timer_);
        close_timer_ = nullptr;
    }
    if (anim_timer_) {
        lv_timer_del(anim_timer_);
        anim_timer_ = nullptr;
    }
    bars_.clear();
    if (logo_) NEWS_DROP_IMAGE_CACHE(&logo_dsc_);
    if (container_) {
        lv_obj_del(container_);  // apaga também os filhos, inclusive a imagem do logo
        container_ = nullptr;
    }
    header_ = card_ = card_text_ = logo_ = nullptr;
    source_label_ = status_dot_ = status_label_ = title_label_ = eq_container_ = nullptr;
    if (logo_buf_) {  // só depois de o objeto da imagem ter sido apagado
        heap_caps_free(logo_buf_);
        logo_buf_ = nullptr;
    }
    source_name_.clear();
    playing_ = false;
}

void NewsScreen::AnimTimerCb(lv_timer_t* timer) {
    auto* self = static_cast<NewsScreen*>(lv_timer_get_user_data(timer));
    if (self) self->OnAnimTick();
}

void NewsScreen::OnAnimTick() {
    if (!container_ || bars_.empty()) return;
    ++phase_;
    for (int i = 0; i < kBarCount; ++i) {
        int target = 2;
        if (playing_) {
            float wave = std::sin(phase_ * 0.35f + i * 0.65f) * 0.5f + 0.5f;
            target = 3 + static_cast<int>(wave * (kEqH - 10)) + std::rand() % 5;
            target = std::min(target, kEqH);
        }
        Bar& bar = bars_[i];
        if (target >= bar.level) {
            bar.level = target;
        } else {
            bar.level = std::max(2, bar.level - 3);  // desce devagar
        }
        lv_obj_set_height(bar.obj, bar.level);
        lv_obj_set_y(bar.obj, kEqH - bar.level);
    }
}

namespace {
NewsScreen g_news_screen;
}  // namespace

void NewsScreen_Update(const NewsStatus& status) {
    auto display = Board::GetInstance().GetDisplay();
    if (!display) return;
    DisplayLockGuard lock(display);
    // Evita recriar a tela se as notícias já foram interrompidas enquanto este aviso esperava o display
    if (!g_news_screen.IsVisible() && !NewsPlayer::GetInstance().IsRunning()) return;
    lv_obj_t* scr = lv_scr_act();
    if (scr) g_news_screen.Update(scr, status);
}

void NewsScreen_SetLogo(const NewsLogo& logo) {
    auto display = Board::GetInstance().GetDisplay();
    if (!display) return;
    DisplayLockGuard lock(display);
    g_news_screen.SetLogo(logo);
}

void NewsScreen_Close() {
    auto display = Board::GetInstance().GetDisplay();
    if (!display) return;
    DisplayLockGuard lock(display);
    g_news_screen.Hide();
}
