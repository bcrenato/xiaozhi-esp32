#include "radio_screen.h"
#include <cmath>
#include <cstdlib>
#include "board.h"
#include "display.h"

RadioScreen::RadioScreen() = default;

void RadioScreen::Hide() {
    if (anim_timer_) {
        lv_timer_del(anim_timer_);
        anim_timer_ = nullptr;
    }
    columns_.clear();
    if (container_) {
        lv_obj_del(container_);
        container_ = nullptr;
    }
    header_label_ = nullptr;
    station_label_ = nullptr;
    track_label_ = nullptr;
    spectrum_container_ = nullptr;
}

lv_color_t RadioScreen::GetSegmentColor(int col_idx, int seg_idx) const {
    if (col_idx < 8) {
        if (seg_idx >= 9) return lv_color_hex(0xFF3B30);
        if (seg_idx >= 6) return lv_color_hex(0xFFCC00);
        return lv_color_hex(0x28CD41);
    } else if (col_idx < 15) {
        if (seg_idx >= 7) return lv_color_hex(0x5AC8FA);
        return lv_color_hex(0x0A84FF);
    } else {
        if (seg_idx >= 8) return lv_color_hex(0xFFCC00);
        if (seg_idx >= 5) return lv_color_hex(0x34C759);
        return lv_color_hex(0x30B0C7);
    }
}

void RadioScreen::Show(lv_obj_t* parent, const std::string& station_name, const std::string& now_playing_track) {
    if (container_) {
        UpdateStation(station_name);
        UpdateTrackText(now_playing_track);
        SetPlaying(true);
        lv_obj_move_foreground(container_);
        return;
    }

    container_ = lv_obj_create(parent);
    lv_obj_remove_style_all(container_);
    lv_obj_set_size(container_, 240, 240);
    lv_obj_set_pos(container_, 0, 0);
    lv_obj_set_style_bg_color(container_, lv_color_hex(0x0B1116), 0);
    lv_obj_set_style_bg_opa(container_, LV_OPA_COVER, 0);
    lv_obj_clear_flag(container_, LV_OBJ_FLAG_SCROLLABLE);

    // 1. "TOCANDO AGORA" no topo
    header_label_ = lv_label_create(container_);
    lv_label_set_text(header_label_, "TOCANDO AGORA");
    lv_obj_set_style_text_color(header_label_, lv_color_hex(0xB8C4CE), 0);
    lv_obj_set_style_text_letter_space(header_label_, 2, 0);
    lv_obj_set_style_text_font(header_label_, &lv_font_montserrat_14, 0);
    lv_obj_align(header_label_, LV_ALIGN_TOP_MID, 0, 24);

    // 2. Nome da rádio em destaque
    station_label_ = lv_label_create(container_);
    lv_label_set_text(station_label_, station_name.empty() ? "Rádio Online" : station_name.c_str());
    lv_obj_set_width(station_label_, 220);
    lv_label_set_long_mode(station_label_, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_style_text_align(station_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(station_label_, lv_color_hex(0xFFFFFF), 0);
    lv_obj_align(station_label_, LV_ALIGN_TOP_MID, 0, 62);

    // 3. Nome da música que está tocando no momento (no lugar de "espectro")
    track_label_ = lv_label_create(container_);
    lv_label_set_text(track_label_, now_playing_track.empty() ? "Ao vivo" : now_playing_track.c_str());
    lv_obj_set_width(track_label_, 216);
    lv_label_set_long_mode(track_label_, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_style_text_align(track_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(track_label_, lv_color_hex(0xD0DAE2), 0);
    lv_obj_align(track_label_, LV_ALIGN_TOP_MID, 0, 106);

    // 4. Analisador de espectro na base
    spectrum_container_ = lv_obj_create(container_);
    lv_obj_remove_style_all(spectrum_container_);
    lv_obj_set_size(spectrum_container_, 220, 84);
    lv_obj_align(spectrum_container_, LV_ALIGN_BOTTOM_MID, 0, -14);
    lv_obj_clear_flag(spectrum_container_, LV_OBJ_FLAG_SCROLLABLE);

    BuildSpectrum();
    lv_obj_move_foreground(container_);

    is_playing_ = true;
    anim_timer_ = lv_timer_create(AnimTimerCb, 100, this);
}

void RadioScreen::BuildSpectrum() {
    columns_.clear();
    columns_.resize(kBarCount);

    const int col_width = 7;
    const int col_gap = 3;
    const int seg_height = 4;
    const int seg_gap = 2;
    const int total_w = kBarCount * col_width + (kBarCount - 1) * col_gap;
    const int start_x = (220 - total_w) / 2;
    const int base_y = 80;

    for (int c = 0; c < kBarCount; ++c) {
        int x = start_x + c * (col_width + col_gap);
        columns_[c].current_level = 3 + (c % 5);
        columns_[c].peak_level = columns_[c].current_level + 1;
        columns_[c].peak_hold_ticks = 0;

        for (int s = 0; s < kMaxSegments; ++s) {
            lv_obj_t* seg = lv_obj_create(spectrum_container_);
            lv_obj_remove_style_all(seg);
            lv_obj_set_size(seg, col_width, seg_height);
            int y = base_y - (s + 1) * (seg_height + seg_gap);
            lv_obj_set_pos(seg, x, y);
            lv_obj_set_style_radius(seg, 1, 0);
            lv_obj_set_style_bg_color(seg, GetSegmentColor(c, s), 0);
            lv_obj_set_style_bg_opa(seg, LV_OPA_COVER, 0);
            columns_[c].segments[s] = seg;
        }

        lv_obj_t* dot = lv_obj_create(spectrum_container_);
        lv_obj_remove_style_all(dot);
        lv_obj_set_size(dot, 4, 4);
        lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(dot, lv_color_hex(0xFFCC00), 0);
        lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
        lv_obj_set_pos(dot, x + 1, base_y - (columns_[c].peak_level + 1) * (seg_height + seg_gap));
        columns_[c].peak_dot = dot;
    }
}

void RadioScreen::UpdateStation(const std::string& station_name) {
    if (station_label_ && station_name != lv_label_get_text(station_label_)) {
        lv_label_set_text(station_label_, station_name.empty() ? "Rádio Online" : station_name.c_str());
    }
}

void RadioScreen::UpdateTrackText(const std::string& now_playing_track) {
    if (track_label_) {
        lv_label_set_text(track_label_, now_playing_track.empty() ? "Ao vivo" : now_playing_track.c_str());
    }
}

void RadioScreen::SetPlaying(bool playing) {
    is_playing_ = playing;
}

void RadioScreen::AnimTimerCb(lv_timer_t* timer) {
    auto* self = static_cast<RadioScreen*>(lv_timer_get_user_data(timer));
    if (self) {
        self->OnAnimTick();
    }
}

void RadioScreen::OnAnimTick() {
    if (!container_ || columns_.empty()) return;

    phase_++;
    const int seg_height = 4;
    const int seg_gap = 2;
    const int base_y = 80;

    for (int c = 0; c < kBarCount; ++c) {
        int target = 1;
        if (is_playing_) {
            float envelope = (c < 7) ? 1.0f : ((c < 15) ? 0.72f : 0.82f);
            float wave = std::sin(phase_ * 0.35f + c * 0.65f) * 0.5f + 0.5f;
            int jitter = std::rand() % 4;
            target = static_cast<int>((wave * 8.0f + jitter) * envelope) + 2;
            if (target > kMaxSegments) target = kMaxSegments;
        }

        if (target >= columns_[c].current_level) {
            columns_[c].current_level = target;
        } else if (columns_[c].current_level > 1) {
            columns_[c].current_level--;
        }

        if (columns_[c].current_level >= columns_[c].peak_level) {
            columns_[c].peak_level = columns_[c].current_level;
            columns_[c].peak_hold_ticks = 6;
        } else if (columns_[c].peak_hold_ticks > 0) {
            columns_[c].peak_hold_ticks--;
        } else if (columns_[c].peak_level > columns_[c].current_level) {
            columns_[c].peak_level--;
        }

        for (int s = 0; s < kMaxSegments; ++s) {
            lv_obj_t* seg = columns_[c].segments[s];
            if (!seg) continue;
            if (s < columns_[c].current_level) {
                lv_obj_clear_flag(seg, LV_OBJ_FLAG_HIDDEN);
            } else {
                lv_obj_add_flag(seg, LV_OBJ_FLAG_HIDDEN);
            }
        }

        if (columns_[c].peak_dot) {
            int peak_y = base_y - (columns_[c].peak_level + 1) * (seg_height + seg_gap);
            if (peak_y < 0) peak_y = 0;
            lv_obj_set_y(columns_[c].peak_dot, peak_y);
        }
    }
}

namespace {
RadioScreen g_radio_screen;
}  // namespace

void RadioScreen_Show(const char* payload) {
    if (!payload) return;

    std::string raw(payload);
    std::string station = raw;
    std::string track = "Ao vivo";

    size_t sep = raw.find('|');
    if (sep != std::string::npos) {
        station = raw.substr(0, sep);
        std::string tail = raw.substr(sep + 1);
        if (!tail.empty()) {
            track = tail;
        }
    }

    auto display = Board::GetInstance().GetDisplay();
    if (display) {
        DisplayLockGuard lock(display);
        lv_obj_t* scr = lv_scr_act();
        if (scr) {
            g_radio_screen.Show(scr, station, track);
        }
    }
}

void RadioScreen_UpdateTrack(const char* track) {
    if (!track) return;
    auto display = Board::GetInstance().GetDisplay();
    if (display) {
        DisplayLockGuard lock(display);
        g_radio_screen.UpdateTrackText(track);
    }
}

void RadioScreen_UpdateStation(const char* station) {
    if (!station) return;
    auto display = Board::GetInstance().GetDisplay();
    if (display) {
        DisplayLockGuard lock(display);
        g_radio_screen.UpdateStation(station);
    }
}

void RadioScreen_SetPlaying(bool playing) {
    auto display = Board::GetInstance().GetDisplay();
    if (display) {
        DisplayLockGuard lock(display);
        g_radio_screen.SetPlaying(playing);
    }
}

void RadioScreen_Close() {
    auto display = Board::GetInstance().GetDisplay();
    if (display) {
        DisplayLockGuard lock(display);
        g_radio_screen.Hide();
    }
}
