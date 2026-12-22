#include "../native/edge.h"
#include <cstdio>

// No window, live pointer, wall clock or system hook is involved.
#define CHECK(expression) do { if (!(expression)) { std::fprintf(stderr, "Edge test failed on line %d\n", __LINE__); return 1; } } while (false)

int main() {
    constexpr RECT mainScreen{0, 0, 1920, 1080};
    constexpr RECT secondary{-1920, -100, 0, 980};
    using namespace glance::edge;
    Dwell dwell;
    const auto right = [&](long x, long y, unsigned t) {
        return dwell.update({x, y}, mainScreen, false, false, t);
    };
    CHECK(!right(1916, 540, 0) && !dwell.pending());
    CHECK(!right(1919, 377, 100) && !dwell.pending());
    CHECK(!right(1919, 703, 200) && !dwell.pending());
    CHECK(!right(1917, 378, 300) && dwell.pending());
    CHECK(!right(1919, 380, 649) && right(1919, 380, 650) && !dwell.pending());
    CHECK(!right(1919, 380, 1100) && !right(1908, 380, 1200) && !right(1919, 380, 1700));
    CHECK(!right(1907, 540, 1800) && !right(1919, 702, 1900) && right(1919, 702, 2250));

    dwell = {};
    CHECK(!dwell.update({1919, 540}, mainScreen, false, true, 0));
    CHECK(!right(1919, 540, 400) && !right(1919, 540, 900) && !dwell.pending());
    CHECK(!right(1800, 540, 1000) && !right(1919, 540, 1100) && !right(1800, 540, 1200));
    CHECK(!right(1919, 540, 1500) && !right(1919, 547, 1850) && !right(1919, 547, 2199));
    CHECK(!dwell.update({-1, 440}, secondary, false, false, 2300));
    constexpr POINT left{-1920, 440};
    CHECK(!dwell.update(left, secondary, true, false, 2700));
    CHECK(!dwell.update(left, secondary, true, false, 3049));
    CHECK(dwell.update(left, secondary, true, false, 3050));

    constexpr RECT box{-1908, 330, -1578, 550};
    CHECK(inReach({-1919, 440}, box, left, true, 5));
    CHECK(inReach({-1800, 440}, box, left, true, 5));
    CHECK(!inReach({-1500, 440}, box, left, true, 5));
    constexpr RECT shortPanel{1564, 480, 1908, 600};
    CHECK(inReach({1917, 415}, shortPanel, {1919, 390}, false, 5));
    CHECK(!inReach({1917, 340}, shortPanel, {1919, 390}, false, 5));
    std::puts("Edge gesture checks passed");
    return 0;
}
