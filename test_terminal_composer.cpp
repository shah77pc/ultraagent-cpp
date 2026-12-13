#include "terminal_composer.hpp"

#include <iostream>
#include <string_view>

namespace {
int failures = 0;
void expect(bool condition, const char* message) {
    if (!condition) { std::cerr << "FAIL: " << message << '\n'; ++failures; }
}

struct Extent { std::size_t chars = 0, columns = 0; };
Extent fit(std::wstring_view text, std::size_t width) {
    const auto count = text.size() < width ? text.size() : width;
    return {count, count};
}
}

int main() {
    TerminalComposer composer;
    composer.insert(L'a'); composer.insert(L'b'); composer.insert(L'c');
    composer.left(); composer.insert(L'X');
    expect(composer.text() == L"abXc", "insertion follows the caret");
    composer.backspace(); composer.erase_forward();
    expect(composer.text() == L"ab", "backspace and delete edit around the caret");

    composer.clear();
    for (const auto ch : std::wstring(L"one two-three")) composer.insert(ch);
    composer.word_left();
    expect(composer.view(20, fit).caret_column == 8, "word-left stops at the beginning of the final word");
    composer.end(); composer.erase_word_back();
    expect(composer.text() == L"one two-", "word deletion treats punctuation separately");
    composer.home(); composer.word_right();
    expect(composer.view(20, fit).caret_column == 4, "word-right skips following spaces");

    composer.end(); composer.remember(); composer.clear();
    for (const auto ch : std::wstring(L"draft")) composer.insert(ch);
    expect(composer.history_previous() && composer.text() == L"one two-", "history recalls submitted text");
    expect(composer.history_next() && composer.text() == L"draft", "history restores the unsent draft");

    composer.end();
    const auto narrow = composer.view(3, fit);
    expect(narrow.text == L"aft" && narrow.caret_column == 3 && narrow.clipped_left,
           "narrow view follows the caret and reports left clipping");
    composer.home();
    const auto leading = composer.view(3, fit);
    expect(leading.text == L"dra" && leading.clipped_right, "leading view reports right clipping");

    composer.clear();
    composer.insert(static_cast<wchar_t>(0xd83d));
    expect(composer.empty(), "pending high surrogate is not exposed");
    composer.insert(static_cast<wchar_t>(0xde00));
    expect(composer.text().size() == 2, "surrogate pair is inserted atomically");
    composer.left(); composer.erase_forward();
    expect(composer.empty(), "caret movement and deletion preserve surrogate pairs");

    if (failures) return 1;
    std::cout << "TUI composer tests passed\n";
    return 0;
}
