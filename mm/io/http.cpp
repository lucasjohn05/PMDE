#include "io/http.h"

#include <curl/curl.h>

#include <mutex>

namespace mm::io {

struct HttpClient::Handle {
    CURL* curl = nullptr;
    ~Handle() { curl_easy_cleanup(curl); }
};

namespace {

std::size_t append(char* data, std::size_t size, std::size_t n, void* out) {
    static_cast<std::string*>(out)->append(data, size * n);
    return size * n;
}

struct SlistFree {
    void operator()(curl_slist* s) const { curl_slist_free_all(s); }
};

}  // namespace

HttpClient::HttpClient(long timeout_ms) : h_(std::make_unique<Handle>()), timeout_ms_(timeout_ms) {
    static std::once_flag init;
    std::call_once(init, [] { curl_global_init(CURL_GLOBAL_DEFAULT); });
    h_->curl = curl_easy_init();
    if (!h_->curl) {
        throw std::runtime_error("curl_easy_init failed");
    }
}

HttpClient::~HttpClient() = default;

HttpResponse HttpClient::send(const std::string& method, const std::string& url,
                              const Headers& headers, const std::string& body) {
    CURL* c = h_->curl;
    curl_easy_reset(c);
    HttpResponse out;
    std::unique_ptr<curl_slist, SlistFree> list;
    auto add = [&list](const std::string& line) {
        curl_slist* next = curl_slist_append(list.get(), line.c_str());
        if (!next) {
            throw std::runtime_error("curl_slist_append failed");
        }
        static_cast<void>(list.release());
        list.reset(next);
    };
    for (const auto& [k, v] : headers) {
        add(k + ": " + v);
    }
    add("Accept: application/json");
    add("Expect:");  // no 100-continue round trip on POST
    if (!body.empty()) {
        add("Content-Type: application/json");
    }
    curl_easy_setopt(c, CURLOPT_URL, url.c_str());
    curl_easy_setopt(c, CURLOPT_CUSTOMREQUEST, method.c_str());
    if (method == "POST" || !body.empty()) {
        curl_easy_setopt(c, CURLOPT_POSTFIELDS, body.c_str());
        curl_easy_setopt(c, CURLOPT_POSTFIELDSIZE, static_cast<long>(body.size()));
    }
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, list.get());
    curl_easy_setopt(c, CURLOPT_TIMEOUT_MS, timeout_ms_);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, append);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &out.body);
    const CURLcode rc = curl_easy_perform(c);
    if (rc != CURLE_OK) {
        throw HttpError(method + " " + url.substr(0, url.find('?')) + ": " +
                        curl_easy_strerror(rc));
    }
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &out.status);
    return out;
}

}  // namespace mm::io
