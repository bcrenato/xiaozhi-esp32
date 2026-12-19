
#include "news_player.h"

#include "board.h"
#include "audio_codec.h"

#include <esp_crt_bundle.h>
#include <esp_http_client.h>
#include <esp_log.h>

#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

#include <esp_aac_dec.h>
#include <esp_audio_simple_dec.h>
#include <esp_mp3_dec.h>

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#define TAG "NewsPlayer"

// Forward declarations - todos dentro do namespace anônimo para evitar duplicatas
namespace {

struct DecodeTaskArg;
struct PlaybackState;
void StreamTask(void* arg);
void DecodeTask(void* arg);

constexpr const char* kResumaoFeed =
    "https://www.omnycontent.com/d/playlist/651a251e-06e1-47e0-9336-ac5a00f41628/c0352a05-8e56-4596-a160-acf0015b7bf1/272b5be8-893c-493b-954e-acf0015b7d07/podcast.rss";

std::string DecodeXml(std::string value) {
    const std::pair<const char*, const char*> entities[] = {
        {"&amp;", "&"}, {"&quot;", "\""},
        {"&apos;", "'"}, {"&lt;", "<"},
        {"&gt;", ">"}
    };

    for (const auto& e : entities) {
        size_t pos = 0;
        while ((pos = value.find(e.first, pos)) != std::string::npos) {
            value.replace(pos, strlen(e.first), e.second);
            pos += strlen(e.second);
        }
    }

    return value;
}

std::string ExtractTag(const std::string& xml, const std::string& tag) {
    std::string open = "<" + tag;
    size_t start = xml.find(open);

    if (start == std::string::npos) return "";

    start = xml.find('>', start);
    if (start == std::string::npos) return "";

    size_t end = xml.find("</" + tag + ">", start);
    if (end == std::string::npos) return "";

    std::string value = xml.substr(start + 1, end - start - 1);

    size_t cdata = value.find("<![CDATA[");
    if (cdata != std::string::npos) {
        size_t finish = value.find("]]>", cdata);
        if (finish != std::string::npos) {
            value = value.substr(cdata + 9, finish - cdata - 9);
        }
    }

    return DecodeXml(value);
}

std::string ExtractEnclosure(const std::string& item) {
    size_t pos = item.find("<enclosure");
    if (pos == std::string::npos) return "";

    size_t end = item.find('>', pos);
    if (end == std::string::npos) return "";

    std::string tag = item.substr(pos, end - pos);

    size_t url = tag.find("url=");
    if (url == std::string::npos) return "";

    url += 4;

    if (url >= tag.size()) return "";

    char quote = tag[url];

    if (quote != '"' && quote != '\'') return "";

    size_t finish = tag.find(quote, url + 1);
    if (finish == std::string::npos) return "";

    return DecodeXml(tag.substr(url + 1, finish - url - 1));
}

__attribute__((noinline))
std::string CleanAudioUrl(const std::string& url) {
    // Remover parâmetros de query string que podem causar "invalid host"
    size_t query_pos = url.find('?');
    if (query_pos != std::string::npos) {
        return url.substr(0, query_pos);
    }
    return url;
}

bool DownloadFeed(const char* url, std::string& body) {
    esp_http_client_config_t config = {};
    config.url = url;
    config.timeout_ms = 15000;
    config.buffer_size = 4096;
    config.crt_bundle_attach = esp_crt_bundle_attach;
    config.user_agent = "Alexa-NewsPlayer/1.0";
    config.disable_auto_redirect = false;
    config.max_redirection_count = 5;

    auto client = esp_http_client_init(&config);
    if (!client) return false;

    esp_err_t err = esp_http_client_open(client, 0);

    if (err != ESP_OK) {
        esp_http_client_cleanup(client);
        return false;
    }

    esp_http_client_fetch_headers(client);

    int status = esp_http_client_get_status_code(client);

    if (status < 200 || status >= 300) {
        ESP_LOGE(TAG, "RSS HTTP status: %d", status);
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return false;
    }

    char buffer[1024];
    int received = 0;

    while ((received = esp_http_client_read(
                client, buffer, sizeof(buffer))) > 0) {
        if (body.size() + received > 96 * 1024) {
            ESP_LOGE(TAG, "RSS excedeu o limite de tamanho");
            break;
        }

        body.append(buffer, received);
    }

    esp_http_client_close(client);
    esp_http_client_cleanup(client);

    return !body.empty();
}

// Structs internas - definidas DENTRO do namespace
struct PlaybackState {
    esp_http_client_handle_t client = nullptr;
    std::atomic<size_t> head{0}, tail{0};
    std::atomic<bool> eof{false}, done{false};
    std::atomic<uint32_t>* generation = nullptr;
    uint32_t id = 0;
    bool aac = false;
    size_t buffer_size = 256 * 1024;
    uint8_t* buffer = nullptr;

    ~PlaybackState() {
        if (buffer) heap_caps_free(buffer);
    }

    bool Active() const { return generation && *generation == id; }
    size_t Used() const { return head.load() - tail.load(); }

    void Write(const uint8_t* src, size_t len) {
        while (len > 0 && Active() && !done) {
            size_t pos = head.load() % buffer_size;
            size_t n = std::min({len, buffer_size - Used(), buffer_size - pos});
            if (n == 0) { vTaskDelay(pdMS_TO_TICKS(20)); continue; }
            std::memcpy(buffer + pos, src, n);
            head += n;
            src += n;
            len -= n;
        }
    }

    size_t Read(uint8_t* dst, size_t len) {
        size_t pos = tail.load() % buffer_size;
        size_t n = std::min({len, Used(), buffer_size - pos});
        std::memcpy(dst + pos, buffer + pos, n);
        tail += n;
        return n;
    }
};

struct DecodeTaskArg {
    NewsPlayer* player;
    PlaybackState* stream;  // ponteiro para evitar cópia de atomics
    const uint8_t* meta;
    size_t meta_len;
};

// FreeRTOS tasks
void StreamTask(void* arg) {
    auto* task_arg = static_cast<DecodeTaskArg*>(arg);
    auto& stream = *task_arg->stream;
    NewsPlayer* player = task_arg->player;

    int errors = 0, reconnects = 0;
    while (stream.Active() && !stream.done) {
        int r = esp_http_client_read(stream.client, reinterpret_cast<char*>(stream.buffer + stream.Used()), stream.buffer_size - stream.Used());
        if (r <= 0) {
            if (stream.client && ++errors <= 3) {
                vTaskDelay(pdMS_TO_TICKS(50));
                continue;
            }
            if (stream.client) esp_http_client_cleanup(stream.client);
            stream.client = nullptr;
            if (++reconnects > 5) break;
            ESP_LOGW(TAG, "Reconectando (%d)", reconnects);
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }
        errors = 0;
        reconnects = 0;
        stream.Write(stream.buffer + stream.Used(), r);
    }

    stream.eof = true;
    while (!stream.done) vTaskDelay(pdMS_TO_TICKS(20));
    if (stream.client) esp_http_client_cleanup(stream.client);
    if (player) player->setRunning(false);
    // Não deletar state aqui - o DecodeTask faz a limpeza final para evitar double-free
    delete task_arg;
    vTaskDelete(nullptr);
}

void DecodeTask(void* arg) {
    auto* task_arg = static_cast<DecodeTaskArg*>(arg);
    auto* player = task_arg->player;
    auto& stream = *task_arg->stream;

    auto codec = Board::GetInstance().GetAudioCodec();
    esp_mp3_dec_register();
    esp_aac_dec_register();

    esp_aac_dec_cfg_t aac_cfg = ESP_AAC_DEC_CONFIG_DEFAULT();
    aac_cfg.aac_plus_enable = true;
    esp_audio_simple_dec_cfg_t cfg = {};
    cfg.dec_type = stream.aac ? ESP_AUDIO_SIMPLE_DEC_TYPE_AAC : ESP_AUDIO_SIMPLE_DEC_TYPE_MP3;
    if (stream.aac) {
        cfg.cfg_size = sizeof(aac_cfg);
        cfg.dec_cfg = &aac_cfg;
    }
    esp_audio_simple_dec_handle_t dec = nullptr;
    if (!codec || esp_audio_simple_dec_open(&cfg, &dec) != ESP_AUDIO_ERR_OK) {
        ESP_LOGE(TAG, "Falha ao abrir o decodificador");
        if (player) player->setRunning(false);
        delete task_arg;
        vTaskDelete(nullptr);
        return;
    }

    std::vector<uint8_t> in(2048), pcm(8192);
    std::vector<int16_t> mono, out;
    float pos = 0.0f;
    int16_t prev = 0;
    bool buffering = true;

    while (stream.Active()) {
        if (buffering && (stream.Used() >= 48 * 1024 || stream.Used() >= stream.buffer_size / 2 || stream.eof)) {
            buffering = false;
        }
        size_t len = buffering ? 0 : stream.Read(in.data(), in.size());
        if (len == 0) {
            if (stream.eof && stream.Used() == 0) break;
            if (!buffering) ESP_LOGW(TAG, "Buffer vazio, recarregando");
            buffering = true;
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }

        esp_audio_simple_dec_raw_t raw = {};
        raw.buffer = in.data();
        raw.len = len;
        while (raw.len > 0 && stream.Active()) {
            esp_audio_simple_dec_out_t frame = {};
            frame.buffer = pcm.data();
            frame.len = pcm.size();
            esp_audio_err_t ret = esp_audio_simple_dec_process(dec, &raw, &frame);
            if (ret == ESP_AUDIO_ERR_BUFF_NOT_ENOUGH) {
                pcm.resize(frame.needed_size);
                continue;
            }
            if (ret != ESP_AUDIO_ERR_OK) break;
            raw.buffer += raw.consumed;
            raw.len -= raw.consumed;
            if (frame.decoded_size == 0) {
                if (raw.consumed == 0) break;
                continue;
            }

            esp_audio_simple_dec_info_t info = {};
            esp_audio_simple_dec_get_info(dec, &info);
            if (info.channel == 0 || info.bits_per_sample != 16) continue;
            const int16_t* src = reinterpret_cast<const int16_t*>(frame.buffer);
            int samples = frame.decoded_size / (2 * info.channel);
            if (samples == 0) continue;
            mono.resize(samples);
            for (int i = 0; i < samples; ++i) {
                mono[i] = info.channel == 2 ? (src[i * 2] + src[i * 2 + 1]) / 2 : src[i];
            }

            const float step = static_cast<float>(info.sample_rate) / codec->output_sample_rate();
            const int ch = std::max(1, codec->output_channels());
            out.clear();
            while (pos < samples) {
                int i = static_cast<int>(pos);
                int a = i == 0 ? prev : mono[i - 1];
                int16_t v = a + static_cast<int>((mono[i] - a) * (pos - i));
                out.insert(out.end(), ch, v);
                pos += step;
            }
            pos -= samples;
            prev = mono[samples - 1];

            if (!codec->output_enabled()) codec->EnableOutput(true);
            if (stream.Active() && !out.empty()) codec->OutputData(out);
        }
    }

    esp_audio_simple_dec_close(dec);
    if (player) player->setRunning(false);
    // Limpeza final: o DecodeTask é responsável por deletar o state
    if (task_arg->stream) {
        auto* state = task_arg->stream;
        if (state->client) esp_http_client_cleanup(state->client);
        heap_caps_free(state->buffer);
        delete state;
    }
    delete task_arg;
    vTaskDelete(nullptr);
}

} // namespace

NewsPlayer& NewsPlayer::GetInstance() {
    static NewsPlayer instance;
    return instance;
}

bool NewsPlayer::FetchLatest(NewsEpisode& episode) {
    std::string xml;

    if (!DownloadFeed(kResumaoFeed, xml)) {
        ESP_LOGE(TAG, "Não foi possível baixar o RSS");
        return false;
    }

    size_t item_start = xml.find("<item");

    if (item_start == std::string::npos) {
        ESP_LOGE(TAG, "RSS não contém episódios");
        return false;
    }

    size_t item_end = xml.find("</item>", item_start);

    if (item_end == std::string::npos) {
        ESP_LOGE(TAG, "Item RSS incompleto");
        return false;
    }

    std::string item = xml.substr(
        item_start, item_end + 7 - item_start);

    NewsEpisode result;
    result.source = "Resumão Diário";
    result.title = ExtractTag(item, "title");
    result.pub_date = ExtractTag(item, "pubDate");
    result.audio_url = ExtractEnclosure(item);

    if (result.audio_url.empty()) {
        ESP_LOGE(TAG, "Episódio sem URL de áudio");
        return false;
    }

    if (result.title.empty()) {
        result.title = "Resumão Diário";
    }

    episode = std::move(result);

    ESP_LOGI(TAG, "Fonte: %s", episode.source.c_str());
    ESP_LOGI(TAG, "Título: %s", episode.title.c_str());
    ESP_LOGI(TAG, "Data: %s", episode.pub_date.c_str());
    ESP_LOGI(TAG, "URL do áudio: %s", episode.audio_url.c_str());

    return true;
}

bool NewsPlayer::Start(const NewsEpisode* episode) {
    // Se nenhum episódio fornecido, busca o mais recente e armazena internamente
    if (!episode) {
        if (!FetchLatest(current_episode_)) {
            ESP_LOGE(TAG, "Falha ao buscar episódio mais recente");
            return false;
        }
        episode = &current_episode_;
    }

    if (episode->audio_url.empty()) {
        ESP_LOGE(TAG, "Episódio sem URL de áudio");
        return false;
    }

    setRunning(true);
    ++generation_;

    // Cria a state de playback
    auto* state = new PlaybackState();
    state->buffer_size = 256 * 1024;
    state->buffer = static_cast<uint8_t*>(heap_caps_malloc(state->buffer_size, MALLOC_CAP_SPIRAM));
    if (!state->buffer) {
        state->buffer_size = 32 * 1024;
        state->buffer = static_cast<uint8_t*>(heap_caps_malloc(state->buffer_size, MALLOC_CAP_8BIT));
    }
    if (!state->buffer) {
        ESP_LOGE(TAG, "Sem memória para buffer de áudio");
        setRunning(false);
        delete state;
        return false;
    }
    state->generation = &generation_;
    state->id = generation_;
    state->aac = false;

    // Abre a conexão HTTP para o URL de áudio
    esp_http_client_config_t config = {};
    config.url = current_episode_.audio_url.c_str();
    config.timeout_ms = 15000;
    config.buffer_size = 4096;
    config.buffer_size_tx = 2048;
    config.crt_bundle_attach = esp_crt_bundle_attach;
    config.user_agent = "Alexa-NewsPlayer/1.0";
    config.disable_auto_redirect = false;
    config.max_redirection_count = 5;

    state->client = esp_http_client_init(&config);
    if (!state->client) {
        // Tentar com URL limpa (sem query string) em caso de "invalid host"
        std::string clean_url = CleanAudioUrl(current_episode_.audio_url);
        if (clean_url != current_episode_.audio_url) {
            ESP_LOGW(TAG, "Tentando URL limpa sem query string");
            config.url = clean_url.c_str();
            state->client = esp_http_client_init(&config);
        }
    }
    if (!state->client) {
        ESP_LOGE(TAG, "Falha ao inicializar cliente HTTP");
        setRunning(false);
        heap_caps_free(state->buffer);
        delete state;
        return false;
    }

    esp_err_t err = esp_http_client_open(state->client, 0);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Falha ao abrir conexão HTTP: %s", esp_err_to_name(err));
        esp_http_client_cleanup(state->client);
        setRunning(false);
        heap_caps_free(state->buffer);
        delete state;
        return false;
    }

    esp_http_client_fetch_headers(state->client);

    // Cria task_arg e inicia tasks
    DecodeTaskArg* task_arg = new DecodeTaskArg();
    task_arg->player = this;
    task_arg->stream = state;

    // Inicia a task de streaming HTTP
    if (xTaskCreate(StreamTask, "news_stream", 8 * 1024, task_arg, 4, nullptr) != pdPASS) {
        ESP_LOGE(TAG, "Sem memória para task de streaming");
        esp_http_client_cleanup(state->client);
        setRunning(false);
        heap_caps_free(state->buffer);
        delete state;
        delete task_arg;
        return false;
    }

    // Inicia a task de decodificação
    if (xTaskCreate(DecodeTask, "news_decode", 12 * 1024, task_arg, 5, nullptr) != pdPASS) {
        ESP_LOGE(TAG, "Sem memória para task de decodificação");
        setRunning(false);
        heap_caps_free(state->buffer);
        delete state;
        return false;
    }

    return true;
}

void NewsPlayer::Stop() {
    setRunning(false);
    ++generation_;  // Força tasks a verificarem a nova geração
}
