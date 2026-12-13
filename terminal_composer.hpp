#pragma once

#include <cstddef>
#include <cwctype>
#include <optional>
#include <string>
#include <string_view>
#include <vector>
class TerminalComposer {
public:
    struct View {
        std::wstring_view text;
        std::size_t caret_column = 0;
        // Renderers can expose these non-colour cues instead of making
        // horizontally clipped input discoverable by colour alone.
        bool clipped_left = false;
        bool clipped_right = false;
    };

    std::wstring_view text() const { return draft_; }
    bool empty() const { return draft_.empty(); }

    void insert(wchar_t unit, std::size_t count = 1) {
        // Win32 key records deliver one UTF-16 unit at a time. Do not
        // expose an unpaired high surrogate to repaint or caret movement.
        if (high(unit)) {
            pending_high_ = unit;
            return;
        }
        if (low(unit)) {
            if (!pending_high_) return;
            std::wstring pairs(count * 2, pending_high_);
            for (std::size_t i = 1; i < pairs.size(); i += 2) pairs[i] = unit;
            draft_.insert(caret_, pairs);
            caret_ += pairs.size();
        } else {
            draft_.insert(caret_, count, unit);
            caret_ += count;
        }
        pending_high_ = 0;
    }

    void left(std::size_t count = 1) {
        pending_high_ = 0;
        while (count && caret_) {
            caret_ = previous(caret_);
            --count;
        }
    }

    void right(std::size_t count = 1) {
        pending_high_ = 0;
        while (count && caret_ < draft_.size()) {
            caret_ = next(caret_);
            --count;
        }
    }

    // Word operations provide the conventional Ctrl+Arrow/Ctrl+Backspace
    // behaviour without splitting UTF-16 surrogate pairs. Punctuation is a
    // separate run, so moving through paths and command flags remains useful.
    void word_left(std::size_t count = 1) {
        pending_high_ = 0;
        while (count-- && caret_) {
            while (caret_ && category_at(previous(caret_)) == Category::space) caret_ = previous(caret_);
            if (!caret_) continue;
            const auto category = category_at(previous(caret_));
            while (caret_ && category_at(previous(caret_)) == category) caret_ = previous(caret_);
        }
    }

    void word_right(std::size_t count = 1) {
        pending_high_ = 0;
        while (count-- && caret_ < draft_.size()) {
            const auto category = category_at(caret_);
            while (caret_ < draft_.size() && category_at(caret_) == category) caret_ = next(caret_);
            while (caret_ < draft_.size() && category_at(caret_) == Category::space) caret_ = next(caret_);
        }
    }

    void home() { pending_high_ = 0; caret_ = 0; }
    void end() { pending_high_ = 0; caret_ = draft_.size(); }
    void clear() { draft_.clear(); home(); }

    void backspace(std::size_t count = 1) {
        const auto end = caret_;
        left(count);
        draft_.erase(caret_, end - caret_);
    }

    void erase_forward(std::size_t count = 1) {
        const auto start = caret_;
        right(count);
        draft_.erase(start, caret_ - start);
        caret_ = start;
    }

    void erase_word_back(std::size_t count = 1) {
        const auto end = caret_;
        word_left(count);
        draft_.erase(caret_, end - caret_);
    }

    void erase_word_forward(std::size_t count = 1) {
        const auto start = caret_;
        word_right(count);
        draft_.erase(start, caret_ - start);
        caret_ = start;
    }
    // Remember submitted prompts and navigate them without losing the draft
    // that was present when history navigation began.
    void remember() {
        if (!draft_.empty() && (history_.empty() || history_.back() != draft_)) history_.push_back(draft_);
        history_index_.reset();
        saved_draft_.clear();
    }

    bool history_previous() {
        if (history_.empty()) return false;
        if (!history_index_) {
            saved_draft_ = draft_;
            history_index_ = history_.size() - 1;
        } else if (*history_index_ != 0) {
            --*history_index_;
        } else return false;
        select_history();
        return true;
    }

    bool history_next() {
        if (!history_index_) return false;
        if (++*history_index_ < history_.size()) select_history();
        else {
            draft_ = std::move(saved_draft_);
            history_index_.reset();
            end();
        }
        return true;
    }


    template<class Fit>
    View view(std::size_t width, Fit fit) const {
        if (!width) return {{}, 0, caret_ != 0, caret_ != draft_.size()};
        const auto line = text();
        // Leave space for the glyph under the caret, if it fits, and
        // walk back by whole code points for as much context as possible.
        const auto caret_fit = caret_ == line.size() ? decltype(fit(line, width)){} :
            fit(line.substr(caret_, next(caret_) - caret_), width);
        const auto under_caret = caret_fit.columns <= width ? caret_fit.columns : width;
        auto start = caret_;
        std::size_t column = 0;
        while (start && column <= width - under_caret) {
            const auto before = previous(start);
            const auto available = width - under_caret - column;
            const auto glyph = fit(line.substr(before, start - before), available);
            if (glyph.chars != start - before || glyph.columns > available) break;
            column += glyph.columns;
            start = before;
        }
        const auto visible = line.substr(start);
        const auto fitted = fit(visible, width);
        const auto chars = fitted.chars <= visible.size() ? fitted.chars : visible.size();
        return {visible.substr(0, chars), column, start != 0, start + chars < line.size()};
    }
private:
    enum class Category { space, word, punctuation };

    static bool high(wchar_t unit) { return unit >= 0xd800 && unit <= 0xdbff; }
    static bool low(wchar_t unit) { return unit >= 0xdc00 && unit <= 0xdfff; }

    Category category_at(std::size_t index) const {
        const auto unit = draft_[index];
        if (std::iswspace(static_cast<wint_t>(unit))) return Category::space;
        if (std::iswalnum(static_cast<wint_t>(unit)) || unit == L'_') return Category::word;
        return Category::punctuation;
    }

    std::size_t previous(std::size_t index) const {
        --index;
        return index && low(draft_[index]) && high(draft_[index - 1]) ? index - 1 : index;
    }

    std::size_t next(std::size_t index) const {
        return high(draft_[index]) && index + 1 < draft_.size() && low(draft_[index + 1]) ? index + 2 : index + 1;
    }
    void select_history() {
        draft_ = history_[*history_index_];
        end();
    }

    std::wstring draft_;
    std::size_t caret_ = 0;
    wchar_t pending_high_ = 0;
    std::vector<std::wstring> history_;
    std::optional<std::size_t> history_index_;
    std::wstring saved_draft_;
};
