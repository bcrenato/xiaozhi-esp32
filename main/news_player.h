#pragma once

#include <string>
#include <vector>
#include <cstddef>

struct NewsEpisode {
    std::string source;
    std::string title;
    std::string audio_url;
    std::string pub_date;
};

struct NewsSource {
    std::string name;
    std::string rss_url;
};

class NewsPlayer {
public:
    static NewsPlayer& GetInstance();

    bool Play();
    bool Next();
    void Stop();

    bool IsPlaying() const;

private:
    NewsPlayer() = default;

    std::vector<NewsSource> sources_;
    size_t current_source_ = 0;
    bool playing_ = false;
};
