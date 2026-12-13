#include "command.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <condition_variable>
#include <deque>
#include <list>
#include <mutex>
#include <thread>
#include <vector>

namespace {
class Handle {
public:
    explicit Handle(HANDLE value = nullptr) : value_(value) {}
    ~Handle() { reset(); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    operator HANDLE() const { return value_; }
    void reset(HANDLE value = nullptr) {
        if (value_ && value_ != INVALID_HANDLE_VALUE) CloseHandle(value_);
        value_ = value;
    }
private:
    HANDLE value_;
};

struct Attributes {
    ~Attributes() {
        if (list) DeleteProcThreadAttributeList(list);
    }
    std::vector<std::byte> storage;
    LPPROC_THREAD_ATTRIBUTE_LIST list = nullptr;
};

[[noreturn]] void fail(const char* message) {
    throw std::runtime_error(std::string(message) + " (" + std::to_string(GetLastError()) + ")");
}

std::string output_text(std::string_view bytes) {
    if (bytes.empty()) return {};
    const auto size = static_cast<int>(bytes.size());
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes.data(), size, nullptr, 0) > 0) {
        return std::string(bytes);
    }
    const auto length = MultiByteToWideChar(GetOEMCP(), 0, bytes.data(), size, nullptr, 0);
    if (!length) return {};
    std::wstring text(length, L'\0');
    MultiByteToWideChar(GetOEMCP(), 0, bytes.data(), size, text.data(), length);
    return utf8(text);
}

class CommandProcess {
public:
    CommandProcess(const std::filesystem::path& root, const std::string& command, const CommandService::Active& active);
    std::optional<Json> poll(const CommandService::Output& emit);
private:
    DWORD available() const;
    void consume(std::string_view bytes, const CommandService::Output& emit);
    void stream(std::string_view bytes, const CommandService::Output& emit);

    Handle reader_, child_, job_;
    std::string pending_, result_;
    bool truncated_ = false;
};

CommandProcess::CommandProcess(const std::filesystem::path& root, const std::string& command,
                               const CommandService::Active& active) {
    if (command.empty() || command.find('\0') != std::string::npos) {
        throw std::runtime_error("cmd requires a nonempty command");
    }
    std::array<wchar_t, MAX_PATH> system{};
    const auto length = GetSystemDirectoryW(system.data(), static_cast<UINT>(system.size()));
    if (!length || length >= system.size()) fail("Find Windows cmd.exe");
    const auto executable = std::filesystem::path(system.data()) / L"cmd.exe";
    auto line = L"cmd.exe /D /S /C \"" + wide(command) + L"\"";
    if (line.size() > 8191) throw std::runtime_error("Command exceeds the cmd.exe length limit");

    SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
    HANDLE read_end = nullptr;
    HANDLE write_end = nullptr;
    if (!CreatePipe(&read_end, &write_end, &inherit, 0)) fail("Create command output pipe");
    reader_.reset(read_end);
    Handle writer(write_end);
    if (!SetHandleInformation(reader_, HANDLE_FLAG_INHERIT, 0)) fail("Protect command pipe");
    Handle input(CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit,
                             OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (input == INVALID_HANDLE_VALUE) fail("Open command input");

    Attributes attributes;
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
    attributes.storage.resize(size);
    auto* list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributes.storage.data());
    if (!InitializeProcThreadAttributeList(list, 1, 0, &size)) fail("Initialize command process attributes");
    attributes.list = list;
    HANDLE handles[] = {writer, input};
    if (!UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, handles,
                                   sizeof(handles), nullptr, nullptr)) fail("Set inherited command handles");

    job_.reset(CreateJobObjectW(nullptr, nullptr));
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!job_ || !SetInformationJobObject(job_, JobObjectExtendedLimitInformation, &limits, sizeof(limits)))
        fail("Create command process job");

    STARTUPINFOEXW start{};
    start.StartupInfo.cb = sizeof(start);
    start.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    start.StartupInfo.hStdInput = input;
    start.StartupInfo.hStdOutput = writer;
    start.StartupInfo.hStdError = writer;
    start.lpAttributeList = list;
    PROCESS_INFORMATION process{};
    if (!active()) throw std::runtime_error("Command cancelled");
    if (!CreateProcessW(executable.c_str(), line.data(), nullptr, nullptr, TRUE,
          EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW | CREATE_SUSPENDED,
          nullptr, root.c_str(), &start.StartupInfo, &process)) fail("Start command");
    child_.reset(process.hProcess);
    Handle thread(process.hThread);
    if (!AssignProcessToJobObject(job_, child_)) {
        const auto error = GetLastError();
        TerminateProcess(child_, 1);
        SetLastError(error);
        fail("Attach command process job");
    }
    if (ResumeThread(thread) == static_cast<DWORD>(-1)) fail("Resume command");
    writer.reset();
}

void CommandProcess::stream(std::string_view bytes, const CommandService::Output& emit) {
    auto text = output_text(bytes);
    if (!text.empty()) emit(text);
    constexpr std::size_t limit = 48000;
    if (text.size() > limit - result_.size()) truncated_ = true;
    auto length = std::min(text.size(), limit - result_.size());
    while (length && length < text.size() && (static_cast<unsigned char>(text[length]) & 0xc0) == 0x80) --length;
    result_.append(text, 0, length);
}

void CommandProcess::consume(std::string_view bytes, const CommandService::Output& emit) {
    pending_.append(bytes);
    const auto end = complete_utf8_prefix(pending_);
    if (end) {
        stream(std::string_view(pending_).substr(0, end), emit);
        pending_.erase(0, end);
    }
}

DWORD CommandProcess::available() const {
    DWORD count = 0;
    if (!PeekNamedPipe(reader_, nullptr, 0, nullptr, &count, nullptr) && GetLastError() != ERROR_BROKEN_PIPE)
        fail("Read command output");
    return count;
}

std::optional<Json> CommandProcess::poll(const CommandService::Output& emit) {
    std::array<char, 4096> buffer{};
    // Drain only buffered bytes, and give other processes a turn even if this one is noisy.
    for (int chunk = 0; chunk < 4; ++chunk) {
        const auto waiting = available();
        if (!waiting) break;
        DWORD read = 0;
        if (!ReadFile(reader_, buffer.data(), std::min<DWORD>(waiting, static_cast<DWORD>(buffer.size())),
                      &read, nullptr)) fail("Read command output");
        consume(std::string_view(buffer.data(), read), emit);
    }

    const auto status = WaitForSingleObject(child_, 0);
    if (status == WAIT_FAILED) fail("Check command process");
    if (status != WAIT_OBJECT_0 || available()) return {};
    if (!pending_.empty()) stream(pending_, emit);
    DWORD code = 0;
    if (!GetExitCodeProcess(child_, &code)) fail("Read command exit status");
    return Json{{"exit_code", code}, {"output", std::move(result_)}, {"truncated", truncated_}};
}
} // namespace

struct CommandService::State {
    struct Request {
        std::string command;
        Active active;
        Output output;
        Completion completed;
    };
    struct Job {
        Request request;
        std::unique_ptr<CommandProcess> process;
    };

    explicit State(std::filesystem::path workspace)
        : root(std::move(workspace)), worker([this] { run(); }) {}

    void run() {
        constexpr std::size_t concurrent_limit = 16;
        std::list<Job> jobs;
        for (;;) {
            std::deque<Request> batch;
            {
                std::unique_lock lock(mutex);
                const auto ready = [&] { return closed || (!pending.empty() && jobs.size() < concurrent_limit); };
                if (jobs.empty()) wake.wait(lock, ready);
                else wake.wait_for(lock, std::chrono::milliseconds(15), ready);
                if (closed) return;
                while (!pending.empty() && jobs.size() + batch.size() < concurrent_limit) {
                    batch.push_back(std::move(pending.front()));
                    pending.pop_front();
                }
            }
            for (auto& request : batch) {
                std::unique_ptr<CommandProcess> process;
                try {
                    process = std::make_unique<CommandProcess>(root, request.command, request.active);
                } catch (const std::exception& error) {
                    request.completed(std::nullopt, error.what());
                    continue;
                }
                jobs.push_back({std::move(request), std::move(process)});
            }
            for (auto job = jobs.begin(); job != jobs.end();) {
                std::optional<Json> result;
                std::string error;
                try {
                    if (!job->request.active()) throw std::runtime_error("Command cancelled");
                    result = job->process->poll(job->request.output);
                } catch (const std::exception& failure) {
                    error = failure.what();
                }
                if (!result && error.empty()) {
                    ++job;
                    continue;
                }
                auto completed = std::move(job->request.completed);
                job = jobs.erase(job);
                completed(std::move(result), std::move(error));
            }
        }
    }

    std::filesystem::path root;
    std::mutex mutex;
    std::condition_variable wake;
    std::deque<Request> pending;
    bool closed = false;
    std::thread worker;
};

CommandService::CommandService(std::filesystem::path root)
    : state_(std::make_unique<State>(std::move(root))) {}

CommandService::~CommandService() { close(); }

bool CommandService::submit(std::string command, Active active, Output output, Completion completed) {
    auto& state = *state_;
    {
        std::lock_guard lock(state.mutex);
        if (state.closed || state.pending.size() >= 128) return false;
        state.pending.push_back({std::move(command), std::move(active), std::move(output), std::move(completed)});
    }
    state.wake.notify_one();
    return true;
}

void CommandService::close() {
    auto& state = *state_;
    {
        std::lock_guard lock(state.mutex);
        state.closed = true;
        state.pending.clear();
    }
    state.wake.notify_all();
    if (state.worker.joinable()) state.worker.join();
}
