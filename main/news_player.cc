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
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>
#include <atomic>
#include <esp_err.h>
#include <esp_timer.h>
#include <esp_aac_dec.h>
#include <esp_audio_simple_dec.h>
#include <esp_heap_caps.h>
#include <esp_mp3_dec.h>

#define TAG "NewsPlayer"

// Decodificador de JPEG que já existe no projeto (display/lvgl_display/jpg/jpeg_to_image.c).
// A versão "_fit" reduz a imagem durante a decodificação; é declarada como "weak" para o código
// continuar compilando e ligando mesmo numa versão do projeto que ainda não a tenha.
extern "C" {
esp_err_t jpeg_to_image(const uint8_t* src, size_t src_len, uint8_t** out, size_t* out_len, size_t* width,
                        size_t* height, size_t* stride);
esp_err_t jpeg_to_image_fit(const uint8_t* src, size_t src_len, size_t max_width, size_t max_height,
                            uint8_t** out, size_t* out_len, size_t* width, size_t* height, size_t* stride)
    __attribute__((weak));
}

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
// 1.0 = sem ganho. Os picos acima de kLimiterKnee são comprimidos suavemente (sem estalo de corte),
// então dá para usar ganho alto. Se notar som "esmagado" nas vozes mais altas, diminua o ganho.
constexpr float kNewsGain = 3.0f;
constexpr float kLimiterKnee = 18000.0f;  // a partir daqui os picos passam a ser comprimidos (máx. 32767)

inline int16_t SoftLimit(float x) {
    float a = std::fabs(x);
    if (a > kLimiterKnee) {
        constexpr float room = 32767.0f - kLimiterKnee;
        a = kLimiterKnee + room * std::tanh((a - kLimiterKnee) / room);
    }
    return static_cast<int16_t>(x < 0 ? -a : a);
}

const NewsSource kSources[] = {
    {"Resumão Diário", "Notícias diárias, Resumão do G-1",
     "https://www.omnycontent.com/d/playlist/651a251e-06e1-47e0-9336-ac5a00f41628/"
     "c0352a05-8e56-4596-a160-acf0015b7bf1/272b5be8-893c-493b-954e-acf0015b7d07/podcast.rss"},
    {"Boletim folha", "Boletim Folha de São Paulo", "https://www.omnycontent.com/d/playlist/2f6a79aa-d181-48a4-92e0-ac5d00c8eb1d/3d46b2bc-0503-4d56-8c8a-ac5d0168cd1f/bd27a0a8-30b2-4cc8-b2e8-ac5d0168cd32/podcast.rss"},
    {"Panorama CBN", "Panorama CBN", "https://feeds.megaphone.fm/GLOBO1083791815"},
};
constexpr size_t kSourceCount = sizeof(kSources) / sizeof(kSources[0]);

constexpr int64_t kMaxHoldUs = 20 * 1000000LL;  // espera máxima pela liberação do áudio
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
esp_http_client_handle_t Connect(const std::string& url, size_t range_from, ConnInfo* info,
                                 bool small_buffers = false, const char* accept = "*/*") {
    esp_http_client_config_t cfg = {};
    cfg.url = url.c_str();
    cfg.timeout_ms = 10000;
    // Os redirecionamentos do Omny levam a URLs longas e assinadas: buffers maiores que os do rádio
    // O logo usa buffers menores para não pesar na memória interna
    cfg.buffer_size = small_buffers ? 4096 : 6144;
    cfg.buffer_size_tx = small_buffers ? 4096 : 8192;
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
    cfg.event_handler = HttpEvent;
    cfg.user_data = info;
    cfg.user_agent = "xiaozhi-news/1.0";

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) return nullptr;
    esp_http_client_set_header(client, "Accept", accept);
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

// Logo do canal: <itunes:image href="..."/> ou <image><url>...</url></image>, antes do primeiro <item>
std::string ParseChannelImage(const std::string& xml) {
    size_t first_item = xml.find("<item");
    std::string head = xml.substr(0, first_item);
    std::string url = AttrValue(head, "<itunes:image", "href");
    if (url.empty()) {
        size_t img = head.find("<image>");
        if (img != std::string::npos) url = TagText(head.substr(img), "url");
    }
    return url;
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
    ep.image_url = ParseChannelImage(body);
    ESP_LOGI(TAG, "Logo: %s", ep.image_url.empty() ? "(nenhum)" : ep.image_url.c_str());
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
// Logo da fonte
// ---------------------------------------------------------------------------
constexpr size_t kMaxLogoBytes = 768 * 1024;  // JPEGs maiores que isto são ignorados
constexpr size_t kLogoMaxW = 200;             // área útil do cartão da tela de notícias
constexpr size_t kLogoMaxH = 100;

std::string Lower(const char* text) {
    std::string out = text ? text : "";
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return std::tolower(c); });
    return out;
}

// BEGIN_LOGOURL
// Troca o valor de um parâmetro da URL (?chave=valor ou &chave=valor). Devolve a URL igual se não houver.
std::string ReplaceParam(const std::string& url, const std::string& key, const std::string& value) {
    for (const char* sep : {"?", "&"}) {
        std::string needle = std::string(sep) + key + "=";
        size_t pos = url.find(needle);
        if (pos == std::string::npos) continue;
        size_t start = pos + needle.size();
        size_t end = url.find('&', start);
        if (end == std::string::npos) end = url.size();
        return url.substr(0, start) + value + url.substr(end);
    }
    return url;
}

// Codifica para colocar uma URL dentro de outra (?url=...)
std::string UrlEncode(const std::string& in) {
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : in) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(hex[c >> 4]);
            out.push_back(hex[c & 15]);
        }
    }
    return out;
}

// Redimensionador público (wsrv.nl / images.weserv.nl): baixa a imagem e devolve um JPEG comum (baseline)
// pequeno. Serve para logos que o decodificador do projeto não lê (JPEG progressivo) ou que são enormes.
std::string ProxyUrl(const std::string& src) {
    return "https://wsrv.nl/?url=" + UrlEncode(src) + "&w=200&h=200&fit=inside&output=jpg&q=85";
}

// Os feeds trazem o logo em tamanho enorme. Lista, em ordem, o que vale tentar:
//  - Omny: as imagens vêm em JPEG progressivo (o decodificador do projeto não lê). Vai direto ao
//    redimensionador, usando a versão pequena (size=Small) como origem.
//  - Megaphone/Spotify (max-w / max-h): tenta 400 px direto e, se não servir, o redimensionador.
//  - Outros: o endereço original e, se não servir, o redimensionador.
std::vector<std::string> LogoCandidates(const std::string& url) {
    std::vector<std::string> list;
    if (url.find("omnycontent.com") != std::string::npos && url.find("size=Large") != std::string::npos) {
        list.push_back(ProxyUrl(ReplaceParam(url, "size", "Small")));
        return list;
    }
    std::string direct = url;
    if (url.find("max-w=") != std::string::npos || url.find("max-h=") != std::string::npos) {
        direct = ReplaceParam(ReplaceParam(url, "max-w", "400"), "max-h", "400");
    }
    list.push_back(direct);
    list.push_back(ProxyUrl(direct));
    return list;
}
// END_LOGOURL

// BEGIN_JPEGINFO
// Lê só o cabeçalho do JPEG: tamanho e se é do tipo comum (baseline) que o decodificador do projeto entende
bool ParseJpegInfo(const uint8_t* d, size_t n, int* width, int* height, bool* baseline) {
    if (n < 4 || d[0] != 0xFF || d[1] != 0xD8) return false;
    size_t i = 2;
    while (i + 4 <= n) {
        if (d[i] != 0xFF) {
            ++i;
            continue;
        }
        uint8_t m = d[i + 1];
        if (m == 0xFF) {
            ++i;
            continue;
        }
        if (m == 0x00 || m == 0x01 || m == 0xD8 || (m >= 0xD0 && m <= 0xD7)) {
            i += 2;
            continue;
        }
        size_t len = (static_cast<size_t>(d[i + 2]) << 8) | d[i + 3];
        if (m >= 0xC0 && m <= 0xCF && m != 0xC4 && m != 0xC8 && m != 0xCC) {  // SOFn
            if (i + 9 > n) return false;
            *baseline = (m == 0xC0 || m == 0xC1);
            *height = (d[i + 5] << 8) | d[i + 6];
            *width = (d[i + 7] << 8) | d[i + 8];
            return true;
        }
        if (m == 0xDA) return false;  // começou a imagem sem ter achado o tamanho
        i += 2 + len;
    }
    return false;
}
// END_JPEGINFO

bool DownloadImage(const std::string& url, const std::function<bool()>& active, uint8_t** data, size_t* len) {
    ConnInfo info;
    esp_http_client_handle_t client = Connect(url, 0, &info, true, "image/jpeg,image/*;q=0.8");
    if (!client) {
        ESP_LOGW(TAG, "Logo: não conseguiu abrir a imagem");
        return false;
    }

    const std::string ct = Lower(info.content_type);
    const int64_t content_length = esp_http_client_get_content_length(client);
    ESP_LOGI(TAG, "Logo: Content-Type '%s', %lld bytes", info.content_type, static_cast<long long>(content_length));
    uint8_t* buf = nullptr;
    bool ok = false;
    do {
        if (ct.find("jpeg") == std::string::npos && ct.find("jpg") == std::string::npos) {
            ESP_LOGW(TAG, "Logo ignorado: formato '%s' (só JPEG)", info.content_type);
            break;
        }
        if (content_length > static_cast<int64_t>(kMaxLogoBytes)) {
            ESP_LOGW(TAG, "Logo ignorado: %lld bytes é grande demais", static_cast<long long>(content_length));
            break;
        }
        size_t cap = content_length > 0 ? static_cast<size_t>(content_length) : kMaxLogoBytes;
        buf = static_cast<uint8_t*>(heap_caps_malloc(cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (!buf) {
            ESP_LOGW(TAG, "Logo ignorado: sem memória para %u bytes", static_cast<unsigned>(cap));
            break;
        }
        size_t got = 0;
        int errors = 0;
        while (active() && got < cap) {
            int r = esp_http_client_read(client, reinterpret_cast<char*>(buf) + got, cap - got);
            if (r > 0) {
                got += r;
                errors = 0;
                continue;
            }
            if (r == 0 || ++errors > 3) break;
            vTaskDelay(pdMS_TO_TICKS(100));
        }
        ok = got > 0 && esp_http_client_is_complete_data_received(client);
        if (!ok) ESP_LOGW(TAG, "Logo: download incompleto (%u bytes)", static_cast<unsigned>(got));
        if (ok) {
            *data = buf;
            *len = got;
            buf = nullptr;
        }
    } while (false);

    if (buf) heap_caps_free(buf);
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    return ok;
}

// JPEG -> RGB565 já reduzido para caber no cartão da tela
bool DecodeLogo(const uint8_t* jpeg, size_t jpeg_len, uint8_t** pixels, size_t* width, size_t* height,
                size_t* stride) {
    int w = 0, h = 0;
    bool baseline = false;
    if (!ParseJpegInfo(jpeg, jpeg_len, &w, &h, &baseline)) {
        ESP_LOGW(TAG, "Logo ignorado: arquivo não é um JPEG válido");
        return false;
    }
    ESP_LOGI(TAG, "Logo: JPEG %dx%d %s, %u bytes", w, h, baseline ? "baseline" : "progressivo/outro",
             static_cast<unsigned>(jpeg_len));
    if (!baseline) {
        ESP_LOGW(TAG, "Logo ignorado: o decodificador do projeto só lê JPEG baseline");
        return false;
    }

    size_t out_len = 0;
    esp_err_t err = ESP_FAIL;
    if (jpeg_to_image_fit != nullptr) {
        err = jpeg_to_image_fit(jpeg, jpeg_len, kLogoMaxW, kLogoMaxH, pixels, &out_len, width, height, stride);
    } else if (static_cast<size_t>(w) * h <= 300000) {
        // Sem a versão que reduz, só decodifica em tamanho real imagens pequenas (até ~550x550)
        err = jpeg_to_image(jpeg, jpeg_len, pixels, &out_len, width, height, stride);
    } else {
        ESP_LOGW(TAG, "Logo ignorado: %dx%d é grande e o projeto não tem jpeg_to_image_fit", w, h);
        return false;
    }
    if (err != ESP_OK || !*pixels) {
        ESP_LOGW(TAG, "Logo: falha ao decodificar o JPEG (%s)", esp_err_to_name(err));
        return false;
    }
    ESP_LOGI(TAG, "Logo decodificado: %ux%u", static_cast<unsigned>(*width), static_cast<unsigned>(*height));
    return true;
}

struct LogoCacheEntry {
    std::string url;
    uint8_t* pixels = nullptr;
    size_t width = 0, height = 0, stride = 0;
};

// Baixa e decodifica o logo na primeira vez e guarda na RAM; nas próximas reproduções é instantâneo.
// Se algo falhar, não faz nada: a tela mostra o nome da fonte no lugar do logo.
void ShowLogo(size_t index, const std::string& url, const std::function<bool()>& active,
              const NewsPlayer::LogoCallback& on_logo) {
    if (url.empty() || !on_logo) return;
    static std::vector<LogoCacheEntry> cache(kSourceCount);
    LogoCacheEntry& entry = cache[index];

    if (!entry.pixels || entry.url != url) {
        // A etapa do logo atrasa o início do áudio: no máximo 10 s, depois segue só com o nome da fonte
        const int64_t deadline = esp_timer_get_time() + 10 * 1000000LL;
        auto in_time = [&]() { return active() && esp_timer_get_time() < deadline; };
        for (const std::string& candidate : LogoCandidates(url)) {
            if (!in_time()) return;
            ESP_LOGI(TAG, "Logo: tentando %.150s", candidate.c_str());
            uint8_t* jpeg = nullptr;
            size_t jpeg_len = 0;
            if (!DownloadImage(candidate, in_time, &jpeg, &jpeg_len)) continue;
            uint8_t* pixels = nullptr;
            size_t w = 0, h = 0, stride = 0;
            bool ok = DecodeLogo(jpeg, jpeg_len, &pixels, &w, &h, &stride);
            heap_caps_free(jpeg);
            if (!ok) continue;
            if (entry.pixels) heap_caps_free(entry.pixels);
            entry = {url, pixels, w, h, stride};
            break;
        }
    }
    if (!entry.pixels || !active()) return;
    NewsLogo logo;
    logo.pixels = entry.pixels;
    logo.width = entry.width;
    logo.height = entry.height;
    logo.stride = entry.stride;
    on_logo(logo);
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
    std::atomic<bool>* hold = nullptr;  // enquanto true, o decodificador espera antes de tocar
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

    // Sessão preparada com antecedência: o buffer enche, mas o som só sai quando for liberado.
    // Se a liberação nunca chegar, solta sozinho depois de um tempo.
    const int64_t hold_start = esp_timer_get_time();
    while (ring.hold && ring.hold->load() && ring.Active()) {
        if (esp_timer_get_time() - hold_start > kMaxHoldUs) {
            ESP_LOGW(TAG, "Liberação não chegou, tocando assim mesmo");
            ring.hold->store(false);
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }

    while (ring.Active()) {
        // Junta uma reserva antes de tocar (e de novo se ela acabar)
        if (buffering && (ring.Used() >= 96 * 1024 || ring.Used() >= ring.size / 2 || ring.eof)) {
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
                int16_t v = SoftLimit(mixed * kNewsGain);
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

bool NewsPlayer::Play(StatusCallback on_status, LogoCallback on_logo, bool hold_audio) {
    return Launch(0, std::move(on_status), std::move(on_logo), hold_audio);
}

bool NewsPlayer::Next(StatusCallback on_status, LogoCallback on_logo, bool hold_audio) {
    int cur = current_.load();
    size_t next = cur < 0 ? 0 : (static_cast<size_t>(cur) + 1) % kSourceCount;
    return Launch(next, std::move(on_status), std::move(on_logo), hold_audio);
}

void NewsPlayer::Stop() {
    ++generation_;  // a task antiga percebe e encerra sozinha
    running_ = false;
    hold_ = false;
}

bool NewsPlayer::Launch(size_t index, StatusCallback on_status, LogoCallback on_logo, bool hold_audio) {
    if (kSourceCount == 0) return false;
    current_ = static_cast<int>(index);
    hold_ = hold_audio;
    auto* session = new Session{this, ++generation_, index, std::move(on_status), std::move(on_logo)};
    ++alive_;
    running_ = true;
    if (xTaskCreate(SessionTask, "news_stream", 12 * 1024, session, 4, nullptr) != pdPASS) {
        ESP_LOGE(TAG, "Sem memória para criar a task news_stream");
        --alive_;
        delete session;
        running_ = false;
        hold_ = false;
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
    NewsStatus st;
    auto report = [&](NewsState state, const char* message) {
        st.state = state;
        st.message = message;
        ESP_LOGI(TAG, "[%s] %s | %s", message, st.source.c_str(), st.title.c_str());
        if (Active(session) && session.on_status) session.on_status(st);
    };
    auto active = [&]() { return Active(session); };

    // 1. Busca o episódio mais recente. Se a fonte falhar, tenta as seguintes
    NewsEpisode ep;
    bool found = false;
    size_t idx = session.index;
    for (size_t tried = 0; tried < kSourceCount && Active(session); ++tried) {
        st.source = kSources[idx].name;
        st.title.clear();
        st.pub_date.clear();
        report(NewsState::kSearching, "Buscando...");
        if (FetchLatestEpisode(kSources[idx], active, ep)) {
            found = true;
            break;
        }
        idx = (idx + 1) % kSourceCount;
    }
    if (!found) {
        if (Active(session)) {
            st.source = "Notícias";
            st.title.clear();
            report(NewsState::kError, "Falha ao buscar notícias");
        }
        return;
    }
    if (!Active(session)) return;
    current_ = static_cast<int>(idx);
    st.source = ep.source;
    st.title = ep.title;
    st.pub_date = ep.pub_date;

    // 2. Mostra o episódio na tela e carrega o logo (na primeira vez baixa; depois vem do cache)
    report(NewsState::kConnecting, "Conectando...");
    ShowLogo(idx, ep.image_url, active, session.on_logo);
    if (!Active(session)) return;

    // 3. Conecta ao áudio original
    ConnInfo info;
    esp_http_client_handle_t client = Connect(ep.audio_url, 0, &info);
    if (!client) {
        report(NewsState::kError, "Falha ao conectar");
        return;
    }
    AudioFormat fmt = DetectFormat(info.content_type, ep.audio_url);
    ESP_LOGI(TAG, "Content-Type: '%s'", info.content_type);
    if (fmt == AudioFormat::kUnsupported) {
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        report(NewsState::kError, "Formato de áudio não suportado");
        return;
    }

    // 4. Reserva de áudio (PSRAM quando houver) e task de reprodução
    auto ring = std::make_unique<Ring>();
    ring->size = 256 * 1024;
    ring->data = static_cast<uint8_t*>(heap_caps_malloc(ring->size, MALLOC_CAP_SPIRAM));
    if (!ring->data) {  // placa sem PSRAM
        ring->size = 32 * 1024;
        ring->data = static_cast<uint8_t*>(heap_caps_malloc(ring->size, MALLOC_CAP_8BIT));
    }
    ring->generation = &generation_;
    ring->hold = &hold_;
    ring->id = session.id;
    ring->aac = fmt == AudioFormat::kAac;
    if (!ring->data || xTaskCreate(PlayTask, "news_play", 12 * 1024, ring.get(), 5, nullptr) != pdPASS) {
        ESP_LOGE(TAG, "Sem memória para tocar as notícias");
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        report(NewsState::kError, "Sem memória");
        return;
    }
    // Sessão preparada com antecedência: o estado "Tocando" só aparece quando o áudio for liberado
    bool announced = !hold_.load();
    if (announced) report(NewsState::kPlaying, "Tocando");

    // 5. Rede -> reserva de áudio. Se a conexão cair, retoma do byte onde parou
    std::vector<uint8_t> chunk(2048);
    Id3Skipper id3;
    if (fmt == AudioFormat::kAac) id3.done = true;
    size_t received = 0;
    int errors = 0, reconnects = 0;
    bool finished = false;

    while (Active(session) && !ring->done) {
        if (!announced && !hold_.load()) {
            report(NewsState::kPlaying, "Tocando");
            announced = true;
        }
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

    if (!announced && Active(session)) report(NewsState::kPlaying, "Tocando");

    // 6. Encerramento: deixa o decodificador esvaziar a reserva (ou parar, se foi cancelado)
    ring->eof = true;
    while (!ring->done) vTaskDelay(pdMS_TO_TICKS(20));
    if (client) {
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
    }
    if (Active(session)) {
        if (finished) {
            report(NewsState::kEnded, "Fim do episódio");
        } else {
            report(NewsState::kError, "Conexão perdida");
        }
    }
}
