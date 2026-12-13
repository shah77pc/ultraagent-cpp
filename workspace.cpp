#include "workspace.hpp"

#include <algorithm>
#include <fstream>
#include <ranges>
#include <stdexcept>

namespace fs = std::filesystem;
using namespace std::chrono_literals;

namespace {
constexpr auto file_limit = 4 * 1024 * 1024;

std::vector<std::string> lines(std::string_view text) {
    std::vector<std::string> result;
    while (!text.empty()) {
        const auto newline = text.find('\n');
        const auto length = newline == std::string_view::npos ? text.size() : newline + 1;
        result.emplace_back(text.substr(0, length));
        text.remove_prefix(length);
    }
    return result;
}

std::string join(const std::vector<std::string>& parts, std::size_t first, std::size_t end) {
    std::string result;
    for (auto i = first; i < end; ++i) result += parts[i];
    return result;
}

std::wstring folded(std::wstring path) {
    if (!path.empty()) CharLowerBuffW(path.data(), static_cast<DWORD>(path.size()));
    return path;
}

std::optional<std::string> load(const fs::path& path) {
    if (!fs::exists(path)) return {};
    if (!fs::is_regular_file(path)) throw std::runtime_error("Expected a regular file");
    if (fs::file_size(path) > file_limit) throw std::runtime_error("File exceeds the 4 MiB text limit");
    std::ifstream file(path, std::ios::binary);
    if (!file) throw std::runtime_error("Could not open file");
    std::string bytes(file_limit + 1, '\0');
    file.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    if (file.bad()) throw std::runtime_error("Could not read file");
    bytes.resize(static_cast<std::size_t>(file.gcount()));
    if (bytes.size() > file_limit) throw std::runtime_error("File exceeds the 4 MiB text limit");
    return bytes;
}
}

Workspace::Workspace(fs::path root, Change change)
    : root_(fs::canonical(root)), change_(std::move(change)) {
    if (!fs::is_directory(root_)) throw std::runtime_error("Workspace must be a directory");
}

std::shared_ptr<Workspace::File> Workspace::resolve(const std::string& name) {
    if (name.empty()) throw std::runtime_error("File path is empty");
    const auto path = fs::weakly_canonical(root_ / fs::path(wide(name)));
    const auto root = folded(root_.wstring());
    const auto key = folded(path.wstring());
    const auto prefix = root.ends_with(L'\\') ? root : root + L"\\";
    if (!key.starts_with(prefix)) throw std::runtime_error("File path is outside the workspace");
    std::lock_guard lock(mutex_);
    auto& entry = files_[key];
    if (!entry) {
        entry = std::make_shared<File>();
        entry->path = path;
    }
    return entry;
}

std::vector<std::shared_ptr<Workspace::File>> Workspace::files() {
    std::lock_guard lock(mutex_);
    std::vector<std::shared_ptr<File>> result;
    for (const auto& [key, file] : files_) result.push_back(file);
    return result;
}

void Workspace::publish(const File& file) {
    auto ranges = Json::array();
    for (const auto& lease : file.leases) {
        ranges.push_back({{"agent", lease.owner}, {"first", lease.first + 1}, {"last", lease.end},
                          {"lease", lease.id}, {"exclusive", lease.exclusive}});
    }
    change_({{"path", utf8(file.path.lexically_relative(root_).wstring())},
             {"revision", file.revision}, {"ranges", ranges}});
}

void Workspace::refresh(File& file) {
    auto content = load(file.path);
    if (file.staged_creation && !content && !file.leases.empty()) return;
    if (!file.revision || content != file.content) {
        file.content = std::move(content);
        file.staged_creation = false;
        ++file.revision;
        file.leases.clear();
        publish(file);
    }
}

void Workspace::expire(File& file) {
    const auto now = Clock::now();
    if (std::erase_if(file.leases, [now](const Lease& lease) { return lease.expires <= now; })) publish(file);
}

void Workspace::expire() {
    for (const auto& file : files()) {
        std::unique_lock lock(file->mutex, std::try_to_lock);
        if (lock.owns_lock()) expire(*file);
    }
}

void Workspace::release_agent(const std::string& agent) {
    for (const auto& file : files()) {
        std::lock_guard lock(file->mutex);
        if (std::erase_if(file->leases, [&](const Lease& lease) { return lease.owner == agent; })) publish(*file);
    }
}

void Workspace::commit(File& file, std::string bytes) {
    if (bytes.size() > file_limit) throw std::runtime_error("Result exceeds the 4 MiB text limit");
    const auto temporary = file.path.parent_path() / wide(".ultraagent-" + new_id() + ".tmp");
    try {
        std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
        output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        output.close();
        if (!output) throw std::runtime_error("Could not stage file contents");
        if (!MoveFileExW(temporary.c_str(), file.path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            throw std::runtime_error("Could not commit file (" + std::to_string(GetLastError()) + ")");
        }
    } catch (...) {
        std::error_code ignored;
        fs::remove(temporary, ignored);
        throw;
    }
    file.content = std::move(bytes);
    file.staged_creation = false;
    ++file.revision;
}

bool Workspace::overlaps(std::size_t first, std::size_t end, const Lease& other) {
    if (other.exclusive) return true;
    if (first == end) return other.first <= first && first <= other.end;
    if (other.first == other.end) return first <= other.first && other.first <= end;
    return first < other.end && other.first < end;
}

std::optional<Json> Workspace::edit_ranges(File& file, const Json& args, const std::function<bool()>& active,
                                          const std::function<bool()>& permit) {
    const auto& revision = args.at("revision");
    if (!revision.is_number_integer() || revision.get<std::uint64_t>() != file.revision)
        throw std::runtime_error("File revision changed. Read the file before trying again.");
    const auto& edits = args.at("edits");
    if (!edits.is_array() || edits.empty() || edits.size() > 128)
        throw std::runtime_error("Supply between 1 and 128 edits");

    struct Edit {
        std::size_t first;
        std::size_t end;
        std::string_view content;
        std::ptrdiff_t line_delta = 0;
    };
    const std::string_view original = *file.content;
    std::vector<Edit> batch;
    batch.reserve(edits.size());
    for (const auto& edit : edits) {
        if (!edit.is_object() || edit.size() != 3 || !edit.contains("first") || !edit.contains("last") ||
            !edit.contains("content") || !edit.at("first").is_number_integer() ||
            !edit.at("last").is_number_integer() || !edit.at("content").is_string())
            throw std::runtime_error("Each edit needs integer first and last lines and text content");
        const auto first = edit.at("first").get<std::uint64_t>();
        const auto last = edit.at("last").get<std::uint64_t>();
        if (first == 0 || last > original.size() || first - 1 > last)
            throw std::runtime_error("Invalid edit range");
        batch.push_back({static_cast<std::size_t>(first - 1), static_cast<std::size_t>(last),
                         edit.at("content").get_ref<const std::string&>()});
    }
    std::stable_sort(batch.begin(), batch.end(), [](const Edit& left, const Edit& right) {
        return left.first != right.first ? left.first < right.first : left.end < right.end;
    });

    // Walk the original file once. Every range refers to that same revision.
    std::string combined;
    combined.reserve(original.size());
    const auto append = [&](std::string_view bytes) {
        if (bytes.size() > file_limit - combined.size()) throw std::runtime_error("Result exceeds the 4 MiB text limit");
        combined.append(bytes);
    };
    std::size_t line = 0;
    std::size_t offset = 0;
    const auto offset_at = [&](std::size_t target) {
        if (target < line) throw std::runtime_error("Batch edit ranges overlap");
        for (; line < target; ++line) {
            if (offset == original.size()) throw std::runtime_error("Edit range extends past the end of the file");
            const auto newline = original.find('\n', offset);
            offset = newline == std::string_view::npos ? original.size() : newline + 1;
        }
        return offset;
    };
    for (auto& edit : batch) {
        const auto preceding = offset;
        const auto begin = offset_at(edit.first);
        const auto end = offset_at(edit.end);
        append(original.substr(preceding, begin - preceding));
        if (!edit.content.empty()) {
            if (end < original.size() && !edit.content.ends_with('\n'))
                throw std::runtime_error("Replacement lines must end with a newline when followed by existing lines");
            if (begin == original.size() && !combined.empty() && !combined.ends_with('\n'))
                throw std::runtime_error("Replace the unterminated last line to append after it");
        }
        append(edit.content);
        const auto new_lines = std::ranges::count(edit.content, '\n') +
                               (!edit.content.empty() && !edit.content.ends_with('\n') ? 1 : 0);
        edit.line_delta = new_lines - static_cast<std::ptrdiff_t>(edit.end - edit.first);
    }
    append(original.substr(offset));

    for (const auto& edit : batch) {
        if (std::ranges::any_of(file.leases, [&](const Lease& lease) { return overlaps(edit.first, edit.end, lease); }))
            return {};
    }
    if (!active() || !permit()) throw std::runtime_error("Call is no longer active");
    if (combined != original) {
        commit(file, std::move(combined));
        for (auto& lease : file.leases) {
            std::ptrdiff_t delta = 0;
            for (const auto& edit : batch) {
                if (edit.end > lease.first) break;
                delta += edit.line_delta;
            }
            lease.first = static_cast<std::size_t>(static_cast<std::ptrdiff_t>(lease.first) + delta);
            lease.end = static_cast<std::size_t>(static_cast<std::ptrdiff_t>(lease.end) + delta);
        }
        publish(file);
    }
    return Json{{"revision", file.revision}, {"applied", batch.size()}};
}

std::optional<Json> Workspace::execute(const std::string& agent, const std::string& name, const Json& args,
                                       const std::function<bool()>& active, const std::function<bool()>& permit) {
    const auto file = resolve(args.at("path").get<std::string>());
    std::unique_lock lock(file->mutex, std::try_to_lock);
    if (!lock.owns_lock()) return {};
    if (!active()) throw std::runtime_error("Call is no longer active");
    refresh(*file);
    expire(*file);
    auto result = Json{{"revision", file->revision}};

    if (name == "write_file") {
        if (!file->leases.empty()) return {};
        if (args.at("revision").get<std::uint64_t>() != file->revision)
            throw std::runtime_error("File revision changed. Read the file before trying again.");
        if (!active()) throw std::runtime_error("Call is no longer active");
        if (!permit()) throw std::runtime_error("Call is no longer active");
        commit(*file, args.at("content").get<std::string>());
        publish(*file);
        return Json{{"revision", file->revision}};
    }

    if (!file->content) {
        if (name == "read_file") return Json{{"exists", false}, {"revision", file->revision}};
        if (name == "begin_edit" && args.value("mode", "") == "whole") {
            file->content = std::string{};
            file->staged_creation = true;
        }
        else throw std::runtime_error("File does not exist");
    }
    if (name == "edit_ranges") return edit_ranges(*file, args, active, permit);
    const auto parts = lines(*file->content);
    if (name == "read_file") {
        const auto start = args.value("first", 1LL);
        
        if (start < 1 || start > static_cast<long long>(parts.size()) + 1)
            throw std::runtime_error("Invalid first line");
        const auto finish = args.value("last", start + 199);
        if (finish < start) throw std::runtime_error("Invalid last line");
        const auto first = static_cast<std::size_t>(start - 1);
        const auto end = std::min(static_cast<std::size_t>(finish), parts.size());
        auto text = join(parts, first, end);
        if (text.size() > 60000) {
            throw std::runtime_error("Read a smaller line range to stay within 60,000 bytes");
        }
        result.update(Json{{"exists", true}, {"first", start}, {"last", end},
                           {"line_count", parts.size()}, {"content", text}});
        return result;
    }

    auto lease = file->leases.end();
    const auto id = args.value("lease", "");
    if (!id.empty()) {
        lease = std::ranges::find_if(file->leases, [&](const Lease& current) {
            return current.id == id && current.owner == agent;
        });
        if (lease == file->leases.end()) throw std::runtime_error("Reservation expired or is no longer valid");
    }

    if (name == "release_edit" || name == "commit_edit" || name == "abort_edit") {
        if (lease == file->leases.end()) throw std::runtime_error("A reservation ID is required");
        file->leases.erase(lease);
        publish(*file);
        return result;
    }

    if (lease == file->leases.end()) {
        if (args.at("revision").get<std::uint64_t>() != file->revision)
            throw std::runtime_error("File revision changed. Read the file before claiming a range.");
        const auto mode = name == "begin_edit" ? args.at("mode").get<std::string>() : std::string{};
        const auto cursor_mode = name == "reserve_cursor" || mode == "cursor";
        const auto whole_mode = mode == "whole";
        if (name == "begin_edit" && mode != "whole" && mode != "range" && mode != "cursor") {
            throw std::runtime_error("Edit mode must be whole, range, or cursor");
        }
        if (whole_mode && !file->leases.empty()) return {};
        const auto start = whole_mode ? 1LL : cursor_mode ? args.at("line").get<long long>()
                                                        : args.at("first").get<long long>();
        const auto finish = whole_mode ? static_cast<long long>(parts.size())
                                       : cursor_mode ? start - 1 : args.at("last").get<long long>();
        if (start < 1 || start > static_cast<long long>(parts.size()) + 1 ||
            finish < start - 1 || finish > static_cast<long long>(parts.size())) {
            throw std::runtime_error("Invalid edit range");
        }
        const auto first = static_cast<std::size_t>(start - 1);
        const auto end = static_cast<std::size_t>(finish);
        if (std::ranges::any_of(file->leases, [&](const Lease& other) { return overlaps(first, end, other); })) return {};
        if (!active()) throw std::runtime_error("Call is no longer active");
        file->leases.push_back({new_id(), agent, first, end, Clock::now() + 90s, whole_mode});
        lease = std::prev(file->leases.end());
        publish(*file);
    }

    if (name == "reserve_edit" || name == "reserve_cursor" || name == "begin_edit") {
        result.update(Json{{"lease", lease->id}, {"first", lease->first + 1}, {"last", lease->end}});
        if (name == "reserve_cursor" || (name == "begin_edit" && args.at("mode") == "cursor")) {
            result["line"] = lease->first + 1;
        }
        if (name == "begin_edit") result["mode"] = args.at("mode");
        return result;
    }

    if (name == "write_at_cursor" || name == "write_chunk") {
        if (name == "write_at_cursor" && lease->first != lease->end) {
            throw std::runtime_error("The lease is not a cursor reservation");
        }
        const auto content = args.at("content").get<std::string>();
        const auto finish = args.at("finish").get<bool>();
        if (!finish && !content.empty() && !content.ends_with('\n')) {
            throw std::runtime_error("A non-final cursor chunk must end with a newline");
        }
        const auto reserved_first = lease->first;
        const auto reserved_end = lease->end;
        auto combined = join(parts, 0, reserved_first) + content + join(parts, reserved_end, parts.size());
        const auto new_count = lines(combined).size();
        const auto delta = static_cast<std::ptrdiff_t>(new_count) - static_cast<std::ptrdiff_t>(parts.size());
        if (!active()) throw std::runtime_error("Call is no longer active");
        if (!permit()) throw std::runtime_error("Call is no longer active");
        commit(*file, std::move(combined));
        for (auto& other : file->leases) {
            if (&other != &*lease && other.first >= reserved_end) {
                other.first = static_cast<std::size_t>(static_cast<std::ptrdiff_t>(other.first) + delta);
                other.end = static_cast<std::size_t>(static_cast<std::ptrdiff_t>(other.end) + delta);
            }
        }
        if (finish) {
            file->leases.erase(lease);
            publish(*file);
            return Json{{"revision", file->revision}, {"finished", true}};
        }
        lease->first = reserved_first + lines(content).size();
        lease->end = lease->first;
        lease->expires = Clock::now() + 90s;
        publish(*file);
        return Json{{"revision", file->revision}, {"lease", lease->id}, {"line", lease->first + 1},
                    {"finished", false}};
    }

    const auto reserved = *lease;
    try {
        const auto replacement = name == "delete_lines" ? std::string{} : args.at("replacement").get<std::string>();
        if (!replacement.empty() && reserved.end < parts.size() && !replacement.ends_with('\n')) {
            throw std::runtime_error("Replacement lines must end with a newline when followed by existing lines");
        }
        if (reserved.first == parts.size() && reserved.end == parts.size() && !parts.empty() &&
            !parts.back().ends_with('\n') && !replacement.empty()) {
            throw std::runtime_error("Reserve the unterminated last line to append after it");
        }
        auto combined = join(parts, 0, reserved.first) + replacement + join(parts, reserved.end, parts.size());
        const auto delta = static_cast<std::ptrdiff_t>(lines(replacement).size()) -
                           static_cast<std::ptrdiff_t>(reserved.end - reserved.first);
        if (!active()) throw std::runtime_error("Call is no longer active");
        if (!permit()) throw std::runtime_error("Call is no longer active");
        commit(*file, std::move(combined));
        file->leases.erase(lease);
        for (auto& other : file->leases) {
            if (other.first >= reserved.end) {
                other.first = static_cast<std::size_t>(static_cast<std::ptrdiff_t>(other.first) + delta);
                other.end = static_cast<std::size_t>(static_cast<std::ptrdiff_t>(other.end) + delta);
            }
        }
    } catch (...) {
        file->leases.erase(lease);
        publish(*file);
        throw;
    }
    publish(*file);
    return Json{{"revision", file->revision}};
}
