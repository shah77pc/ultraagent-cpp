#pragma once

#include <string>
#include <string_view>
#include <variant>

namespace terminal_command {

struct Submit { std::string text; };
struct Quit {};
struct CancelRoot {};
struct CancelTarget { std::string id; };
struct Help {};
struct Invalid { std::string message; };

using Command = std::variant<Submit, Quit, CancelRoot, CancelTarget, Help, Invalid>;

inline std::string_view trim(std::string_view value) {
    constexpr std::string_view whitespace = " \t\r\n";
    const auto first = value.find_first_not_of(whitespace);
    if (first == std::string_view::npos) return {};
    return value.substr(first, value.find_last_not_of(whitespace) - first + 1);
}

// Parse only the command envelope. Runtime-dependent checks (for example,
// whether an agent exists) deliberately remain with the caller.
inline Command parse(std::string_view input) {
    const auto text = trim(input);
    if (text.empty()) return Submit{""};
    if (!text.starts_with('/')) return Submit{std::string(text)};
    if (text.starts_with("//")) return Submit{std::string(text.substr(1))};

    const auto separator = text.find_first_of(" \t\r\n");
    const auto name = text.substr(0, separator);
    const auto argument = separator == std::string_view::npos ? std::string_view{} : trim(text.substr(separator));

    if (name == "/quit")
        return argument.empty() ? Command{Quit{}} : Command{Invalid{"/quit does not accept an argument"}};
    if (name == "/help")
        return argument.empty() ? Command{Help{}} : Command{Invalid{"/help does not accept an argument"}};
    if (name == "/cancel")
        return argument.empty() ? Command{CancelRoot{}} : Command{CancelTarget{std::string(argument)}};
    return Invalid{"Unknown command: " + std::string(name)};
}

} // namespace terminal_command
