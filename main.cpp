#include "runtime.hpp"
#include "terminal.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <sstream>

namespace fs = std::filesystem;
using namespace std::chrono_literals;

namespace {
void expect(bool condition, const char* description) {
    if (!condition) throw std::runtime_error(description);
}

std::string load_system_prompt(const fs::path& path) {
    constexpr std::size_t max_size = 64 * 1024;
    if (!fs::is_regular_file(path)) throw std::runtime_error("--system-prompt requires a readable file");
    std::ifstream file(path, std::ios::binary);
    if (!file) throw std::runtime_error("Could not open the system prompt file");
    std::string prompt(max_size + 1, '\0');
    file.read(prompt.data(), static_cast<std::streamsize>(prompt.size()));
    if (file.bad() || (file.fail() && !file.eof())) throw std::runtime_error("Could not read the system prompt file");
    prompt.resize(static_cast<std::size_t>(file.gcount()));
    if (prompt.size() > max_size) throw std::runtime_error("The system prompt file exceeds 64 KiB");
    if (prompt.starts_with("\xef\xbb\xbf")) prompt.erase(0, 3);
    if (prompt.find_first_not_of(" \t\r\n\v\f") == std::string::npos) {
        throw std::runtime_error("The system prompt file is empty");
    }
    if (prompt.find('\0') != std::string::npos) throw std::runtime_error("The system prompt file contains a NUL byte");
    static_cast<void>(wide(prompt));
    return prompt;
}

void test_client_events(Runtime& runtime) {
    const std::string summary = "caf\xc3\xa9\n";
    const std::string target = "caf\xc3\xa9.txt";
    const std::string arguments = "{\"path\":\"" + target + "\"}";
    runtime.emit("thinking", "agent-test", "Waiting for model", {}, "task-test");
    runtime.emit("reasoning_summary", "agent-test", summary, "rs_1:0", "task-test");
    runtime.emit("tool_target", "agent-test", "read_file [call_1]", target, "task-test");
    runtime.emit("tool_delta", "agent-test", arguments, "read_file [call_1]", "task-test");
    runtime.emit("delta", "agent-test", "TQ==", {}, "task-test");
    runtime.emit("error", "agent-test", "Model stopped", {}, "task-test");

    auto events = runtime.take_events();
    expect(events.size() == 6, "All client events should be queued");
    for (const auto& event : events) {
        expect(event.agent == "agent-test" && event.task == "task-test",
               "Every queued event should retain routing fields");
    }
    expect(events[0].text == "Waiting for model" && events[0].channel.empty() &&
           events[1].text == summary && events[1].channel == "rs_1:0" &&
           events[2].text == "read_file [call_1]" && events[2].channel == target &&
           events[3].text == arguments && events[3].channel == "read_file [call_1]" &&
           events[4].text == "TQ==" && events[5].text == "Model stopped",
           "UTF-8 and Base64-looking plaintext should pass through unchanged");
}

void test_edit_ranges(Runtime& runtime, const std::string& a, const std::string& b) {
    const auto allowed = [] { return true; };
    const auto edit = [](int first, int last, std::string content) {
        return Json{{"first", first}, {"last", last}, {"content", std::move(content)}};
    };
    const auto run = [&](const std::string& agent, const std::string& name, Json args = Json::object()) {
        args["path"] = "batch.txt";
        return runtime.tool(agent, name, args, allowed, allowed);
    };
    const std::string original = "one\r\ntwo\r\nthree\r\nfour\r\nfive\r\nsix";
    const auto missing = run(a, "read_file");
    const auto created = run(a, "write_file", {{"revision", missing->at("revision")}, {"content", original}});
    const auto revision = created->at("revision").get<std::uint64_t>();
    const auto lease = run(b, "reserve_edit", {{"revision", revision}, {"first", 4}, {"last", 4}});
    expect(lease.has_value(), "A peer should be able to reserve a line before a batch");

    const auto batch = [&](std::uint64_t at, Json edits) {
        return run(a, "edit_ranges", {{"revision", at}, {"edits", std::move(edits)}});
    };
    const auto reject = [&](std::uint64_t at, Json edits) {
        try {
            batch(at, std::move(edits));
        } catch (const std::runtime_error&) {
            return true;
        }
        return false;
    };
    expect(!batch(revision, Json::array({edit(1, 1, "ONE\r\n"), edit(4, 4, "FOUR\r\n")})),
           "An overlapping lease should block the entire batch");
    expect(reject(revision, Json::array({edit(1, 2, "bad\n"), edit(2, 3, "also bad\n")})),
           "Overlapping edits should fail together");
    expect(reject(revision, Json::array({edit(1, 1, "ONE\r\n"), edit(7, 6, "tail")})),
           "Insertion after an unterminated last line should require replacing that line");
    expect(reject(revision, Json::array({edit(1, 1, "ONE\r\n"), edit(8, 7, "invalid")})),
           "An out-of-bounds edit should fail the whole batch");
    expect(run(a, "read_file")->at("content") == original, "A failed batch must leave the file intact");

    const auto changed = batch(revision, Json::array({edit(5, 5, ""), edit(1, 1, "ONE\r\nextra\r\n"),
                                                     edit(3, 2, "inserted\r\n"), edit(6, 6, "SIX")}));
    expect(changed && changed->at("revision") == revision + 1 && changed->at("applied") == 4,
           "The batch should apply all edits in a single revision");
    expect(reject(revision, Json::array({edit(1, 1, "stale\n")})), "A stale batch should fail");
    const auto peer = run(b, "edit_file", {{"lease", lease->at("lease")}, {"replacement", "FOUR\r\n"}});
    const auto result = run(a, "read_file");
    expect(peer && result->at("content") == "ONE\r\nextra\r\ntwo\r\ninserted\r\nthree\r\nFOUR\r\nSIX",
           "A batch should use original coordinates and shift a disjoint peer reservation");
}

void test_commands(Runtime& runtime, const std::string& agent, const std::string& file) {
    struct Probe {
        std::promise<void> started;
        std::promise<std::string> stopped;
        bool has_output = false;
    };
    const auto keep_running = std::make_shared<std::atomic_bool>(true);
    std::vector<std::future<void>> started;
    std::vector<std::future<std::string>> stopped;
    for (int i = 0; i < 8; ++i) {
        const auto probe = std::make_shared<Probe>();
        started.push_back(probe->started.get_future());
        stopped.push_back(probe->stopped.get_future());
        expect(runtime.commands.submit("echo EARLY & ping -n 30 127.0.0.1 >nul & echo LATE",
            [keep_running] { return keep_running->load(); }, [probe](std::string output) {
                if (!probe->has_output && !output.empty()) {
                    probe->has_output = true;
                    probe->started.set_value();
                }
            }, [probe](std::optional<Json>, std::string error) { probe->stopped.set_value(std::move(error)); }),
            "Long-running commands should queue");
    }
    for (auto& signal : started) expect(signal.wait_for(5s) == std::future_status::ready,
                                         "All commands should stream output while they run");

    const auto allowed = [] { return true; };
    const auto read_result = std::make_shared<std::promise<std::optional<Json>>>();
    auto read = read_result->get_future();
    expect(runtime.tool_pool.submit([&runtime, agent, file, read_result, allowed] {
        try {
            read_result->set_value(runtime.tool(agent, "read_file", {{"path", file}}, allowed, allowed));
        } catch (...) {
            read_result->set_exception(std::current_exception());
        }
    }), "The file read should queue while commands are active");

    const auto cmd_result = std::make_shared<std::promise<std::optional<Json>>>();
    auto cmd = cmd_result->get_future();
    expect(runtime.commands.submit("echo QUICK & exit /b 7", allowed, [](std::string) {},
        [cmd_result](std::optional<Json> result, std::string) { cmd_result->set_value(std::move(result)); }),
        "A short command should queue while long commands are active");
    expect(read.wait_for(3s) == std::future_status::ready && read.get().has_value(),
           "A file read should complete independently of running commands");
    expect(cmd.wait_for(3s) == std::future_status::ready, "A short command should overtake long commands");
    const auto result = cmd.get();
    expect(result && result->at("exit_code") == 7 &&
           result->at("output").get<std::string>().find("QUICK") != std::string::npos,
           "The short command should retain its output and native exit code");
    for (auto& signal : stopped) expect(signal.wait_for(0s) == std::future_status::timeout,
                                         "The long commands should still be running");
    keep_running->store(false);
    for (auto& signal : stopped)
        expect(signal.wait_for(3s) == std::future_status::ready && signal.get() == "Command cancelled",
               "Cancellation should terminate running command jobs");
}

void self_test() {
    test_terminal_transcript();

    const auto temp = fs::temp_directory_path();
    const auto root = temp / wide("ultraagent-cpp-test-" + new_id());
    fs::create_directory(root);
    struct Cleanup {
        fs::path temp;
        fs::path root;
        ~Cleanup() {
            if (root.parent_path() == temp && root.filename().wstring().starts_with(L"ultraagent-cpp-test-")) {
                std::error_code ignored;
                fs::remove_all(root, ignored);
            }
        }
    } cleanup{temp, root};
    {
        HistoryStore history(root, true);
        history.record("Use api_key=fixture-secret", "Completed with Authorization: Bearer fixture-token");
        history.record("Render an image thumbnail", "Image rendering completed");
        history.record("Update the database schema", "Database migration completed");
        const auto recalled = history.recall();
        expect(recalled.find("fixture-secret") == std::string::npos &&
               recalled.find("fixture-token") == std::string::npos &&
               recalled.find("[REDACTED]") != std::string::npos,
               "Persistent history should redact common credential forms");
        const auto relevant = history.recall("database migration");
        expect(relevant.find("database schema") < relevant.find("image thumbnail"),
               "Persistent history should rank matching entries before merely recent entries");
    }
    HistoryStore reloaded(root, true);
    expect(reloaded.recall().find("[REDACTED]") != std::string::npos,
           "Persistent history should survive a reload");

    Runtime runtime(root, "offline", true, false);
    test_client_events(runtime);

    const auto a = runtime.spawn("");
    const auto b = runtime.spawn("");
    const auto c = runtime.spawn("");
    runtime.set_active(a, true);
    runtime.set_active(b, true);
    runtime.set_active(c, true);
    expect(runtime.roster().at("count") == 3, "All agents must appear on the same roster");
    const auto allowed = [] { return true; };
    const auto file = "sample.txt";
    const auto run = [&](const std::string& id, const std::string& tool, const Json& args) {
        return runtime.tool(id, tool, args, allowed, allowed);
    };
    const auto missing = run(a, "read_file", {{"path", file}});
    expect(missing && !missing->at("exists").get<bool>(), "Read must return a revision for new files");
    const auto write = run(a, "write_file", {{"path", file}, {"revision", missing->at("revision")},
                                            {"content", "one\r\ntwo\r\nthree\r\nfour\r\n"}});
    expect(write.has_value(), "Write should commit a new file");
    const auto revision = write->at("revision");
    const auto first = run(a, "reserve_edit", {{"path", file}, {"revision", revision}, {"first", 1}, {"last", 1}});
    const auto third = run(b, "reserve_edit", {{"path", file}, {"revision", revision}, {"first", 3}, {"last", 3}});
    const auto overlap = run(c, "reserve_edit", {{"path", file}, {"revision", revision}, {"first", 1}, {"last", 2}});
    expect(first && third && !overlap, "Disjoint leases must coexist and overlapping leases must wait");
    const auto expansion = run(a, "edit_file", {{"path", file}, {"lease", first->at("lease")},
                                               {"replacement", "one changed\r\ninserted\r\n"}});
    expect(expansion.has_value(), "First edit should insert a line");
    const auto shifted = run(b, "edit_file", {{"path", file}, {"lease", third->at("lease")},
                                            {"replacement", "three changed\r\n"}});
    expect(shifted.has_value(), "The second lease should survive adjacent line movement");
    const auto merged = run(a, "read_file", {{"path", file}});
    expect(merged->at("content") == "one changed\r\ninserted\r\ntwo\r\nthree changed\r\nfour\r\n",
           "Both edits must appear at the intended lines");
    const auto cursor = run(a, "reserve_cursor", {{"path", file}, {"revision", merged->at("revision")}, {"line", 3}});
    const auto deletion = run(b, "reserve_edit", {{"path", file}, {"revision", merged->at("revision")},
                                                   {"first", 5}, {"last", 5}});
    expect(cursor && deletion, "Disjoint cursor and deletion leases should coexist on one file");
    const auto chunk = run(a, "write_at_cursor", {{"path", file}, {"lease", cursor->at("lease")},
                                                   {"content", "stream one\r\n"}, {"finish", false}});
    expect(chunk && !chunk->at("finished").get<bool>(), "A cursor should remain reserved between streamed chunks");
    const auto final_chunk = run(a, "write_at_cursor", {{"path", file}, {"lease", cursor->at("lease")},
                                                         {"content", "stream two\r\n"}, {"finish", true}});
    const auto removed = run(b, "delete_lines", {{"path", file}, {"lease", deletion->at("lease")}});
    expect(final_chunk && removed, "Cursor insertion and shifted line deletion should both commit");
    const auto concurrent = run(a, "read_file", {{"path", file}});
    expect(concurrent->at("content") ==
               "one changed\r\ninserted\r\nstream one\r\nstream two\r\ntwo\r\nthree changed\r\n",
           "Concurrent same-file cursor writes should shift a peer's reserved deletion range");
    const auto streamed_file = "streamed.txt";
    const auto absent = run(a, "read_file", {{"path", streamed_file}});
    const auto whole = run(a, "begin_edit", {{"path", streamed_file}, {"revision", absent->at("revision")},
                                              {"mode", "whole"}});
    expect(whole.has_value(), "A whole-file edit session should create a missing file");
    const auto blocked = run(b, "begin_edit", {{"path", streamed_file}, {"revision", absent->at("revision")},
                                                {"mode", "cursor"}, {"line", 1}});
    expect(!blocked, "A whole-file edit session should remain exclusive between chunks");
    const auto first_chunk = run(a, "write_chunk", {{"path", streamed_file}, {"lease", whole->at("lease")},
                                                      {"content", "alpha\n"}, {"finish", false}});
    expect(first_chunk && !first_chunk->at("finished").get<bool>(),
           "A whole-file edit session should stay open after a non-final chunk");
    const auto still_blocked = run(b, "begin_edit", {{"path", streamed_file},
        {"revision", first_chunk->at("revision")}, {"mode", "cursor"}, {"line", 2}});
    expect(!still_blocked, "Whole-file exclusivity should survive streamed commits");
    const auto last_chunk = run(a, "write_chunk", {{"path", streamed_file}, {"lease", whole->at("lease")},
                                                     {"content", "beta\n"}, {"finish", true}});
    const auto streamed = run(a, "read_file", {{"path", streamed_file}});
    expect(last_chunk && streamed->at("content") == "alpha\nbeta\n",
           "Unified whole-file chunks should commit in order");
    const auto sent = run(a, "send_message", {{"to", "all"}, {"text", "ready"}});
    expect(sent && sent->at("queued") == 2, "Broadcast should route to both peers");
    const auto child = runtime.spawn(a);
    const auto pending = run(a, "agent_status", {{"agent", child}});
    expect(pending && pending->at("agent_status") == "pending", "A status check should return while a child is pending");
    runtime.finish(child, a, "done", "Child result", "task-child");
    const auto complete = run(a, "agent_status", {{"agent", child}});
    expect(complete && complete->at("agent_status") == "done" && complete->at("text") == "Child result",
           "A status check should include the completed child result");
    test_edit_ranges(runtime, a, b);
    test_commands(runtime, a, file);
    runtime.set_active(c, false);
    expect(runtime.roster().at("count") == 2, "Roster should reflect departures");
    runtime.finish(c, {}, "done", {}, "task-done");
    bool roster_seen = false;
    bool edits_seen = false;
    bool finish_seen = false;
    for (auto& event : runtime.take_events()) {
        if (event.kind == "roster") {
            roster_seen = Json::parse(event.text).at("count") == 2;
        } else if (event.kind == "edits") {
            edits_seen = !Json::parse(event.text).at("ranges").empty();
        } else if (event.kind == "done") {
            finish_seen = event.agent == c && event.task == "task-done" && event.text.empty() && event.channel.empty();
        }
    }
    expect(roster_seen && edits_seen && finish_seen, "Decoded roster, edit and completion events should retain their data");
    std::cout << "Passed plaintext client events, roster, messaging, coordinated edits, and concurrent commands.\n";
}
}

int wmain(int argc, wchar_t** argv) {
    try {
        auto root = fs::current_path();
        std::string task;
        std::vector<std::string> submissions;
        std::string model;
        std::optional<std::wstring> sample_url;
        std::optional<fs::path> system_prompt_path;
        bool tools = true;
        bool persistent_history = true;
        for (int i = 1; i < argc; ++i) {
            const std::wstring_view value = argv[i];
            if (value == L"--self-test") {
                self_test();
                return 0;
            }
            if (value == L"--help") {
                std::cout << "ultraagent-cpp [--workspace PATH] [--model MODEL] [--no-tools] [--task TASK]... [TASK]\n"
                             "  --sample-url URL  Use a local sample-compatible HTTP/SSE service (requires --no-tools)\n"
                             "  --system-prompt FILE  Load launch-time system instructions from a UTF-8 file\n"
                             "  --no-history      Do not load or save .ultraagent/history.json\n";
                return 0;
            }
            if (value == L"--no-tools") tools = false;
            else if (value == L"--no-history") persistent_history = false;
            else if (value == L"--workspace" && i + 1 < argc) root = argv[++i];
            else if (value == L"--model" && i + 1 < argc) model = utf8(argv[++i]);
            else if (value == L"--sample-url" && i + 1 < argc) sample_url = argv[++i];
            else if (value == L"--system-prompt" && i + 1 < argc) system_prompt_path = argv[++i];
            else if (value == L"--task" && i + 1 < argc) submissions.push_back(utf8(argv[++i]));
            else if (value.starts_with(L"--")) throw std::runtime_error("Unknown option or missing value: " + utf8(value));
            else {
                if (!task.empty()) task += ' ';
                task += utf8(value);
            }
        }
        std::shared_ptr<const LocalSampleEndpoint> sample;
        if (sample_url) {
            if (system_prompt_path) throw std::runtime_error("--system-prompt cannot be used with --sample-url");
            if (tools) throw std::runtime_error("--sample-url requires --no-tools");
            sample = std::make_shared<LocalSampleEndpoint>(load_local_sample_endpoint(*sample_url));
        } else {
            throw std::runtime_error("This public source build requires --sample-url for a local loopback fixture");
        }
        auto system_prompt = system_prompt_path ? load_system_prompt(*system_prompt_path) : std::string{};
        Runtime runtime(std::move(root), std::move(model), tools, persistent_history, std::move(sample),
                        std::move(system_prompt));
        Terminal terminal;
        const auto agent = runtime.spawn("");
        if (!task.empty()) submissions.push_back(std::move(task));
        if (submissions.empty() && !terminal.interactive) throw std::runtime_error("Pass a task when running without a terminal");
        for (auto& submission : submissions) runtime.submit(agent, std::move(submission));

        auto expiry = Clock::now();
        while (terminal.input(runtime, agent)) {
            terminal.update(runtime, agent);
            if (!terminal.interactive && runtime.idle()) {
                terminal.update(runtime, agent);
                break;
            }
            if (Clock::now() >= expiry) {
                runtime.workspace.expire();
                expiry = Clock::now() + 1s;
            }
            std::this_thread::sleep_for(25ms);
        }
        terminal.finish();
        return terminal.root_failed ? 1 : 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
