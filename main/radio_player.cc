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
#include <memory>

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
    auto client_cfg = std::make_unique<esp_http_client_config_t>();
    *client_cfg = {};
    client_cfg->url = stream_url_.c_str();
    client_cfg->timeout_ms = 8000;
    client_cfg->buffer_size = 2048;
    client_cfg->buffer_size_tx = 1024;
    client_cfg->disable_auto_redirect = false;
    client_cfg->crt_bundle_attach = esp_crt_bundle_attach;

    esp_http_client_handle_t client = esp_http_client_init(client_cfg.get());
    client_cfg.reset();
    if (!client) {
        ESP_LOGE(TAG, "Falha ao inicializar esp_http_client");
        running_ = false;
        return;
    }

    esp_err_t err = esp_http_client_open(client, 0);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Falha ao conectar em %s: %s", stream_url_.c_str(), esp_err_to_name(err));
        esp_http_client_cleanup(client);
        running_ = false;
        return;
    }

    esp_http_client_fetch_headers(client);

    auto mp3d = std::make_unique<mp3dec_t>();
    mp3dec_init(mp3d.get());

    auto frame_info = std::make_unique<mp3dec_frame_info_t>();
    std::vector<uint8_t> mp3_buf;
    mp3_buf.reserve(16384);

    std::vector<int16_t> pcm_out(MINIMP3_MAX_SAMPLES_PER_FRAME);
    std::vector<int16_t> out_vec;
    out_vec.reserve(MINIMP3_MAX_SAMPLES_PER_FRAME);
    std::vector<uint8_t> read_chunk(1024);

    auto codec = Board::GetInstance().GetAudioCodec();

    while (running_ && !stop_requested_) {
        int r = esp_http_client_read(client, reinterpret_cast<char*>(read_chunk.data()),
                                     static_cast<int>(read_chunk.size()));
        if (r > 0) {
            mp3_buf.insert(mp3_buf.end(), read_chunk.data(), read_chunk.data() + r);

            size_t consumed = 0;
            while (mp3_buf.size() - consumed > 0) {
                int samples = mp3dec_decode_frame(
                    mp3d.get(),
                    mp3_buf.data() + consumed,
                    static_cast<int>(mp3_buf.size() - consumed),
                    pcm_out.data(),
                    frame_info.get()
                );

                if (frame_info->frame_bytes <= 0) {
                    break;
                }

                consumed += static_cast<size_t>(frame_info->frame_bytes);

                if (samples > 0 && codec) {
                    int out_ch = codec->output_channels();
                    if (out_ch <= 0) out_ch = 1;

                    if (frame_info->channels == out_ch) {
                        out_vec.assign(pcm_out.begin(), pcm_out.begin() + (samples * out_ch));
                    } else if (frame_info->channels == 2 && out_ch == 1) {
                        out_vec.resize(samples);
                        for (int i = 0; i < samples; ++i) {
                            int32_t mix = (int32_t)pcm_out[i * 2] + (int32_t)pcm_out[i * 2 + 1];
                            out_vec[i] = static_cast<int16_t>(mix / 2);
                        }
                    } else if (frame_info->channels == 1 && out_ch == 2) {
                        out_vec.resize(samples * 2);
                        for (int i = 0; i < samples; ++i) {
                            out_vec[i * 2] = pcm_out[i];
                            out_vec[i * 2 + 1] = pcm_out[i];
                        }
                    } else {
                        out_vec.assign(pcm_out.begin(), pcm_out.begin() + (samples * frame_info->channels));
                    }

                    codec->OutputData(out_vec);
                }
            }

            if (consumed > 0) {
                mp3_buf.erase(mp3_buf.begin(), mp3_buf.begin() + consumed);
            }
        } else if (r == 0) {
            vTaskDelay(pdMS_TO_TICKS(10));
        } else {
            ESP_LOGW(TAG, "Erro na leitura HTTP do stream: %d", r);
            break;
        }
    }

    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    running_ = false;
}
