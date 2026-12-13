#pragma once
#include "transport.hpp"

#include <chrono>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <vector>

class Workspace {
public:
    using Change = std::function<void(const Json&)>;
    explicit Workspace(std::filesystem::path root, Change change);

    std::optional<Json> execute(const std::string& agent, const std::string& name, const Json& args,
                                const std::function<bool()>& active, const std::function<bool()>& permit);
    void release_agent(const std::string& agent);
    void expire();
    const std::filesystem::path& root() const { return root_; }
private:
    using Clock = std::chrono::steady_clock;
    struct Lease {
        std::string id;
        std::string owner;
        std::size_t first;
        std::size_t end;
        Clock::time_point expires;
        bool exclusive = false;
    };
    struct File {
        std::filesystem::path path;
        std::optional<std::string> content;
        bool staged_creation = false;
        std::uint64_t revision = 0;
        std::vector<Lease> leases;
        std::mutex mutex;
    };

    std::filesystem::path root_;
    Change change_;
    std::mutex mutex_;
    std::map<std::wstring, std::shared_ptr<File>> files_;

    std::shared_ptr<File> resolve(const std::string& path);
    std::vector<std::shared_ptr<File>> files();
    void publish(const File& file);
    void refresh(File& file);
    void expire(File& file);
    void commit(File& file, std::string bytes);
    static bool overlaps(std::size_t first, std::size_t end, const Lease& other);
    std::optional<Json> edit_ranges(File& file, const Json& args, const std::function<bool()>& active,
                                    const std::function<bool()>& permit);
};
