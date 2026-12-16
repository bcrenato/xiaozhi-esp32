#pragma once

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <atomic>
#include <functional>
#include <string>

class RadioPlayer {
public:
    using TrackCallback = std::function<void(const std::string& station_name, const std::string& track_title)>;

    static RadioPlayer& GetInstance();

    bool StartByNameOrQuery(const std::string& query, TrackCallback on_track_update = nullptr);
    bool StartUrl(const std::string& station_name, const std::string& url, TrackCallback on_track_update = nullptr);
    void Stop();
    bool IsRunning() const { return running_.load(); }
    std::string CurrentStation() const;
    std::string CurrentTrack() const;

private:
    RadioPlayer() = default;
    ~RadioPlayer();

    static void StreamTask(void* arg);
    void RunStreamLoop();
    static std::string ParseStreamTitle(const std::string& meta_block);
    static std::string ToLowerAscii(const std::string& s);

    TaskHandle_t task_handle_ = nullptr;
    std::atomic<bool> running_{false};
    std::atomic<bool> stop_requested_{false};

    std::string station_name_;
    std::string stream_url_;
    std::string current_track_;
    TrackCallback on_track_update_;
};
