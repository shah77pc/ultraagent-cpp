#pragma once

#include <filesystem>
#include <mutex>
#include <set>
#include <string>
#include <string_view>

#include <json.hpp>

class HistoryStore {
public:
    HistoryStore(std::filesystem::path workspace, bool enabled);
    std::string recall(std::string_view query = {}, std::size_t byte_limit = 12000,
                       const std::set<std::string>& excluded_turns = {}) const;
    void record(const std::string& task, const std::string& response, std::string_view turn_id = {});
    bool enabled() const { return enabled_; }
    const std::filesystem::path& path() const { return path_; }

private:
    bool enabled_;
    std::filesystem::path path_;
    mutable std::mutex mutex_;
    nlohmann::json entries_ = nlohmann::json::array();
};
