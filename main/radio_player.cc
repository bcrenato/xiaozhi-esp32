#include "radio_player.h"
#include "audio_codec.h"
#include "board.h"
#include "esp_crt_bundle.h"
#include <cJSON.h>
#include <esp_http_client.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <strings.h>
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>
// O minimp3 usa ~16 KB de pilha; a task radio_stream reserva 32 KB para isso
#pragma GCC diagnostic ignored "-Wframe-larger-than="
#define MINIMP3_ONLY_MP3
#define MINIMP3_NO_SIMD
#define MINIMP3_IMPLEMENTATION
#include "minimp3.h"

#define TAG "RadioPlayer"

namespace {
struct Station {
    std::string name;
    std::string url;
    bool local;  // emissora do estado preferido
};

constexpr const char* kPreferredState = "Rio de Janeiro";
constexpr const char* kApiServers[] = {
    "https://de1.api.radio-browser.info",
    "https://nl1.api.radio-browser.info",
    "https://at1.api.radio-browser.info",
};

esp_err_t HttpEvent(esp_http_client_event_t* e) {
    if (e->event_id == HTTP_EVENT_ON_HEADER && strcasecmp(e->header_key, "icy-metaint") == 0) {
        *static_cast<int*>(e->user_data) = std::atoi(e->header_value);
    }
    return ESP_OK;
}

// Muitas rádios enviam o título em Latin-1; o LVGL precisa de UTF-8
std::string ToUtf8(const std::string& s) {
    bool utf8 = true;
    for (size_t i = 0; i < s.size() && utf8; ++i) {
        unsigned char c = s[i];
        int extra = c < 0x80 ? 0 : (c & 0xE0) == 0xC0 ? 1 : (c & 0xF0) == 0xE0 ? 2 : (c & 0xF8) == 0xF0 ? 3 : -1;
        if (extra < 0) utf8 = false;
        for (int k = 0; k < extra && utf8; ++k) {
            if (++i >= s.size() || (static_cast<unsigned char>(s[i]) & 0xC0) != 0x80) utf8 = false;
        }
    }
    if (utf8) return s;
    std::string out;
    for (unsigned char c : s) {
        if (c < 0x80) {
            out.push_back(c);
        } else {
            out.push_back(0xC0 | (c >> 6));
            out.push_back(0x80 | (c & 0x3F));
        }
    }
    return out;
}

std::string ParseStreamTitle(const std::string& meta) {
    const std::string tag = "StreamTitle='";
    size_t start = meta.find(tag);
    if (start == std::string::npos) return "";
    start += tag.size();
    size_t end = meta.find("';", start);
    if (end == std::string::npos) return "";
    return ToUtf8(meta.substr(start, end - start));
}
// Abre a URL seguindo redirecionamentos; open() não faz isso sozinho
esp_http_client_handle_t Connect(const std::string& url, bool icy, int* metaint) {
    esp_http_client_config_t cfg = {};
    cfg.url = url.c_str();
    cfg.timeout_ms = 8000;
    cfg.buffer_size = 4096;
    cfg.buffer_size_tx = 2048;
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
    cfg.event_handler = HttpEvent;
    cfg.user_data = metaint;
    cfg.user_agent = "xiaozhi-radio/1.0";

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) return nullptr;
    if (icy) esp_http_client_set_header(client, "Icy-MetaData", "1");

    for (int hop = 0; hop < 5; ++hop) {
        *metaint = 0;
        if (esp_http_client_open(client, 0) != ESP_OK) break;
        esp_http_client_fetch_headers(client);
        int status = esp_http_client_get_status_code(client);
        ESP_LOGI(TAG, "HTTP %d em %s", status, url.c_str());
        if (status == 200) return client;
        if (status != 301 && status != 302 && status != 303 && status != 307 && status != 308) break;
        esp_http_client_set_redirection(client);
        esp_http_client_close(client);
    }
    esp_http_client_cleanup(client);
    return nullptr;
}

std::string UrlEncode(const std::string& s) {
    const char* hex = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : s) {
        if (std::isalnum(c)) {
            out.push_back(c);
        } else {
            out.push_back('%');
            out.push_back(hex[c >> 4]);
            out.push_back(hex[c & 15]);
        }
    }
    return out;
}

// Retorna false se o servidor não respondeu (para tentar o próximo)
bool Query(const std::string& server, const std::string& name, std::vector<Station>& result) {
    std::string url = server + "/json/stations/search?countrycode=BR&codec=MP3&hidebroken=true"
                      "&order=clickcount&reverse=true&limit=8&name=" + UrlEncode(name);
    int unused = 0;
    esp_http_client_handle_t client = Connect(url, false, &unused);
    if (!client) return false;

    std::string body;
    char buf[512];
    int r;
    while ((r = esp_http_client_read(client, buf, sizeof(buf))) > 0 && body.size() < 48 * 1024) {
        body.append(buf, r);
    }
    esp_http_client_close(client);
    esp_http_client_cleanup(client);

    cJSON* root = cJSON_Parse(body.c_str());
    if (!cJSON_IsArray(root)) {
        cJSON_Delete(root);
        return false;
    }
    cJSON* item = nullptr;
    cJSON_ArrayForEach(item, root) {
        cJSON* n = cJSON_GetObjectItem(item, "name");
        cJSON* u = cJSON_GetObjectItem(item, "url_resolved");
        cJSON* st = cJSON_GetObjectItem(item, "state");
        cJSON* hls = cJSON_GetObjectItem(item, "hls");
        if (!cJSON_IsString(n) || !cJSON_IsString(u) || u->valuestring[0] == '\0') continue;
        if (cJSON_IsNumber(hls) && hls->valueint != 0) continue;
        bool local = cJSON_IsString(st) && std::string(st->valuestring).find(kPreferredState) != std::string::npos;
        result.push_back({n->valuestring, u->valuestring, local});
    }
    cJSON_Delete(root);
    return true;
}

std::vector<Station> Search(std::string name) {
    // "Rádio CBN" -> "CBN": o cadastro nem sempre tem a palavra "rádio"
    for (const char* prefix : {"rádio ", "Rádio ", "radio ", "Radio "}) {
        if (name.rfind(prefix, 0) == 0) {
            name.erase(0, std::strlen(prefix));
            break;
        }
    }
    std::vector<Station> result;
    for (const char* server : kApiServers) {
        if (!Query(server, name, result)) continue;
        // Nada encontrado com "FM" no final: tenta sem
        size_t n = name.size();
        if (result.empty() && n > 3 && strcasecmp(name.c_str() + n - 3, " fm") == 0) {
            Query(server, name.substr(0, n - 3), result);
        }
        break;
    }
    std::stable_partition(result.begin(), result.end(), [](const Station& s) { return s.local; });
    return result;
}
}  // namespace

RadioPlayer& RadioPlayer::GetInstance() {
    static RadioPlayer instance;
    return instance;
}

bool RadioPlayer::StartByNameOrQuery(const std::string& query, TrackCallback on_track_update) {
    // URL vazia: a task faz a busca, sem travar o loop principal
    return Launch(query, "", on_track_update);
}

bool RadioPlayer::StartUrl(const std::string& station_name, const std::string& url, TrackCallback on_track_update) {
    return Launch(station_name, url, on_track_update);
}

bool RadioPlayer::Launch(const std::string& name, const std::string& url, TrackCallback on_track_update) {
    auto* session = new Session{this, ++generation_, name, url, on_track_update};
    running_ = true;
    // O minimp3 usa cerca de 16 KB de pilha só para decodificar um quadro
    if (xTaskCreate(StreamTask, "radio_stream", 32 * 1024, session, 4, nullptr) != pdPASS) {
        ESP_LOGE(TAG, "Sem memória para criar a task radio_stream");
        delete session;
        running_ = false;
        return false;
    }
    return true;
}

void RadioPlayer::Stop() {
    ++generation_;  // a task antiga percebe e encerra sozinha
    running_ = false;
}

void RadioPlayer::StreamTask(void* arg) {
    {
        std::unique_ptr<Session> session(static_cast<Session*>(arg));
        session->self->RunStreamLoop(*session);
        if (session->self->Active(*session)) session->self->running_ = false;
    }
    vTaskDelete(nullptr);
}

void RadioPlayer::RunStreamLoop(const Session& session) {
    auto codec = Board::GetInstance().GetAudioCodec();
    if (!codec) return;

    std::vector<Station> stations;
    if (session.url.empty()) {
        stations = Search(session.name);
    } else {
        stations.push_back({session.name, session.url, false});
    }

    // Tenta as emissoras encontradas até uma responder
    int metaint = 0;
    esp_http_client_handle_t client = nullptr;
    std::string station_name = session.name;
    for (const auto& s : stations) {
        if (!Active(session)) break;
        client = Connect(s.url, true, &metaint);
        if (client) {
            station_name = s.name;
            break;
        }
    }
    if (!client) {
        if (Active(session) && session.on_track) {
            session.on_track(session.name, stations.empty() ? "Rádio não encontrada" : "Rádio indisponível");
        }
        return;
    }
    if (Active(session) && session.on_track) session.on_track(station_name, "Ao vivo");

    auto mp3d = std::make_unique<mp3dec_t>();
    mp3dec_init(mp3d.get());
    mp3dec_frame_info_t info = {};
    std::vector<uint8_t> chunk(1024), mp3;
    mp3.reserve(16384);
    std::vector<int16_t> pcm(MINIMP3_MAX_SAMPLES_PER_FRAME), mono, out;
    std::string meta;
    int audio_left = metaint, meta_len = -1, errors = 0;
    float pos = 0.0f;
    int16_t prev = 0;

    while (Active(session)) {
        int r = esp_http_client_read(client, reinterpret_cast<char*>(chunk.data()), chunk.size());
        if (r <= 0) {
            if (++errors > 3) {
                ESP_LOGW(TAG, "Stream parou de enviar dados");
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }
        errors = 0;

        // Separa o áudio dos metadados ICY (nome da música)
        for (int i = 0; i < r;) {
            if (metaint <= 0 || audio_left > 0) {
                int n = metaint <= 0 ? r - i : std::min(r - i, audio_left);
                mp3.insert(mp3.end(), chunk.begin() + i, chunk.begin() + i + n);
                audio_left -= n;
                i += n;
                continue;
            }
            if (meta_len < 0) {
                meta_len = chunk[i++] * 16;
                meta.clear();
            } else {
                int n = std::min(r - i, meta_len - static_cast<int>(meta.size()));
                meta.append(reinterpret_cast<char*>(chunk.data()) + i, n);
                i += n;
            }
            if (static_cast<int>(meta.size()) == meta_len) {
                std::string title = ParseStreamTitle(meta);
                if (!title.empty() && Active(session) && session.on_track) session.on_track(station_name, title);
                meta_len = -1;
                audio_left = metaint;
            }
        }

        // Só decodifica com folga no buffer, para não perder a sincronia
        size_t used = 0;
        while (Active(session) && mp3.size() - used >= 4096) {
            int samples = mp3dec_decode_frame(mp3d.get(), mp3.data() + used, mp3.size() - used,
                                              pcm.data(), &info);
            if (info.frame_bytes <= 0) break;
            used += info.frame_bytes;
            if (samples <= 0) continue;

            mono.resize(samples);
            for (int i = 0; i < samples; ++i) {
                mono[i] = info.channels == 2 ? (pcm[i * 2] + pcm[i * 2 + 1]) / 2 : pcm[i];
            }

            // Reamostra de 44,1/48 kHz para a taxa do codec (normalmente 16 ou 24 kHz)
            const float step = static_cast<float>(info.hz) / codec->output_sample_rate();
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

            // O AudioService desliga a saída após um tempo sem TTS
            if (!codec->output_enabled()) codec->EnableOutput(true);
            if (Active(session) && !out.empty()) codec->OutputData(out);
        }
        mp3.erase(mp3.begin(), mp3.begin() + used);
        if (mp3.size() > 16384) mp3.clear();
    }

    esp_http_client_close(client);
    esp_http_client_cleanup(client);
}
