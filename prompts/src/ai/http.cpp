#include "http.hpp"
#include "diagnostics.hpp"
#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <curl/curl.h>
#include <memory>
#include <mutex>
#include <random>
#include <sstream>
#include <string>

#ifdef PROMPT_HAVE_CURL_IMPERSONATE
extern "C" CURLcode curl_easy_impersonate(CURL* curl, char const* target, int default_headers);
#endif

namespace prompt::ai {

namespace {

std::once_flag g_curl_init;

void ensure_global_init() {
    std::call_once(g_curl_init, [] { curl_global_init(CURL_GLOBAL_DEFAULT); });
}

std::string lower(std::string_view value) {
    std::string out(value);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

std::string http_error_message(long status, std::string_view body) {
    std::string text(body);
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == ' ')) text.pop_back();
    if (!text.empty()) {
        if (text.size() > 300) text.resize(300);
        return "HTTP " + std::to_string(status) + ": " + text;
    }
    if (status == 413) return "HTTP 413: request body too large";
    return "HTTP " + std::to_string(status);
}

struct transfer_state {
    long status = 0;
    std::string header_buffer;
    std::string body;
    std::string line_buffer;
    std::vector<std::pair<std::string, std::string>> headers;
    line_callback on_line;
    chunk_callback on_chunk;
    bool streaming = false;
    bool debug = false;
    std::string error_body;

    void header(char const* data, std::size_t size) {
        header_buffer.append(data, size);
        std::size_t start = 0;
        for (;;) {
            auto const newline = header_buffer.find('\n', start);
            if (newline == std::string::npos) break;
            std::string line = header_buffer.substr(start, newline - start);
            start = newline + 1;
            while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
            if (line.empty()) continue;
            if (line.starts_with("HTTP/")) {
                auto const space = line.find(' ');
                if (space != std::string::npos) {
                    long parsed = 0;
                    std::size_t index = space + 1;
                    while (index < line.size() && std::isdigit(static_cast<unsigned char>(line[index])) != 0) {
                        parsed = (parsed * 10) + (line[index] - '0');
                        ++index;
                    }
                    if (parsed > 0) status = parsed;
                }
                continue;
            }
            auto const colon = line.find(':');
            if (colon == std::string::npos) continue;
            std::string name = line.substr(0, colon);
            std::string value = line.substr(colon + 1);
            std::size_t first = value.find_first_not_of(" \t");
            value = first == std::string::npos ? std::string{} : value.substr(first);
            headers.emplace_back(std::move(name), std::move(value));
        }
        if (start > 0) header_buffer.erase(0, start);
    }

    void chunk(char const* data, std::size_t size) {
        if (status >= 400) {
            if (error_body.size() < 64UL * 1024UL) error_body.append(data, size);
            return;
        }
        if (!streaming) {
            body.append(data, size);
            return;
        }
        if (on_chunk) {
            on_chunk(std::string_view(data, size));
            return;
        }
        line_buffer.append(data, size);
        std::size_t start = 0;
        for (;;) {
            auto const newline = line_buffer.find('\n', start);
            if (newline == std::string::npos) break;
            std::string line = line_buffer.substr(start, newline - start);
            start = newline + 1;
            while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
            if (debug) std::fprintf(stderr, "[net] %s\n", line.c_str());
            if (on_line) on_line(line);
        }
        if (start > 0) line_buffer.erase(0, start);
    }

    void finish_lines() {
        if (!streaming || on_chunk || line_buffer.empty()) return;
        std::string line = std::move(line_buffer);
        line_buffer.clear();
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (debug) std::fprintf(stderr, "[net] %s\n", line.c_str());
        if (on_line) on_line(line);
    }
};

std::size_t write_callback(char* data, std::size_t size, std::size_t count, void* user) {
    auto* state = static_cast<transfer_state*>(user);
    state->chunk(data, size * count);
    return size * count;
}

std::size_t header_callback(char* data, std::size_t size, std::size_t count, void* user) {
    auto* state = static_cast<transfer_state*>(user);
    state->header(data, size * count);
    return size * count;
}

struct curl_slist_deleter {
    void operator()(curl_slist* list) const { curl_slist_free_all(list); }
};

using header_list = std::unique_ptr<curl_slist, curl_slist_deleter>;

header_list build_headers(std::vector<std::pair<std::string, std::string>> const& headers) {
    curl_slist* list = nullptr;
    for (auto const& [name, value] : headers) {
        std::string line = name;
        line += ": ";
        line += value;
        list = curl_slist_append(list, line.c_str());
    }
    return header_list(list);
}

std::string impersonate_target(std::string const& requested) {
    // libcurl-impersonate only accepts versioned profile names; the Python
    // engine's generic "firefox" means "the newest bundled Firefox profile".
    if (requested == "firefox") return "firefox147";
    if (requested == "chrome") return "chrome136";
    if (requested == "safari") return "safari180";
    return requested;
}

http_response run(http_request const& request, transfer_state& state) {
    ensure_global_init();
    CURL* easy = curl_easy_init();
    if (easy == nullptr) throw http_error(0, {}, "could not initialise libcurl");

    struct guard {
        CURL* easy;
        ~guard() { curl_easy_cleanup(easy); }
    } cleanup{easy};

#ifdef PROMPT_HAVE_CURL_IMPERSONATE
    bool const impersonating = !request.impersonate.empty();
    if (impersonating) {
        CURLcode const impersonate_code =
            curl_easy_impersonate(easy, impersonate_target(request.impersonate).c_str(), 1);
        if (impersonate_code != CURLE_OK)
            warn(std::string("could not impersonate ") + request.impersonate + ": " +
                     curl_easy_strerror(impersonate_code),
                 "ai");
    }
#else
    bool const impersonating = false;
    if (!request.impersonate.empty()) {
        static std::once_flag warned;
        std::call_once(warned, [] {
            warn("this build links the system libcurl, not libcurl-impersonate; Cloudflare-protected sites may "
                 "reject the request");
        });
    }
#endif

    curl_easy_setopt(easy, CURLOPT_URL, request.url.c_str());
    curl_easy_setopt(easy, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(easy, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(easy, CURLOPT_MAXREDIRS, 10L);
    // Enable response decompression with the same Accept-Encoding Firefox
    // advertises; the impersonation profile sets the header but not always the
    // decoder, so a gzip/br body would otherwise reach the line splitter raw.
    curl_easy_setopt(easy, CURLOPT_ACCEPT_ENCODING, "gzip, deflate, br, zstd");
    if (!impersonating) curl_easy_setopt(easy, CURLOPT_HTTP_VERSION, static_cast<long>(CURL_HTTP_VERSION_2TLS));
    curl_easy_setopt(easy, CURLOPT_TIMEOUT, request.timeout_seconds > 0 ? request.timeout_seconds : 600L);
    curl_easy_setopt(easy, CURLOPT_CONNECTTIMEOUT, 30L);
    curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, &write_callback);
    curl_easy_setopt(easy, CURLOPT_WRITEDATA, &state);
    curl_easy_setopt(easy, CURLOPT_HEADERFUNCTION, &header_callback);
    curl_easy_setopt(easy, CURLOPT_HEADERDATA, &state);

    std::string method = request.method;
    std::transform(method.begin(), method.end(), method.begin(),
                   [](unsigned char c) { return static_cast<char>(std::toupper(c)); });

    std::string payload;
    std::vector<std::pair<std::string, std::string>> headers = request.headers;
    if (request.json_body) {
        payload = *request.json_body;
        if (std::ranges::none_of(headers, [](auto const& h) { return lower(h.first) == "content-type"; }))
            headers.emplace_back("Content-Type", "application/json");
    } else if (request.body) {
        payload = *request.body;
        if (!request.content_type.empty() &&
            std::ranges::none_of(headers, [](auto const& h) { return lower(h.first) == "content-type"; }))
            headers.emplace_back("Content-Type", request.content_type);
    }

    auto list = build_headers(headers);
    if (list) curl_easy_setopt(easy, CURLOPT_HTTPHEADER, list.get());

    if (method == "GET" && payload.empty()) {
        curl_easy_setopt(easy, CURLOPT_HTTPGET, 1L);
    } else if (method == "POST" && payload.empty() && !request.body && !request.json_body) {
        curl_easy_setopt(easy, CURLOPT_POST, 1L);
        curl_easy_setopt(easy, CURLOPT_POSTFIELDSIZE, 0L);
    } else {
        if (method != "POST") curl_easy_setopt(easy, CURLOPT_CUSTOMREQUEST, method.c_str());
        curl_easy_setopt(easy, CURLOPT_POST, 1L);
        curl_easy_setopt(easy, CURLOPT_POSTFIELDS, payload.data());
        curl_easy_setopt(easy, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(payload.size()));
    }

    CURLcode const code = curl_easy_perform(easy);
    state.finish_lines();

    if (code != CURLE_OK) {
        std::string message = curl_easy_strerror(code);
        if (state.status > 0) message += " (HTTP " + std::to_string(state.status) + ")";
        throw http_error(state.status, state.error_body, message);
    }
    if (state.status >= 400) {
        std::string body = state.error_body;
        if (body.empty()) body = state.body;
        throw http_error(state.status, body, http_error_message(state.status, body));
    }

    http_response response;
    response.status = state.status;
    response.body = std::move(state.body);
    response.headers = std::move(state.headers);
    return response;
}

} // namespace

bool have_impersonate() {
#ifdef PROMPT_HAVE_CURL_IMPERSONATE
    return true;
#else
    return false;
#endif
}

http_response stream_lines(http_request const& request, line_callback const& on_line) {
    transfer_state state;
    state.streaming = true;
    state.on_line = on_line;
    state.debug = request.debug;
    return run(request, state);
}

http_response stream_chunks(http_request const& request, chunk_callback const& on_chunk) {
    transfer_state state;
    state.streaming = true;
    state.on_chunk = on_chunk;
    state.debug = request.debug;
    return run(request, state);
}

http_response perform(http_request const& request) {
    transfer_state state;
    return run(request, state);
}

nlohmann::json request_json(http_request const& request) {
    auto const response = perform(request);
    if (response.body.empty()) return {};
    auto data = nlohmann::json::parse(response.body, nullptr, false);
    if (data.is_discarded()) {
        std::string preview = response.body.substr(0, 200);
        throw http_error(response.status, response.body, "expected JSON, got: " + preview);
    }
    return data;
}

std::string request_text(http_request const& request) { return perform(request).body; }

std::pair<long, std::string> request_raw(http_request const& request) {
    transfer_state state;
    ensure_global_init();
    CURL* easy = curl_easy_init();
    if (easy == nullptr) throw http_error(0, {}, "could not initialise libcurl");
    struct guard {
        CURL* easy;
        ~guard() { curl_easy_cleanup(easy); }
    } cleanup{easy};

#ifdef PROMPT_HAVE_CURL_IMPERSONATE
    if (!request.impersonate.empty()) curl_easy_impersonate(easy, impersonate_target(request.impersonate).c_str(), 1);
#endif
    curl_easy_setopt(easy, CURLOPT_URL, request.url.c_str());
    curl_easy_setopt(easy, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(easy, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(easy, CURLOPT_TIMEOUT, request.timeout_seconds > 0 ? request.timeout_seconds : 600L);
    curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, &write_callback);
    curl_easy_setopt(easy, CURLOPT_WRITEDATA, &state);
    curl_easy_setopt(easy, CURLOPT_HEADERFUNCTION, &header_callback);
    curl_easy_setopt(easy, CURLOPT_HEADERDATA, &state);
    auto list = build_headers(request.headers);
    if (list) curl_easy_setopt(easy, CURLOPT_HTTPHEADER, list.get());

    std::string const payload = request.body.value_or(std::string{});
    if (request.method == "PUT" || request.method == "POST") {
        curl_easy_setopt(easy, CURLOPT_CUSTOMREQUEST, request.method.c_str());
        curl_easy_setopt(easy, CURLOPT_POSTFIELDS, payload.data());
        curl_easy_setopt(easy, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(payload.size()));
    }
    CURLcode const code = curl_easy_perform(easy);
    if (code != CURLE_OK) throw http_error(state.status, state.body, curl_easy_strerror(code));
    return {state.status, state.body};
}

bool is_transient(std::string_view message) {
    static constexpr std::array<std::string_view, 14> kMarkers{
        "429",
        "too many requests",
        "timed out",
        "timeout",
        "curl: (28)",
        "curl: (35)",
        "curl: (52)",
        "curl: (56)",
        "502",
        "503",
        "504",
        "connection reset",
        "temporarily unavailable",
        "connection refused",
    };
    std::string const text = lower(message);
    return std::ranges::any_of(kMarkers, [&text](std::string_view marker) { return text.contains(marker); });
}

std::vector<std::string> sse_payloads(std::vector<std::string> const& lines) {
    std::vector<std::string> out;
    for (auto const& line : lines) {
        if (line.empty() || line.front() == ':') continue;
        if (line.starts_with("data:")) {
            std::string payload = line.substr(5);
            std::size_t first = payload.find_first_not_of(" \t");
            out.push_back(first == std::string::npos ? std::string{} : payload.substr(first));
        }
    }
    return out;
}

std::string encode_multipart(std::vector<multipart_field> const& fields, std::string& content_type) {
    static thread_local std::mt19937_64 rng{std::random_device{}()};
    std::ostringstream boundary_stream;
    boundary_stream << std::hex << rng();
    std::string const boundary = boundary_stream.str();
    content_type = "multipart/form-data; boundary=" + boundary;
    std::string out;
    for (auto const& field : fields) {
        out += "--" + boundary + "\r\n";
        if (!field.filename.empty()) {
            out +=
                "Content-Disposition: form-data; name=\"" + field.name + "\"; filename=\"" + field.filename + "\"\r\n";
            out += "Content-Type: " +
                   (field.content_type.empty() ? std::string("application/octet-stream") : field.content_type) +
                   "\r\n\r\n";
            out += field.value;
        } else {
            out += "Content-Disposition: form-data; name=\"" + field.name + "\"\r\n\r\n";
            out += field.value;
        }
        out += "\r\n";
    }
    out += "--" + boundary + "--\r\n";
    return out;
}

} // namespace prompt::ai
