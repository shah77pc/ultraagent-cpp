#pragma once

#include <memory>
#include <string>

class Runtime;

class Terminal {
public:
    Terminal();
    ~Terminal();

    bool interactive = false;
    bool root_failed = false;

    void update(Runtime& runtime, const std::string& root);
    bool input(Runtime& runtime, const std::string& root);
    void finish();

private:
    struct Screen;
    std::unique_ptr<Screen> screen_;
};

void test_terminal_transcript();
