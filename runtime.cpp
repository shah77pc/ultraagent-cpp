#include "runtime.hpp"

#include <algorithm>
#include <cctype>
#include <ranges>

using namespace std::chrono_literals;

namespace {
constexpr auto model_attempt_timeout = 180s;

constexpr std::size_t recent_context_bytes = 48 * 1024;
constexpr std::size_t recent_message_bytes = 24 * 1024 - 2;
constexpr std::size_t retained_turns = 12;

Json schema(const std::string& type) {
    return {{"type", type}};
}

Json definition(const std::string& name, const std::string& description, Json fields, Json required) {
    fields["tag"] = schema("string");
    fields["after"] = {{"type", "array"}, {"items", schema("string")}};
    return {{"type", "function"}, {"name", name}, {"description", description}, {"strict", false},
            {"parameters", {{"type", "object"}, {"additionalProperties", false},
                            {"properties", fields}, {"required", required}}}};
}

const Json& definitions() {
    static const auto string = schema("string");
    static const auto integer = schema("integer");
    static const Json range_edit = {
        {"type", "object"}, {"additionalProperties", false},
        {"properties", {{"first", integer}, {"last", integer}, {"content", string}}},
        {"required", Json::array({"first", "last", "content"})}
    };
    static const Json tools = Json::array({
        definition("read_file", "Read numbered lines and their current revision.",
                   {{"path", string}, {"first", integer}, {"last", integer}}, Json::array({"path"})),
        definition("edit_ranges", "Apply 1 to 128 edits to one file in a single atomic write. "
                   "Use the revision from read_file and 1-based inclusive ranges from that same revision. "
                   "Use last = first - 1 to insert before first, or empty content to delete. "
                   "Preserve line endings and end replacement content with a newline before existing lines. "
                   "Use this for targeted edits; use edit sessions for streaming large changes.",
                   {{"path", string}, {"revision", integer}, {"edits", {{"type", "array"}, {"items", range_edit}}}},
                   Json::array({"path", "revision", "edits"})),
        definition("begin_edit", "Begin a shared edit session. Mode is whole, range, or cursor. Whole mode is exclusive; disjoint range and cursor sessions may coexist.",
                   {{"path", string}, {"revision", integer},
                    {"mode", {{"type", "string"}, {"enum", Json::array({"whole", "range", "cursor"})}}},
                    {"first", integer}, {"last", integer}, {"line", integer}},
                   Json::array({"path", "revision", "mode"})),
        definition("write_chunk", "Atomically write one chunk in an edit session. The first range chunk replaces its range; later chunks append at its cursor. Non-final chunks must end with a newline.",
                   {{"path", string}, {"lease", string}, {"content", string}, {"finish", schema("boolean")}},
                   Json::array({"path", "lease", "content", "finish"})),
        definition("commit_edit", "Finish an edit session and release its reservation without writing another chunk.",
                   {{"path", string}, {"lease", string}}, Json::array({"path", "lease"})),
        definition("abort_edit", "Release an edit session. Already committed chunks remain on disk.",
                   {{"path", string}, {"lease", string}}, Json::array({"path", "lease"})),
        definition("delete_lines", "Delete reserved lines by lease, or atomically claim and delete an inclusive line range at a revision.",
                   {{"path", string}, {"revision", integer}, {"first", integer}, {"last", integer}, {"lease", string}},
                   Json::array({"path"})),
        definition("browser", "Open a URL or read the current visible text of a tab. Open returns its tab ID.",
                   {{"action", {{"type", "string"}, {"enum", Json::array({"open", "read"})}}},
                    {"url", string}, {"tab", string}}, Json::array({"action"})),
        definition("send_message", "Queue a message for one agent, or use all to broadcast to the active roster.",
                   {{"to", string}, {"text", string}}, Json::array({"to", "text"})),
        definition("deploy_agent", "Start a new agent with its own context and assignment. Returns its ID when ready.",
                   {{"task", string}}, Json::array({"task"})),
        definition("agent_status", "Check a deployed agent's result immediately. A pending agent can keep working while you "
                   "continue other tasks. Read its completion notice in your coordination context.",
                   {{"agent", string}}, Json::array({"agent"})),
        definition("cmd", "Run a Windows cmd.exe command in the workspace. Output streams live. Use the shared file tools for coordinated edits.",
                   {{"command", string}}, Json::array({"command"})),
        definition("remember", "Save or update a concise fact or decision in your own memory.",
                   {{"key", string}, {"fact", string}, {"source", string}}, Json::array({"key", "fact"}))
    });
    return tools;
}

std::string compact(std::string_view text, std::size_t limit) {
    auto end = std::min(text.size(), limit);
    while (end < text.size() && end > 0 && (static_cast<unsigned char>(text[end]) & 0xc0) == 0x80) --end;
    return std::string(text.substr(0, end));
}

std::string excerpt(std::string_view text, std::size_t limit) {
    if (text.size() <= limit) return std::string(text);
    constexpr std::string_view marker = "\n[Middle of message omitted]\n";
    const auto retained = limit - marker.size();
    auto tail = text.size() - retained / 2;
    while (tail < text.size() && (static_cast<unsigned char>(text[tail]) & 0xc0) == 0x80) ++tail;
    auto result = compact(text, retained - retained / 2);
    return result.append(marker).append(text.substr(tail));
}

Json retained_message(std::string_view role, std::string_view text) {
    // Count encoded bytes so quoted or control-heavy prompts obey the same budget.
    auto limit = recent_message_bytes;
    auto message = model_protocol::text_message(role, excerpt(text, limit));
    while (message.dump(-1, ' ', false, Json::error_handler_t::replace).size() > recent_message_bytes) {
        limit /= 2;
        message = model_protocol::text_message(role, excerpt(text, limit));
    }
    return message;
}

std::string partial_path(std::string_view arguments) {
    const auto key = arguments.find("\"path\"");
    if (key == std::string_view::npos) return {};
    auto cursor = arguments.find_first_not_of(" \t\r\n", key + 6);
    if (cursor == std::string_view::npos || arguments[cursor] != ':') return {};
    const auto start = arguments.find_first_not_of(" \t\r\n", cursor + 1);
    if (start == std::string_view::npos || arguments[start] != '"') return {};
    for (cursor = start + 1; cursor < arguments.size(); ++cursor) {
        if (arguments[cursor] == '\\') ++cursor;
        else if (arguments[cursor] == '"') {
            const auto value = Json::parse(arguments.substr(start, cursor - start + 1), nullptr, false);
            if (value.is_string()) return compact(value.get<std::string>(), 260);
            break;
        }
    }
    return {};
}

std::string tool_target(const Json& args) {
    if (!args.is_object()) return {};
    for (const auto* key : {"path", "command", "url", "tab", "to", "agent", "task", "key"}) {
        const auto item = args.find(key);
        if (item != args.end() && item->is_string()) return compact(item->get_ref<const std::string&>(), 160);
    }
    return {};
}

std::string terminal_text(const Json& response) {
    std::string text;
    for (const auto& item : response.value("output", Json::array())) {
        if (item.value("type", "") != "message") continue;
        for (const auto& part : item.value("content", Json::array())) {
            if (part.value("type", "") == "output_text") text += part.value("text", "");
        }
    }
    return text;
}
}

WorkerPool::WorkerPool(unsigned count) {
    for (unsigned i = 0; i < count; ++i) {
        threads_.emplace_back([this] {
            for (;;) {
                std::function<void()> work;
                {
                    std::unique_lock lock(mutex_);
                    wake_.wait(lock, [this] { return closed_ || !queue_.empty(); });
                    if (closed_) return;
                    work = std::move(queue_.front());
                    queue_.pop_front();
                }
                try {
                    work();
                } catch (...) {
                    // A failed job must not terminate the worker thread or process.
                }
            }
        });
    }
}
WorkerPool::~WorkerPool() { close(); }

bool WorkerPool::submit(std::function<void()> work) {
    {
        std::lock_guard lock(mutex_);
        if (closed_ || queue_.size() >= 128) return false;
        queue_.push_back(std::move(work));
    }
    wake_.notify_one();
    return true;
}

void WorkerPool::close() {
    {
        std::lock_guard lock(mutex_);
        closed_ = true;
        queue_.clear();
    }
    wake_.notify_all();
    for (auto& thread : threads_) {
        if (thread.joinable()) thread.join();
    }
}

Runtime::Runtime(std::filesystem::path root, std::string model_name, bool use_tools, bool persistent_history,
                 std::shared_ptr<const LocalSampleEndpoint> sample_endpoint, std::string system_prompt)
    : workspace(root, [this](const Json& status) { publish_edits(status); }),
      history(std::move(root), persistent_history),
      commands(workspace.root()), model(std::move(model_name)), tools(use_tools && !sample_endpoint),
      sample(std::move(sample_endpoint)), instructions(model_protocol::make_instructions(tools, system_prompt)) {}

Runtime::~Runtime() {
    std::vector<std::shared_ptr<Head>> agents;
    {
        std::lock_guard lock(mutex_);
        closing_ = true;
        for (const auto& [id, head] : heads_) agents.push_back(head);
    }
    for (const auto& agent : agents) agent->stop();
    commands.close();
    tool_pool.close();
    model_pool.close();
}

std::string Runtime::spawn(const std::string& parent, std::string initial) {
    std::lock_guard lock(mutex_);
    if (closing_) throw std::runtime_error("Runtime is stopping");
    if (active_.size() >= 16 || heads_.size() >= 128) throw std::runtime_error("Agent limit reached");
    auto id = "agent-" + std::to_string(++next_agent_);
    auto head = std::make_shared<Head>(*this, id, parent);
    heads_.emplace(id, head);
    for (const auto& [path, status] : edits_) head->observe_edits(status);
    head->start();
    if (!initial.empty()) {
        active_.insert(id);
        publish_roster();
        head->submit(std::move(initial));
    }
    return id;
}

void Runtime::submit(const std::string& agent, std::string task) {
    std::lock_guard lock(mutex_);
    if (active_.insert(agent).second) publish_roster();
    heads_.at(agent)->submit(std::move(task));
}

void Runtime::cancel(const std::string& agent) {
    std::lock_guard lock(mutex_);
    if (const auto head = heads_.find(agent); head != heads_.end()) head->second->cancel();
}

void Runtime::set_active(const std::string& id, bool active) {
    std::lock_guard lock(mutex_);
    if (active ? active_.insert(id).second : active_.erase(id) > 0) publish_roster();
}

void Runtime::finish(const std::string& id, const std::string& parent, const std::string& status,
                     const std::string& text, const std::string& task) {
    {
        std::lock_guard lock(mutex_);
        events_.push_back({status, id, {}, {}, task});
        if (!parent.empty()) {
            results_[id] = {{"agent", id}, {"agent_status", status}, {"text", text}};
            if (const auto head = heads_.find(parent); head != heads_.end()) {
                head->second->receive(id, "Assignment " + status + ": " + compact(text, 2000));
            }
        }
        if (!heads_.at(id)->working() && active_.erase(id)) publish_roster();
    }
    if (!parent.empty()) tool_pool.submit([this, id] { workspace.release_agent(id); });
}

void Runtime::publish_roster() {
    const Json status = {{"version", ++version_}, {"count", active_.size()}, {"agents", active_}};
    for (const auto& [id, head] : heads_) head->observe_roster(status);
    events_.push_back({"roster", {}, status.dump()});
}

void Runtime::publish_edits(const Json& status) {
    std::lock_guard lock(mutex_);
    edits_[status.at("path").get<std::string>()] = status;
    for (const auto& [id, head] : heads_) head->observe_edits(status);
    if (!status.at("ranges").empty()) {
        events_.push_back({"edits", {}, status.dump()});
    }
}

Json Runtime::roster() {
    std::lock_guard lock(mutex_);
    return {{"version", version_}, {"count", active_.size()}, {"agents", active_}};
}

Json Runtime::edit_status() {
    std::lock_guard lock(mutex_);
    auto status = Json::array();
    for (const auto& [path, file] : edits_) {
        if (!file.at("ranges").empty()) status.push_back(file);
    }
    return status;
}

bool Runtime::idle() {
    std::lock_guard lock(mutex_);
    return active_.empty();
}

void Runtime::emit(std::string kind, std::string agent, std::string text, std::string channel, std::string task) {
    Event event{std::move(kind), std::move(agent), std::move(text),
                std::move(channel), std::move(task)};
    std::lock_guard lock(mutex_);
    events_.push_back(std::move(event));
}

std::vector<Event> Runtime::take_events() {
    std::lock_guard lock(mutex_);
    std::vector<Event> events;
    events.reserve(events_.size());
    while (!events_.empty()) {
        events.push_back(std::move(events_.front()));
        events_.pop_front();
    }
    return events;
}

std::optional<Json> Runtime::tool(const std::string& agent, const std::string& name, const Json& args,
                                  const std::function<bool()>& active, const std::function<bool()>& commit) {
    if (!active()) throw std::runtime_error("Call is no longer active");
    if (name == "read_file" || name == "write_file" || name == "edit_ranges" || name == "reserve_edit" ||
        name == "begin_edit" || name == "write_chunk" || name == "commit_edit" || name == "abort_edit" ||
        name == "reserve_cursor" || name == "write_at_cursor" || name == "delete_lines" ||
        name == "edit_file" || name == "release_edit") {
        return workspace.execute(agent, name, args, active, commit);
    }
    if (name == "browser") return browser.run(agent, args, active);
    if (name == "deploy_agent") {
        const auto task = compact(args.at("task").get<std::string>(), 12000);
        if (task.empty()) throw std::runtime_error("A child assignment is required");
        if (!commit()) throw std::runtime_error("Call is no longer active");
        return Json{{"agent", spawn(agent, task)}, {"status", "ready"}};
    }

    if (name == "send_message" || name == "agent_status") {
        std::lock_guard lock(mutex_);
        if (name == "agent_status") {
            const auto target = args.at("agent").get<std::string>();
            if (target == agent || !heads_.contains(target)) throw std::runtime_error("Unknown peer agent");
            const auto result = results_.find(target);
            if (result == results_.end()) return Json{{"agent", target}, {"agent_status", "pending"}};
            return result->second;
        }
        const auto target = args.at("to").get<std::string>();
        const auto text = compact(args.at("text").get<std::string>(), 6000);
        if (!commit()) throw std::runtime_error("Call is no longer active");
        if (target == "all") {
            auto sent = 0;
            for (const auto& receiver : active_) {
                if (receiver != agent) {
                    heads_.at(receiver)->receive(agent, text);
                    ++sent;
                }
            }
            return Json{{"queued", sent}};
        }
        const auto receiver = heads_.find(target);
        if (receiver == heads_.end()) throw std::runtime_error("Unknown recipient");
        receiver->second->receive(agent, text);
        return Json{{"queued", 1}, {"to", target}};
    }
    throw std::runtime_error("Unknown tool: " + name);
}

Head::~Head() { stop(); }

void Head::start() { thread_ = std::jthread([this] { loop(); }); }

void Head::stop() {
    {
        std::lock_guard lock(mutex_);
        stopping_ = true;
        events_.clear();
    }
    wake_.notify_one();
    if (thread_.joinable()) thread_.join();
}

void Head::post(std::function<void()> work) {
    {
        std::lock_guard lock(mutex_);
        if (stopping_) return;
        events_.push_back(std::move(work));
    }
    wake_.notify_one();
}

void Head::submit(std::string task) {
    ++outstanding_;
    post([this, task = std::move(task)] {
        tasks_.push_back(task);
        start_tasks();
    });
}

void Head::receive(std::string from, std::string text) {
    post([this, from = std::move(from), text = std::move(text)] {
        auto entry = from + " -> " + id_ + " | " + text;
        inbox_.push_back(compact(entry, 2500));
        ++inbox_version_;
        if (inbox_.size() > 24) inbox_.pop_front();
        runtime_.emit("message", id_, std::move(entry));
    });
}

void Head::observe_roster(Json roster) {
    post([this, roster = std::move(roster)] { roster_ = roster; });
}

void Head::observe_edits(Json status) {
    post([this, status = std::move(status)] {
        const auto path = status.at("path").get<std::string>();
        if (status.at("ranges").empty()) edits_.erase(path);
        else edits_[path] = status;
    });
}

void Head::cancel() {
    post([this] {
        outstanding_.fetch_sub(tasks_.size());
        tasks_.clear();
        std::vector<std::string> ids;
        for (const auto& [id, run] : runs_) ids.push_back(id);
        for (const auto& id : ids) with_run(id, [this](Run& run) {
            run.cancelled = true;
            std::vector<std::string> cancelled;
            for (const auto& [call_id, call] : run.calls) {
                if (call.control->cancel()) cancelled.push_back(call_id);
            }
            for (const auto& call_id : cancelled) complete_call(run, call_id, "cancelled", Json::object());
            if (run.calls.empty()) finish(run, "cancelled", run.text);
        });
    });
}

void Head::loop() {
    for (;;) {
        std::function<void()> event;
        {
            std::unique_lock lock(mutex_);
            const auto pending = [this] { return stopping_ || !events_.empty(); };
            if (runs_.empty()) wake_.wait(lock, pending);
            else wake_.wait_for(lock, 35ms, pending);
            if (stopping_) {
                for (auto& [id, run] : runs_) {
                    run.model_stop.request_stop();
                    for (const auto& [call_id, call] : run.calls) call.control->cancel();
                }
                return;
            }
            if (!events_.empty()) {
                event = std::move(events_.front());
                events_.pop_front();
            }
        }
        try {
            if (event) event();
            std::vector<std::string> ids;
            for (const auto& [id, run] : runs_) ids.push_back(id);
            for (const auto& id : ids) with_run(id, [this](Run& run) { tick(run); });
            start_tasks();
        } catch (const std::exception& error) {
            runtime_.emit("error", id_, error.what());
        }
    }
}

void Head::with_run(const std::string& id, const std::function<void(Run&)>& action) {
    const auto position = runs_.find(id);
    if (position == runs_.end()) return;
    try {
        action(position->second);
    } catch (const std::exception& error) {
        if (const auto remaining = runs_.find(id); remaining != runs_.end()) {
            runtime_.emit("error", id_, error.what(), {}, remaining->second.label);
            finish(remaining->second, "failed", error.what());
        }
    }
}

void Head::start_tasks() {
    while (!tasks_.empty() && runs_.size() < 4) {
        auto id = new_id();
        auto& run = runs_[id];
        run.id = id;
        run.label = "task-" + std::to_string(++sequence_);
        run.task = std::move(tasks_.front());
        tasks_.pop_front();
        with_run(id, [this](Run& current) {
            auto messages = Json::array({retained_message("user", current.task)});
            const auto bytes = messages.dump(-1, ' ', false, Json::error_handler_t::replace).size();
            recent_.push_back({current.id, std::move(messages), bytes});
            if (recent_.size() > retained_turns) recent_.pop_front();
            if (parent_.empty()) runtime_.history.record(current.task, {}, current.id);
            current.model = std::make_shared<ModelSession>(runtime_.model, runtime_.sample);
            runtime_.emit("start", id_, compact(current.task, 1200), {}, current.label);
            request(current);
        });
    }
}

std::string Head::add_context(const Run& run, Json& input) const {
    std::vector<const Turn*> turns;
    std::set<std::string> excluded{run.id};
    auto budget = recent_context_bytes;
    for (auto it = recent_.rbegin(); it != recent_.rend(); ++it) {
        if (it->id == run.id) continue;
        if (it->bytes > budget) break;
        turns.push_back(&*it);
        excluded.insert(it->id);
        budget -= it->bytes;
    }
    for (auto it = turns.rbegin(); it != turns.rend(); ++it)
        for (const auto& message : (*it)->messages) input.push_back(message);
    input.push_back(model_protocol::text_message("user", run.task));

    // Rank retained facts by matching words from the task and the memory key.
    auto normalize = [](std::string text) {
        std::ranges::transform(text, text.begin(), [](unsigned char ch) {
            return std::isalnum(ch) ? static_cast<char>(std::tolower(ch)) : ' ';
        });
        return text;
    };
    const auto query = normalize(run.task);
    std::multimap<int, const Json*, std::greater<>> ranked;
    for (const auto& [key, memory] : memory_) {
        const auto fact = normalize(key + " " + memory.at("fact").get<std::string>());
        auto score = 0;
        auto word_start = std::size_t{0};
        while (word_start < query.size()) {
            const auto word_end = query.find(' ', word_start);
            const auto word = query.substr(word_start, word_end - word_start);
            if (word.size() > 3 && fact.find(word) != std::string::npos) ++score;
            if (word_end == std::string::npos) break;
            word_start = word_end + 1;
        }
        if (score > 0) ranked.emplace(score, &memory);
    }
    auto facts = Json::array();
    auto fact_budget = 1800u;
    for (const auto& [score, fact] : ranked) {
        const auto size = fact->dump().size();
        if (size > fact_budget) continue;
        facts.push_back(*fact);
        fact_budget -= static_cast<unsigned>(size);
    }
    std::string context = "Current coordination snapshot\n" + awareness(run);
    if (parent_.empty()) {
        const auto history = runtime_.history.recall(run.task, 12000, excluded);
        if (history != "[]") context += "\n\nEarlier workspace conversations\n" + history;
    }
    if (!facts.empty()) context += "\n\nRemembered facts\n" + facts.dump();
    return context;
}

Json Head::recent_messages() const {
    auto messages = Json::array();
    for (auto it = inbox_.rbegin(); it != inbox_.rend() && messages.size() < 6; ++it)
        messages.push_back(compact(*it, 900));
    return messages;
}

std::string Head::awareness(const Run& current) const {
    auto edits = Json::array();
    for (const auto& [path, edit] : edits_) {
        if (edits.size() >= 12) break;
        edits.push_back(edit);
    }
    auto tasks = Json::array();
    for (const auto& [id, other] : runs_) {
        if (id == current.id) continue;
        auto activity = Json::array();
        for (const auto& [call_id, call] : other.calls) {
            auto item = Json{{"tool", call.name}, {"state", call.running ? "running" : "waiting"}};
            if (call.args.contains("path") && call.args.at("path").is_string()) {
                item["path"] = compact(call.args.at("path").get<std::string>(), 260);
            }
            activity.push_back(std::move(item));
            if (activity.size() >= 8) break;
        }
        for (const auto& [item_id, draft] : other.drafts) {
            if (activity.size() >= 8) break;
            if (draft.bound) continue;
            auto item = Json{{"tool", draft.name}, {"state", "preparing arguments"}};
            if (auto path = partial_path(draft.arguments); !path.empty()) item["path"] = std::move(path);
            activity.push_back(std::move(item));
        }
        tasks.push_back({{"task", other.label},
                         {"state", other.cancelled ? "cancelling" : activity.empty() ? "model in progress" : "tool work in progress"},
                         {"activity", std::move(activity)}});
    }
    return Json{{"agent", id_}, {"active_roster", roster_}, {"edit_ranges", edits},
                {"other_active_tasks_of_this_agent", tasks}, {"peer_messages_newest_first", recent_messages()}}
        .dump(-1, ' ', false, Json::error_handler_t::replace);
}

void Head::request(Run& run, Json input) {
    std::string context;
    if (run.step == 0) context = add_context(run, input);
    else if (run.inbox_version != inbox_version_) {
        context = "Peer coordination messages, newest first\n" +
                  recent_messages().dump(-1, ' ', false, Json::error_handler_t::replace);
    }
    run.inbox_version = inbox_version_;
    if (++run.step > 32) throw std::runtime_error("Model step limit reached");
    run.deadline = Clock::now() + model_attempt_timeout;
    run.response_start = run.text.size();
    run.drafts.clear();
    run.summary_parts.clear();
    const auto model = run.model;
    const auto run_id = run.id;
    const auto previous = run.response;
    const auto stop = run.model_stop.get_token();
    const auto self = shared_from_this();
    if (!runtime_.model_pool.submit([self, model, run_id, previous, stop,
                                    context = std::move(context), input = std::move(input)]() mutable {
        try {
            const auto tools = self->runtime_.tools ? definitions() : Json::array();
            model->request(self->runtime_.instructions, context, std::move(input), tools, previous, [&](const Json& event) {
                const auto type = event.value("type", "");                if (type == "model.response_retry" || type == "response.output_text.delta" || type == "response.completed" ||
                    type == "response.reasoning_summary_text.delta" ||
                    type == "response.reasoning_summary_text.done" ||
                    type == "response.function_call_arguments.delta" ||
                    type == "response.function_call_arguments.done" ||
                    ((type == "response.output_item.added" || type == "response.output_item.done") &&
                     event.value("item", Json::object()).value("type", "") == "function_call")) {
                    self->post([self, run_id, event] {
                        self->with_run(run_id, [&](Run& active) { self->on_model(active, event); });
                    });
                }
            }, stop);
        } catch (const std::exception& error) {
            self->post([self, run_id, problem = std::string(error.what())] {
                self->with_run(run_id, [&](Run&) { throw std::runtime_error(problem); });
            });
        }
    })) throw std::runtime_error("Model worker queue is full");
}

void Head::on_model(Run& run, const Json& event) {
    const auto type = event.value("type", "");
    if (type == "model.response_retry") {
        // A response arrived; give the next attempt a fresh response timeout.
        run.deadline = Clock::now() + model_attempt_timeout;
        run.text.resize(run.response_start);
        runtime_.emit("discard_model_stream", id_, "Discarded invalid streamed model output", {}, run.label);
        for (const auto& [id, draft] : run.drafts) {
            if (!draft.bound) runtime_.emit("exit", id_, draft.label + " discarded | Invalid model response", {}, run.label);
        }
        run.drafts.clear();
        runtime_.emit("thinking", id_, "Invalid model response; retrying with context (retry " +
                      std::to_string(event.at("retry").get<Json::number_unsigned_t>()) + ")", {}, run.label);
        return;
    }
    if (type == "response.output_text.delta") {
        const auto delta = event.value("delta", "");
        if (!delta.empty()) {
            run.text += delta;
            runtime_.emit("delta", id_, delta, {}, run.label);
        }
        return;
    }

    const auto publish_summary = [&](const Json& part, const char* field, const std::string& item_id,
                                     std::size_t index, bool append) {
        const auto text = part.find(field);
        if (text == part.end() || !text->is_string() || text->get_ref<const std::string&>().empty()) return;
        auto channel = item_id + ':' + std::to_string(index);
        // The done and completed events can repeat a summary whose deltas were already shown.
        const bool first = run.summary_parts.insert(channel).second;
        if (append || first) runtime_.emit("reasoning_summary", id_, text->get<std::string>(), std::move(channel), run.label);
    };

    if (type == "response.reasoning_summary_text.delta" || type == "response.reasoning_summary_text.done") {
        const auto id = event.find("item_id");
        const auto index = event.find("summary_index");
        if (id != event.end() && id->is_string()) {
            const auto slot = index != event.end() && index->is_number_integer() ? index->get<std::size_t>() : 0;
            const bool delta = type == "response.reasoning_summary_text.delta";
            publish_summary(event, delta ? "delta" : "text", id->get_ref<const std::string&>(), slot, delta);
        }
        return;
    }

    if (type != "response.completed") {
        preview_arguments(run, event);
        return;
    }

    const auto response = event.value("response", Json::object());
    run.response = response.value("id", "");
    const auto output = response.value("output", Json::array());
    for (const auto& item : output) {
        if (item.value("type", "") != "reasoning") continue;
        // Only the provider's display summary is relayed, never the reasoning item itself.
        const auto summary = item.find("summary");
        const auto id = item.find("id");
        if (summary == item.end() || !summary->is_array() || id == item.end() || !id->is_string()) continue;
        for (std::size_t index = 0; index < summary->size(); ++index) {
            const auto& part = (*summary)[index];
            const auto part_type = part.find("type");
            if (part_type != part.end() && *part_type == "summary_text") {
                publish_summary(part, "text", id->get_ref<const std::string&>(), index, false);
            }
        }
    }
    if (run.text.size() == run.response_start) {
        const auto text = terminal_text(response);
        run.text += text;
        if (!text.empty()) runtime_.emit("delta", id_, text, {}, run.label);
    }

    std::map<std::string, std::vector<std::string>> tags;
    std::map<std::string, std::vector<std::string>> names;
    for (const auto& item : output) {
        if (item.value("type", "") != "function_call") continue;
        if (run.calls.size() >= 32) throw std::runtime_error("Tool call batch is too large");
        const auto call_id = item.value("call_id", "");
        if (call_id.empty() || run.call_ids.contains(call_id)) throw std::runtime_error("Invalid tool call ID");
        auto args = Json::parse(item.value("arguments", ""), nullptr, false);
        const auto name = item.value("name", "");
        const auto item_id = item.value("id", "");
        run.call_ids.emplace(call_id, call_id);
        if (!item_id.empty()) run.call_ids.emplace(item_id, call_id);
        names[name].push_back(call_id);
        if (args.is_object() && args.contains("tag") && args.at("tag").is_string()) {
            const auto tag = args.at("tag").get<std::string>();
            if (!tag.empty()) tags[tag].push_back(call_id);
        }

        const auto deadline = Clock::now() + 75s;
        run.order.push_back(call_id);
        run.calls.emplace(call_id, Call{name, std::move(args), std::make_shared<Control>(), deadline, Clock::now()});
        preview_arguments(run, {{"type", "response.output_item.done"}, {"item", item}});
        run.drafts.at(item_id.empty() ? call_id : item_id).bound = true;
        runtime_.emit("tool_ready", id_, name + " [" + call_id + "]",
                      tool_target(run.calls.at(call_id).args), run.label);
    }
    for (auto& [id, draft] : run.drafts) {
        if (!draft.bound) {
            runtime_.emit("exit", id_, draft.label + " failed | No executable call received", {}, run.label);
            draft.bound = true;
        }
    }
    if (run.order.empty()) {
        finish(run, "done", run.text);
        return;
    }
    if (run.response.empty()) throw std::runtime_error("Model returned tools without a continuation ID");
    for (auto& [tag, ids] : tags) run.tags.insert_or_assign(tag, std::move(ids));
    for (auto& [name, ids] : names) run.tool_names.insert_or_assign(name, std::move(ids));
    for (const auto& id : run.order) {
        auto& call = run.calls.at(id);
        try {
            if (!call.args.is_object()) throw std::runtime_error("Tool arguments are invalid");
            auto after = call.args.value("after", Json::array());
            if (after.is_string()) after = Json::array({after});
            for (const auto& label : after.get<std::vector<std::string>>()) {
                auto prerequisite = resolve_dependency(run, label);
                if (prerequisite == id) throw std::runtime_error("Call depends on itself: " + label);
                call.dependencies.emplace_back(label, std::move(prerequisite));
            }
        } catch (const std::exception& error) {
            complete_call(run, id, "failed", {{"error", error.what()}});
        }
    }
}

std::string Head::resolve_dependency(const Run& run, const std::string& label) {
    if (const auto match = run.call_ids.find(label); match != run.call_ids.end()) return match->second;
    const std::vector<std::string>* matches = nullptr;
    if (const auto tag = run.tags.find(label); tag != run.tags.end()) matches = &tag->second;
    else if (const auto name = run.tool_names.find(label); name != run.tool_names.end()) matches = &name->second;
    if (!matches) throw std::runtime_error("Unknown dependency '" + label + "'. Use an explicit tag or call ID.");
    if (matches->size() != 1)
        throw std::runtime_error("Ambiguous dependency '" + label + "'. Use a unique tag or call ID.");
    return matches->front();
}

void Head::dispatch(Run& run, const std::string& id, Call& call) {
    if (call.name == "remember") {
        const auto key = compact(call.args.at("key").get<std::string>(), 100);
        if (key.empty()) throw std::runtime_error("Memory key is empty");
        if (memory_.size() >= 128 && !memory_.contains(key)) memory_.erase(memory_.begin());
        memory_[key] = {{"fact", compact(call.args.at("fact").get<std::string>(), 500)},
                        {"source", compact(call.args.value("source", ""), 350)}};
        complete_call(run, id, "success", {{"remembered", key}});
        return;
    }

    const auto self = shared_from_this();
    const auto run_id = run.id;
    const auto active = [control = call.control] { return control->active(); };
    const auto completed = [self, id, run_id](std::optional<Json> result, std::string error) {
        self->post([self, id, run_id, result = std::move(result), error = std::move(error)]() mutable {
            self->with_run(run_id, [&](Run& current) {
                const auto pending = current.calls.find(id);
                if (pending == current.calls.end()) return;
                if (!error.empty()) self->complete_call(current, id, "failed", {{"error", error}});
                else if (result) {
                    const auto status = pending->second.name == "cmd" && result->value("exit_code", 0u) != 0u
                        ? "failed" : "success";
                    self->complete_call(current, id, status, std::move(*result));
                } else {
                    pending->second.running = false;
                    pending->second.retry = Clock::now() + 125ms;
                    if (!pending->second.waiting_announced) {
                        pending->second.waiting_announced = true;
                        self->runtime_.emit("tool_wait", self->id_, pending->second.name + " [" + id + "]", {}, current.label);
                    }
                }
            });
        });
    };

    if (call.name == "cmd") {
        call.running = runtime_.commands.submit(call.args.at("command").get<std::string>(), active,
            [self, id, run_id](std::string chunk) {
                self->post([self, id, run_id, chunk = std::move(chunk)] {
                    self->with_run(run_id, [&](Run& current) {
                        if (current.calls.contains(id))
                            self->runtime_.emit("tool_delta", self->id_, chunk, "cmd output [" + id + "]", current.label);
                    });
                });
            }, completed);
    } else {
        call.running = runtime_.tool_pool.submit(
            [self, active, control = call.control, completed, name = call.name, args = call.args] {
                try {
                    completed(self->runtime_.tool(self->id_, name, args, active,
                        [control] { return control->commit(); }), {});
                } catch (const std::exception& error) {
                    completed(std::nullopt, error.what());
                }
            });
    }
    if (!call.running) call.retry = Clock::now() + 125ms;
    else if (!call.activity_announced) {
        call.activity_announced = true;
        runtime_.emit("tool_running", id_, call.name + " [" + id + "]", {}, run.label);
    }
}

void Head::complete_call(Run& run, const std::string& id, std::string status, Json result) {
    const auto call = run.calls.find(id);
    if (call == run.calls.end()) return;
    run.outcomes[id] = status;
    result["status"] = status;
    run.results[id] = result;
    const auto label = call->second.name + " [" + id + "]";
    auto shown = result;
    shown.erase("status");
    shown.erase("error");
    if (call->second.name == "cmd") shown.erase("output");
    std::string text;
    for (const auto* key : {"content", "text"}) {
        if (shown.contains(key) && shown.at(key).is_string()) {
            text += shown.at(key).get<std::string>();
            shown.erase(key);
        }
    }
    if (!shown.empty()) {
        auto metadata = shown.dump(2, ' ', false, Json::error_handler_t::replace);
        text = text.empty() ? std::move(metadata) : std::move(metadata) + "\n" + text;
    }
    if (!text.empty()) runtime_.emit("tool_delta", id_, std::move(text), "result " + label, run.label);
    auto details = label + " " + status;
    if (result.contains("error")) details += " | " + compact(result.at("error").get<std::string>(), 240);
    runtime_.emit("exit", id_, details, {}, run.label);
    run.calls.erase(call);
}

void Head::advance(Run& run) {
    auto input = Json::array();
    for (const auto& id : run.order) {
        input.push_back({{"type", "function_call_output"}, {"call_id", id},
                         {"output", run.results.at(id).dump(-1, ' ', false, Json::error_handler_t::replace)}});
    }
    run.order.clear();
    run.results.clear();
    request(run, std::move(input));
}

void Head::tick(Run& run) {
    const auto now = Clock::now();
    if (run.calls.empty()) {
        if (run.cancelled) finish(run, "cancelled", run.text);
        else if (!run.order.empty()) advance(run);
        else if (now >= run.deadline) throw std::runtime_error("Model response timed out");
        return;
    }

    std::vector<std::string> order;
    for (const auto& [id, call] : run.calls) order.push_back(id);
    bool waiting_only = true;
    for (const auto& id : order) {
        auto& call = run.calls.at(id);
        if (now >= call.deadline && call.control->cancel()) {
            complete_call(run, id, "timeout", Json::object());
            waiting_only = false;
            continue;
        }
        if (call.running || run.cancelled) {
            waiting_only = false;
            continue;
        }
        try {
            auto ready = true;
            for (const auto& [label, dependency] : call.dependencies) {
                const auto status = run.outcomes.find(dependency);
                if (status == run.outcomes.end()) ready = false;
                else if (status->second != "success")
                    throw std::runtime_error("Dependency '" + label + "' ended with status " + status->second);
            }
            if (ready) {
                waiting_only = false;
                if (now >= call.retry) dispatch(run, id, call);
            }
        } catch (const std::exception& error) {
            complete_call(run, id, "failed", {{"error", error.what()}});
            waiting_only = false;
        }
    }
    if (waiting_only && !run.calls.empty()) {
        for (const auto& id : order) {
            complete_call(run, id, "failed", {{"error", "Cyclic tool dependency"}});
        }
    }
    if (run.calls.empty()) {
        if (run.cancelled) finish(run, "cancelled", run.text);
        else advance(run);
    }
}

void Head::finish(Run& run, std::string status, std::string text) {
    run.model_stop.request_stop();
    for (const auto& [id, draft] : run.drafts) {
        if (!draft.bound) runtime_.emit("exit", id_, draft.label + " " + status, {}, run.label);
    }
    for (const auto& [id, call] : run.calls) {
        call.control->cancel();
        runtime_.emit("exit", id_, call.name + " [" + id + "] " + status, {}, run.label);
    }
    if (status == "done" && text.size() > run.response_start) {
        const auto reply = text.substr(run.response_start);
        const auto turn = std::ranges::find(recent_, run.id, &Turn::id);
        if (turn != recent_.end()) {
            auto message = retained_message("assistant", reply);
            turn->bytes += message.dump(-1, ' ', false, Json::error_handler_t::replace).size() + 1;
            turn->messages.push_back(std::move(message));
        }
        if (parent_.empty()) runtime_.history.record(run.task, reply, run.id);
    }
    const auto label = run.label;
    const auto id = run.id;
    runs_.erase(id);
    --outstanding_;
    runtime_.finish(id_, parent_, status, text, label);
}

void Head::preview_arguments(Run& run, const Json& event) {
    const auto type = event.value("type", "");
    const auto item = event.value("item", Json::object());
    auto id = event.value("item_id", item.value("id", ""));
    const auto call_id = item.value("call_id", "");
    if (id.empty()) id = call_id;
    if (id.empty()) return;
    auto& draft = run.drafts[id];
    if (draft.label.empty()) {
        draft.name = item.value("name", event.value("name", "tool"));
        draft.label = draft.name + " [" + (call_id.empty() ? id : call_id) + "]";
        runtime_.emit("enter", id_, draft.label, {}, run.label);
    }
    if (type == "response.output_item.added") return;
    const auto delta = type == "response.function_call_arguments.delta";
    if (!delta && draft.received) return;
    const auto bytes = delta ? event.value("delta", "") : event.value("arguments", item.value("arguments", ""));
    if (bytes.empty()) return;
    draft.received = true;
    constexpr std::size_t argument_context_limit = 4096;
    const auto before = draft.arguments.size();
    draft.arguments.append(bytes, 0, argument_context_limit - before);
    if (draft.target.empty() && draft.arguments.size() != before) {
        draft.target = partial_path(draft.arguments);
        if (!draft.target.empty()) runtime_.emit("tool_target", id_, draft.label, draft.target, run.label);
    }
    std::string preview;
    for (const auto character : bytes) {
        if (draft.escaped) {
            if (character == 'n') preview += '\n';
            else if (character == 't') preview += '\t';
            else if (character == 'r') {}
            else if (character == '\\' || character == '"') preview += character;
            else {
                preview += '\\';
                preview += character;
            }
            draft.escaped = false;
        } else if (character == '\\') {
            draft.escaped = true;
        } else {
            preview += character;
        }
    }
    if (!preview.empty()) runtime_.emit("tool_delta", id_, std::move(preview), draft.label, run.label);
}
