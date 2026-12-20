#pragma once

#include <lvgl.h>
#include <string>
#include <vector>
#include "news_player.h"

// Tela de notícias: logo da fonte, nome, título do episódio e estado da reprodução.
// Independente das telas de rádio e de clima.
class NewsScreen {
public:
    NewsScreen() = default;
    ~NewsScreen() = default;

    // Cria a tela se ainda não existir e atualiza os textos e o estado
    void Update(lv_obj_t* parent, const NewsStatus& status);
    // Mostra o logo da fonte no cartão (copia os pixels)
    void SetLogo(const NewsLogo& logo);
    void Hide();
    bool IsVisible() const { return container_ != nullptr; }

private:
    static constexpr int kBarCount = 22;

    lv_obj_t* container_ = nullptr;
    lv_obj_t* header_ = nullptr;
    lv_obj_t* card_ = nullptr;
    lv_obj_t* card_text_ = nullptr;
    lv_obj_t* logo_ = nullptr;
    lv_obj_t* source_label_ = nullptr;
    lv_obj_t* status_dot_ = nullptr;
    lv_obj_t* status_label_ = nullptr;
    lv_obj_t* title_label_ = nullptr;
    lv_obj_t* eq_container_ = nullptr;

    struct Bar {
        lv_obj_t* obj = nullptr;
        int level = 2;
    };
    std::vector<Bar> bars_;

    lv_timer_t* anim_timer_ = nullptr;
    lv_timer_t* close_timer_ = nullptr;
    bool playing_ = false;
    uint32_t phase_ = 0;
    std::string source_name_;

    lv_image_dsc_t logo_dsc_ = {};
    uint8_t* logo_buf_ = nullptr;

    void Build(lv_obj_t* parent);
    void ClearLogo();
    void ScheduleClose(uint32_t ms);
    void OnAnimTick();
    static void SetText(lv_obj_t* label, const std::string& text);
    static void AnimTimerCb(lv_timer_t* timer);
    static void CloseTimerCb(lv_timer_t* timer);
};

void NewsScreen_Update(const NewsStatus& status);
void NewsScreen_SetLogo(const NewsLogo& logo);
void NewsScreen_Close();
