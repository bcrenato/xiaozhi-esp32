#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>

// Etapas da reprodução, para a tela e para o log
enum class NewsState { kSearching, kConnecting, kPlaying, kEnded, kError };

struct NewsStatus {
    NewsState state = NewsState::kSearching;
    std::string source;    // nome da fonte (ex.: "Resumão Diário")
    std::string title;     // título do episódio (vazio enquanto busca)
    std::string pub_date;  // data de publicação, como veio no feed
    std::string message;   // texto curto do estado ("Buscando...", "Falha ao conectar", ...)
};

// Logo da fonte já reduzido, em RGB565. Os dados só valem durante a chamada do callback:
// quem precisar deles depois deve copiar.
struct NewsLogo {
    const uint8_t* pixels = nullptr;
    size_t width = 0;
    size_t height = 0;
    size_t stride = 0;  // bytes por linha
};

// Episódio encontrado no feed RSS de uma fonte
struct NewsEpisode {
    std::string source;     // nome da fonte
    std::string title;      // título do episódio
    std::string pub_date;   // data de publicação, como veio no feed
    std::string audio_url;  // endereço do áudio original (enclosure)
    std::string image_url;  // logo do canal (itunes:image), pode ficar vazio
};

// Toca podcasts/notícias de feeds RSS com o áudio original.
// Independente do RadioPlayer: tem suas próprias tasks, buffer e sessão.
class NewsPlayer {
public:
    // Os dois callbacks são chamados a partir de uma task em segundo plano, não da task principal.
    using StatusCallback = std::function<void(const NewsStatus&)>;
    using LogoCallback = std::function<void(const NewsLogo&)>;

    static NewsPlayer& GetInstance();

    // Primeira fonte da lista, episódio mais recente.
    // hold_audio = true: carrega, conecta e enche o buffer, mas só começa a tocar depois de Release()
    // (serve para preparar tudo enquanto o assistente ainda está falando).
    bool Play(StatusCallback on_status = nullptr, LogoCallback on_logo = nullptr, bool hold_audio = false);
    // Próxima fonte (volta à primeira depois da última), episódio mais recente
    bool Next(StatusCallback on_status = nullptr, LogoCallback on_logo = nullptr, bool hold_audio = false);
    // Libera o áudio de uma sessão iniciada com hold_audio = true
    void Release() { hold_ = false; }
    // Interrompe a reprodução. Mantém a posição na lista para o Next()
    void Stop();

    bool IsRunning() const { return running_.load(); }
    // Há uma sessão preparada esperando o Release()
    bool IsHolding() const { return running_.load() && hold_.load(); }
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
        LogoCallback on_logo;
    };

    NewsPlayer() = default;
    static void SessionTask(void* arg);
    void RunSession(const Session& session);
    bool Launch(size_t index, StatusCallback on_status, LogoCallback on_logo, bool hold_audio);
    bool Active(const Session& s) const { return generation_.load() == s.id; }

    std::atomic<uint32_t> generation_{0};
    std::atomic<bool> running_{false};
    std::atomic<bool> hold_{false};  // áudio segurado até o Release()
    std::atomic<int> alive_{0};     // tasks de sessão ainda vivas (a antiga precisa sair antes da nova)
    std::atomic<int> current_{-1};  // fonte atual; -1 = nenhuma tocada ainda
};
