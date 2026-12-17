#pragma once

#include <atomic>
#include <cstdint>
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

private:
    // Cada task recebe sua própria cópia: não há disputa entre a rádio antiga e a nova
    struct Session {
        RadioPlayer* self;
        uint32_t id;
        std::string name;
        std::string url;
        TrackCallback on_track;
    };

    RadioPlayer() = default;
    static void StreamTask(void* arg);
    void RunStreamLoop(const Session& session);
    bool Launch(const std::string& name, const std::string& url, TrackCallback on_track_update);
    bool Active(const Session& s) const { return generation_.load() == s.id; }

    std::atomic<uint32_t> generation_{0};
    std::atomic<bool> running_{false};
};
