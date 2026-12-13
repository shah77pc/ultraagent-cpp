#pragma once

#include <cstddef>

enum class TuiLayoutMode { tiny, compact, standard, wide, tall };

struct TuiLayout {
    struct PaneColumns {
        std::size_t primary = 0;
        std::size_t gap = 0;
        std::size_t companion = 0;

        bool split() const { return companion != 0; }
        std::size_t total() const { return primary + gap + companion; }
    };

    std::size_t width = 0;
    std::size_t height = 0;
    TuiLayoutMode mode = TuiLayoutMode::tiny;

    static TuiLayout for_terminal(std::size_t width, std::size_t height) {
        TuiLayout result{width, height};
        if (height < 3 || width < 12) result.mode = TuiLayoutMode::tiny;
        else if (height < 6 || width < 24) result.mode = TuiLayoutMode::compact;
        else if (width >= 110) result.mode = TuiLayoutMode::wide;
        else if (height >= 24) result.mode = TuiLayoutMode::tall;
        else result.mode = TuiLayoutMode::standard;
        return result;
    }

    bool show_status() const { return height >= 3; }
    bool show_header() const { return height >= 6; }
    bool show_activity() const { return height >= 10 && width >= 32; }
    bool side_by_side() const { return mode == TuiLayoutMode::wide; }
    std::size_t reserved_bottom() const { return show_status() ? 2 : 1; }

    std::size_t body_rows(std::size_t used) const {
        const auto bottom = reserved_bottom();
        if (bottom >= height) return 0;
        const auto available = height - bottom;
        return used < available ? available - used : 0;
    }

    // The active conversation is deliberately wider than the context pane.
    // This preserves readable prose while still exposing concurrent work.
    PaneColumns pane_columns(std::size_t requested_gap = 1) const {
        if (!side_by_side() || width <= requested_gap) return {width, 0, 0};
        const auto content = width - requested_gap;
        const auto primary = content * 3 / 5;
        return {primary, requested_gap, content - primary};
    }

    bool can_show_companion(std::size_t body_rows) const {
        return body_rows >= (side_by_side() ? 3u : 7u);
    }
};
