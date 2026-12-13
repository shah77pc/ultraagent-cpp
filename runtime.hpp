#pragma once
#include "browser.hpp"
#include "client_event.hpp"
#include "command.hpp"
#include "history.hpp"
#include "workspace.hpp"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <map>
#include <set>
#include <thread>

using Clock = std::chrono::steady_clock;

class WorkerPool {
public:
    explicit WorkerPool(unsigned count);
    ~WorkerPool();
    bool submit(std::function<void()> work);
    void close();
private:
    std::mutex mutex_;
    std::condition_variable wake_;
    std::deque<std::function<void()>> queue_;
    bool closed_ = false;
    std::vector<std::thread> threads_;
};

class Head;

class Runtime {
public:
    Runtime(std::filesystem::path workspace, std::string model, bool tools, bool persistent_history = true,
            std::shared_ptr<const LocalSampleEndpoint> sample_endpoint = {}, std::string system_prompt = {});
    ~Runtime();
    std::string spawn(const std::string& parent, std::string initial = {});
    void submit(const std::string& agent, std::string task);
    void cancel(const std::string& agent);
    void set_active(const std::string& id, bool active);
    void finish(const std::string& id, const std::string& parent, const std::string& status, const std::string& text, const std::string& task);
    Json roster();
    Json edit_status();
    bool idle();
    void emit(std::string kind, std::string agent, std::string text, std::string channel = {}, std::string task = {});
    std::vector<Event> take_events();
    std::optional<Json> tool(const std::string& agent, const std::string& name, const Json& args,
                             const std::function<bool()>& active, const std::function<bool()>& commit);

    Workspace workspace;
    HistoryStore history;
    Browser browser;
    CommandService commands;
    WorkerPool model_pool{8};
    WorkerPool tool_pool{8};
    std::string model;
    bool tools;
    const std::shared_ptr<const LocalSampleEndpoint> sample;
    const std::string instructions;
private:
    void publish_roster();
    void publish_edits(const Json& status);

    std::mutex mutex_;
    std::map<std::string, std::shared_ptr<Head>> heads_;
    std::set<std::string> active_;
    std::map<std::string, Json> results_;
    std::map<std::string, Json> edits_;
    std::deque<Event> events_;
    std::uint64_t version_ = 0;
    std::uint64_t next_agent_ = 0;
    bool closing_ = false;
};

class Head : public std::enable_shared_from_this<Head> {
public:
    Head(Runtime& runtime, std::string id, std::string parent)
        : runtime_(runtime), id_(std::move(id)), parent_(std::move(parent)) {}
    ~Head();
    void start();
    void stop();
    void post(std::function<void()> work);
    void submit(std::string task);
    void receive(std::string from, std::string text);
    void cancel();
    bool working() const { return outstanding_.load() > 0; }
    void observe_roster(Json roster);
    void observe_edits(Json status);
private:
    struct Control {
        std::atomic_int state = 0;
        bool active() const { return state.load() != 2; }
        bool commit() {
            int expected = 0;
            return state.compare_exchange_strong(expected, 1) || expected == 1;
        }
        bool cancel() {
            int expected = 0;
            return state.compare_exchange_strong(expected, 2);
        }
    };
    struct Call {
        std::string name;
        Json args;
        std::shared_ptr<Control> control = std::make_shared<Control>();
        Clock::time_point deadline;
        Clock::time_point retry;
        bool running = false;
        bool activity_announced = false;
        bool waiting_announced = false;
        std::vector<std::pair<std::string, std::string>> dependencies{};
    };
    struct Draft {
        std::string label;
        std::string name;
        std::string arguments;
        std::string target;
        bool escaped = false;
        bool received = false;
        bool bound = false;
    };
    struct Run {
        std::string id;
        std::string label;
        std::string task;
        std::string response;
        std::string text;
        std::size_t step = 0;
        std::size_t response_start = 0;
        std::size_t inbox_version = 0;
        bool cancelled = false;
        Clock::time_point deadline;
        std::shared_ptr<ModelSession> model;
        std::stop_source model_stop;
        std::map<std::string, Call> calls;
        std::map<std::string, Draft> drafts;
        std::set<std::string> summary_parts;
        std::vector<std::string> order;
        std::map<std::string, std::string> call_ids;
        std::map<std::string, std::vector<std::string>> tags;
        std::map<std::string, std::vector<std::string>> tool_names;
        std::map<std::string, std::string> outcomes;
        std::map<std::string, Json> results;
    };
    struct Turn {
        std::string id;
        Json messages;
        std::size_t bytes;
    };

    void loop();
    void tick(Run& run);
    void start_tasks();
    void with_run(const std::string& id, const std::function<void(Run&)>& action);
    void request(Run& run, Json input = Json::array());
    void on_model(Run& run, const Json& event);
    void preview_arguments(Run& run, const Json& event);
    static std::string resolve_dependency(const Run& run, const std::string& label);
    void dispatch(Run& run, const std::string& id, Call& call);
    void complete_call(Run& run, const std::string& id, std::string status, Json result);
    void advance(Run& run);
    void finish(Run& run, std::string status, std::string text);
    std::string add_context(const Run& run, Json& input) const;
    std::string awareness(const Run& current) const;
    Json recent_messages() const;

    Runtime& runtime_;
    const std::string id_;
    const std::string parent_;
    std::mutex mutex_;
    std::condition_variable wake_;
    std::deque<std::function<void()>> events_;
    bool stopping_ = false;
    std::jthread thread_;
    std::deque<std::string> tasks_;
    std::deque<Turn> recent_;
    std::deque<std::string> inbox_;
    std::size_t inbox_version_ = 0;
    std::map<std::string, Json> memory_;
    std::map<std::string, Json> edits_;
    Json roster_ = Json::object();
    std::atomic_size_t outstanding_ = 0;
    std::size_t sequence_ = 0;
    std::map<std::string, Run> runs_;
};
