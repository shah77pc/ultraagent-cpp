#pragma once
#include <chrono>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

// Thread-safe project blackboard and dependency-aware work queue.
class CollaborationGraph {
public:
    enum class State { ready, running, waiting_for_event, reviewable, integrating, validating, done, failed, cancelled };
    struct Task {
        std::string id, description, owner, blocked_reason;
        State state = State::ready;
        std::set<std::string> required_artifacts, optional, produces;
    };
    struct Artifact {
        std::string id, producer, kind, value, supersedes;
        unsigned version = 1;
        double confidence = 1.0;
        std::chrono::system_clock::time_point published_at;
    };

    void add(Task task) {
        std::lock_guard lock(mutex_);
        if (task.id.empty() || tasks_.contains(task.id)) throw std::invalid_argument("duplicate or empty task id");
        refresh(task);
        tasks_.emplace(task.id, std::move(task));
    }
    std::optional<Task> claim_ready(const std::string& worker) {
        std::lock_guard lock(mutex_);
        for (auto& [id, task] : tasks_) if (task.state == State::ready) {
            task.state = State::running; task.owner = worker; task.blocked_reason.clear(); return task;
        }
        return std::nullopt;
    }
    void wait_for(const std::string& id, std::set<std::string> artifacts) {
        std::lock_guard lock(mutex_); auto& task = tasks_.at(id);
        task.required_artifacts.insert(artifacts.begin(), artifacts.end()); refresh(task);
        if (task.state == State::ready) task.owner.clear(); // release worker when a real dependency remains
    }
    void transition(const std::string& id, State state) {
        std::lock_guard lock(mutex_); auto& task = tasks_.at(id);
        if (terminal(task.state)) throw std::logic_error("terminal task cannot transition");
        task.state = state;
        if (state != State::running) task.owner.clear();
    }
    void publish(Artifact artifact) {
        std::lock_guard lock(mutex_);
        if (artifact.id.empty()) throw std::invalid_argument("empty artifact id");
        auto found = artifacts_.find(artifact.id);
        artifact.version = found == artifacts_.end() ? 1u : found->second.version + 1;
        artifact.published_at = std::chrono::system_clock::now();
        artifacts_[artifact.id] = std::move(artifact);
        for (auto& [id, task] : tasks_) if (task.state == State::waiting_for_event) refresh(task);
    }
    std::optional<Artifact> artifact(const std::string& id) const {
        std::lock_guard lock(mutex_); auto it = artifacts_.find(id);
        return it == artifacts_.end() ? std::nullopt : std::optional<Artifact>(it->second);
    }
    Task task(const std::string& id) const { std::lock_guard lock(mutex_); return tasks_.at(id); }
    std::vector<Task> snapshot() const {
        std::lock_guard lock(mutex_); std::vector<Task> out;
        for (const auto& [id, task] : tasks_) out.push_back(task); return out;
    }
private:
    static bool terminal(State s) { return s == State::done || s == State::failed || s == State::cancelled; }
    void refresh(Task& task) {
        if (terminal(task.state)) return;
        std::vector<std::string> missing;
        for (const auto& id : task.required_artifacts) if (!artifacts_.contains(id)) missing.push_back(id);
        if (missing.empty()) { task.state = State::ready; task.blocked_reason.clear(); }
        else {
            task.state = State::waiting_for_event; task.blocked_reason = "waiting for artifact";
            for (const auto& id : missing) task.blocked_reason += " " + id;
        }
    }
    mutable std::mutex mutex_;
    std::map<std::string, Task> tasks_;
    std::map<std::string, Artifact> artifacts_;
};
