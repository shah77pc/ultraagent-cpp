#pragma once
#include "transport.hpp"

#include <filesystem>
#include <memory>
#include <optional>

class CommandService {
public:
    using Active = std::function<bool()>;
    using Output = std::function<void(std::string)>;
    using Completion = std::function<void(std::optional<Json>, std::string)>;

    explicit CommandService(std::filesystem::path root);
    ~CommandService();

    bool submit(std::string command, Active active, Output output, Completion completed);
    void close();

private:
    struct State;
    std::unique_ptr<State> state_;
};
