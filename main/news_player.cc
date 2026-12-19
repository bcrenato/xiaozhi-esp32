#include "news_player.h"
#include "audio_codec.h"
#include "board.h"
#include "esp_crt_bundle.h"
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

#define TAG "NewsPlayer"

namespace {

// ---------------------------------------------------------------------------
// Fontes de notícias. Para adicionar outra, basta incluir uma linha aqui.
// O "next" percorre esta lista na ordem e volta ao início depois da última.
// ---------------------------------------------------------------------------
struct NewsSource {
    const char* name;
    const char* intro;  // frase que o assistente fala antes de começar o áudio
    const char* url;
};

// Ganho aplicado ao áudio das notícias (podcasts costumam ser mais baixos que o rádio).
// 1.0 = sem ganho. Se notar distorção em trechos altos, diminua (ex.: 1.5).
constexpr float kNewsGain = 1.8f;

const NewsSource kSources[] = {
    {"Resumão Diário", "Notícias diárias, Resumão do G1",
     "https://www.omnycontent.com/d/playlist/651a251e-06e1-47e0-9336-ac5a00f41628/"
     "c0352a05-8e56-4596-a160-acf0015b7bf1/272b5be8-893c-493b-954e-acf0015b7d07/podcast.rss"},
    {"Boletim folha", "Boletim Folha de São Paulo", "https://www.omnycontent.com/d/playlist/2f6a79aa-d181-48a4-92e0-ac5d00c8eb1d/3d46b2bc-0503-4d56-8c8a-ac5d0168cd1f/bd27a0a8-30b2-4cc8-b2e8-ac5d0168cd32/podcast.rss"},
    {"Panorama CBN", "Panorama CBN", "https://feeds.megaphone.fm/GLOBO1083791815"},
};
constexpr size_t kSourceCount = sizeof(kSources) / sizeof(kSources[0]);

constexpr size_t kMaxFeedBytes = 128 * 1024;  // o primeiro <item> vem logo após o cabeçalho do canal

enum class AudioFormat { kMp3, kAac, kUnsupported };

struct ConnInfo {
    char content_type[64] = {};
    size_t location_len = 0;  // tamanho do cabeçalho Location do último redirecionamento
};

esp_err_t HttpEvent(esp_http_client_event_t* e) {
    if (e->event_id == HTTP_EVENT_ON_HEADER) {
        auto* info = static_cast<ConnInfo*>(e->user_data);
        if (strcasecmp(e->header_key, "content-type") == 0) {
            strlcpy(info->content_type, e->header_value, sizeof(info->content_type));
        } else if (strcasecmp(e->header_key, "location") == 0) {
            info->location_len = std::strlen(e->header_value);
        }
    }
    return ESP_OK;
}

// Abre a URL seguindo redirecionamentos (open() não faz isso sozinho).
// range_from > 0 retoma o download a partir desse byte (exige resposta 206).
esp_http_client_handle_t Connect(const std::string& url, size_t range_from, ConnInfo* info) {
    esp_http_client_config_t cfg = {};
    cfg.url = url.c_str();
    cfg.timeout_ms = 10000;
    // Os redirecionamentos do Omny levam a URLs longas e assinadas: buffers maiores que os do rádio
    cfg.buffer_size = 6144;
    cfg.buffer_size_tx = 8192;
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
    cfg.event_handler = HttpEvent;
    cfg.user_data = info;
    cfg.user_agent = "xiaozhi-news/1.0";

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) return nullptr;
    esp_http_client_set_header(client, "Accept", "*/*");
    if (range_from > 0) {
        char range[40];
        snprintf(range, sizeof(range), "bytes=%u-", static_cast<unsigned>(range_from));
        esp_http_client_set_header(client, "Range", range);
    }

    for (int hop = 0; hop < 6; ++hop) {
        *info = ConnInfo{};
        if (esp_http_client_open(client, 0) != ESP_OK) break;
        esp_http_client_fetch_headers(client);
        int status = esp_http_client_get_status_code(client);
        ESP_LOGI(TAG, "HTTP %d (salto %d, Location de %u bytes)", status, hop,
                 static_cast<unsigned>(info->location_len));
        if (status == 200 && range_from == 0) return client;
        if (status == 206 && range_from > 0) return client;
        if (status != 301 && status != 302 && status != 303 && status != 307 && status != 308) break;
        esp_http_client_set_redirection(client);
        esp_http_client_close(client);
    }
    esp_http_client_cleanup(client);
    return nullptr;
}

// ---------------------------------------------------------------------------
// Leitura do RSS
// ---------------------------------------------------------------------------
// BEGIN_PARSER
void AppendUtf8(std::string& out, unsigned long cp) {
    if (cp < 0x80) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x110000) {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

// &amp; &lt; &gt; &quot; &apos; &#233; &#xE9;
std::string DecodeEntities(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] != '&') {
            out.push_back(s[i]);
            continue;
        }
        size_t semi = s.find(';', i + 1);
        if (semi == std::string::npos || semi - i > 10) {
            out.push_back(s[i]);
            continue;
        }
        std::string ent = s.substr(i + 1, semi - i - 1);
        if (ent == "amp") {
            out.push_back('&');
        } else if (ent == "lt") {
            out.push_back('<');
        } else if (ent == "gt") {
            out.push_back('>');
        } else if (ent == "quot") {
            out.push_back('"');
        } else if (ent == "apos") {
            out.push_back('\'');
        } else if (ent.size() > 1 && ent[0] == '#') {
            bool hex = ent[1] == 'x' || ent[1] == 'X';
            char* end = nullptr;
            unsigned long cp = std::strtoul(ent.c_str() + (hex ? 2 : 1), &end, hex ? 16 : 10);
            if (end && *end == '\0') {
                AppendUtf8(out, cp);
            } else {
                out.push_back(s[i]);
                continue;
            }
        } else {
            out.push_back(s[i]);
            continue;
        }
        i = semi;
    }
    return out;
}

std::string Trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

// Texto de <tag>...</tag> (aceita CDATA). Não confunde com <itunes:tag>.
std::string TagText(const std::string& block, const std::string& tag) {
    std::string open = "<" + tag;
    size_t pos = 0;
    while ((pos = block.find(open, pos)) != std::string::npos) {
        char next = pos + open.size() < block.size() ? block[pos + open.size()] : '\0';
        if (next == '>' || next == ' ') break;
        pos += open.size();
    }
    if (pos == std::string::npos) return "";
    size_t start = block.find('>', pos);
    if (start == std::string::npos) return "";
    if (block[start - 1] == '/') return "";  // <tag/>
    ++start;
    size_t end = block.find("</" + tag + ">", start);
    if (end == std::string::npos) return "";
    std::string text = Trim(block.substr(start, end - start));
    const std::string cdata_open = "<![CDATA[";
    if (text.compare(0, cdata_open.size(), cdata_open) == 0) {
        size_t cdata_end = text.rfind("]]>");
        if (cdata_end != std::string::npos && cdata_end >= cdata_open.size()) {
            // Muitos feeds colocam "&amp;" dentro do CDATA; decodificar evita mostrar isso na tela
            return DecodeEntities(Trim(text.substr(cdata_open.size(), cdata_end - cdata_open.size())));
        }
    }
    return DecodeEntities(text);
}

// Valor de um atributo dentro de uma tag, ex.: AttrValue(item, "<enclosure", "url")
std::string AttrValue(const std::string& block, const std::string& tag_open, const std::string& attr) {
    size_t tag = block.find(tag_open);
    if (tag == std::string::npos) return "";
    size_t tag_end = block.find('>', tag);
    if (tag_end == std::string::npos) return "";
    std::string tag_text = block.substr(tag, tag_end - tag);
    std::string key = " " + attr + "=";
    size_t k = tag_text.find(key);
    if (k == std::string::npos) return "";
    size_t q = k + key.size();
    if (q >= tag_text.size()) return "";
    char quote = tag_text[q];
    if (quote != '"' && quote != '\'') return "";
    size_t v_end = tag_text.find(quote, q + 1);
    if (v_end == std::string::npos) return "";
    return DecodeEntities(tag_text.substr(q + 1, v_end - q - 1));
}

// Extrai o primeiro <item> do feed (o mais recente)
bool ParseFirstItem(const std::string& xml, NewsEpisode& ep) {
    size_t a = xml.find("<item>");
    if (a == std::string::npos) a = xml.find("<item ");
    if (a == std::string::npos) return false;
    size_t b = xml.find("</item>", a);
    if (b == std::string::npos) return false;
    std::string item = xml.substr(a, b - a);

    ep.title = TagText(item, "title");
    ep.pub_date = TagText(item, "pubDate");
    ep.audio_url = AttrValue(item, "<enclosure", "url");
    if (ep.audio_url.empty()) ep.audio_url = AttrValue(item, "<media:content", "url");
    return !ep.audio_url.empty();
}
// END_PARSER

bool FetchLatestEpisode(const NewsSource& src, const std::function<bool()>& active, NewsEpisode& ep) {
    ConnInfo info;
    esp_http_client_handle_t client = Connect(src.url, 0, &info);
    if (!client) {
        ESP_LOGW(TAG, "Feed indisponível: %s", src.name);
        return false;
    }

    // Lê só o começo do feed: o primeiro <item> é o episódio mais recente
    std::string body;
    body.reserve(16 * 1024);
    std::vector<char> buf(1024);
    size_t search_from = 0;
    int errors = 0;
    bool got_item = false;
    while (active() && body.size() < kMaxFeedBytes) {
        int r = esp_http_client_read(client, buf.data(), buf.size());
        if (r > 0) {
            errors = 0;
            body.append(buf.data(), r);
            if (body.find("</item>", search_from) != std::string::npos) {
                got_item = true;
                break;
            }
            search_from = body.size() > 7 ? body.size() - 7 : 0;
            continue;
        }
        if (r == 0 || ++errors > 3) break;
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    esp_http_client_close(client);
    esp_http_client_cleanup(client);

    if (!got_item) {
        ESP_LOGW(TAG, "Nenhum episódio no feed de %s (%u bytes lidos)", src.name,
                 static_cast<unsigned>(body.size()));
        return false;
    }
    if (!ParseFirstItem(body, ep)) {
        ESP_LOGW(TAG, "Episódio sem áudio no feed de %s", src.name);
        return false;
    }
    ep.source = src.name;
    ESP_LOGI(TAG, "Episódio: %s (%s)", ep.title.c_str(), ep.pub_date.c_str());
    ESP_LOGI(TAG, "Áudio: %s", ep.audio_url.c_str());
    return true;
}

AudioFormat DetectFormat(const char* content_type, const std::string& url) {
    std::string ct = content_type ? content_type : "";
    std::transform(ct.begin(), ct.end(), ct.begin(), [](unsigned char c) { return std::tolower(c); });
    std::string path = url.substr(0, url.find('?'));
    std::transform(path.begin(), path.end(), path.begin(), [](unsigned char c) { return std::tolower(c); });
    auto ends_with = [&](const char* ext) {
        size_t n = std::strlen(ext);
        return path.size() >= n && path.compare(path.size() - n, n, ext) == 0;
    };
    if (ct.find("mp4") != std::string::npos || ct.find("m4a") != std::string::npos || ends_with(".m4a") ||
        ends_with(".mp4")) {
        return AudioFormat::kUnsupported;
    }
    if (ct.find("aac") != std::string::npos || ends_with(".aac")) return AudioFormat::kAac;
    return AudioFormat::kMp3;  // audio/mpeg, octet-stream e desconhecidos
}

// ---------------------------------------------------------------------------
// Reserva de áudio entre a rede (quem escreve) e o decodificador (quem lê)
// ---------------------------------------------------------------------------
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

// Descarta a etiqueta ID3v2 que abre muitos MP3 de podcast (capa, textos),
// para o decodificador não tentar interpretá-la como áudio
struct Id3Skipper {
    uint8_t hdr[10] = {};
    size_t have = 0;
    size_t skip = 0;
    bool done = false;

    void Feed(const uint8_t* p, size_t n, Ring& ring) {
        while (n > 0) {
            if (done) {
                ring.Write(p, n);
                return;
            }
            if (skip > 0) {
                size_t d = std::min(skip, n);
                p += d;
                n -= d;
                skip -= d;
                if (skip == 0) done = true;
                continue;
            }
            size_t take = std::min(sizeof(hdr) - have, n);
            std::memcpy(hdr + have, p, take);
            have += take;
            p += take;
            n -= take;
            if (have < sizeof(hdr)) continue;
            if (std::memcmp(hdr, "ID3", 3) == 0) {
                skip = (static_cast<size_t>(hdr[6] & 0x7F) << 21) | (static_cast<size_t>(hdr[7] & 0x7F) << 14) |
                       (static_cast<size_t>(hdr[8] & 0x7F) << 7) | static_cast<size_t>(hdr[9] & 0x7F);
                if (hdr[5] & 0x10) skip += 10;  // rodapé
                if (skip == 0) done = true;
            } else {
                ring.Write(hdr, have);
                done = true;
            }
        }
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
                int mixed = a + static_cast<int>((mono[i] - a) * (pos - i));
                int16_t v = static_cast<int16_t>(std::clamp(static_cast<int>(mixed * kNewsGain), -32768, 32767));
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

// ---------------------------------------------------------------------------
// NewsPlayer
// ---------------------------------------------------------------------------
NewsPlayer& NewsPlayer::GetInstance() {
    static NewsPlayer instance;
    return instance;
}

size_t NewsPlayer::SourceCount() const { return kSourceCount; }

std::string NewsPlayer::FirstIntro() const { return kSourceCount ? kSources[0].intro : ""; }

std::string NewsPlayer::NextIntro() const {
    if (kSourceCount == 0) return "";
    int cur = current_.load();
    size_t next = cur < 0 ? 0 : (static_cast<size_t>(cur) + 1) % kSourceCount;
    return kSources[next].intro;
}

bool NewsPlayer::Play(StatusCallback on_status) { return Launch(0, std::move(on_status)); }

bool NewsPlayer::Next(StatusCallback on_status) {
    int cur = current_.load();
    size_t next = cur < 0 ? 0 : (static_cast<size_t>(cur) + 1) % kSourceCount;
    return Launch(next, std::move(on_status));
}

void NewsPlayer::Stop() {
    ++generation_;  // a task antiga percebe e encerra sozinha
    running_ = false;
}

bool NewsPlayer::Launch(size_t index, StatusCallback on_status) {
    if (kSourceCount == 0) return false;
    current_ = static_cast<int>(index);
    auto* session = new Session{this, ++generation_, index, std::move(on_status)};
    ++alive_;
    running_ = true;
    if (xTaskCreate(SessionTask, "news_stream", 12 * 1024, session, 4, nullptr) != pdPASS) {
        ESP_LOGE(TAG, "Sem memória para criar a task news_stream");
        --alive_;
        delete session;
        running_ = false;
        return false;
    }
    return true;
}

void NewsPlayer::SessionTask(void* arg) {
    {
        std::unique_ptr<Session> session(static_cast<Session*>(arg));
        NewsPlayer* self = session->self;
        // Se havia uma sessão anterior, espera ela liberar a rede e o áudio
        for (int i = 0; i < 500 && self->alive_.load() > 1 && self->Active(*session); ++i) {
            vTaskDelay(pdMS_TO_TICKS(20));
        }
        if (self->Active(*session)) self->RunSession(*session);
        if (self->Active(*session)) self->running_ = false;
        --self->alive_;
    }
    vTaskDelete(nullptr);
}

void NewsPlayer::RunSession(const Session& session) {
    auto report = [&](const std::string& source, const std::string& title, const char* state) {
        ESP_LOGI(TAG, "[%s] %s | %s", state, source.c_str(), title.c_str());
        if (Active(session) && session.on_status) session.on_status(source, title, state);
    };
    auto active = [&]() { return Active(session); };

    // 1. Busca o episódio mais recente. Se a fonte falhar, tenta as seguintes
    NewsEpisode ep;
    bool found = false;
    size_t idx = session.index;
    for (size_t tried = 0; tried < kSourceCount && Active(session); ++tried) {
        report(kSources[idx].name, "", "Buscando...");
        if (FetchLatestEpisode(kSources[idx], active, ep)) {
            found = true;
            break;
        }
        idx = (idx + 1) % kSourceCount;
    }
    if (!found) {
        if (Active(session)) report("Notícias", "", "Falha ao buscar notícias");
        return;
    }
    if (!Active(session)) return;
    current_ = static_cast<int>(idx);

    // 2. Conecta ao áudio original
    report(ep.source, ep.title, "Conectando...");
    ConnInfo info;
    esp_http_client_handle_t client = Connect(ep.audio_url, 0, &info);
    if (!client) {
        report(ep.source, ep.title, "Falha ao conectar");
        return;
    }
    AudioFormat fmt = DetectFormat(info.content_type, ep.audio_url);
    ESP_LOGI(TAG, "Content-Type: '%s'", info.content_type);
    if (fmt == AudioFormat::kUnsupported) {
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        report(ep.source, ep.title, "Formato de áudio não suportado");
        return;
    }

    // 3. Reserva de áudio (PSRAM quando houver) e task de reprodução
    auto ring = std::make_unique<Ring>();
    ring->size = 256 * 1024;
    ring->data = static_cast<uint8_t*>(heap_caps_malloc(ring->size, MALLOC_CAP_SPIRAM));
    if (!ring->data) {  // placa sem PSRAM
        ring->size = 32 * 1024;
        ring->data = static_cast<uint8_t*>(heap_caps_malloc(ring->size, MALLOC_CAP_8BIT));
    }
    ring->generation = &generation_;
    ring->id = session.id;
    ring->aac = fmt == AudioFormat::kAac;
    if (!ring->data || xTaskCreate(PlayTask, "news_play", 12 * 1024, ring.get(), 5, nullptr) != pdPASS) {
        ESP_LOGE(TAG, "Sem memória para tocar as notícias");
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        report(ep.source, ep.title, "Sem memória");
        return;
    }
    report(ep.source, ep.title, "Tocando");

    // 4. Rede -> reserva de áudio. Se a conexão cair, retoma do byte onde parou
    std::vector<uint8_t> chunk(2048);
    Id3Skipper id3;
    if (fmt == AudioFormat::kAac) id3.done = true;
    size_t received = 0;
    int errors = 0, reconnects = 0;
    bool finished = false;

    while (Active(session) && !ring->done) {
        int r = client ? esp_http_client_read(client, reinterpret_cast<char*>(chunk.data()), chunk.size()) : -1;
        if (r > 0) {
            errors = 0;
            received += r;
            id3.Feed(chunk.data(), r, *ring);
            continue;
        }
        if (client && esp_http_client_is_complete_data_received(client)) {
            finished = true;  // fim normal do arquivo
            break;
        }
        if (client && ++errors <= 3) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        // Conexão perdida: reconecta enquanto o buffer continua tocando
        if (client) {
            esp_http_client_close(client);
            esp_http_client_cleanup(client);
            client = nullptr;
        }
        if (++reconnects > 4) break;
        ESP_LOGW(TAG, "Reconectando (%d) a partir do byte %u", reconnects, static_cast<unsigned>(received));
        vTaskDelay(pdMS_TO_TICKS(500));
        client = Connect(ep.audio_url, received, &info);
        errors = 0;
    }

    // 5. Encerramento: deixa o decodificador esvaziar a reserva (ou parar, se foi cancelado)
    ring->eof = true;
    while (!ring->done) vTaskDelay(pdMS_TO_TICKS(20));
    if (client) {
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
    }
    if (Active(session)) {
        report(ep.source, ep.title, finished ? "Fim do episódio" : "Conexão perdida");
    }
}
