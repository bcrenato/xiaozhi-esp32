#pragma once

#include <string>

struct NewsEpisode {
    std::string source;
    std::string title;
    std::string audio_url;
    std::string pub_date;
};

class NewsPlayer {
public:
    static NewsPlayer& GetInstance();

    // Consulta o episódio mais recente de uma fonte RSS.
    bool FetchLatest(NewsEpisode& episode);

private:
    NewsPlayer() = default;
};
