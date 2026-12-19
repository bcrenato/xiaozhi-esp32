#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>

// Episódio encontrado no feed RSS de uma fonte
struct NewsEpisode {
    std::string source;     // nome da fonte (ex.: "Resumão Diário")
    std::string title;      // título do episódio
    std::string pub_date;   // data de publicação, como veio no feed
    std::string audio_url;  // endereço do áudio original (enclosure)
};

// Toca podcasts/notícias de feeds RSS com o áudio original.
// Independente do RadioPlayer: tem suas próprias tasks, buffer e sessão.
class NewsPlayer {
public:
    // state: texto curto para a tela ("Buscando...", "Conectando...", "Tocando", ...)
    // Atenção: é chamado a partir de uma task em segundo plano, não da task principal.
    using StatusCallback =
        std::function<void(const std::string& source, const std::string& title, const std::string& state)>;

    static NewsPlayer& GetInstance();

    // Primeira fonte da lista, episódio mais recente
    bool Play(StatusCallback on_status = nullptr);
    // Próxima fonte (volta à primeira depois da última), episódio mais recente
    bool Next(StatusCallback on_status = nullptr);
    // Interrompe a reprodução. Mantém a posição na lista para o Next()
    void Stop();

    bool IsRunning() const { return running_.load(); }
    size_t SourceCount() const;

    // Frase de abertura da fonte que o Play() / o Next() vão tocar (para o assistente falar antes do áudio)
    std::string FirstIntro() const;
    std::string NextIntro() const;

private:
    // Cada task recebe sua própria cópia: não há disputa entre sessões antigas e novas
    struct Session {
        NewsPlayer* self;
        uint32_t id;
        size_t index;
        StatusCallback on_status;
    };

    NewsPlayer() = default;
    static void SessionTask(void* arg);
    void RunSession(const Session& session);
    bool Launch(size_t index, StatusCallback on_status);
    bool Active(const Session& s) const { return generation_.load() == s.id; }

    std::atomic<uint32_t> generation_{0};
    std::atomic<bool> running_{false};
    std::atomic<int> alive_{0};     // tasks de sessão ainda vivas (a antiga precisa sair antes da nova)
    std::atomic<int> current_{-1};  // fonte atual; -1 = nenhuma tocada ainda
};
