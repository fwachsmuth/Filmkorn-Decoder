// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#pragma once
#include "cineprint.hpp"
namespace filmkorn_test {
using cineprint::FilmCurve;
using Triple = std::array<double, 3>;
struct NegativeVector {
    FilmCurve model;
    Triple base, signal, gamma, scale, expected, quantizedExpected;
};
struct FlatVector {
    int x;
    Triple rgb, brightness;
};
struct ToeSweepVector {
    double exposure, signal, expected;
};
struct ToeSweep {
    double base, gamma;
    std::vector<ToeSweepVector> vectors;
};

struct MonoFixture {
    Triple signal, weights;
    double gamma, straight, toe;
};
struct MatrixFixture {
    Triple signal, black, row;
    double red;
};
} // namespace filmkorn_test
