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
#include <atomic>
#include <esp_aac_dec.h>
#include <esp_audio_simple_dec.h>
#include <esp_heap_caps.h>
#include <esp_mp3_dec.h>

#define TAG "RadioPlayer"

namespace {
struct Station {
    std::string name;
    std::string url;
    bool local;  // emissora do estado preferido
};

struct ConnInfo {
    int metaint = 0;
    bool aac = false;
};

constexpr const char* kPreferredState = "Rio de Janeiro";
constexpr const char* kApiServers[] = {
    "https://de1.api.radio-browser.info",
    "https://nl1.api.radio-browser.info",
    "https://at1.api.radio-browser.info",
};

esp_err_t HttpEvent(esp_http_client_event_t* e) {
    if (e->event_id == HTTP_EVENT_ON_HEADER) {
        auto* info = static_cast<ConnInfo*>(e->user_data);
        if (strcasecmp(e->header_key, "icy-metaint") == 0) {
            info->metaint = std::atoi(e->header_value);
        } else if (strcasecmp(e->header_key, "content-type") == 0) {
            info->aac = std::strstr(e->header_value, "aac") != nullptr;
        }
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
esp_http_client_handle_t Connect(const std::string& url, bool icy, ConnInfo* info) {
    esp_http_client_config_t cfg = {};
    cfg.url = url.c_str();
    cfg.timeout_ms = 8000;
    cfg.buffer_size = 4096;
    cfg.buffer_size_tx = 2048;
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
    cfg.event_handler = HttpEvent;
    cfg.user_data = info;
    cfg.user_agent = "xiaozhi-radio/1.0";

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) return nullptr;
    if (icy) esp_http_client_set_header(client, "Icy-MetaData", "1");

    for (int hop = 0; hop < 5; ++hop) {
        *info = ConnInfo{};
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
    std::string url = server + "/json/stations/search?countrycode=BR&hidebroken=true"
                      "&order=clickcount&reverse=true&limit=15&name=" + UrlEncode(name);
    ConnInfo unused;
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
        cJSON* codec = cJSON_GetObjectItem(item, "codec");
        if (!cJSON_IsString(codec)) continue;
        std::string c = codec->valuestring;
        if (c != "MP3" && c != "AAC" && c != "AAC+") continue;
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
// Reserva de áudio entre a rede (quem escreve) e o decodificador (quem lê)
struct Ring {
    uint8_t* data = nullptr;
    size_t size = 0;
    std::atomic<size_t> head{0}, tail{0};
    std::atomic<bool> eof{false}, done{false};
    std::atomic<uint32_t>* generation = nullptr;
    uint32_t id = 0;
    bool aac = false;

    ~Ring() { heap_caps_free(data); }
    bool Active() const { return generation->load() == id; }
    size_t Used() const { return head.load() - tail.load(); }

    void Write(const uint8_t* src, size_t len) {
        while (len > 0 && Active() && !done) {
            size_t pos = head.load() % size;
            size_t n = std::min({len, size - Used(), size - pos});
            if (n == 0) {
                vTaskDelay(pdMS_TO_TICKS(20));
                continue;
            }
            std::memcpy(data + pos, src, n);
            head += n;
            src += n;
            len -= n;
        }
    }

    size_t Read(uint8_t* dst, size_t len) {
        size_t pos = tail.load() % size;
        size_t n = std::min({len, Used(), size - pos});
        std::memcpy(dst, data + pos, n);
        tail += n;
        return n;
    }
};

void Play(Ring& ring) {
    auto codec = Board::GetInstance().GetAudioCodec();
    esp_mp3_dec_register();
    esp_aac_dec_register();

    esp_aac_dec_cfg_t aac_cfg = ESP_AAC_DEC_CONFIG_DEFAULT();
    aac_cfg.aac_plus_enable = true;
    esp_audio_simple_dec_cfg_t cfg = {};
    cfg.dec_type = ring.aac ? ESP_AUDIO_SIMPLE_DEC_TYPE_AAC : ESP_AUDIO_SIMPLE_DEC_TYPE_MP3;
    if (ring.aac) {
        cfg.dec_cfg = &aac_cfg;
        cfg.cfg_size = sizeof(aac_cfg);
    }
    esp_audio_simple_dec_handle_t dec = nullptr;
    if (!codec || esp_audio_simple_dec_open(&cfg, &dec) != ESP_AUDIO_ERR_OK) {
        ESP_LOGE(TAG, "Falha ao abrir o decodificador");
        return;
    }

    std::vector<uint8_t> in(2048), pcm(8192);
    std::vector<int16_t> mono, out;
    float pos = 0.0f;
    int16_t prev = 0;
    bool buffering = true;

    while (ring.Active()) {
        // Junta uma reserva antes de tocar (e de novo se ela acabar)
        if (buffering && (ring.Used() >= 48 * 1024 || ring.Used() >= ring.size / 2 || ring.eof)) {
            buffering = false;
        }
        size_t len = buffering ? 0 : ring.Read(in.data(), in.size());
        if (len == 0) {
            if (ring.eof && ring.Used() == 0) break;
            if (!buffering) ESP_LOGW(TAG, "Buffer vazio, recarregando");
            buffering = true;
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }

        esp_audio_simple_dec_raw_t raw = {};
        raw.buffer = in.data();
        raw.len = len;
        while (raw.len > 0 && ring.Active()) {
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

            // Reamostra para a taxa do codec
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
            if (ring.Active() && !out.empty()) codec->OutputData(out);
        }
    }
    esp_audio_simple_dec_close(dec);
}

void PlayTask(void* arg) {
    auto* ring = static_cast<Ring*>(arg);
    Play(*ring);
    ring->done = true;  // depois disto o ring pode ser destruído
    vTaskDelete(nullptr);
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
    if (xTaskCreate(StreamTask, "radio_stream", 10 * 1024, session, 4, nullptr) != pdPASS) {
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
    std::vector<Station> stations;
    if (session.url.empty()) {
        stations = Search(session.name);
    } else {
        stations.push_back({session.name, session.url, false});
    }

    // Tenta as emissoras encontradas até uma responder
    ConnInfo info;
    std::string url;
    esp_http_client_handle_t client = nullptr;
    std::string station_name = session.name;
    for (const auto& s : stations) {
        if (!Active(session)) break;
        client = Connect(s.url, true, &info);
        if (client) {
            station_name = s.name;
            url = s.url;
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

    auto ring = std::make_unique<Ring>();
    ring->size = 256 * 1024;
    ring->data = static_cast<uint8_t*>(heap_caps_malloc(ring->size, MALLOC_CAP_SPIRAM));
    if (!ring->data) {  // placa sem PSRAM
        ring->size = 32 * 1024;
        ring->data = static_cast<uint8_t*>(heap_caps_malloc(ring->size, MALLOC_CAP_8BIT));
    }
    ring->generation = &generation_;
    ring->id = session.id;
    ring->aac = info.aac;
    if (!ring->data || xTaskCreate(PlayTask, "radio_play", 12 * 1024, ring.get(), 5, nullptr) != pdPASS) {
        ESP_LOGE(TAG, "Sem memória para tocar a rádio");
        esp_http_client_cleanup(client);
        return;
    }

    std::vector<uint8_t> chunk(2048);
    std::string meta;
    int audio_left = info.metaint, meta_len = -1, errors = 0, reconnects = 0;

    while (Active(session) && !ring->done) {
        int r = client ? esp_http_client_read(client, reinterpret_cast<char*>(chunk.data()), chunk.size()) : -1;
        if (r <= 0) {
            if (client && ++errors <= 3) {
                vTaskDelay(pdMS_TO_TICKS(50));
                continue;
            }
            // Reconecta enquanto o buffer continua tocando
            if (client) esp_http_client_cleanup(client);
            client = nullptr;
            if (++reconnects > 5) break;
            ESP_LOGW(TAG, "Reconectando (%d)", reconnects);
            vTaskDelay(pdMS_TO_TICKS(500));
            client = Connect(url, true, &info);
            audio_left = info.metaint;
            meta_len = -1;
            errors = 0;
            continue;
        }
        errors = 0;
        reconnects = 0;

        // Separa o áudio dos metadados ICY (nome da música)
        const int metaint = info.metaint;
        for (int i = 0; i < r;) {
            if (metaint <= 0 || audio_left > 0) {
                int n = metaint <= 0 ? r - i : std::min(r - i, audio_left);
                ring->Write(chunk.data() + i, n);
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
    }

    ring->eof = true;
    while (!ring->done) vTaskDelay(pdMS_TO_TICKS(20));
    if (client) esp_http_client_cleanup(client);
}
