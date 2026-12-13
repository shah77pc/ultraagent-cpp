#include "terminal.hpp"
#include "runtime.hpp"
#include "terminal_composer.hpp"
#include "terminal_command.hpp"
#include "tui_layout.hpp"

#include <algorithm>
#include <array>
#include <iostream>

namespace {
enum class Tone { header, status, focused, companion, muted, task, reply, enter, output, success, warning, error, prompt };
// A restrained dark palette: one cyan accent, semantic state colors, and
// distinct surfaces for navigation, content, status, and the composer.
constexpr auto canvas = L"\x1b[0m\x1b[38;2;205;214;229m\x1b[48;2;10;15;24m";

const wchar_t* color(Tone tone) {
    switch (tone) {
    case Tone::header:    return L"\x1b[1;38;2;226;232;240;48;2;20;31;48m";
    case Tone::status:    return L"\x1b[38;2;166;180;199;48;2;16;25;39m";
    case Tone::focused:   return L"\x1b[1;38;2;103;232;249;48;2;20;42;57m";
    case Tone::companion: return L"\x1b[1;38;2;196;181;253;48;2;28;27;46m";
    case Tone::muted:     return L"\x1b[38;2;112;128;151m";
    case Tone::task:      return L"\x1b[1;38;2;196;181;253m";
    case Tone::reply:     return L"\x1b[38;2;218;225;236m";
    case Tone::enter:     return L"\x1b[1;38;2;103;232;249m";
    case Tone::output:    return L"\x1b[38;2;166;214;192m";
    case Tone::success:   return L"\x1b[1;38;2;134;239;172m";
    case Tone::warning:   return L"\x1b[1;38;2;251;191;96m";
    case Tone::error:     return L"\x1b[1;38;2;251;113;133m";
    case Tone::prompt:    return L"\x1b[1;38;2;103;232;249;48;2;16;25;39m";
    }
    return L"\x1b[0m";
}

std::string sanitized(std::string text) {
    std::erase(text, '\r');
    for (auto& character : text) {
        if (static_cast<unsigned char>(character) < 32 && character != '\n' && character != '\t') character = ' ';
    }

    return text;
}

std::wstring display_wide(std::string_view text) {
    if (text.empty()) return {};
    const auto length = static_cast<int>(text.size());
    const auto size = MultiByteToWideChar(CP_UTF8, 0, text.data(), length, nullptr, 0);
    if (!size) return L"\ufffd";
    std::wstring result(size, L'\0');
    if (!MultiByteToWideChar(CP_UTF8, 0, text.data(), length, result.data(), size)) return L"\ufffd";
    return result;
}

std::string display_utf8(std::wstring_view text) {
    if (text.empty()) return {};
    const auto length = static_cast<int>(text.size());
    const auto size = WideCharToMultiByte(CP_UTF8, 0, text.data(), length, nullptr, 0, nullptr, nullptr);
    if (!size) return "\xef\xbf\xbd";
    std::string result(size, '\0');
    if (!WideCharToMultiByte(CP_UTF8, 0, text.data(), length, result.data(), size, nullptr, nullptr))
        return "\xef\xbf\xbd";
    return result;
}

std::wstring console_text(std::string_view text) {
    auto result = display_wide(sanitized(std::string(text)));
    for (auto pos = result.find(L'\t'); pos != std::wstring::npos; pos = result.find(L'\t', pos + 4))
        result.replace(pos, 1, L"    ");
    return result;
}

std::wstring single_line(const std::string& text) {
    auto result = console_text(text);
    std::ranges::replace(result, L'\n', L' ');
    return result;
}

struct Extent { std::size_t chars = 0, columns = 0; };

// Measure the first code point of a nonempty view. Keep UTF-16 pairs intact.
Extent glyph_extent(std::wstring_view text) {
    const auto ch = text.front();
    if (ch >= 0xd800 && ch <= 0xdbff && text.size() > 1 && text[1] >= 0xdc00 && text[1] <= 0xdfff)
        return {2, 2};

    WORD type = 0;
    if (ch >= 0x0300) GetStringTypeW(CT_CTYPE3, text.data(), 1, &type);
    if (type & C3_NONSPACING) return {1, 0};
    // Win32's FULLWIDTH flag alone misses ordinary CJK and Hangul. Cover
    // common wide characters without treating halfwidth kana as wide.
    const auto wide = (type & (C3_FULLWIDTH | C3_IDEOGRAPH)) ||
        (ch >= 0x1100 && ch <= 0x115f) || (ch >= 0x3000 && ch <= 0x303e) ||
        (ch >= 0x3041 && ch <= 0x30ff) || (ch >= 0xac00 && ch <= 0xd7a3);
    return {1, wide ? 2u : 1u};
}

Extent fit(std::wstring_view text, std::size_t width) {
    Extent result;
    if (!width) return result;
    while (result.chars < text.size()) {
        const auto glyph = glyph_extent(text.substr(result.chars));
        if (glyph.columns > width - result.columns) break;
        result.columns += glyph.columns;
        result.chars += glyph.chars;
    }
    return result;
}

struct Row {
    std::wstring_view text;
    Tone tone = Tone::reply;
};

void paint(std::wstring& frame, Row row, std::size_t width, bool fill = false) {
    const auto size = fit(row.text, width);
    frame += color(row.tone);
    frame += row.text.substr(0, size.chars);
    if (fill) frame.append(width - size.columns, L' ');
    frame += canvas;
}

class Transcript {
public:
    void clear() {
        pending_.clear();
        lines_ = {L""};
        rows_.clear();
        first_row_.clear();
        dirty_ = 0;
        width_ = 0;
    }

    void append(std::wstring_view text) {
        dirty_ = std::min(dirty_, lines_.size() - 1);
        while (!text.empty()) {
            const auto end = text.find(L'\n');
            lines_.back() += text.substr(0, end);
            if (end == std::wstring_view::npos) break;
            lines_.emplace_back();
            text.remove_prefix(end + 1);
        }
    }

    void append_bytes(std::string_view text, bool complete = false) {
        pending_.append(text);
        const auto length = complete ? pending_.size() : complete_utf8_prefix(pending_);
        if (length) {
            append(console_text(std::string_view(pending_).substr(0, length)));
            pending_.erase(0, length);
        }
    }

    void flush() { append_bytes({}, true); }

    void separate() {
        flush();
        if (!lines_.back().empty()) append(L"\n");
    }

    const std::vector<std::wstring>& rows(std::size_t width) {
        if (!width) {
            static const std::vector<std::wstring> empty;
            return empty;
        }
        if (width_ != width) {
            width_ = width;
            dirty_ = 0;
        }
        if (dirty_ < first_row_.size()) {
            rows_.resize(first_row_[dirty_]);
            first_row_.resize(dirty_);
        }
        for (auto line = dirty_; line < lines_.size(); ++line) {
            first_row_.push_back(rows_.size());
            auto remaining = std::wstring_view(lines_[line]);
            do {
                const auto amount = fit(remaining, width).chars;
                if (!amount && !remaining.empty()) {
                    // A glyph wider than the pane still has to advance this row.
                    // Use a single-cell marker here, leaving the source intact.
                    rows_.emplace_back(L"?");
                    remaining.remove_prefix(glyph_extent(remaining).chars);
                    while (!remaining.empty()) {
                        const auto mark = glyph_extent(remaining);
                        if (mark.columns) break;
                        remaining.remove_prefix(mark.chars);
                    }
                } else {
                    rows_.emplace_back(remaining.substr(0, amount));
                    remaining.remove_prefix(amount);
                }
            } while (!remaining.empty());
        }
        dirty_ = lines_.size();
        return rows_;
    }

private:
    std::string pending_;
    std::vector<std::wstring> lines_{L""};
    std::vector<std::wstring> rows_;
    std::vector<std::size_t> first_row_;
    std::size_t dirty_ = 0;
    std::size_t width_ = 0;
};

struct ToolLabel {
    std::string name, id, detail;
    bool output = false;
};

ToolLabel tool_label(std::string_view value) {
    const auto open = value.find(" [");
    const auto close = open == std::string_view::npos ? open : value.find(']', open + 2);
    ToolLabel label{std::string(value.substr(0, open)), {}, {}, false};
    if (close != std::string_view::npos) {
        label.id = value.substr(open + 2, close - open - 2);
        if (close + 2 < value.size()) label.detail = value.substr(close + 2);
    }
    if (label.name.starts_with("result ")) {
        label.output = true;
        label.name.erase(0, 7);
    } else if (label.name.ends_with(" output")) {
        label.output = true;
        label.name.resize(label.name.size() - 7);
    }
    return label;
}

enum class ToolPhase { preparing, queued, running };

struct Block {
    std::wstring title, footer, tool_name, target;
    ToolPhase phase = ToolPhase::preparing;
    Tone title_tone;
    Tone footer_tone = Tone::success;
    Transcript content, output;
    bool has_content = false, has_output = false;

    Block(std::wstring heading, Tone tone) : title(std::move(heading)), title_tone(tone) {}

    void append(const std::string& text, bool is_output = false, bool complete = false) {
        if (text.empty()) return;
        (is_output ? output : content).append_bytes(text, complete);
        (is_output ? has_output : has_content) = true;
    }

    void flush() {
        content.flush();
        output.flush();
    }

    struct Rows {
        Row label;
        std::span<const std::wstring> lines{};

        std::size_t size() const { return lines.empty() ? 1 : lines.size(); }
        Row at(std::size_t index) const { return lines.empty() ? label : Row{lines[index], label.tone}; }
    };

    void collect(std::vector<Rows>& groups, std::size_t width) {
        groups.push_back({{title, title_tone}});
        const auto add = [&](Transcript& transcript, Tone tone) {
            std::span<const std::wstring> lines = transcript.rows(width);
            if (!lines.empty() && lines.back().empty()) lines = lines.first(lines.size() - 1);
            if (!lines.empty()) groups.push_back({{L"", tone}, lines});
        };
        if (has_content) add(content, Tone::reply);
        if (has_output) {
            groups.push_back({{L"Output", Tone::muted}});
            add(output, Tone::output);
        }
        if (!footer.empty()) groups.push_back({{footer, footer_tone}});
    }
};

struct TaskView {
    std::string agent;
    std::string state;
    bool active = false;
    std::size_t scroll = 0, page = 8, last_width = 0, last_count = 0;
    std::size_t truncated_blocks = 0;
    std::vector<Block> blocks;
    std::map<std::string, std::size_t> tools, summaries;
    std::optional<std::size_t> reply;

    explicit TaskView(std::string id) : agent(std::move(id)) {}

    Block& add(std::wstring title, Tone tone, const std::string& text = {}) {
        auto& block = blocks.emplace_back(std::move(title), tone);
        block.append(text, false, true);
        return block;
    }

    Block& tool(const ToolLabel& label) {
        const auto [position, fresh] = tools.try_emplace(label.id.empty() ? label.name : label.id, blocks.size());
        if (fresh) {
            auto title = L"ENTER  " + single_line(label.name);
            if (!label.id.empty()) title += L"  #" + single_line(label.id.substr(label.id.size() > 6 ? label.id.size() - 6 : 0));
            add(std::move(title), Tone::enter).tool_name = single_line(label.name);
        }
        return blocks[position->second];
    }

    void flush_model_streams() {
        if (reply) blocks[*reply].flush();
        reply.reset();
        for (const auto& entry : summaries) blocks[entry.second].flush();
        summaries.clear();
    }

    static constexpr std::size_t retained_blocks = 256;

    void trim_completed_blocks() {
        while (blocks.size() > retained_blocks) {
            std::optional<std::size_t> victim;
            for (std::size_t i = 0; i < blocks.size(); ++i) {
                if (reply == i) continue;
                bool live = false;
                for (const auto& entry : summaries) live |= entry.second == i;
                for (const auto& entry : tools)
                    live |= entry.second == i && blocks[i].footer.empty();
                if (!live) { victim = i; break; }
            }
            // A burst can legitimately contain more than the limit in-flight.
            if (!victim) break;
            const auto removed = *victim;
            blocks.erase(blocks.begin() + static_cast<std::ptrdiff_t>(removed));
            ++truncated_blocks;
            const auto adjust_map = [removed](auto& indices) {
                for (auto it = indices.begin(); it != indices.end();) {
                    if (it->second == removed) it = indices.erase(it);
                    else {
                        if (it->second > removed) --it->second;
                        ++it;
                    }
                }
            };
            if (reply) {
                if (*reply == removed) reply.reset();
                else if (*reply > removed) --*reply;
            }
            adjust_map(summaries);
            adjust_map(tools);
        }
    }
    void receive(const Event& event) {
        if (event.kind == "discard_model_stream") {
            if (reply) {
                auto& block = blocks[*reply];                block.content.clear();
                block.has_content = false;
                block.title = L"Discarded reply";
                block.title_tone = Tone::warning;
            }
            reply.reset();
            for (const auto& entry : summaries) {
                auto& block = blocks[entry.second];                block.content.clear();
                block.has_content = false;
                block.title = L"Discarded reasoning summary";
                block.title_tone = Tone::warning;
            }
            summaries.clear();
            state = event.text;
        } else if (event.kind == "delta") {
            if (!reply) {
                reply = blocks.size();
                add(L"Reply", Tone::task);
            }
            blocks[*reply].append(event.text);
        } else if (event.kind == "reasoning_summary") {
            const auto [part, fresh] = summaries.try_emplace(event.channel, blocks.size());
            if (fresh) add(L"Reasoning summary", Tone::muted);
            blocks[part->second].append(event.text);
        } else if (event.kind == "tool_delta") {
            const auto label = tool_label(event.channel);
            auto& block = tool(label);
            if (event.channel.starts_with("result ")) block.output.separate();
            block.append(event.text, label.output, event.channel.starts_with("result "));
        } else if (event.kind == "tool_target" || event.kind == "tool_ready" ||
                   event.kind == "tool_running" || event.kind == "tool_wait") {
            auto& block = tool(tool_label(event.text));
            if (!event.channel.empty()) block.target = single_line(event.channel);
            if (event.kind == "tool_running") block.phase = ToolPhase::running;
            else if (event.kind == "tool_ready" || event.kind == "tool_wait") block.phase = ToolPhase::queued;
        } else if (event.kind == "enter" || event.kind == "exit") {
            const auto label = tool_label(event.text);
            auto& block = tool(label);
            if (event.kind == "exit") {
                block.flush();
                block.footer = L"EXIT    " + single_line(label.name) + L"  |  " + single_line(label.detail);
                block.footer_tone = label.detail == "success" ? Tone::success :
                    label.detail.starts_with("failed") ? Tone::error : Tone::warning;
                if (const auto detail = label.detail.find(" | "); detail != std::string::npos) {
                    block.output.separate();
                    block.append(label.detail.substr(detail + 3), true, true);
                }
            }
        } else if (event.kind == "thinking") {
            state = event.text;
            flush_model_streams();
        } else if (event.kind == "start") {
            active = true;
            state = "Running";
            add(L"Task", Tone::task, event.text);
        } else if (event.kind == "message") {
            add(L"Message", Tone::task, event.text);
        } else {
            const auto final = event.kind == "done" || event.kind == "failed" || event.kind == "cancelled";
            if (final) {
                active = false;
                flush_model_streams();
            }
            state = event.kind == "done" ? "Complete" : event.kind == "failed" ? "Failed" :
                event.kind == "cancelled" ? "Cancelled" : event.kind == "error" ? "Error" : event.kind;
            const auto tone = event.kind == "done" ? Tone::success : event.kind == "cancelled" ? Tone::warning : Tone::error;
            add(single_line(state), tone, event.text);
        }
        trim_completed_blocks();
    }

    std::pair<std::wstring, Tone> activity() const {
        const Block* current = nullptr;
        std::size_t open = 0;
        for (const auto& block : blocks) {
            if (block.tool_name.empty() || !block.footer.empty()) continue;
            ++open;
            if (!current || block.phase >= current->phase) current = &block;
        }
        if (current) {
            const auto& name = current->tool_name;
            const auto& target = current->target;
            std::wstring description;
            auto tone = Tone::enter;
            if (current->phase == ToolPhase::preparing) {
                description = L"Preparing " + name;
            } else if (current->phase == ToolPhase::queued) {
                description = L"Waiting for " + name;
                tone = Tone::warning;
            } else if (name == L"read_file") {
                description = L"Reading";
            } else if (name == L"write_file") {
                description = L"Writing";
            } else if (name == L"edit_file") {
                description = L"Editing";
            } else if (name == L"cmd") {
                description = L"Running CMD";
            } else if (name == L"browser") {
                description = L"Browsing";
            } else if (name == L"deploy_agent") {
                description = L"Starting agent";
                description = L"Running " + name;
            }
            if (!target.empty()) description += L" " + target;
            if (open > 1) description += L" +" + std::to_wstring(open - 1);
            return {std::move(description), tone};
        }
        if (active && reply) return {L"Replying", Tone::reply};
        return {state.empty() ? L"Idle" : single_line(state), active ? Tone::reply :
            state == "Failed" || state == "Error" ? Tone::error : Tone::muted};
    }

    std::wstring title(std::string_view key) const {
        return single_line(std::string(key)) + L"  |  " + activity().first;
    }

    std::vector<Row> visible(std::size_t width, std::size_t height) {
        // Keep spans into wrapped transcripts; only materialize rows in this viewport.
        std::vector<Block::Rows> groups;
        if (truncated_blocks)
            groups.push_back({{L"Older output truncated", Tone::warning}});
        for (auto& block : blocks) {
            if (!groups.empty()) groups.push_back({{}});
            block.collect(groups, width);
        }
        std::size_t count = 0;
        for (const auto& group : groups) count += group.size();
        page = std::max(std::size_t{1}, height);
        if (scroll && width == last_width && count > last_count)
            scroll = std::min(scroll, last_count) + (count - last_count);
        last_width = width;
        last_count = count;
        scroll = std::min(scroll, count > height ? count - height : 0);
        const auto end = count - scroll;
        const auto start = end > height ? end - height : 0;
        std::vector<Row> rows;
        rows.reserve(end - start);
        std::size_t offset = 0;
        for (const auto& group : groups) {
            if (offset >= end) break;
            const auto next = offset + group.size();
            if (next > start) {
                const auto first = std::max(offset, start) - offset;
                const auto last = std::min(next, end) - offset;
                for (auto i = first; i < last; ++i) {
                    const auto row = group.at(i);
                    if (!rows.empty() || !row.text.empty()) rows.push_back(row);
                }
            }
            offset = next;
        }
        return rows;
    }
};

std::wstring edit_line(const Json& edits) {
    auto line = std::string("Editing  ");
    for (const auto& edit : edits) {
        for (const auto& range : edit.at("ranges")) {
            const auto first = range.at("first").get<std::size_t>();
            const auto last = range.at("last").get<std::size_t>();
            line += edit.at("path").get<std::string>() + " / " + range.at("agent").get<std::string>() +
                (last < first ? " +" + std::to_string(first)
                              : " " + std::to_string(first) + "-" + std::to_string(last)) + "   ";
        }
    }
    return single_line(line);
}
} // namespace

struct Terminal::Screen {
    HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
    HANDLE output = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD input_mode = 0, output_mode = 0;
    std::size_t count = 0;
    std::string root_agent;
    std::vector<std::string> active_agents;
    std::size_t agent_cursor = 0, agent_page = 1;
    bool agent_overview = false;
    bool help_visible = false;    Json edits = Json::array();
    std::map<std::string, TaskView> tasks;
    std::vector<std::string> order;
    std::size_t focused = 0;
    TerminalComposer prompt;
    bool split = true;
    bool dirty = true;

    std::string stream_label, stream_part;
    bool stream_open = false;

    void write(const std::wstring& text) const {
        DWORD size = 0;
        WriteConsoleW(output, text.data(), static_cast<DWORD>(text.size()), &size, nullptr);
    }

    void log(const std::string& label, const std::string& text) {
        if (stream_open) std::cout << '\n';
        stream_open = false;
        stream_label.clear();
        stream_part.clear();
        std::cout << '[' << label << "] " << display_utf8(display_wide(sanitized(text))) << '\n' << std::flush;
    }

    void stream(const std::string& label, const std::string& text, const std::string& part = {}) {
        if (stream_open && (label != stream_label || part != stream_part)) {
            std::cout << '\n';
            stream_open = false;
        }
        for (const auto character : display_utf8(display_wide(sanitized(text)))) {
            if (!stream_open) std::cout << '[' << label << "] ";
            std::cout << character;
            stream_open = character != '\n';
        }
        std::cout << std::flush;
        stream_label = label;
        stream_part = part;
    }

    void receive(const Event& event, std::string label) {
        if (event.task.empty() && event.kind == "message") {
            const auto target = std::ranges::find_if(order.rbegin(), order.rend(), [&](const auto& key) {
                return tasks.at(key).agent == event.agent;
            });
            if (target != order.rend()) label = *target;
        }
        const auto [task, fresh] = tasks.try_emplace(label, event.agent);
        if (fresh) {
            if (order.empty() || (event.kind == "start" && !tasks.at(order[focused]).active && !tasks.at(order[focused]).scroll))
                focused = order.size();
            order.push_back(label);
        }
        task->second.receive(event);
        dirty = true;
    }

    std::optional<std::size_t> companion() const {
        if (!split || order.size() < 2) return {};
        std::optional<std::size_t> latest;
        for (auto i = order.size(); i-- > 0;) {
            if (i == focused) continue;
            if (tasks.at(order[i]).active) return i;
            if (!latest) latest = i;
        }
        return latest;
    }

    std::vector<std::string> agent_ids(bool include_idle) const {
        auto ids = active_agents;
        if (!include_idle && !ids.empty()) return ids;
        const auto remember = [&](const std::string& id) {
            if (!id.empty() && std::ranges::find(ids, id) == ids.end()) ids.push_back(id);
        };
        remember(root_agent);
        for (const auto& key : order) remember(tasks.at(key).agent);
        return ids;
    }

    std::vector<std::size_t> agent_tasks(const std::string& agent) const {
        std::vector<std::size_t> work;
        std::optional<std::size_t> latest;
        for (auto i = order.size(); i-- > 0;) {
            const auto& task = tasks.at(order[i]);
            if (task.agent != agent) continue;
            if (!latest) latest = i;
            if (task.active) work.push_back(i);
        }
        if (work.empty() && latest) work.push_back(*latest);
        return work;
    }

    void show_agent_task() {
        const auto ids = agent_ids(true);
        if (agent_cursor < ids.size()) {
            const auto work = agent_tasks(ids[agent_cursor]);
            if (!work.empty()) focused = work.front();
        }
        agent_overview = false;
    }

    void draw_agent(std::wstring& frame, const std::string& id, std::size_t width, bool selected = false) const {
        const auto work = agent_tasks(id);
        const auto online = std::ranges::find(active_agents, id) != active_agents.end();
        auto label = (selected ? L"> " : L"  ") + single_line(id);
        const auto id_columns = fit(label, width).columns;
        if (work.size() > 1) label += L" (" + std::to_wstring(work.size()) + L")";
        const auto preferred = std::max(std::size_t{14}, fit(label, width).columns + 2);
        const auto columns = std::min(width, std::max(id_columns + 1, std::min(width / 2, preferred)));
        paint(frame, {label, selected ? Tone::focused : online ? Tone::task : Tone::muted}, columns, true);
        auto [action, tone] = work.empty() ? std::pair{std::wstring(L"Idle"), Tone::muted}
                                          : tasks.at(order[work.front()]).activity();
        paint(frame, {action, tone}, width - columns);
        frame += L"\x1b[K\r\n";
    }

    void draw_agents(std::wstring& frame, std::size_t width, std::size_t body) {
        const auto ids = agent_ids(true);
        if (ids.empty()) {
            agent_page = 1;
            paint(frame, {L"No agents yet", Tone::muted}, width);
            frame += L"\x1b[K\r\n";
            for (std::size_t row = 1; row < body; ++row) frame += L"\x1b[K\r\n";
            return;
        }
        agent_cursor = std::min(agent_cursor, ids.size() - 1);
        const auto work = agent_tasks(ids[agent_cursor]);
        const auto details = std::min(work.size(), body / 3);
        agent_page = body - details;
        const auto start = agent_cursor < agent_page ? 0 : agent_cursor - agent_page + 1;
        for (std::size_t row = 0; row < agent_page; ++row) {
            const auto pos = start + row;
            if (pos < ids.size()) draw_agent(frame, ids[pos], width, pos == agent_cursor);
            else frame += L"\x1b[K\r\n";
        }
        for (std::size_t i = 0; i < details; ++i) {
            const auto text = L"   " + tasks.at(order[work[i]]).title(order[work[i]]);
            paint(frame, {text, Tone::companion}, width, true);
            frame += L"\x1b[K\r\n";
        }
    }

    void draw() {
        CONSOLE_SCREEN_BUFFER_INFO info{};
        if (!GetConsoleScreenBufferInfo(output, &info) || info.srWindow.Right < info.srWindow.Left ||
            info.srWindow.Bottom < info.srWindow.Top) return;
        const auto width = static_cast<std::size_t>(info.srWindow.Right - info.srWindow.Left);
        const auto height = static_cast<std::size_t>(info.srWindow.Bottom - info.srWindow.Top + 1);
        const auto layout = TuiLayout::for_terminal(width, height);
        const auto active_tasks = std::ranges::count_if(tasks, [](const auto& entry) { return entry.second.active; });
        std::wstring frame = L"\x1b[?25l\x1b[H";
        frame += canvas;
        const auto end_line = [&] { frame += L"\x1b[K\r\n"; };

        std::size_t lines_used = 0;
        if (layout.show_header()) {
            std::wstring heading = L"  ULTRAAGENT";            const auto metrics = std::to_wstring(count) + L" agents  " + std::to_wstring(active_tasks) + L" running  ";
            const auto used = fit(heading, width).columns + fit(metrics, width).columns;
            if (used <= width) heading.append(width - used, L' ');
            else heading = L" UA  ";
            heading += metrics;
            paint(frame, {heading, Tone::header}, width, true);
            end_line();
            ++lines_used;
        }
        if (!agent_overview && layout.show_activity() && (!active_agents.empty() || !edits.empty())) {
            auto activity = L" Activity  " + std::to_wstring(active_agents.size()) + L" online";
            if (!edits.empty()) activity += L"  |  shared edits active";
            activity += L"  |  F3 details";
            paint(frame, {activity, Tone::muted}, width);
            end_line();
            ++lines_used;
        }
        const auto body = layout.body_rows(lines_used);
        const auto other = layout.can_show_companion(body) ? companion() : std::nullopt;
        const auto draw_pane = [&](std::size_t index, std::size_t columns, std::size_t rows, Tone tone) {
            auto& task = tasks.at(order[index]);
            const auto content = task.visible(columns, rows > 1 ? rows - 1 : rows);
            if (rows) {
                paint(frame, {(tone == Tone::focused ? L"  FOCUS  " : L"  CONTEXT  ") + task.title(order[index]), tone}, columns, true);
                end_line();
                --rows;
            }
            for (std::size_t i = 0; i < rows; ++i) {
                if (i < content.size()) paint(frame, content[i], columns);
                end_line();
            }
        };

        if (!width) {
            for (std::size_t row = 0; row < body; ++row) end_line();
        } else if (body && help_visible) {
            const std::wstring_view help[] = {L" Keyboard help  (F1 or Esc to close)", L" Tab / Shift+Tab   Next / previous task",
                L" Page Up / Down    Scroll transcript", L" Ctrl+End          Return to live output",
                L" F2                Toggle companion", L" F3                Agent overview",
                L" /cancel [agent]   Cancel work    /quit   Exit"};
            for (std::size_t row = 0; row < body; ++row) {
                if (row < std::size(help)) paint(frame, {std::wstring(help[row]), row ? Tone::muted : Tone::focused}, width);
                end_line();
            }
        } else if (body && agent_overview) {
            draw_agents(frame, width, body);
        } else if (body && order.empty()) {
            paint(frame, {L"  Describe a task below to begin.  F1 shows keyboard controls.", Tone::muted}, width);
            end_line();
            for (std::size_t row = 1; row < body; ++row) end_line();
        } else if (body && other && layout.side_by_side()) {
            const auto panes = layout.pane_columns();
            auto& first = tasks.at(order[focused]);
            auto& second = tasks.at(order[*other]);
            paint(frame, {L"  FOCUS  " + first.title(order[focused]), Tone::focused}, panes.primary, true);
            paint(frame, {L"|", Tone::muted}, panes.gap, true);
            paint(frame, {L"  CONTEXT  " + second.title(order[*other]), Tone::companion}, panes.companion, true);
            end_line();
            const auto primary = first.visible(panes.primary, body - 1);
            const auto secondary = second.visible(panes.companion, body - 1);
            for (std::size_t i = 0; i + 1 < body; ++i) {
                paint(frame, i < primary.size() ? primary[i] : Row{}, panes.primary, true);
                paint(frame, {L"|", Tone::muted}, panes.gap, true);
                if (i < secondary.size()) paint(frame, secondary[i], panes.companion);
                end_line();
            }
        } else if (body && other) {
            const auto first_rows = (body - 1) / 2;
            draw_pane(focused, width, first_rows, Tone::focused);
            paint(frame, {L"-- context ------------------------------------------------", Tone::muted}, width);
            end_line();
            draw_pane(*other, width, body - first_rows - 1, Tone::companion);
        } else if (body) draw_pane(focused, width, body, Tone::focused);

        if (layout.show_status()) {
            const auto history = !agent_overview && !order.empty() && tasks.at(order[focused]).scroll;
            auto status = agent_overview ? std::wstring(L" AGENTS   Enter open   F3 close") : order.empty() ?
                std::wstring(L" READY   F1 help") : (history ? L" HISTORY  " : L" LIVE  ") +
                std::to_wstring(focused + 1) + L"/" + std::to_wstring(order.size()) +
                L"   Tab task   PgUp/Dn scroll   F1 help";
            paint(frame, {status, history ? Tone::warning : Tone::status}, width, true);
            end_line();
        }
        const std::wstring_view marker = width >= 3 ? L" > " : width == 2 ? L">" : L"";
        const auto room = width - marker.size();
        const auto draft = prompt.view(room, fit);
        if (!marker.empty()) paint(frame, {marker, Tone::prompt}, marker.size(), true);
        paint(frame, {draft.text, Tone::status}, room, true);
        frame += L"\x1b[K\x1b[J\x1b[" + std::to_wstring(marker.size() + draft.caret_column + 1) + L"G\x1b[?25h";
        write(frame);
        dirty = false;
    }
};

Terminal::Terminal() : screen_(std::make_unique<Screen>()) {
    SetConsoleOutputCP(CP_UTF8);
    auto& s = *screen_;
    if (!GetConsoleMode(s.input, &s.input_mode) || !GetConsoleMode(s.output, &s.output_mode)) return;
    if (!SetConsoleMode(s.output, s.output_mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING)) return;
    const auto mode = (s.input_mode | ENABLE_WINDOW_INPUT)
        & ~(ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT | ENABLE_PROCESSED_INPUT);
    if (!SetConsoleMode(s.input, mode)) {
        SetConsoleMode(s.output, s.output_mode);
        return;
    }
    interactive = true;
    s.write(L"\x1b[?1049h\x1b[?25l");
}

Terminal::~Terminal() {
    if (!interactive) return;
    auto& s = *screen_;
    s.write(L"\x1b[0m\x1b[?25h\x1b[?1049l");
    SetConsoleMode(s.input, s.input_mode);
    SetConsoleMode(s.output, s.output_mode);
}

void Terminal::update(Runtime& runtime, const std::string& root) {
    auto& s = *screen_;
    for (auto& event : runtime.take_events()) {
        if (event.kind == "roster") {
            if (!interactive) s.log("problem", "active agents: " + std::to_string(Json::parse(event.text).at("count").get<std::size_t>()));
            continue;
        }
        if (event.kind == "edits") {
            if (!interactive) s.log("problem", "shared edits: " + event.text);
            continue;
        }
        if (!interactive && event.kind.starts_with("tool_") && event.kind != "tool_delta") continue;
        if ((event.kind == "failed" || event.kind == "cancelled") && event.agent == root) root_failed = true;
        auto label = event.agent;
        if (!event.task.empty()) label += "/" + event.task;
        if (interactive) {
            s.receive(event, std::move(label));
        } else if (event.kind == "reasoning_summary") {
            s.stream(label + " reasoning summary", event.text, event.channel);
        } else if (event.kind == "delta" || event.kind == "tool_delta") {
            s.stream(label + (event.channel.empty() ? " reply" : " " + event.channel), event.text);
        } else if (event.kind == "discard_model_stream") {
            s.log(label, event.text);
        } else {
            const auto state = event.kind == "enter" ? "ENTER" : event.kind == "exit" ? "EXIT" : event.kind;
            s.log(label, state + (event.text.empty() ? "" : " | " + event.text));
        }
    }
    if (!interactive) return;
    const auto roster = runtime.roster();
    const auto count = roster.at("count").get<std::size_t>();
    const auto agents = roster.at("agents").get<std::vector<std::string>>();
    const auto edits = runtime.edit_status();
    s.dirty = s.dirty || s.count != count || s.edits != edits || s.active_agents != agents;
    s.root_agent = root;
    s.count = count;
    s.active_agents = agents;
    s.edits = edits;
    if (s.dirty) s.draw();
}

bool Terminal::input(Runtime& runtime, const std::string& root) {
    if (!interactive) return true;
    auto& s = *screen_;
    DWORD count = 0;
    if (!GetNumberOfConsoleInputEvents(s.input, &count) || !count) return true;
    INPUT_RECORD records[64];
    DWORD read = 0;
    if (!ReadConsoleInputW(s.input, records, std::min(count, 64UL), &read)) return false;
    for (DWORD i = 0; i < read; ++i) {
        if (records[i].EventType == WINDOW_BUFFER_SIZE_EVENT) s.dirty = true;
        if (records[i].EventType != KEY_EVENT) continue;
        const auto& key = records[i].Event.KeyEvent;
        if (!key.bKeyDown) continue;
        if (key.uChar.UnicodeChar == 3) return false;
        auto* task = s.order.empty() ? nullptr : &s.tasks.at(s.order[s.focused]);
        if (key.wVirtualKeyCode == VK_F1 || (s.help_visible && key.wVirtualKeyCode == VK_ESCAPE)) {
            s.help_visible = !s.help_visible;
        } else if (key.wVirtualKeyCode == VK_F3) {            s.agent_overview = !s.agent_overview;
            if (s.agent_overview && task) {
                const auto ids = s.agent_ids(true);
                const auto selected = std::ranges::find(ids, task->agent);
                s.agent_cursor = selected == ids.end() ? 0 : static_cast<std::size_t>(selected - ids.begin());
            }
        } else if (s.agent_overview && key.wVirtualKeyCode == VK_ESCAPE) {
            s.agent_overview = false;
        } else if (s.agent_overview && (key.wVirtualKeyCode == VK_UP || key.wVirtualKeyCode == VK_DOWN ||
                   key.wVirtualKeyCode == VK_PRIOR || key.wVirtualKeyCode == VK_NEXT)) {
            const auto ids = s.agent_ids(true);
            const auto key_code = key.wVirtualKeyCode;
            const auto amount = key_code == VK_PRIOR || key_code == VK_NEXT ? s.agent_page : 1;
            if (!ids.empty()) {
                if (key_code == VK_UP || key_code == VK_PRIOR)
                    s.agent_cursor = s.agent_cursor >= amount ? s.agent_cursor - amount : 0;
                else s.agent_cursor = std::min(s.agent_cursor + amount, ids.size() - 1);
            }
        } else if (!s.agent_overview && key.wVirtualKeyCode == VK_TAB && task) {
            s.focused = (s.focused + ((key.dwControlKeyState & SHIFT_PRESSED) ? s.order.size() - 1 : 1)) % s.order.size();
        } else if (key.wVirtualKeyCode == VK_F2) {
            s.split = !s.split;
        } else if (key.wVirtualKeyCode == VK_PRIOR && task) {
            task->scroll += task->page;
        } else if (key.wVirtualKeyCode == VK_NEXT && task) {
            task->scroll = task->scroll > task->page ? task->scroll - task->page : 0;
        } else {
            const auto repeat = std::max(1u, static_cast<unsigned>(key.wRepeatCount));
            switch (key.wVirtualKeyCode) {
            case VK_LEFT:
                if (key.dwControlKeyState & (LEFT_CTRL_PRESSED | RIGHT_CTRL_PRESSED)) s.prompt.word_left(repeat);
                else s.prompt.left(repeat);
                break;
            case VK_RIGHT:
                if (key.dwControlKeyState & (LEFT_CTRL_PRESSED | RIGHT_CTRL_PRESSED)) s.prompt.word_right(repeat);
                else s.prompt.right(repeat);
                break;
            case VK_UP: s.prompt.history_previous(); break;
            case VK_DOWN: s.prompt.history_next(); break;
            case 'A':
                if (key.dwControlKeyState & (LEFT_CTRL_PRESSED | RIGHT_CTRL_PRESSED)) s.prompt.home();
                else if (key.uChar.UnicodeChar >= 32) s.prompt.insert(key.uChar.UnicodeChar, repeat);
                break;
            case 'E':
                if (key.dwControlKeyState & (LEFT_CTRL_PRESSED | RIGHT_CTRL_PRESSED)) s.prompt.end();
                else if (key.uChar.UnicodeChar >= 32) s.prompt.insert(key.uChar.UnicodeChar, repeat);
                break;
            case VK_HOME: s.prompt.home(); break;
            case VK_END: {
                const auto control = key.dwControlKeyState & (LEFT_CTRL_PRESSED | RIGHT_CTRL_PRESSED);
                if (task && (control || s.prompt.empty())) task->scroll = 0;
                if (!control) s.prompt.end();
                break;
            }
            case VK_BACK:
                if (key.dwControlKeyState & (LEFT_CTRL_PRESSED | RIGHT_CTRL_PRESSED)) s.prompt.erase_word_back(repeat);
                else s.prompt.backspace(repeat);
                break;
            case VK_DELETE:
                if (key.dwControlKeyState & (LEFT_CTRL_PRESSED | RIGHT_CTRL_PRESSED)) s.prompt.erase_word_forward(repeat);
                else s.prompt.erase_forward(repeat);
                break;
            case VK_RETURN: {
                const auto text = display_utf8(s.prompt.text());
                if (!text.empty()) s.prompt.remember();
                s.prompt.clear();
                const auto command = terminal_command::parse(text);
                if (std::holds_alternative<terminal_command::Quit>(command)) return false;
                if (const auto* submit = std::get_if<terminal_command::Submit>(&command)) {
                    if (submit->text.empty() && s.agent_overview) s.show_agent_task();
                    else if (!submit->text.empty()) {
                        root_failed = false;
                        runtime.submit(root, submit->text);
                    }
                } else if (std::holds_alternative<terminal_command::CancelRoot>(command)) {
                    runtime.cancel(root);
                } else if (const auto* cancel = std::get_if<terminal_command::CancelTarget>(&command)) {
                    runtime.cancel(cancel->id);
                } else if (std::holds_alternative<terminal_command::Help>(command)) {
                    s.help_visible = true;
                }
                break;
            }
            default:
                if (key.uChar.UnicodeChar >= 32) s.prompt.insert(key.uChar.UnicodeChar, repeat);
                break;
            }
        }
        s.dirty = true;
    }
    return true;
}

void Terminal::finish() {
    if (!interactive && screen_->stream_open) std::cout << '\n' << std::flush;
}

void test_terminal_transcript() {
    {
        TerminalComposer draft;
        for (const auto unit : std::wstring_view(L"abcd")) draft.insert(unit);
        draft.left(2);
        draft.insert(L'X', 2);
        draft.erase_forward();
        draft.backspace(2);
        if (draft.text() != L"abd" || draft.view(8, fit).caret_column != 2)
            throw std::runtime_error("Composer must support repeated keys and edits within a draft");
        draft.home();
        draft.insert(L'[');
        draft.end();
        draft.insert(L']');
        if (draft.text() != L"[abd]")
            throw std::runtime_error("Home and End must move the composer caret to its boundaries");
        draft.left(2);
        const auto clipped = draft.view(3, fit);
        if (clipped.text != L"abd" || clipped.caret_column != 2)
            throw std::runtime_error("Prompt scrolling must keep the glyph under the caret visible");

        draft.clear();
        draft.insert(L'A');
        draft.insert(L'\xd83d');
        if (draft.text() != L"A") throw std::runtime_error("Composer must wait for the low surrogate");
        draft.insert(L'\xde42');
        draft.insert(L'B');
        draft.left(2);
        const auto tight = draft.view(2, fit);
        if (tight.text != L"\U0001f642" || tight.caret_column != 0 ||
            draft.view(1, fit).text != L"A" || !draft.view(0, fit).text.empty())
            throw std::runtime_error("Tiny prompt widths must stay in bounds without clipping surrogate pairs");
        draft.right();
        draft.backspace();
        draft.insert(L'\xd83d');
        draft.insert(L'\xde42');
        draft.left();
        draft.erase_forward();
        if (draft.text() != L"AB" || draft.view(2, fit).caret_column != 1)
            throw std::runtime_error("Caret movement, backspace and delete must preserve whole surrogate pairs");

        draft.clear();
        for (const auto unit : std::wstring_view(L"first")) draft.insert(unit);
        draft.remember();
        draft.clear();
        for (const auto unit : std::wstring_view(L"second")) draft.insert(unit);
        draft.remember();
        draft.clear();
        draft.insert(L'x');
        if (!draft.history_previous() || draft.text() != L"second" ||
            !draft.history_previous() || draft.text() != L"first" || draft.history_previous())
            throw std::runtime_error("Prompt history must traverse newest to oldest and stop at its boundary");
        if (!draft.history_next() || draft.text() != L"second" ||
            !draft.history_next() || draft.text() != L"x" || draft.history_next())
            throw std::runtime_error("Prompt history must restore the draft after its newest entry");
    }

    Transcript encoded;
    encoded.append_bytes("A:\xff", false);
    encoded.append_bytes(":\xe2\x82", false);
    encoded.append_bytes("\xac:B", true);
    if (encoded.rows(80).front() != L"A:\ufffd:\u20ac:B")
        throw std::runtime_error("Console must retain valid Unicode while replacing malformed UTF-8");
    encoded.append_bytes("\n\xe2", false);
    encoded.flush();
    if (encoded.rows(80).back() != L"\ufffd")
        throw std::runtime_error("An incomplete UTF-8 character must be replaced at the end of a stream");

    Transcript transcript;
    transcript.append(L"ENTER read_file\n");
    for (auto i = 0; i < 4000; ++i) transcript.append(L"A tool result line retained in scrollback.\n");
    const auto& live = transcript.rows(60);
    if (live.front() != L"ENTER read_file" || live.size() != 4002)
        throw std::runtime_error("Scrollback must retain tool content beyond the visible screen");
    transcript.append(L"EXIT read_file\n");
    const auto& resized = transcript.rows(20);
    if (resized.front() != L"ENTER read_file" || resized[resized.size() - 2] != L"EXIT read_file")
        throw std::runtime_error("Resizing should preserve the full transcript");

    Transcript narrow;
    const auto wide_text = L"A\u6f22\u0301\U0001f642B";
    narrow.append(wide_text);
    if (narrow.rows(1) != std::vector<std::wstring>{L"A", L"?", L"?", L"B"} || !narrow.rows(0).empty())
        throw std::runtime_error("A narrow transcript should replace unfit glyphs without getting stuck");
    if (narrow.rows(2) != std::vector<std::wstring>{L"A", L"\u6f22\u0301", L"\U0001f642", L"B"} ||
        narrow.rows(16) != std::vector<std::wstring>{wide_text})
        throw std::runtime_error("Resizing should restore full wide glyphs, including UTF-16 pairs and combining marks");

    const auto cjk = fit(L"\uac00\u3042", 3);
    const auto halfwidth = fit(L"\uff76\u0301", 1);
    if (cjk.chars != 1 || cjk.columns != 2 || halfwidth.chars != 2 || halfwidth.columns != 1)
        throw std::runtime_error("Measure CJK, halfwidth kana, and nonspacing marks in console cells");

    TaskView first("agent-1"), second("agent-1");
    first.receive({"enter", "agent-1", "edit_file [call_alpha]"});
    second.receive({"enter", "agent-1", "edit_file [call_beta]"});
    second.receive({"tool_target", "agent-1", "edit_file [call_beta]", "game.html"});
    if (second.activity().first != L"Preparing edit_file game.html")
        throw std::runtime_error("Activity should identify the path while tool arguments are streaming");
    second.receive({"tool_ready", "agent-1", "edit_file [call_beta]", "game.html"});
    if (second.activity().first != L"Waiting for edit_file game.html")
        throw std::runtime_error("Activity should distinguish a queued tool");
    second.receive({"tool_running", "agent-1", "edit_file [call_beta]"});
    if (second.activity().first != L"Editing game.html")
        throw std::runtime_error("Activity should identify the executing tool and its target");
    first.receive({"tool_delta", "agent-1", "const snakes", "edit_file [call_alpha]"});
    second.receive({"tool_delta", "agent-1", "ctx.arc(", "edit_file [call_beta]"});
    first.receive({"enter", "agent-1", "cmd [call_other]"});
    first.receive({"tool_delta", "agent-1", " = 1;", "edit_file [call_alpha]"});
    first.receive({"tool_delta", "agent-1", "CMD-OUTPUT", "cmd output [call_other]"});
    second.receive({"tool_delta", "agent-1", "x, y);", "edit_file [call_beta]"});
    first.receive({"exit", "agent-1", "edit_file [call_alpha] success"});
    const auto first_rows = first.visible(100, 12);
    const auto second_rows = second.visible(100, 12);
    if (first_rows.size() != 7 || first_rows[1].text != L"const snakes = 1;" ||
        first_rows[2].tone != Tone::success || first_rows[6].text != L"CMD-OUTPUT" ||
        second_rows.size() != 2 || second_rows[1].text != L"ctx.arc(x, y);")
        throw std::runtime_error("Tool chunks must stay in their own stream when tasks overlap");

    TaskView history("agent-1");
    auto& reply = history.add(L"Reply", Tone::reply, "one\ntwo\nthree\nfour\nfive\n");
    if (const auto rows = history.visible(24, 2); rows.size() != 2 || rows.back().text != L"five")
        throw std::runtime_error("A live viewport should display the end of the transcript");
    history.scroll += history.page;
    if (const auto rows = history.visible(24, 2); rows.size() != 2 ||
        rows.front().text != L"two" || rows.back().text != L"three")
        throw std::runtime_error("Paging up should display earlier transcript rows");
    reply.append("six\nseven\n", false, true);
    if (const auto rows = history.visible(24, 2); rows.size() != 2 ||
        rows.front().text != L"two" || rows.back().text != L"three")
        throw std::runtime_error("Streaming output should not displace the current history page");
    history.scroll = 0;
    if (const auto rows = history.visible(24, 2); rows.size() != 2 || rows.back().text != L"seven")
        throw std::runtime_error("Returning live should display the newest transcript rows");

    const auto tiny = TuiLayout::for_terminal(10, 2);
    const auto compact = TuiLayout::for_terminal(23, 8);
    const auto standard = TuiLayout::for_terminal(80, 20);
    const auto wide_layout = TuiLayout::for_terminal(120, 20);
    const auto tall = TuiLayout::for_terminal(80, 30);
    if (tiny.mode != TuiLayoutMode::tiny || tiny.show_status() || tiny.body_rows(0) != 1 ||
        compact.mode != TuiLayoutMode::compact || compact.show_activity() ||
        standard.mode != TuiLayoutMode::standard || !standard.show_activity() ||
        wide_layout.mode != TuiLayoutMode::wide || !wide_layout.side_by_side() ||
        tall.mode != TuiLayoutMode::tall || tall.side_by_side())
        throw std::runtime_error("Named TUI breakpoints must produce stable responsive layout decisions");
    if (TuiLayout::for_terminal(80, 3).body_rows(8) != 0)
        throw std::runtime_error("Layout row accounting must not underflow in a constrained terminal");
}
