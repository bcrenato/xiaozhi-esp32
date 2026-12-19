#pragma once

#include <string>
#include <atomic>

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

    // Inicia a reprodução do episódio fornecido. Se episode for nullptr,
    // busca o mais recente do RSS.
    // Retorna true se conseguiu buscar o episódio.
    bool Start(const NewsEpisode* episode = nullptr);

    // Para a reprodução em andamento.
    void Stop();

    // Retorna verdadeiro se a reprodução está ativa.
    bool IsRunning() const { return running_.load(); }

private:
    NewsPlayer() = default;
    std::atomic<bool> running_{false};
    NewsEpisode current_episode_;
};
