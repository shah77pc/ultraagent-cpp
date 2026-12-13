#pragma once
#include "transport.hpp"

#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>

class Browser {
public:
    ~Browser();
    std::optional<Json> run(const std::string& agent, const Json& args, const std::function<bool()>& active);
private:
    struct Channel {
        WebSocket socket;
        int id = 0;
        Json command(const std::string& method, Json params = Json::object());
    };
    struct Tab {
        std::mutex mutex;
        std::string owner;
        Channel channel;
    };
    void start();

    std::mutex mutex_;
    std::map<std::string, std::shared_ptr<Tab>> tabs_;
    std::filesystem::path profile_;
    HANDLE job_ = nullptr;
    HANDLE process_ = nullptr;
    INTERNET_PORT port_ = 0;
    Channel controller_;
};
