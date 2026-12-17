#pragma once

#include <lvgl.h>
#include <string>
#include <vector>

class RadioScreen {
public:
    RadioScreen();
    ~RadioScreen() = default;

    void Show(lv_obj_t* parent, const std::string& station_name, const std::string& now_playing_track);
    void UpdateTrackText(const std::string& now_playing_track);
    void UpdateStation(const std::string& station_name);
    void SetPlaying(bool playing);
    void Hide();
    bool IsVisible() const { return container_ != nullptr; }

private:
    static constexpr int kBarCount = 22;
    static constexpr int kMaxSegments = 12;

    lv_obj_t* container_ = nullptr;
    lv_obj_t* header_label_ = nullptr;
    lv_obj_t* station_label_ = nullptr;
    lv_obj_t* track_label_ = nullptr;
    lv_obj_t* spectrum_container_ = nullptr;

    struct SpectrumColumn {
        lv_obj_t* segments[kMaxSegments] = {nullptr};
        lv_obj_t* peak_dot = nullptr;
        int current_level = 0;
        int peak_level = 0;
        int peak_hold_ticks = 0;
    };

    std::vector<SpectrumColumn> columns_;
    lv_timer_t* anim_timer_ = nullptr;
    bool is_playing_ = true;
    uint32_t phase_ = 0;

    void BuildSpectrum();
    lv_color_t GetSegmentColor(int col_idx, int seg_idx) const;
    static void AnimTimerCb(lv_timer_t* timer);
    void OnAnimTick();
};

void RadioScreen_Show(const char* payload);
void RadioScreen_UpdateTrack(const char* track);
void RadioScreen_UpdateStation(const char* station);
void RadioScreen_SetPlaying(bool playing);
void RadioScreen_Close();
