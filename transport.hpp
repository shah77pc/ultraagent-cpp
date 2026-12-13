#pragma once

#include "model_protocol.hpp"

#include <windows.h>
#include <winhttp.h>

#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

using Json = nlohmann::json;

std::string new_id();
std::size_t complete_utf8_prefix(std::string_view text);
std::wstring wide(std::string_view text);
std::string utf8(std::wstring_view text);
std::wstring environment(const wchar_t* name);

class InternetHandle {
public:
    explicit InternetHandle(HINTERNET handle = nullptr) : handle_(handle) {}
    ~InternetHandle();
    InternetHandle(const InternetHandle&) = delete;
    InternetHandle& operator=(const InternetHandle&) = delete;
    operator HINTERNET() const { return handle_.load(); }
    void reset(HINTERNET handle);
private:
    std::atomic<HINTERNET> handle_;
};

class WebSocket {
public:
    void connect(const std::wstring& host, INTERNET_PORT port, const std::wstring& path,
                 bool secure, const std::wstring& headers = {});
    void send(const Json& value);
    Json receive();
    void cancel();
private:
    InternetHandle session_;
    InternetHandle connection_;
    InternetHandle socket_;
};

struct LocalSampleEndpoint {
    INTERNET_PORT port;
    std::wstring path;
    std::string slug;
    std::string token;
    std::string tier;
};

// Explicit fixture/service settings. Never read the browser session or the reference script.
LocalSampleEndpoint load_local_sample_endpoint(std::wstring_view url);

class ModelSession {
public:
    using Emit = std::function<void(const Json&)>;
    explicit ModelSession(std::string model, std::shared_ptr<const LocalSampleEndpoint> sample = {})
        : model_(std::move(model)), sample_(std::move(sample)) {}
    void request(const std::string& instructions, const std::string& context, Json input,
                 const Json& tools, const std::string& previous, const Emit& emit,
                 std::stop_token stop);
private:
    void request_sample(const std::string& instructions, const std::string& context,
                        const Json& input, const Emit& emit);

    std::string model_;
    std::shared_ptr<const LocalSampleEndpoint> sample_;
    std::string id_ = new_id();
    WebSocket socket_;
    model_protocol::Conversation conversation_;
    bool connected_ = false;
};
