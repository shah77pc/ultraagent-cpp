#include "tui_layout.hpp"

#include <cstddef>
#include <iostream>
#include <limits>

namespace {
int failures = 0;

void expect(bool condition, const char* description) {
    if (!condition) {
        std::cerr << "FAIL: " << description << '\n';
        ++failures;
    }
}

void expect_mode(std::size_t width, std::size_t height, TuiLayoutMode mode) {
    const auto layout = TuiLayout::for_terminal(width, height);
    if (layout.mode != mode) {
        std::cerr << "FAIL: unexpected mode at " << width << 'x' << height << '\n';
        ++failures;
    }
}
} // namespace

int main() {
    // Exercise every threshold on both sides: terminal resize events commonly
    // land exactly on these dimensions.
    expect_mode(11, 24, TuiLayoutMode::tiny);
    expect_mode(12, 2, TuiLayoutMode::tiny);
    expect_mode(12, 3, TuiLayoutMode::compact);
    expect_mode(23, 24, TuiLayoutMode::compact);
    expect_mode(24, 6, TuiLayoutMode::standard);
    expect_mode(109, 24, TuiLayoutMode::tall);
    expect_mode(110, 6, TuiLayoutMode::wide);
    expect_mode(110, 24, TuiLayoutMode::wide); // Width takes precedence over tall.

    for (std::size_t width = 0; width != 125; ++width) {
        for (std::size_t height = 0; height != 32; ++height) {
            const auto layout = TuiLayout::for_terminal(width, height);
            expect(layout.width == width && layout.height == height,
                   "layout must preserve terminal dimensions");
            expect(layout.reserved_bottom() <= 2,
                   "bottom reservation must stay bounded");
            expect(layout.body_rows(0) <= height,
                   "body rows must not exceed terminal height");
            expect(!layout.side_by_side() || width >= 110,
                   "side-by-side panes require wide mode");
            expect(layout.pane_columns().total() == width,
                   "pane allocation must consume the drawable width");
        }
    }

    const auto ordinary = TuiLayout::for_terminal(80, 20);
    expect(ordinary.body_rows(0) == 18, "status and input reserve two rows");
    expect(ordinary.body_rows(18) == 0, "used rows saturate body capacity");
    expect(ordinary.body_rows(std::numeric_limits<std::size_t>::max()) == 0,
           "body row accounting must not wrap on an oversized used count");

    const auto wide = TuiLayout::for_terminal(120, 24).pane_columns();
    expect(wide.primary > wide.companion, "focused pane must be wider than context pane");
    expect(wide.total() == 120, "wide pane allocation must consume terminal width");

    if (failures) return 1;
    std::cout << "TUI layout boundary tests passed\n";
    return 0;
}
