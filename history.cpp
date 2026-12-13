#include "history.hpp"

#include <windows.h>
#include <algorithm>
#include <chrono>
#include <cctype>
#include <fstream>
#include <functional>
#include <ranges>
#include <regex>
#include <stdexcept>
#include <vector>

namespace {
using Json = nlohmann::json;
namespace fs = std::filesystem;

constexpr std::size_t retained_turns = 24;
constexpr std::size_t request_limit = 12000;
constexpr std::size_t response_limit = 8000;

std::string excerpt(std::string_view text, std::size_t limit) {
    if (text.size() <= limit) return std::string(text);
    constexpr std::string_view marker = "\n[...]\n";
    const auto is_continuation = [&text](std::size_t offset) {
        return (static_cast<unsigned char>(text[offset]) & 0xc0) == 0x80;
    };
    const auto available = limit > marker.size() ? limit - marker.size() : limit;
    auto end = limit > marker.size() ? available - available / 2 : available;
    while (end > 0 && is_continuation(end)) --end;
    auto result = std::string(text.substr(0, end));
    if (limit <= marker.size()) return result;
    auto tail = text.size() - available / 2;
    while (tail < text.size() && is_continuation(tail)) ++tail;
    result.append(marker);
    result.append(text.substr(tail));
    return result;
}

std::string redact(std::string text) {
    static const std::regex bearer(R"(\b(authorization["']?\s*:\s*["']?bearer\s+)[A-Za-z0-9._~+/=-]+)",
                                   std::regex::icase);
    static const std::regex named(
        R"secret((\b(?:api[_-]?key|access[_-]?token|refresh[_-]?token|password|secret)["']?\s*[:=]\s*)(?:"[^"\r\n]*"|'[^'\r\n]*'|`[^`\r\n]*`|[^\s,"'`]+))secret",
        std::regex::icase);
    text = std::regex_replace(text, bearer, "$1[REDACTED]");
    return std::regex_replace(text, named, "$1[REDACTED]");
}

std::set<std::string> words(std::string_view text) {
    static constexpr std::string_view stop_words[] = {
        "about", "and", "are", "can", "did", "for", "from", "have", "how", "just", "like",
        "please", "should", "that", "the", "them", "then", "there", "these", "they", "this",
        "those", "was", "were", "what", "when", "where", "which", "will", "with", "would", "you", "your"
    };
    std::set<std::string> result;
    std::string word;
    const auto flush = [&] {
        if (word.size() >= 2 && std::ranges::find(stop_words, word) == std::end(stop_words)) {
            result.insert(std::move(word));
        }
        word.clear();
    };
    for (const unsigned char ch : text) {
        if (ch >= 0x80) word += static_cast<char>(ch);
        else if (std::isalnum(ch)) word += static_cast<char>(std::tolower(ch));
        else flush();
    }
    flush();
    return result;
}

std::string serialize(const Json& content, int indent = -1) {
    return content.dump(indent, ' ', false, Json::error_handler_t::replace);
}

Json load_entries(const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        if (fs::exists(path)) throw std::runtime_error("Could not read history");
        return Json::array();
    }
    auto document = Json::parse(file, nullptr, false);
    auto entries = Json::array();
    if (!document.is_object()) return entries;
    const auto version = document.find("version");
    auto records = document.find("entries");
    if (version == document.end() || *version != 1 || records == document.end() || !records->is_array()) {
        return entries;
    }
    for (auto& entry : *records) {
        if (!entry.is_object()) continue;
        const auto request = entry.find("request");
        const auto response = entry.find("response");
        if (request == entry.end() || !request->is_string() || response == entry.end() || !response->is_string()) {
            continue;
        }
        entries.push_back(std::move(entry));
        if (entries.size() > retained_turns) entries.erase(entries.begin());
    }
    return entries;
}

class HistoryLock {
public:
    explicit HistoryLock(const fs::path& path) {
        auto canonical = fs::weakly_canonical(path).wstring();
        if (!canonical.empty()) CharLowerBuffW(canonical.data(), static_cast<DWORD>(canonical.size()));
        const auto name = L"Local\\UltraAgentHistory-" + std::to_wstring(std::hash<std::wstring>{}(canonical));
        handle_ = CreateMutexW(nullptr, FALSE, name.c_str());
        if (!handle_) throw std::runtime_error("Could not lock history");
        const auto result = WaitForSingleObject(handle_, 5000);
        if (result == WAIT_OBJECT_0 || result == WAIT_ABANDONED) return;
        CloseHandle(handle_);
        throw std::runtime_error("Could not lock history");
    }
    ~HistoryLock() {
        ReleaseMutex(handle_);
        CloseHandle(handle_);
    }
    HistoryLock(const HistoryLock&) = delete;
    HistoryLock& operator=(const HistoryLock&) = delete;

private:
    HANDLE handle_;
};

void save_entries(const fs::path& path, const Json& entries) {
    const auto bytes = serialize(Json{{"version", 1}, {"entries", entries}}, 2);
    auto pending = path;
    pending += L"." + std::to_wstring(GetCurrentProcessId()) + L".tmp";
    try {
        std::ofstream file(pending, std::ios::binary | std::ios::trunc);
        file.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        file.close();
        if (!file || !MoveFileExW(pending.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            throw std::runtime_error("Could not save history");
        }
    } catch (...) {
        std::error_code ignored;
        fs::remove(pending, ignored);
        throw;
    }
}

bool update_entries(Json& entries, const Json& entry, std::string_view turn_id) {
    if (!turn_id.empty()) {
        const auto& response = entry.at("response").get_ref<const std::string&>();
        const auto existing = std::ranges::find_if(entries, [&](const Json& value) {
            const auto id = value.find("id");
            return id != value.end() && id->is_string() && id->get_ref<const std::string&>() == turn_id;
        });
        if (existing != entries.end()) {
            if (!response.empty()) (*existing)["response"] = response;
            return true;
        }
        // A late reply must not reinsert a turn that the retention limit already evicted.
        if (!response.empty()) return false;
    }
    entries.push_back(entry);
    if (entries.size() > retained_turns) entries.erase(entries.begin());
    return true;
}

std::string pack_turn(Json turn, std::size_t budget) {
    auto packed = serialize(turn);
    if (packed.size() <= budget) return packed;
    const auto request = turn.at("request").get<std::string>();
    const auto response = turn.at("response").get<std::string>();
    packed.clear();
    std::size_t low = 1;
    auto high = std::min(budget, request.size() + response.size());
    while (low <= high) {
        const auto size = low + (high - low) / 2;
        const auto response_bytes = std::min(response.size(), size - std::min(request.size(), size - size / 3));
        turn["request"] = excerpt(request, size - response_bytes);
        turn["response"] = excerpt(response, response_bytes);
        auto candidate = serialize(turn);
        if (candidate.size() <= budget) {
            if (!turn["request"].get_ref<const std::string&>().empty()) packed = std::move(candidate);
            low = size + 1;
        } else {
            high = size - 1;
        }
    }
    return packed;
}
}

HistoryStore::HistoryStore(std::filesystem::path workspace, bool enabled)
    : enabled_(enabled), path_(std::move(workspace) / ".ultraagent" / "history.json") {
    if (!enabled_) return;
    try {
        const HistoryLock file_lock(path_);
        entries_ = load_entries(path_);
    } catch (...) {
        // A missing or unreadable history must not prevent starting a session.
    }
}

std::string HistoryStore::recall(std::string_view query, std::size_t byte_limit,
                                 const std::set<std::string>& excluded_turns) const {
    if (!enabled_ || byte_limit <= 2) return "[]";
    std::lock_guard lock(mutex_);
    const auto query_words = words(query);
    struct Candidate {
        const Json* entry;
        std::size_t score;
    };
    std::vector<Candidate> ranked;
    ranked.reserve(entries_.size());
    for (auto entry = entries_.rbegin(); entry != entries_.rend(); ++entry) {
        const auto turn_id = entry->find("id");
        if (turn_id != entry->end() && turn_id->is_string() &&
            excluded_turns.contains(turn_id->get_ref<const std::string&>())) continue;
        std::size_t score = 0;
        if (ranked.size() >= 2 && !query_words.empty()) {
            const auto request_words = words(entry->at("request").get_ref<const std::string&>());
            const auto response_words = words(entry->at("response").get_ref<const std::string&>());
            for (const auto& word : query_words) {
                if (request_words.contains(word)) score += 2;
                if (response_words.contains(word)) ++score;
            }
        }
        ranked.push_back({&*entry, score});
    }
    const auto recent = std::min<std::size_t>(2, ranked.size());
    std::stable_sort(ranked.begin() + recent, ranked.end(), [](const Candidate& left, const Candidate& right) {
        return left.score > right.score;
    });
    std::string selected = "[";
    std::size_t count = 0;
    for (std::size_t index = 0; index < ranked.size() && count < 12; ++index) {
        const auto overhead = 1 + (count != 0);
        if (selected.size() + overhead >= byte_limit) break;
        const auto& [entry, score] = ranked[index];
        const auto available = byte_limit - selected.size() - overhead;
        auto turn = Json{{"request", entry->at("request")}, {"response", entry->at("response")}};
        const auto time = entry->find("time");
        if (time != entry->end() && time->is_number_integer()) turn["time"] = *time;
        auto packed = serialize(turn);
        if (index < recent && index + 1 < ranked.size()) {
            const auto share = std::max<std::size_t>(96, byte_limit / (index == 0 ? 2 : 4));
            packed = pack_turn(std::move(turn), std::min(available, share));
        } else if (packed.size() > available) {
            if (index >= recent && score == 0) continue;
            packed = pack_turn(std::move(turn), available);
        }
        if (packed.empty()) continue;
        if (count++ != 0) selected += ',';
        selected += packed;
    }
    return selected + ']';
}

void HistoryStore::record(const std::string& task, const std::string& response, std::string_view turn_id) {
    if (!enabled_ || task.empty()) return;
    try {
        const auto now = std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        const auto finishing = !turn_id.empty() && !response.empty();
        auto entry = Json{{"time", now}, {"request", finishing ? std::string{} : excerpt(redact(task), request_limit)},
                          {"response", excerpt(redact(response), response_limit)}};
        if (!turn_id.empty()) entry["id"] = turn_id;
        std::lock_guard lock(mutex_);
        update_entries(entries_, entry, turn_id);
        fs::create_directories(path_.parent_path());
        const HistoryLock file_lock(path_);
        auto disk = load_entries(path_);
        if (update_entries(disk, entry, turn_id)) {
            save_entries(path_, disk);
            entries_ = std::move(disk);
        }
    } catch (...) {
        // History is optional and must never fail an otherwise valid task.
    }
}
