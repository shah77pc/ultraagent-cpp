#include "transport.hpp"
#include "model_protocol.hpp"

#include <array>
#include <objbase.h>
#include <filesystem>
#include <fstream>
#include <stdexcept>

namespace fs = std::filesystem;

namespace {
void check(bool okay, const char* operation, DWORD error = GetLastError()) {
    if (!okay) throw std::runtime_error(std::string(operation) + " (" + std::to_string(error) + ")");
}


}

std::wstring environment(const wchar_t* name) {
    const auto capacity = GetEnvironmentVariableW(name, nullptr, 0);
    if (!capacity) return {};
    std::wstring value(capacity, L'\0');
    const auto length = GetEnvironmentVariableW(name, value.data(), capacity);
    if (!length || length >= capacity) return {};
    value.resize(length);
    return value;
}

std::size_t complete_utf8_prefix(std::string_view text) {
    if (text.empty()) return 0;
    auto lead = text.size() - 1;
    while (lead && text.size() - lead < 4 && (static_cast<unsigned char>(text[lead]) & 0xc0) == 0x80) --lead;
    const auto byte = static_cast<unsigned char>(text[lead]);
    const auto width = byte >= 0xc2 && byte <= 0xf4 ? (byte < 0xe0 ? 2u : byte < 0xf0 ? 3u : 4u) : 1u;
    return text.size() - lead < width ? lead : text.size();
}

std::wstring wide(std::string_view text) {
    if (text.empty()) return {};
    const auto length = static_cast<int>(text.size());
    const int size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), length, nullptr, 0);
    check(size > 0, "Invalid UTF-8");
    std::wstring result(size, L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), length, result.data(), size);
    return result;
}

std::string utf8(std::wstring_view text) {
    if (text.empty()) return {};
    const auto length = static_cast<int>(text.size());
    const int size = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(), length, nullptr, 0, nullptr, nullptr);
    check(size > 0, "Invalid UTF-16");
    std::string result(size, '\0');
    WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(), length, result.data(), size, nullptr, nullptr);
    return result;
}

std::string new_id() {
    GUID id;
    if (FAILED(CoCreateGuid(&id))) throw std::runtime_error("Could not allocate an ID");
    wchar_t buffer[40]{};
    StringFromGUID2(id, buffer, 40);
    return utf8(std::wstring_view(buffer + 1, 36));
}

InternetHandle::~InternetHandle() { reset(nullptr); }

void InternetHandle::reset(HINTERNET handle) {
    if (const auto previous = handle_.exchange(handle)) WinHttpCloseHandle(previous);
}

void WebSocket::connect(const std::wstring& host, INTERNET_PORT port, const std::wstring& path,
                        bool secure, const std::wstring& headers) {
    socket_.reset(nullptr);
    connection_.reset(nullptr);
    session_.reset(WinHttpOpen(L"UltraAgent/0.1",
        secure ? WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY : WINHTTP_ACCESS_TYPE_NO_PROXY,
        WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0));
    check(session_ != nullptr, "Open HTTP session");
    check(WinHttpSetTimeouts(session_, 15000, 15000, 15000, 120000), "Set HTTP timeouts");
    connection_.reset(WinHttpConnect(session_, host.c_str(), port, 0));
    check(connection_ != nullptr, "Open HTTP connection");
    InternetHandle request(WinHttpOpenRequest(connection_, L"GET", path.c_str(), nullptr,
        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, secure ? WINHTTP_FLAG_SECURE : 0));
    check(request != nullptr, "Create WebSocket upgrade");
    DWORD redirects = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
    check(WinHttpSetOption(request, WINHTTP_OPTION_REDIRECT_POLICY, &redirects, sizeof(redirects)),
          "Disable redirects");
    check(WinHttpSetOption(request, WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET, nullptr, 0), "Prepare WebSocket");
    check(WinHttpSendRequest(request, headers.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : headers.c_str(),
          static_cast<DWORD>(headers.size()), WINHTTP_NO_REQUEST_DATA, 0, 0, 0), "Send WebSocket upgrade");
    check(WinHttpReceiveResponse(request, nullptr), "Receive WebSocket upgrade");
    DWORD status = 0;
    DWORD length = sizeof(status);
    check(WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr,
          &status, &length, WINHTTP_NO_HEADER_INDEX), "Read WebSocket status");
    if (status != 101) throw std::runtime_error("WebSocket upgrade returned HTTP " + std::to_string(status));
    socket_.reset(WinHttpWebSocketCompleteUpgrade(request, 0));
    check(socket_ != nullptr, "Complete WebSocket upgrade");
}

void WebSocket::send(const Json& value) {
    auto bytes = value.dump(-1, ' ', false, Json::error_handler_t::replace);
    const auto code = WinHttpWebSocketSend(socket_, WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE,
                                          bytes.data(), static_cast<DWORD>(bytes.size()));
    check(code == ERROR_SUCCESS, "Send WebSocket message", code);
}

Json WebSocket::receive() {
    std::string bytes;
    std::array<char, 16384> chunk{};
    while (true) {
        DWORD count = 0;
        WINHTTP_WEB_SOCKET_BUFFER_TYPE type{};
        const auto code = WinHttpWebSocketReceive(socket_, chunk.data(), static_cast<DWORD>(chunk.size()),
                                                 &count, &type);
        check(code == ERROR_SUCCESS, "Receive WebSocket message", code);
        if (type == WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE) {
            USHORT status = 0;
            DWORD length = 0;
            WinHttpWebSocketQueryCloseStatus(socket_, &status, nullptr, 0, &length);
            throw std::runtime_error("WebSocket closed (" + std::to_string(status) + ")");
        }
        bytes.append(chunk.data(), count);
        if (bytes.size() > 16 * 1024 * 1024) throw std::runtime_error("WebSocket message is too large");
        if (type == WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE ||
            type == WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE) {
            auto value = Json::parse(bytes, nullptr, false);
            if (!value.is_object()) throw std::runtime_error("WebSocket returned an invalid event");
            return value;
        }
    }
}

void WebSocket::cancel() { socket_.reset(nullptr); }

void ModelSession::request(const std::string& instructions, const std::string& context, Json input,
                           const Json& tools, const std::string& previous, const Emit& emit,
                           std::stop_token stop) {
    if (stop.stop_requested()) return;
    if (sample_) {
        if (!tools.empty() || !previous.empty()) {
            throw std::runtime_error("Local sample mode supports text replies only");
        }
        request_sample(instructions, context, input, emit);
        return;
    }
    (void)instructions;
    (void)context;
    (void)input;
    (void)tools;
    (void)previous;
    (void)emit;
    throw std::runtime_error("This public source build supports only --sample-url with a local loopback service");
}
