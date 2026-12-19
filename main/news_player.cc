
#include "news_player.h"

#include <esp_crt_bundle.h>
#include <esp_http_client.h>
#include <esp_log.h>

#include <algorithm>
#include <cstring>
#include <string>

#define TAG "NewsPlayer"

namespace {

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

    running_.store(true);
    current_episode_ = *episode;

    ESP_LOGI(TAG, "Notícias iniciadas: %s", episode->title.c_str());
    ESP_LOGI(TAG, "URL do áudio: %s", episode->audio_url.c_str());

    return true;
}

void NewsPlayer::Stop() {
    running_.store(false);
    ESP_LOGI(TAG, "Notícias paradas");
}
