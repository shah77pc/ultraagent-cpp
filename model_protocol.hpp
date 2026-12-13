#pragma once

#include <json.hpp>

#include <functional>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>

namespace model_protocol {
using Json = nlohmann::json;

std::string make_instructions(bool tools, std::string_view system_prompt);
Json text_message(std::string_view role, std::string text);

// Build an ordinary UTF-8 Responses WebSocket request.
Json make_request(const std::string& model, const std::string& instructions,
                  const Json& input, const Json& tools, const std::string& previous);

// Only validated completed output and content-free tool start notices reach the runtime.
std::optional<Json> normalize_event(const Json& event, const Json& tools);

struct Exchange {
    std::function<void(const Json&)> send;
    std::function<Json()> receive;
    std::function<void(const Json&)> emit;
};

// One per task. Use incremental requests normally. Retry malformed responses
// with a bounded backoff, replaying only accepted application history.
class Conversation {
public:
    void request(const std::string& model, const std::string& instructions, const Json& input,
                 const Json& tools, const std::string& previous, const Exchange& io,
                 std::stop_token stop = {});
private:
    Json history_ = Json::array();
};
}
