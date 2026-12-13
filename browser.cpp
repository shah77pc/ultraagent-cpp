#include "browser.hpp"

#include <chrono>
#include <fstream>
#include <thread>

namespace fs = std::filesystem;
using namespace std::chrono_literals;

namespace {
fs::path executable() {
    const auto configured = environment(L"ULTRAAGENT_BROWSER");
    if (!configured.empty() && fs::is_regular_file(configured)) return fs::absolute(configured);
    for (const auto* variable : {L"ProgramFiles", L"ProgramFiles(x86)", L"LocalAppData"}) {
        const auto home = environment(variable);
        if (home.empty()) continue;
        for (const auto* relative : {L"Google\\Chrome\\Application\\chrome.exe",
                                     L"Microsoft\\Edge\\Application\\msedge.exe"}) {
            const auto path = fs::path(home) / relative;
            if (fs::is_regular_file(path)) return path;
        }
    }
    throw std::runtime_error("Install Chrome or Edge, or set ULTRAAGENT_BROWSER");
}
}

Json Browser::Channel::command(const std::string& method, Json params) {
    ++id;
    socket.send({{"id", id}, {"method", method}, {"params", std::move(params)}});
    for (;;) {
        const auto event = socket.receive();
        if (event.value("id", 0) != id) continue;
        if (event.contains("error")) {
            throw std::runtime_error("Browser " + method + ": " + event.at("error").value("message", "failed"));
        }
        return event.at("result");
    }
}

Browser::~Browser() {
    if (job_) CloseHandle(job_);
    if (process_) {
        WaitForSingleObject(process_, 4000);
        CloseHandle(process_);
    }
    if (!profile_.empty() && profile_.parent_path() == fs::temp_directory_path() &&
        profile_.filename().wstring().starts_with(L"ultraagent-browser-")) {
        std::error_code ignored;
        fs::remove_all(profile_, ignored);
    }
}

void Browser::start() {
    if (port_) return;
    if (process_) throw std::runtime_error("The browser could not start");
    const auto browser = executable();
    profile_ = fs::temp_directory_path() / wide("ultraagent-browser-" + new_id());
    fs::create_directory(profile_);
    std::wstring command = L"\"" + browser.wstring() + L"\" --headless=new --disable-gpu "
        L"--no-first-run --no-default-browser-check "
        L"--remote-debugging-address=127.0.0.1 --remote-debugging-port=0 \"--user-data-dir=" +
        profile_.wstring() + L"\" about:blank";
    job_ = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!job_ || !SetInformationJobObject(job_, JobObjectExtendedLimitInformation, &limits, sizeof(limits))) {
        throw std::runtime_error("Could not isolate the browser process");
    }
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(browser.c_str(), command.data(), nullptr, nullptr, FALSE,
                        CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr, nullptr, &startup, &process)) {
        throw std::runtime_error("Could not launch the browser");
    }
    process_ = process.hProcess;
    if (!AssignProcessToJobObject(job_, process_)) {
        TerminateProcess(process_, 1);
        CloseHandle(process.hThread);
        throw std::runtime_error("Could not attach the browser process");
    }
    if (ResumeThread(process.hThread) == DWORD(-1)) {
        TerminateProcess(process_, 1);
        CloseHandle(process.hThread);
        throw std::runtime_error("Could not resume the browser process");
    }
    CloseHandle(process.hThread);
    for (auto attempt = 0; attempt < 100; ++attempt) {
        std::ifstream file(profile_ / "DevToolsActivePort");
        unsigned int port = 0;
        std::string endpoint;
        if ((file >> port >> endpoint) && port < 65536 && endpoint.starts_with("/devtools/browser/")) {
            controller_.socket.connect(L"127.0.0.1", static_cast<INTERNET_PORT>(port), wide(endpoint), false);
            port_ = static_cast<INTERNET_PORT>(port);
            return;
        }
        std::this_thread::sleep_for(100ms);
    }
    throw std::runtime_error("Browser DevTools did not start");
}

std::optional<Json> Browser::run(const std::string& agent, const Json& args,
                                 const std::function<bool()>& active) {
    std::shared_ptr<Tab> tab;
    auto id = args.value("tab", "");
    const auto action = args.at("action").get<std::string>();
    if (action != "open" && action != "read") throw std::runtime_error("Use browser action open or read");
    const auto url = args.value("url", "");
    if (action == "open" && !url.starts_with("https://") && !url.starts_with("http://")) {
        throw std::runtime_error("Browser open requires an HTTP or HTTPS URL");
    }

    {
        std::unique_lock lock(mutex_, std::try_to_lock);
        if (!lock.owns_lock()) return {};
        if (!active()) throw std::runtime_error("Call is no longer active");
        if (id.empty()) {
            if (action != "open") throw std::runtime_error("Browser read requires a tab ID");
            if (tabs_.size() >= 16) throw std::runtime_error("Browser tab limit reached");
            start();
            id = controller_.command("Target.createTarget", {{"url", "about:blank"}}).at("targetId");
            tab = std::make_shared<Tab>();
            tab->owner = agent;
            tab->channel.socket.connect(L"127.0.0.1", port_, wide("/devtools/page/" + id), false);
            tabs_.emplace(id, tab);
        } else {
            const auto position = tabs_.find(id);
            if (position == tabs_.end() || position->second->owner != agent)
                throw std::runtime_error("Unknown tab for this agent");
            tab = position->second;
        }
    }

    std::unique_lock lock(tab->mutex, std::try_to_lock);
    if (!lock.owns_lock()) return {};
    if (!active()) throw std::runtime_error("Call is no longer active");
    if (action == "open") {
        const auto navigation = tab->channel.command("Page.navigate", {{"url", url}});
        if (navigation.contains("errorText")) throw std::runtime_error(navigation.at("errorText").get<std::string>());
    }
    for (auto attempt = 0; active() && attempt < 60; ++attempt) {
        try {
            const auto response = tab->channel.command("Runtime.evaluate", {
                {"expression", "({url:location.href,title:document.title,ready:document.readyState,"
                    "text:document.body?.innerText.slice(0,20000)??''})"}, {"returnByValue", true}
            });
            const auto page = response.at("result").value("value", Json::object());
            if (page.value("ready", "") != "loading" && page.value("url", "about:blank") != "about:blank") {
                return Json{{"tab", id}, {"url", page.at("url")}, {"title", page.at("title")}, {"text", page.at("text")}};
            }
        } catch (const std::exception&) {
            if (attempt == 59) throw;
        }
        std::this_thread::sleep_for(100ms);
    }
    throw std::runtime_error("Browser page did not become ready");
}
