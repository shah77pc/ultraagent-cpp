#include "terminal_command.hpp"

#include <cassert>
#include <string>
#include <variant>

using namespace terminal_command;

int main() {
    auto submit = parse("  write tests  ");
    assert(std::get<Submit>(submit).text == "write tests");
    assert(std::get<Submit>(parse("   ")).text.empty());
    assert(std::get<Submit>(parse("//cancel agent-2")).text == "/cancel agent-2");

    assert(std::holds_alternative<Quit>(parse(" /quit\t")));
    assert(std::holds_alternative<Help>(parse("/help")));
    assert(std::holds_alternative<CancelRoot>(parse("/cancel")));
    assert(std::get<CancelTarget>(parse("/cancel   agent-2 ")).id == "agent-2");

    assert(std::get<Invalid>(parse("/quit now")).message == "/quit does not accept an argument");
    assert(std::get<Invalid>(parse("/wat ever")).message == "Unknown command: /wat");
    assert(std::get<Invalid>(parse("/help me")).message == "/help does not accept an argument");
}
