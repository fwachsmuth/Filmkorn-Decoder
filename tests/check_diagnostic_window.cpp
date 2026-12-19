// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#include "rectangle_commit.hpp"
#include "window.hpp"
#include <algorithm>
#include <array>
#include <cstring>

int main()
{
    const std::array<int,4> old{3,4,10,12};
    for (int fail=0; fail<4; ++fail) {
        auto actual = old;
        int writes = 0;
        try {
            cineprint::commitRectangle({5,6,14,18},[&](size_t i) { return actual[i]; },
                [&](size_t i,int v) {
                    actual[i] = v;
                    if (writes++ == fail) throw std::runtime_error("injected edge failure");
                });
            return 13;
        } catch (const std::runtime_error&) {}
        if (actual != old) return 14;
    }

    // Distinct origins, padded rows, output stored upside down. Compare all
    // bytes, including untouched padding, a NaN payload and negative zero.
    std::array<std::uint32_t, 4 * 19> input, output, expected;
    for (unsigned i = 0; i < input.size(); ++i) input[i] = 0x40000000 + i;
    input[19 + 4] = 0x7fc00042;
    input[19 + 5] = 0x80000000;
    output.fill(0xdeadbeef);
    expected = output;
    cineprint::Buffer source{input.data(), {-4,8,0,12}, 19*4};
    cineprint::Buffer destination{output.data()+3*19, {-3,9,1,13}, -19*4};
    OfxRectI window{-3,9,-1,11};
    if (!source.covers(window) || !destination.covers(window)) return 1;
    if (source.covers({-5,8,0,12})) return 2;
    std::copy_n(input.begin()+19+4, 8, expected.begin()+3*19);
    std::copy_n(input.begin()+38+4, 8, expected.begin()+2*19);
    if (!cineprint::copyWindow(source, destination, window, [] { return false; })) return 3;
    if (output != expected) return 4;
    output.fill(0);
    if (cineprint::copyWindow(source, destination, window, [] { return true; })) return 5;
    if (!std::all_of(output.begin(), output.end(), [](auto value) { return value == 0; })) return 6;

    // Error delivery covers the requested window even after an earlier partial
    // render. Separate windows produce the same pattern and preserve padding.
    std::array<float, 3 * 69> warning, split;
    warning.fill(-2);
    split = warning;
    const OfxRectI full{15,20,31,23};
    cineprint::Buffer direct{warning.data()+2*69,full,-69*4};
    cineprint::Buffer pieces{split.data()+2*69,full,-69*4};
    const auto run = [] { return false; };
    if (!cineprint::paintRenderError(direct,full,run)) return 7;
    if (!cineprint::paintRenderError(pieces,{15,20,26,23},run)
        || !cineprint::paintRenderError(pieces,{26,20,31,23},run) || split != warning) return 8;
    if (cineprint::paintRenderError(pieces,{14,20,26,23},run)
        || cineprint::paintRenderError(pieces,full,[] { return true; }) || split != warning) return 9;
    bool magenta = false, black = false;
    for (int y=full.y1;y<full.y2;++y) for (int x=full.x1;x<full.x2;++x) {
        const auto p = direct.pixel(x,y);
        if (p[0] != p[2] || (p[0] != 1 && p[0] != 0) || p[1] != 0 || p[3] != 1) return 10;
        magenta |= p[0] == 1;
        black |= p[0] == 0;
    }
    for (int row=0; row<3; ++row)
        for (int i=64; i<69; ++i) if (warning[row*69+i] != -2) return 11;
    return magenta && black ? 0 : 12;
}
