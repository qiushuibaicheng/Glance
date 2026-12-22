#pragma once
#include <windows.h>
#include <cstdint>

// Coordinates are physical pixels. All timings use the caller's monotonic clock.
namespace glance::edge {

constexpr bool inside(POINT p, const RECT& box) noexcept {
    return p.x >= box.left && p.x < box.right && p.y >= box.top && p.y < box.bottom;
}

constexpr long distance(POINT p, const RECT& screen, bool left) noexcept {
    return left ? p.x - screen.left : screen.right - 1 - p.x;
}

class Dwell {
    RECT screen_{};
    bool left_{}, blocked_{}, pending_{};
    long y_{};
    std::uint64_t since_{};

public:
    bool pending() const noexcept { return pending_; }
    void requireExit() noexcept { pending_ = false; blocked_ = true; }

    bool update(POINT p, const RECT& s, bool left, bool dragging, std::uint64_t now) noexcept {
        if (left != left_ || s.left != screen_.left || s.right != screen_.right ||
            s.top != screen_.top || s.bottom != screen_.bottom) {
            pending_ = false;
            left_ = left;
            screen_ = s;
        }
        const auto dx = distance(p, s, left);
        if (dx >= 12) blocked_ = false;
        if (dragging && dx >= 0 && dx < 3) requireExit();
        const long h = s.bottom - s.top;
        const long dy = p.y - s.top - h / 2;
        if (blocked_ || dx < 0 || dx >= 3 || dy * 100 < -15 * h || dy * 100 > 15 * h) {
            pending_ = false;
            return false;
        }
        if (!pending_ || p.y < y_ - 6 || p.y > y_ + 6) {
            pending_ = true;
            y_ = p.y;
            since_ = now;
        }
        if (now - since_ < 350) return false;
        requireExit();
        return true;
    }
};

// Bridge the inset between screen edge and panel, including the approach to a
// short loading panel. The pointer may still be above or below the final list.
constexpr bool inReach(POINT p, const RECT& panel, POINT anchor, bool left, int pad) noexcept {
    if (inside(p, {panel.left - pad, panel.top - pad, panel.right + pad, panel.bottom + pad}))
        return true;
    const bool gap = left ? p.x >= anchor.x - 3 && p.x <= panel.left + pad
                          : p.x <= anchor.x + 3 && p.x >= panel.right - pad;
    return gap && (p.y >= panel.top - pad || p.y >= anchor.y - pad) &&
                  (p.y <= panel.bottom + pad || p.y <= anchor.y + pad);
}

} // namespace glance::edge
