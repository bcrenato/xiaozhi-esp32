#include "radio_player.h"
#include "esp_crt_bundle.h"
#include "board.h"
#include "audio_codec.h"
#include <esp_http_client.h>
#include <esp_log.h>
#include <cctype>
#include <cstring>
#include <vector>
#define MINIMP3_IMPLEMENTATION
#include "minimp3.h"

#define TAG "RadioPlayer"

namespace {
struct RadioPreset {
    const char* key;
    const char* name;
    const char* url;
};

// Catálogo inicial editável diretamente no firmware
static constexpr RadioPreset kRadioPresets[] = {
    {"cbn", "Rádio CBN", "https://playerservices.streamtheworld.com/api/livestream-redirect/CBN_SGRJ.mp3"},
    {"bandnews", "BandNews FM", "https://playerservices.streamtheworld.com/api/livestream-redirect/BANDNEWSFM_RJ.mp3"},
    {"jb", "Rádio JB FM", "https://playerservices.streamtheworld.com/api/livestream-redirect/JBFM.mp3"},
    {"antena", "Antena 1", "https://antena1.newradio.it/stream"},
};
}  // namespace

RadioPlayer& RadioPlayer::GetInstance() {
    static RadioPlayer instance;
    return instance;
}

RadioPlayer::~RadioPlayer() {
    Stop();
}

std::string RadioPlayer::ToLowerAscii(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

std::string RadioPlayer::CurrentStation() const {
    return station_name_;
}

std::string RadioPlayer::CurrentTrack() const {
    return current_track_.empty() ? "Ao vivo" : current_track_;
}

bool RadioPlayer::StartByNameOrQuery(const std::string& query, TrackCallback on_track_update) {
    std::string q_low = ToLowerAscii(query);
    for (const auto& preset : kRadioPresets) {
        if (q_low.find(preset.key) != std::string::npos ||
            q_low.find(ToLowerAscii(preset.name)) != std::string::npos) {
            return StartUrl(preset.name, preset.url, on_track_update);
        }
    }
    // Padrão caso peça rádio sem especificar ou peça a CBN
    return StartUrl(kRadioPresets[0].name, kRadioPresets[0].url, on_track_update);
}

bool RadioPlayer::StartUrl(const std::string& station_name, const std::string& url, TrackCallback on_track_update) {
    Stop();

    station_name_ = station_name.empty() ? "Rádio Online" : station_name;
    stream_url_ = url;
    current_track_ = "Conectando...";
    on_track_update_ = on_track_update;

    stop_requested_.store(false);
    running_.store(true);

    BaseType_t ok = xTaskCreate(StreamTask, "radio_stream", 4096 * 2, this, 4, &task_handle_);
    if (ok != pdPASS) {
        running_.store(false);
        task_handle_ = nullptr;
        ESP_LOGE(TAG, "Falha ao criar task radio_stream");
        return false;
    }
    return true;
}

void RadioPlayer::Stop() {
    stop_requested_.store(true);
    int waited_ms = 0;
    while (running_.load() && waited_ms < 300) {
        vTaskDelay(pdMS_TO_TICKS(20));
        waited_ms += 20;
    }
    if (!running_.load()) {
        task_handle_ = nullptr;
    }
}

std::string RadioPlayer::ParseStreamTitle(const std::string& meta_block) {
    const std::string tag = "StreamTitle='";
    size_t start = meta_block.find(tag);
    if (start == std::string::npos) {
        return "";
    }
    start += tag.size();
    size_t end = meta_block.find("';", start);
    if (end == std::string::npos) {
        return "";
    }
    std::string title = meta_block.substr(start, end - start);
    // Remove espaços extras nas pontas
    while (!title.empty() && (title.front() == ' ' || title.front() == '\t')) {
        title.erase(title.begin());
    }
    while (!title.empty() && (title.back() == ' ' || title.back() == '\t')) {
        title.pop_back();
    }
    return title;
}

void RadioPlayer::StreamTask(void* arg) {
    auto* self = static_cast<RadioPlayer*>(arg);
    self->RunStreamLoop();
    self->running_.store(false);
    vTaskDelete(nullptr);
}

void RadioPlayer::RunStreamLoop() {
    esp_http_client_config_t cfg = {};
    cfg.url = stream_url_.c_str();
    cfg.timeout_ms = 8000;
    cfg.buffer_size = 2048;
    cfg.buffer_size_tx = 1024;
    cfg.disable_auto_redirect = false;
    cfg.crt_bundle_attach = esp_crt_bundle_attach;

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        ESP_LOGE(TAG, "Falha ao iniciar cliente HTTP");
        return;
    }

    // Solicita metadados ICY (nome da música atual) se a emissora suportar
    esp_http_client_set_header(client, "Icy-MetaData", "1");
    esp_http_client_set_header(client, "User-Agent", "Xiaozhi-ESP32-Radio/1.0");

    if (esp_http_client_open(client, 0) != ESP_OK) {
        ESP_LOGE(TAG, "Falha ao conectar em %s", stream_url_.c_str());
        esp_http_client_cleanup(client);
        return;
    }

    int content_length = esp_http_client_fetch_headers(client);
    (void)content_length;

    int metaint = 0;
    char* meta_val = nullptr;
    if (esp_http_client_get_header(client, "icy-metaint", &meta_val) == ESP_OK && meta_val) {
        metaint = std::atoi(meta_val);
    }

    auto codec = Board::GetInstance().GetAudioCodec();
    if (codec) {
        codec->EnableOutput(true);
    }

    current_track_ = "Ao vivo";
    if (on_track_update_) {
        on_track_update_(station_name_, current_track_);
    }

    constexpr size_t kChunkSize = 1024;
    std::vector<uint8_t> buf(kChunkSize);
    int bytes_since_meta = 0;

    while (!stop_requested_.load()) {
        size_t to_read = kChunkSize;
        if (metaint > 0) {
            int remaining = metaint - bytes_since_meta;
            if (remaining <= 0) {
                uint8_t len_byte = 0;
                int r = esp_http_client_read(client, reinterpret_cast<char*>(&len_byte), 1);
                if (r <= 0) {
                    break;
                }
                int meta_bytes = static_cast<int>(len_byte) * 16;
                if (meta_bytes > 0) {
                    std::string meta_str(meta_bytes, '\0');
                    int got = 0;
                    while (got < meta_bytes && !stop_requested_.load()) {
                        int chunk = esp_http_client_read(client, &meta_str[got], meta_bytes - got);
                        if (chunk <= 0) break;
                        got += chunk;
                    }
                    std::string parsed_title = ParseStreamTitle(meta_str);
                    if (!parsed_title.empty() && parsed_title != current_track_) {
                        current_track_ = parsed_title;
                        ESP_LOGI(TAG, "Música/Faixa atual: %s", current_track_.c_str());
                        if (on_track_update_) {
                            on_track_update_(station_name_, current_track_);
                        }
                    }
                }
                bytes_since_meta = 0;
                continue;
            }
            if (static_cast<int>(to_read) > remaining) {
                to_read = static_cast<size_t>(remaining);
            }
        }

        int read_len = esp_http_client_read(client, reinterpret_cast<char*>(buf.data()), static_cast<int>(to_read));
        if (read_len < 0) {
            ESP_LOGW(TAG, "Erro de leitura no stream");
            break;
        }
        if (read_len == 0) {
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }

        if (metaint > 0) {
            bytes_since_meta += read_len;
        }

        if (codec && !stop_requested_.load() && read_len > 0) {
            // Ainda sem decodificador MP3/AAC: nao enviar bytes comprimidos direto como PCM
            static uint32_t last_log = 0;
            uint32_t now = xTaskGetTickCount() * portTICK_PERIOD_MS;
            if (now - last_log > 2000) {
                ESP_LOGI(TAG, "Recebidos %d bytes do stream (aguardando decoder MP3/AAC)", read_len);
                last_log = now;
            }
        }
    }

    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    ESP_LOGI(TAG, "Stream da rádio encerrado");
}
