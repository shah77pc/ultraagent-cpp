#include "transport.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <stdexcept>

namespace {
constexpr std::wstring_view local_prefix = L"http://127.0.0.1:";
constexpr std::wstring_view sample_path = L"/api/frame/sample/call?org=";
constexpr std::size_t max_request_bytes = 225000;
constexpr std::size_t max_reply_bytes = 1024 * 1024;
constexpr std::size_t max_stream_bytes = 4 * max_reply_bytes;

[[noreturn]] void invalid_url() {
    throw std::runtime_error("--sample-url must be http://127.0.0.1:PORT/api/frame/sample/call?org=ORG");
}

void check_http(BOOL okay, const char* operation) {
    if (!okay) {
        const auto error = GetLastError();
        throw std::runtime_error(std::string("Local sample: ") + operation + " (" + std::to_string(error) + ")");
    }
}

std::string sample_body(const LocalSampleEndpoint& endpoint, const std::string& model,
                        std::string instructions, const std::string& context, const Json& input) {
    // ai.py sends its initial instructions as a user message, then plain role/content messages.
    // Keep our coordination context in that first message so the task remains the last user message.
    Json messages = Json::array({{{"role", "user"}, {"content", ""}}});
    if (!context.empty()) instructions.append("\n\n").append(context);
    for (const auto& item : input) {
        if (item.value("type", "") != "message" || !item.at("content").is_array()) {
            throw std::runtime_error("Local sample accepts only text messages");
        }
        const auto role = item.value("role", "");
        const auto part_type = role == "assistant" ? "output_text" : "input_text";
        std::string content;
        for (const auto& part : item.at("content")) {
            if (part.value("type", "") != part_type) throw std::runtime_error("Local sample accepts only text messages");
            content += part.at("text").get_ref<const std::string&>();
        }
        if (role == "developer") instructions.append("\n\n").append(content);
        else if (role == "user" || role == "assistant") {
            messages.push_back({{"role", role}, {"content", std::move(content)}});
        } else {
            throw std::runtime_error("Local sample received an unsupported message role");
        }
    }
    messages.front()["content"] = std::move(instructions);
    Json payload = {{"slug", endpoint.slug}, {"token", endpoint.token}, {"modelTier", endpoint.tier},
                    {"messages", std::move(messages)}};
    if (!model.empty()) payload["model"] = model;
    auto body = payload.dump();
    if (body.size() > max_request_bytes) throw std::runtime_error("Local sample request is too large");
    return body;
}

// The sample API sends one JSON event per data: line. A read can end anywhere,
// including inside a multibyte character, so only parse complete lines.
class SampleStream {
public:
    explicit SampleStream(const ModelSession::Emit& emit) : emit_(emit) {}
    bool done() const { return done_; }

    void read(std::string_view chunk) {
        if (chunk.size() > max_stream_bytes - wire_bytes_) throw std::runtime_error("Local sample stream is too large");
        wire_bytes_ += chunk.size();
        while (!chunk.empty() && !done_) {
            const auto newline = chunk.find('\n');
            line_.append(chunk.substr(0, newline));
            if (newline == std::string_view::npos) return;
            on_line(line_);
            line_.clear();
            chunk.remove_prefix(newline + 1);
        }
    }

private:
    void on_line(std::string_view line) {
        if (!line.starts_with("data:")) return;
        line.remove_prefix(5);
        const auto first = line.find_first_not_of(" \t\r");
        if (first == std::string_view::npos) return;
        line = line.substr(first, line.find_last_not_of(" \t\r") - first + 1);
        if (line == "[DONE]") return;
        const auto event = Json::parse(line, nullptr, false);
        const auto type = event.find("type");
        if (!event.is_object() || type == event.end() || !type->is_string()) {
            throw std::runtime_error("Local sample returned a malformed SSE event");
        }
        if (*type == "text") {
            const auto text = event.find("text");
            if (text == event.end() || !text->is_string()) throw std::runtime_error("Local sample returned invalid text");
            const auto size = text->get_ref<const std::string&>().size();
            if (size > max_reply_bytes - reply_bytes_) throw std::runtime_error("Local sample reply is too large");
            if (size != 0) {
                reply_bytes_ += size;
                emit_({{"type", "response.output_text.delta"}, {"delta", *text}});
            }
        } else if (*type == "done") {
            if (reply_bytes_ == 0) throw std::runtime_error("Local sample finished without any text");
            done_ = true;
        } else if (*type == "error") {
            // Error bodies can contain request details; don't echo them into the transcript.
            throw std::runtime_error("Local sample returned an error event");
        }
        // start, thinking, and other metadata aren't reply text.
    }

    const ModelSession::Emit& emit_;
    std::string line_;
    std::size_t wire_bytes_ = 0;
    std::size_t reply_bytes_ = 0;
    bool done_ = false;
};

void require_event_stream(HINTERNET request) {
    wchar_t header[128]{};
    DWORD size = sizeof(header);
    if (WinHttpQueryHeaders(request, WINHTTP_QUERY_CONTENT_TYPE, WINHTTP_HEADER_NAME_BY_INDEX,
                            header, &size, WINHTTP_NO_HEADER_INDEX)) {
        std::wstring_view media(header);
        media = media.substr(0, media.find(L';'));
        const auto first = media.find_first_not_of(L" \t");
        if (first != std::wstring_view::npos) {
            media = media.substr(first, media.find_last_not_of(L" \t") - first + 1);
            if (CompareStringOrdinal(media.data(), static_cast<int>(media.size()), L"text/event-stream", -1, TRUE) == CSTR_EQUAL) return;
        }
    }
    throw std::runtime_error("Local sample response is not text/event-stream");
}
}

LocalSampleEndpoint load_local_sample_endpoint(std::wstring_view url) {
    if (!url.starts_with(local_prefix) || url.size() > 2048) invalid_url();
    const auto path_at = url.find(L'/', local_prefix.size());
    if (path_at == std::wstring_view::npos) invalid_url();
    const auto port_text = url.substr(local_prefix.size(), path_at - local_prefix.size());
    if (port_text.empty() || port_text.size() > 5) invalid_url();
    unsigned int port = 0;
    for (const auto digit : port_text) {
        if (digit < L'0' || digit > L'9') invalid_url();
        port = port * 10 + static_cast<unsigned>(digit - L'0');
    }
    const auto path = url.substr(path_at);
    if (port == 0 || port > 65535 || !path.starts_with(sample_path) || path.size() == sample_path.size()) invalid_url();
    // An org is a label/ID, not an arbitrary query string, URL fragment, or credential.
    for (const auto ch : path.substr(sample_path.size())) {
        if (!((ch >= L'a' && ch <= L'z') || (ch >= L'A' && ch <= L'Z') ||
              (ch >= L'0' && ch <= L'9') || ch == L'_' || ch == L'-' || ch == L'.')) invalid_url();
    }
    auto slug = utf8(environment(L"ULTRAAGENT_SAMPLE_SLUG"));
    auto token = utf8(environment(L"ULTRAAGENT_SAMPLE_TOKEN"));
    auto tier = utf8(environment(L"ULTRAAGENT_SAMPLE_TIER"));
    if (slug.empty() || token.empty()) throw std::runtime_error("Set ULTRAAGENT_SAMPLE_SLUG and ULTRAAGENT_SAMPLE_TOKEN for the local service");
    if (tier.empty()) tier = "default";
    return {static_cast<INTERNET_PORT>(port), std::wstring(path), std::move(slug), std::move(token), std::move(tier)};
}

void ModelSession::request_sample(const std::string& instructions, const std::string& context,
                                  const Json& input, const Emit& emit) {
    auto body = sample_body(*sample_, model_, instructions, context, input);
    InternetHandle session(WinHttpOpen(L"UltraAgent/0.1", WINHTTP_ACCESS_TYPE_NO_PROXY,
                                       WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0));
    check_http(session != nullptr, "open HTTP session");
    check_http(WinHttpSetTimeouts(session, 15000, 15000, 15000, 120000), "set HTTP timeouts");
    InternetHandle connection(WinHttpConnect(session, L"127.0.0.1", sample_->port, 0));
    check_http(connection != nullptr, "open HTTP connection");
    InternetHandle request(WinHttpOpenRequest(connection, L"POST", sample_->path.c_str(), nullptr,
                                             WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, 0));
    check_http(request != nullptr, "create POST request");
    DWORD disabled = WINHTTP_DISABLE_COOKIES | WINHTTP_DISABLE_REDIRECTS | WINHTTP_DISABLE_AUTHENTICATION;
    check_http(WinHttpSetOption(request, WINHTTP_OPTION_DISABLE_FEATURE, &disabled, sizeof(disabled)),
               "disable cookies, redirects and automatic authentication");
    constexpr wchar_t headers[] = L"Content-Type: application/json\r\nAccept: text/event-stream\r\n";
    const auto bytes = static_cast<DWORD>(body.size());
    check_http(WinHttpSendRequest(request, headers, static_cast<DWORD>(std::size(headers) - 1),
                                 body.data(), bytes, bytes, 0), "send POST request");
    check_http(WinHttpReceiveResponse(request, nullptr), "receive response");
    DWORD status = 0;
    DWORD size = sizeof(status);
    check_http(WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                  nullptr, &status, &size, WINHTTP_NO_HEADER_INDEX), "read HTTP status");
    if (status != 200) throw std::runtime_error("Local sample returned HTTP " + std::to_string(status));
    require_event_stream(request);

    SampleStream stream(emit);
    std::array<char, 16384> chunk{};
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::minutes(3);
    while (!stream.done()) {
        if (std::chrono::steady_clock::now() >= deadline) throw std::runtime_error("Local sample stream timed out");
        DWORD available = 0;
        check_http(WinHttpQueryDataAvailable(request, &available), "wait for SSE data");
        if (available == 0) throw std::runtime_error("Local sample stream ended before done");
        DWORD count = 0;
        check_http(WinHttpReadData(request, chunk.data(), std::min(available, static_cast<DWORD>(chunk.size())), &count),
                   "read SSE data");
        if (count == 0) throw std::runtime_error("Local sample stream ended before done");
        stream.read(std::string_view(chunk.data(), count));
    }
    // All reply text has already been sent as deltas. No tool or continuation ID comes from the wire.
    emit({{"type", "response.completed"}, {"response", {{"id", id_}, {"output", Json::array()}}}});
}
