#pragma once

#include <cstddef>
#include <curl/curl.h>
#include <memory>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <utility>

namespace llm::detail {

inline void check_curl(CURLcode code) {
    if (code != CURLE_OK) {
        throw std::runtime_error(std::string("chat request: ") +
                                 curl_easy_strerror(code));
    }
}

class ChatHttp {
    struct CurlRuntime {
        CurlRuntime() { check_curl(curl_global_init(CURL_GLOBAL_DEFAULT)); }
        ~CurlRuntime() { curl_global_cleanup(); }
    };

    std::unique_ptr<CURLU, decltype(&curl_url_cleanup)> url{nullptr,
                                                            curl_url_cleanup};
    std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> headers{
        nullptr, curl_slist_free_all};
    std::string response;
    std::stop_token stop;
    static int progress(void *context, curl_off_t, curl_off_t, curl_off_t,
                        curl_off_t) noexcept {
        return static_cast<const std::stop_token *>(context)->stop_requested();
    }
    std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> handle{
        nullptr, curl_easy_cleanup};

    void add_header(const std::string &value) {
        auto *head = curl_slist_append(headers.get(), value.c_str());
        if (!head) {
            throw std::bad_alloc();
        }
        if (!headers) {
            headers.reset(head);
        }
    }

    std::string url_part(CURLUPart part) const {
        char *raw = nullptr;
        if (curl_url_get(url.get(), part, &raw, 0) != CURLUE_OK) {
            throw std::invalid_argument("invalid chat URL");
        }
        std::unique_ptr<char, decltype(&curl_free)> value(raw, curl_free);
        return value.get();
    }

    static std::size_t write(char *data, std::size_t size, std::size_t count,
                             void *context) noexcept {
        auto &body = *static_cast<std::string *>(context);
        constexpr std::size_t limit = 8 * 1024 * 1024;
        const auto bytes = size * count;
        if (bytes > limit - body.size()) {
            return 0;
        }
        try {
            body.append(data, bytes);
            return bytes;
        } catch (...) {
            return 0;
        }
    }

public:
    ChatHttp(const std::string &endpoint, const std::string &key,
             long timeout) {
        static CurlRuntime runtime;
        url.reset(curl_url());
        handle.reset(curl_easy_init());
        if (!url || !handle) {
            throw std::runtime_error("failed to initialize chat HTTP client");
        }
        if (curl_url_set(url.get(), CURLUPART_URL, endpoint.c_str(),
                         CURLU_DISALLOW_USER) != CURLUE_OK) {
            throw std::invalid_argument("invalid chat URL");
        }
        const auto host = url_part(CURLUPART_HOST);
        const auto scheme = url_part(CURLUPART_SCHEME);
        const bool local =
            host == "127.0.0.1" || host == "[::1]" || host == "localhost";
        if (scheme != "https" && !(local && scheme == "http")) {
            throw std::invalid_argument(
                "chat requires HTTPS except on loopback");
        }
        if (local) {
            check_curl(curl_easy_setopt(handle.get(), CURLOPT_NOPROXY, "*"));
        }
        add_header("Content-Type: application/json");
        if (!key.empty()) {
            if (key.find_first_of("\r\n") != std::string::npos) {
                throw std::invalid_argument("invalid chat API key");
            }
            add_header("Authorization: Bearer " + key);
        }
        check_curl(curl_easy_setopt(handle.get(), CURLOPT_CURLU, url.get()));
        check_curl(
            curl_easy_setopt(handle.get(), CURLOPT_HTTPHEADER, headers.get()));
        check_curl(curl_easy_setopt(handle.get(), CURLOPT_NOSIGNAL, 1L));
        check_curl(curl_easy_setopt(handle.get(), CURLOPT_TIMEOUT, timeout));
        check_curl(curl_easy_setopt(handle.get(), CURLOPT_NOPROGRESS, 0L));
        check_curl(curl_easy_setopt(handle.get(), CURLOPT_XFERINFOFUNCTION,
                                    &progress));
        check_curl(curl_easy_setopt(handle.get(), CURLOPT_XFERINFODATA, &stop));
        check_curl(
            curl_easy_setopt(handle.get(), CURLOPT_WRITEFUNCTION, &write));
        check_curl(
            curl_easy_setopt(handle.get(), CURLOPT_WRITEDATA, &response));
    }

    ChatHttp(ChatHttp &&) = delete;

    std::string post(const std::string &body, std::stop_token token) {
        stop = std::move(token);
        response.clear();
        check_curl(
            curl_easy_setopt(handle.get(), CURLOPT_POSTFIELDS, body.c_str()));
        const auto status_code = curl_easy_perform(handle.get());
        if (stop.stop_requested()) {
            throw std::runtime_error("turn cancelled");
        }
        check_curl(status_code);
        long status = 0;
        check_curl(
            curl_easy_getinfo(handle.get(), CURLINFO_RESPONSE_CODE, &status));
        if (status < 200 || status >= 300) {
            throw std::runtime_error("chat HTTP " + std::to_string(status));
        }
        return std::move(response);
    }
};

}
