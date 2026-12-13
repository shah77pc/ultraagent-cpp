#pragma once

#include <string>

struct Event {
    std::string kind;
    std::string agent;
    std::string text;
    std::string channel{};
    std::string task{};
};
