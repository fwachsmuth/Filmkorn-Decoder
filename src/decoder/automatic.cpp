// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#include "automatic.hpp"
#include "film_base.hpp"
#include "scanner_input.hpp"
#include <algorithm>
#include <cmath>
#include <limits>

namespace cineprint {
namespace {
using Mask = std::vector<std::uint8_t>;
using Triplet = std::array<double, 3>;
int area(Rectangle r) { return (r.right - r.left) * (r.bottom - r.top); }

int gridExtent(int side,int longest) {
    return std::max(1,(side*std::min(338,longest)+longest/2)/longest);
}

struct Grid {
    Geometry native;
    int w, h;
    std::vector<Triplet> rgb;
    Mask clip;
    std::vector<double> minimum;

    Grid(Geometry g, const ReconstructionSettings &settings, const NativeReference &ref,const FilmGrid* mapped=nullptr) : native(g) {
        if (!supportedRaster(g) || !ref.read ||
            (!ref.clipped.empty() && ref.clipped.size() != std::size_t(g.width) * g.height))
            throw std::invalid_argument("Invalid native reference or clipping mask");
        const int longest = std::max(g.width, g.height);
        w = gridExtent(g.width,longest);
        h = gridExtent(g.height,longest);
        if (std::min(w, h) < 16)
            throw std::invalid_argument("Reference too narrow for automatic selection. Use a manual region");
        rgb.resize(w * h);
        clip.resize(w * h);
        minimum.assign(w * h, std::numeric_limits<double>::infinity());
        const ScannerSignalReconstruction scanner(settings);
        for (int j = 0; j < h; ++j)
            for (int i = 0; i < w; ++i) {
                const auto r = nativeRect({i, j, i + 1, j + 1});
                const int k = j * w + i;
                for (int y = r.top; y < r.bottom; ++y)
                    for (int x = r.left; x < r.right; ++x) {
                        const auto p = scanner.reconstruct(ref.pixel(x, y), settings.decodedSource).pixel();
                        if (mapped && p.alpha!=1) clip[k]=1;
                        const auto value=mapped && mapped->correct ? mapped->correct(p.rgb,x,y) : p.rgb;
                        for (int c = 0; c < 3; ++c) {
                            rgb[k][c] += value[c];
                            minimum[k] = std::min(minimum[k], double(p.rgb[c]));
                        }
                        if (!ref.clipped.empty()) {
                            auto flags = ref.clipped[std::size_t(y) * g.width + x];
                            clip[k] |= (flags[0] || flags[1] || flags[2]);
                        }
                    }
                for (double &v : rgb[k])
                    v /= area(r);
            }
    }

    Rectangle nativeRect(Rectangle r) const {
        return {r.left * native.width / w, r.top * native.height / h, r.right * native.width / w,
                r.bottom * native.height / h};
    }
};

double quantile(std::vector<double> &values, unsigned percent) {
    if (values.empty())
        throw NoRepresentativeArea("Insufficient supported reference samples");
    const auto middle = values.begin() + (values.size() - 1) * percent / 100;
    std::nth_element(values.begin(), middle, values.end());
    return *middle;
}

Triplet levels(const std::vector<Triplet> &rgb, const Mask &mask, unsigned percent) {
    Triplet result{};
    for (int c = 0; c < 3; ++c) {
        std::vector<double> values;
        for (std::size_t i = 0; i < rgb.size(); ++i)
            if (mask.empty() || mask[i])
                values.push_back(rgb[i][c]);
        result[c] = quantile(values, percent);
    }
    return result;
}

Mask aperture(const Grid &g, double threshold) {
    const auto level = levels(g.rgb, {}, 85);
    for (double v : level)
        if (!(v > 0))
            throw ApertureNotDetected("Insufficient illuminated signal");
    Mask pending(g.w * g.h), result(pending.size());
    for (std::size_t i = 0; i < pending.size(); ++i) {
        int lit = 0;
        for (int c = 0; c < 3; ++c)
            lit += g.rgb[i][c] > threshold * level[c];
        pending[i] = lit >= 2;
    }
    std::vector<int> component, best;
    for (int first = 0; first < g.w * g.h; ++first)
        if (pending[first]) {
            component.assign(1, first);
            pending[first] = 0;
            auto visit = [&](int i) {
                if (pending[i]) {
                    pending[i] = 0;
                    component.push_back(i);
                }
            };
            for (std::size_t j = 0; j < component.size(); ++j) {
                const int i = component[j], x = i % g.w;
                if (x > 0)
                    visit(i - 1);
                if (x + 1 < g.w)
                    visit(i + 1);
                if (i >= g.w)
                    visit(i - g.w);
                if (i < (g.h - 1) * g.w)
                    visit(i + g.w);
            }
            if (component.size() > best.size())
                best = component;
        }
    if (best.size() < pending.size() / 12)
        throw ApertureNotDetected("Illuminated region is too small. Select a reference region");
    for (int i : best)
        result[i] = 1;
    return result;
}

Mask erode(const Grid &g, const Mask &mask, int radius) {
    Mask result(mask.size());
    const int stride = g.w + 1;
    std::vector<int> sums(stride * (g.h + 1));
    for (int y = 0; y < g.h; ++y) {
        int row = 0;
        for (int x = 0; x < g.w; ++x) {
            row += mask[y * g.w + x];
            sums[(y + 1) * stride + x + 1] = sums[y * stride + x + 1] + row;
        }
    }
    const int side = 2 * radius + 1;
    for (int y = radius; y < g.h - radius; ++y)
        for (int x = radius; x < g.w - radius; ++x) {
            const int k = (y - radius) * stride + x - radius;
            result[y * g.w + x] =
                sums[k + side * stride + side] - sums[k + side * stride] - sums[k + side] + sums[k] ==
                side * side;
        }
    return result;
}

Rectangle largestRectangle(const Grid &g, const Mask &mask) {
    std::vector<int> heights(g.w + 1);
    std::vector<std::pair<int, int>> stack;
    Rectangle best{};
    for (int y = 0; y < g.h; ++y) {
        stack.clear();
        for (int x = 0; x <= g.w; ++x) {
            const int height = x < g.w && mask[y * g.w + x] ? heights[x] + 1 : 0;
            heights[x] = height;
            int left = x;
            while (!stack.empty() && stack.back().second > height) {
                const auto last = stack.back();
                stack.pop_back();
                left = last.first;
                Rectangle r{left, y + 1 - last.second, x, y + 1};
                if (area(r) > area(best))
                    best = r;
            }
            if (stack.empty() || stack.back().second < height)
                stack.emplace_back(left, height);
        }
    }
    return best;
}

// Only relax the search mask. The 7 x 7 median in the flat calculator still
// sees the original samples. Read the unchanged mask so nearby defects cannot
// qualify one another or grow into an edge, scratch or larger obstruction.
Mask allowIsolatedDust(const Grid &g, const Mask &clean, const Mask &dark) {
    Mask result = clean;
    constexpr int guard = 3;
    const auto isolated = [&](int x, int y) {
        for (int j = -guard; j < 2 + guard; ++j)
            for (int i = -guard; i < 2 + guard; ++i) {
                const int k = (y + j) * g.w + x + i;
                const bool inside = i >= 0 && i < 2 && j >= 0 && j < 2;
                if (g.clip[k] || (!clean[k] && !(inside && dark[k])))
                    return false;
            }
        return true;
    };
    for (int y = guard; y < g.h - 1 - guard; ++y)
        for (int x = guard; x < g.w - 1 - guard; ++x) {
            const int k = y * g.w + x;
            if ((dark[k] || dark[k + 1] || dark[k + g.w] || dark[k + g.w + 1]) && isolated(x, y))
                result[k] = result[k + 1] = result[k + g.w] = result[k + g.w + 1] = 1;
        }
    return result;
}

// Coarse medians only screen the sampling support. The stored gains always come
// from the existing v1 calculator. Extend unsupported tile centers by proximity.
struct GateSupport {
    Mask strict, tolerant;
};
GateSupport screened(const Grid &g, const Mask &inner) {
    const int cols = std::min(32, std::max(2, g.w / 6)), rows = std::min(24, std::max(2, g.h / 6));
    std::vector<Triplet> tiles(cols * rows);
    std::vector<int> known;
    for (int y = 0; y < rows; ++y)
        for (int x = 0; x < cols; ++x) {
            Rectangle r{x * g.w / cols, y * g.h / rows, (x + 1) * g.w / cols, (y + 1) * g.h / rows};
            std::vector<Triplet> pixels;
            for (int j = r.top; j < r.bottom; ++j)
                for (int i = r.left; i < r.right; ++i)
                    if (inner[j * g.w + i] && !g.clip[j * g.w + i])
                        pixels.push_back(g.rgb[j * g.w + i]);
            if (10 * int(pixels.size()) < 7 * area(r))
                continue;
            const auto m = levels(pixels, {}, 50);
            if (*std::min_element(m.begin(), m.end()) <= 0)
                continue;
            known.push_back(y * cols + x);
            tiles[y * cols + x] = m;
        }
    if (known.size() < 4)
        throw std::domain_error("Insufficient unclipped empty-gate support");
    for (int i = 0; i < cols * rows; ++i)
        if (tiles[i][0] == 0) {
            int distance = std::numeric_limits<int>::max(), closest = 0;
            for (int k : known) {
                const int dx = i % cols - k % cols, dy = i / cols - k / cols, d = dx * dx + dy * dy;
                if (d < distance) {
                    distance = d;
                    closest = k;
                }
            }
            tiles[i] = tiles[closest];
        }
    auto relative = g.rgb;
    for (int y = 0; y < g.h; ++y)
        for (int x = 0; x < g.w; ++x) {
            const double xx = std::clamp((x + .5) * cols / g.w - .5, 0., double(cols - 1));
            const double yy = std::clamp((y + .5) * rows / g.h - .5, 0., double(rows - 1));
            const int l = int(xx), t = int(yy), r = std::min(cols - 1, l + 1), b = std::min(rows - 1, t + 1);
            for (int c = 0; c < 3; ++c) {
                const double upper =
                    (1 - (xx - l)) / tiles[t * cols + l][c] + (xx - l) / tiles[t * cols + r][c];
                const double lower =
                    (1 - (xx - l)) / tiles[b * cols + l][c] + (xx - l) / tiles[b * cols + r][c];
                relative[y * g.w + x][c] *= (1 - (yy - t)) * upper + (yy - t) * lower;
            }
        }
    const auto typical = levels(relative, inner, 50);
    Mask clean = inner, dark(inner.size());
    for (std::size_t i = 0; i < clean.size(); ++i) {
        bool dim = inner[i];
        for (int c = 0; c < 3; ++c) {
            const double deviation = typical[c] > 0 ? relative[i][c] / typical[c] - 1 : 1;
            if (!(std::abs(deviation) < .10))
                clean[i] = 0;
            if (!(deviation >= -1 && deviation < .10))
                dim = false;
        }
        dark[i] = dim && !clean[i];
    }
    return {erode(g, clean, 1), erode(g, allowIsolatedDust(g, clean, dark), 1)};
}

// The calculator replicates the last measured row and column. Never put
// a newly admitted defect on an edge, even if a distant obstruction cut it.
Rectangle trimDustEdges(const Grid &g, Rectangle r, const Mask &strict) {
    const auto cleanRow = [&](int y) {
        for (int x = r.left; x < r.right; ++x)
            if (!strict[y * g.w + x])
                return false;
        return true;
    };
    const auto cleanColumn = [&](int x) {
        for (int y = r.top; y < r.bottom; ++y)
            if (!strict[y * g.w + x])
                return false;
        return true;
    };
    while (r.top < r.bottom && !cleanRow(r.top))
        ++r.top;
    while (r.top < r.bottom && !cleanRow(r.bottom - 1))
        --r.bottom;
    while (r.left < r.right && !cleanColumn(r.left))
        ++r.left;
    while (r.left < r.right && !cleanColumn(r.right - 1))
        --r.right;
    return r;
}

// Reciprocal gains are illumination up to a common channel scale. Average
// each side of a square perimeter, counting each corner exactly once.
std::array<Triplet, 4> surroundingLight(const FlatGainGrid &map, int x, int y, int radius) {
    std::array<Triplet, 4> sides{};
    const auto add = [&](int side, int u, int v) {
        // Match FlatField::gainsAt at the capture boundary. The first
        // retained center can be closer than one radius to the raster edge.
        u = std::clamp(u, 0, map.width - 1);
        v = std::clamp(v, 0, map.height - 1);
        const auto &gain = map.gains[v * map.width + u].rgb;
        for (int c = 0; c < 3; ++c)
            sides[side][c] += 1. / gain[c];
    };
    for (int i = -radius; i < radius; ++i) {
        add(0, x + i, y - radius);
        add(1, x + radius, y + i);
        add(2, x - i, y + radius);
        add(3, x - radius, y - i);
    }
    for (auto &side : sides)
        for (double &v : side)
            v /= 2 * radius;
    return sides;
}

// Inspect the final gains, including replicated margins. A dark core on the
// detector can be the narrow end of a much larger shadow.
constexpr int localRadius = 4;
constexpr int outerRadius = 3 * localRadius;
enum class DustSite : std::uint8_t { Outside, Nearby, Core };

bool unsafeGain(const FlatGainGrid &map, int x, int y, DustSite site) {
    constexpr double limit = .01;
    const auto near = surroundingLight(map, x, y, localRadius);
    const int room = std::min({x, y, map.width - 1 - x, map.height - 1 - y});
    const auto far = surroundingLight(map, x, y, std::clamp(room, localRadius, outerRadius));
    for (int c = 0; c < 3; ++c) {
        const double gain = map.gains[y * map.width + x].rgb[c];
        const double local = (near[0][c] + near[1][c] + near[2][c] + near[3][c]) / 4;
        if (site == DustSite::Core) {
            // A local highlight can cancel a shadow. Don't trust a mark if
            // the inner perimeter itself is too bright for its surroundings.
            const double outer = (far[0][c] + far[1][c] + far[2][c] + far[3][c]) / 4;
            if (std::abs(gain * local - 1) > limit || outer < local * (1 - limit))
                return true;
        }
        if (site != DustSite::Outside && gain * local > 1 + limit)
            return true;
        // A trough has brighter surroundings on opposite sides. A ramp
        // does not. A broad shadow may cover the whole inner perimeter.
        const auto brighter = [&](const Triplet &side) { return gain * side[c] > 1 + limit; };
        if ((brighter(near[0]) && brighter(near[2])) || (brighter(near[1]) && brighter(near[3])) ||
            std::all_of(far.begin(), far.end(), brighter))
            return true;
    }
    return false;
}

// Outward rounding includes every overlapping cell. Rectangles are half open.
Rectangle projectCells(Rectangle r, int w, int h, int width, int height) {
    return {r.left * width / w, r.top * height / h,
            (r.right * width + w - 1) / w, (r.bottom * height + h - 1) / h};
}

Rectangle neighborhood(int x, int y, int radius, int w, int h) {
    return {std::max(0, x - radius), std::max(0, y - radius),
            std::min(w, x + radius + 1), std::min(h, y + radius + 1)};
}

bool markDust(const Grid &g, Rectangle candidate, const GateSupport &support,
              const FlatGainGrid &map, std::vector<DustSite> &sites) {
    // A cut just outside the rectangle can still leave a fringe on the
    // replication boundary. Test its projection, but grow neighborhoods
    // only around marks actually included in the measurement.
    for (int j = std::max(0, candidate.top - 3); j < std::min(g.h, candidate.bottom + 3); ++j)
        for (int i = std::max(0, candidate.left - 3); i < std::min(g.w, candidate.right + 3); ++i) {
            const int k = j * g.w + i;
            if (!support.tolerant[k] || support.strict[k])
                continue;
            const int u = std::clamp(i, candidate.left, candidate.right - 1);
            const int v = std::clamp(j, candidate.top, candidate.bottom - 1);
            const auto r = projectCells(g.nativeRect({u, v, u + 1, v + 1}), g.native.width, g.native.height,
                                        map.width, map.height);
            if (r.left < localRadius || r.top < localRadius ||
                r.right > map.width - localRadius || r.bottom > map.height - localRadius)
                return false;
            for (int y = r.top; y < r.bottom; ++y)
                for (int x = r.left; x < r.right; ++x) {
                    sites[y * map.width + x] = DustSite::Core;
                    if (i != u || j != v)
                        continue;
                    const auto box = neighborhood(x, y, outerRadius, map.width, map.height);
                    for (int b = box.top; b < box.bottom; ++b)
                        for (int a = box.left; a < box.right; ++a) {
                            auto &site = sites[b * map.width + a];
                            if (site == DustSite::Outside &&
                                (a - x) * (a - x) + (b - y) * (b - y) <= outerRadius * outerRadius)
                                site = DustSite::Nearby;
                        }
                }
        }
    return true;
}

// Remove the failing patch and revoke any relaxation within its outer
// perimeter. This mask is only used to propose another rectangle.
void excludePatch(const Grid &g, const FlatGainGrid &map, int x, int y, const Mask &strict, Mask &retry) {
    const auto project = [&](int radius) {
        return projectCells(neighborhood(x, y, radius, map.width, map.height), map.width, map.height, g.w, g.h);
    };
    const auto patch = project(localRadius), outer = project(outerRadius);
    for (int j = outer.top; j < outer.bottom; ++j)
        for (int i = outer.left; i < outer.right; ++i)
            if (!strict[j * g.w + i] || (i >= patch.left && i < patch.right && j >= patch.top && j < patch.bottom))
                retry[j * g.w + i] = 0;
}

bool suppressedDust(const Grid &g, Rectangle candidate, Rectangle strict, const GateSupport &support,
                    const FlatGainGrid &map, Mask *retry) {
    std::vector<DustSite> sites(map.gains.size());
    if (!markDust(g, candidate, support, map, sites))
        return false;
    const auto layout = flatLayout(g.native, g.nativeRect(candidate));
    const auto prior = g.nativeRect(strict);
    bool safe = true;
    for (int y = 0; y < map.height; ++y)
        for (int x = 0; x < map.width; ++x) {
            const auto site = sites[y * map.width + x];
            const int u = (2 * x + 1) * g.native.width / (2 * map.width);
            const int v = (2 * y + 1) * g.native.height / (2 * map.height);
            const bool added = u < prior.left || u >= prior.right || v < prior.top || v >= prior.bottom;
            if (site == DustSite::Outside && !(added && layout.retainsCenter(x, y)))
                continue;
            if (!unsafeGain(map, x, y, site))
                continue;
            if (!retry || site == DustSite::Core)
                return false;
            safe = false;
            if (site != DustSite::Outside)
                excludePatch(g, map, x, y, support.strict, *retry);
        }
    return safe;
}

Rectangle bounds(const Grid &g, const Mask &mask) {
    Rectangle r{g.w, g.h, 0, 0};
    for (int i = 0; i < g.w * g.h; ++i)
        if (mask[i]) {
            r.left = std::min(r.left, i % g.w);
            r.right = std::max(r.right, i % g.w + 1);
            r.top = std::min(r.top, i / g.w);
            r.bottom = std::max(r.bottom, i / g.w + 1);
        }
    return r;
}

struct Picture {
    Rectangle rect;
    std::array<bool, 4> found{};
};
Picture detectPicture(const Grid &g, const Mask &gate) {
    const auto outer = bounds(g, gate);
    Picture picture{outer};
    std::vector<double> logSignal;
    for (const auto &v : g.rgb)
        logSignal.push_back(std::log(std::max(1e-12, (v[0] + v[1] + v[2]) / 3)));
    int *edges[] = {&picture.rect.left, &picture.rect.top, &picture.rect.right, &picture.rect.bottom};
    for (int side = 0; side < 4; ++side) {
        const bool horizontal = side % 2 == 0;
        const int low = horizontal ? outer.left : outer.top, high = horizontal ? outer.right : outer.bottom;
        const int across = horizontal ? outer.top : outer.left,
                  span = horizontal ? outer.bottom - outer.top : outer.right - outer.left;
        std::vector<double> positions;
        for (int j = 0; j < 13; ++j) {
            const int a = across + span * (4 + j) / 20;
            double best = .13;
            int pos = -1;
            for (int d = std::max(2, (high - low) * 2 / 100); d < (high - low) * 16 / 100; ++d) {
                const int v = side < 2 ? low + d : high - 1 - d;
                const int k = horizontal ? a * g.w + v : v * g.w + a, step = horizontal ? 1 : g.w;
                if (!gate[k - step] || !gate[k + step])
                    continue;
                const double change = std::abs(logSignal[k - step] - logSignal[k + step]);
                if (change > best) {
                    best = change;
                    pos = v;
                }
            }
            if (pos >= 0)
                positions.push_back(pos);
        }
        if (positions.size() < 8)
            continue;
        const int med = int(quantile(positions, 50));
        if (std::count_if(positions.begin(), positions.end(),
                          [&](double p) { return std::abs(p - med) <= 3; }) >= 8) {
            *edges[side] = med;
            picture.found[side] = true;
        }
    }
    return picture;
}

// Detect photographic structure after removal of locally linear illumination.
// Compare 3x3 means across a short baseline. Distributed curvature in two
// channels avoids counting a hot pixel, a dust line or a smooth color ramp.
bool hasPictureStructure(const Grid &g, const Mask &stats) {
    constexpr int radius = 6;
    int tested = 0, structured = 0;
    for (int y = radius + 1; y < g.h - radius - 1; y += 3)
        for (int x = radius + 1; x < g.w - radius - 1; x += 3) {
            Triplet means[5]{};
            bool valid = true;
            for (int j = -1; j <= 1; ++j)
                for (int i = -1; i <= 1; ++i) {
                    const int center = (y + j) * g.w + x + i;
                    const int indices[] = {center, center - radius, center + radius, center - radius * g.w,
                                           center + radius * g.w};
                    for (int k = 0; k < 5; ++k) {
                        valid &= bool(stats[indices[k]]);
                        for (int c = 0; c < 3; ++c)
                            means[k][c] += g.rgb[indices[k]][c];
                    }
                }
            if (!valid)
                continue;
            ++tested;
            int channels = 0;
            for (int c = 0; c < 3; ++c) {
                const double a = means[0][c], xx = (means[1][c] + means[2][c]) * .5,
                             yy = (means[3][c] + means[4][c]) * .5;
                if (std::max(std::abs(a - xx), std::abs(a - yy)) > .015 * std::max(a, 1e-12))
                    ++channels;
            }
            structured += channels >= 2;
        }
    return structured >= 4 && structured * 12 >= tested;
}

// A uniform bright strip flanked by darker picture on both sides is poor
// evidence of base. Sample along the feature as well as across it, so that
// two distant sites on a splice cannot vouch for each other. A rebate at
// the picture boundary lacks the two interior flanks.
struct FilmInterior {
    const Grid &grid;
    const Mask &illuminated;
    Rectangle picture;

    // Check an arbitrary transverse direction. Both dark flanks must lie well
    // inside film along that axis. Holder on one side of a rebate is not evidence.
    bool hasDarkFlanks(int x, int y, double nx, double ny, const Triplet &color) const {
        const int guardX = int(std::abs(nx) * (picture.right - picture.left) / 20);
        const int guardY = int(std::abs(ny) * (picture.bottom - picture.top) / 20);
        const auto dark = [&](int i, int j) {
            if (i < picture.left + guardX || i >= picture.right - guardX || j < picture.top + guardY ||
                j >= picture.bottom - guardY)
                return false;
            const int k = j * grid.w + i;
            if (!illuminated[k] || grid.clip[k])
                return false;
            for (int c = 0; c < 3; ++c)
                if (grid.rgb[k][c] > .70 * color[c])
                    return false;
            return true;
        };
        bool left = false, right = false;
        for (int d = 3; d <= 12 && !(left && right); ++d) {
            const int dx = int(std::lround(d * nx)), dy = int(std::lround(d * ny));
            left |= dark(x - dx, y - dy);
            right |= dark(x + dx, y + dy);
        }
        return left && right;
    }
};

bool looksLikeSplice(const FilmInterior &film, int x, int y, const Triplet &color) {
    const auto similar = [&](int i, int j) {
        const auto p = film.picture;
        if (i < p.left || i >= p.right || j < p.top || j >= p.bottom)
            return false;
        for (int c = 0; c < 3; ++c)
            if (std::abs(film.grid.rgb[j * film.grid.w + i][c] / color[c] - 1) > .14)
                return false;
        return true;
    };
    for (const auto &direction : {std::pair<int, int>{1, 0}, {0, 1}, {1, 1}, {1, -1}}) {
        const auto [dx, dy] = direction;
        for (int sign : {-1, 1}) {
            bool strip = true;
            for (int k : {0, 6, 12, 18}) {
                const int i = x + sign * k * dx, j = y + sign * k * dy;
                if (!similar(i, j) || !film.hasDarkFlanks(i, j, -dy, dx, color)) {
                    strip = false;
                    break;
                }
            }
            if (strip)
                return true;
        }
    }
    return false;
}

struct Patch {
    Rectangle rect;
    Triplet rgb, transmission;
    int band;
    int edge;
    int x, y; // grid center
};

const Patch &choosePatch(const std::vector<Patch> &patches, bool clear, const FilmInterior &film,
                         bool noFlat) {
    const auto geo = film.grid.native;
    int preferred = 2;
    for (const auto &p : patches)
        preferred = std::min(preferred, p.band);
    std::vector<Triplet> bandColors, all;
    for (const auto &p : patches) {
        if (p.band == preferred)
            bandColors.push_back(p.rgb);
        all.push_back(p.transmission);
    }
    const auto typical = levels(bandColors, {}, clear ? 50 : 95);
    const auto joint = [](Triplet v, Triplet ceiling) {
        return std::min({v[0] / ceiling[0], v[1] / ceiling[1], v[2] / ceiling[2]});
    };
    const Patch *winner = nullptr;
    double best = -std::numeric_limits<double>::infinity();
    for (const auto &p : patches)
        if (p.band == preferred) {
            double score = joint(p.rgb, typical);
            if (clear) {
                score = 0;
                for (int c = 0; c < 3; ++c)
                    score -= std::abs(std::log2(p.rgb[c] / typical[c]));
            }
            if (score > best) {
                best = score;
                winner = &p;
            }
        }
    if (clear)
        return *winner;
    const auto ceiling = levels(all, {}, 95);
    const auto &incumbent = *winner;
    best = joint(incumbent.transmission, ceiling);
    const double stronger = std::exp2(.25), agreement = std::exp2(.15);
    const auto hasWitness = [&](const Patch &rival) {
        return std::any_of(patches.begin(), patches.end(), [&](const Patch &witness) {
            if (8 * std::abs(witness.rect.left - rival.rect.left) < geo.width &&
                8 * std::abs(witness.rect.top - rival.rect.top) < geo.height)
                return false;
            for (int c = 0; c < 3; ++c) {
                const double ratio = witness.transmission[c] / rival.transmission[c];
                if (ratio < 1 / agreement || ratio > agreement)
                    return false;
            }
            // Interrupted seams can leave several short surviving fragments.
            // If both spots have opposed dark flanks normal to their common
            // line, their separation supplies no independent corroboration.
            const int dx = witness.x - rival.x, dy = witness.y - rival.y;
            const double scale = std::max(std::abs(dx), std::abs(dy));
            const double nx = -dy / scale, ny = dx / scale;
            return !(film.hasDarkFlanks(rival.x, rival.y, nx, ny, rival.rgb) &&
                     film.hasDarkFlanks(witness.x, witness.y, nx, ny, witness.rgb));
        });
    };
    // A peripheral-only population has no interior incumbent. Require the
    // same independent support even when there is no central patch to beat.
    const bool peripheralOnly = noFlat && preferred == 2;
    if (peripheralOnly) {
        winner = nullptr;
        best = -std::numeric_limits<double>::infinity();
    }
    for (const auto &rival : patches) {
        const double score = joint(rival.transmission, ceiling);
        if (score <= best || (!peripheralOnly && joint(rival.transmission, incumbent.transmission) <= stronger))
            continue;
        if (hasWitness(rival)) {
            best = score;
            winner = &rival;
        }
    }
    if (!winner)
        throw NoRepresentativeArea("No corroborated film patch. Choose another frame or supply a base");
    return *winner;
}
} // namespace

FlatSelection selectAutomaticFlat(Geometry g, const ReconstructionSettings &scanner, const NativeReference &ref) {
    Grid grid(g, scanner, ref);
    auto inner = erode(grid, aperture(grid, .24), 3);
    auto masks = screened(grid, inner);
    auto &support = masks.strict;
    const auto adequate = [&](Rectangle r) {
        return area(r) >= grid.w * grid.h / 20 && r.right - r.left >= 4 && r.bottom - r.top >= 4;
    };
    const auto withinClipBudget = [&](Rectangle r) {
        if (ref.clipped.empty())
            return true;
        const auto native = grid.nativeRect(r);
        const auto measured = flatLayout(g, native).wholeSourcePixels(g);
        std::size_t count = 0;
        for (int y = measured.top; y < measured.bottom; ++y) {
            ref.checkCanceled();
            for (int x = measured.left; x < measured.right; ++x) {
                const auto &flags = ref.clipped[std::size_t(y) * g.width + x];
                count += int(flags[0]) + int(flags[1]) + int(flags[2]);
            }
        }
        return double(count) / (3. * area(measured)) <= FlatSettings{}.maximumClippedFraction;
    };
    auto rect = largestRectangle(grid, support);
    // One proposal, at most one smaller proposal, then the original strict
    // path. Recompute and validate from the same native samples on each try.
    auto retry = masks.tolerant;
    for (int pass = 0; pass < 2 && retry != support; ++pass) {
        const auto candidate = trimDustEdges(grid, largestRectangle(grid, retry), support);
        if (area(candidate) <= area(rect) || !adequate(candidate) || !withinClipBudget(candidate))
            break;
        const auto region = grid.nativeRect(candidate);
        bool reading = false;
        const auto read = [&](int x, int y) {
            reading = true;
            const auto pixel = ref.pixel(x, y);
            reading = false;
            return pixel;
        };
        try {
            auto field = FlatField::calibrateDecoded(read, g, region, scanner, ref.clipped, ref.confirmedUnclipped);
            ref.checkCanceled();
            const bool safe = suppressedDust(grid, candidate, rect, masks, field.gainGrid(), pass ? nullptr : &retry);
            ref.checkCanceled();
            if (safe)
                return {region, std::move(field)};
            if (retry == masks.tolerant)
                break;
        } catch (const FlatSignalError &) {
            if (reading)
                throw;
            // Only a signal failure from the provisional calibration can
            // fall back. Source errors and cancellation must propagate.
            ref.checkCanceled();
            break;
        }
    }
    if (adequate(rect) && !withinClipBudget(rect)) {
        const auto original = rect;
        for (std::size_t i = 0; i < support.size(); ++i)
            if (grid.clip[i])
                support[i] = 0;
        rect = largestRectangle(grid, support);
        // Scattered flags can fragment a useful clean area. Check overlapping
        // strips of the guarded rectangle against the exact v1 population.
        for (int axis = 0; axis < 2; ++axis)
            for (int part = 1; part < 4; ++part) {
                auto low = original, high = original;
                if (axis == 0)
                    low.right = high.left = original.left + (original.right - original.left) * part / 4;
                else
                    low.bottom = high.top = original.top + (original.bottom - original.top) * part / 4;
                for (auto r : {low, high})
                    if (adequate(r) && area(r) > area(rect) && withinClipBudget(r))
                        rect = r;
            }
        if (!adequate(rect))
            throw std::domain_error("Insufficient unclipped empty-gate support");
    }
    if (!adequate(rect))
        throw ApertureNotDetected("No sufficiently large clean illuminated rectangle. Use a manual reference");
    return {grid.nativeRect(rect), std::nullopt};
}

Rectangle automaticFlatRegion(Geometry g, const ReconstructionSettings &scanner, const NativeReference &ref) {
    return selectAutomaticFlat(g, scanner, ref).region;
}

std::size_t retainedFilmSamples(Geometry g,Rectangle patch,BaseOrigin origin) {
    if (!supportedRaster(g) || !withinCapture(patch,g))
        throw std::invalid_argument("Invalid film patch geometry");
    const int count=area(patch);
    if (origin==BaseOrigin::ManualRegion) return count<=legacyReplayLimit ? count : 0;
    if (std::int64_t(g.width)*g.height<=legacyCapturePixels) {
        if (count>legacyReplayLimit) throw std::invalid_argument("Oversized legacy film patch");
        return count;
    }

    // The raster determines the footprint even when it fits a pre-V10 record.
    // Both half-open edges must follow the detector's three-cell stride.
    const auto axis=[&](int size,int lo,int hi) {
        const int cells=gridExtent(size,std::max(g.width,g.height));
        if (cells<16) return false;
        for (int i=0;i+5<=cells;i+=3)
            if (i*size/cells==lo && (i+5)*size/cells==hi) return true;
        return false;
    };
    if (count>extendedReplayLimit || !axis(g.width,patch.left,patch.right) ||
        !axis(g.height,patch.top,patch.bottom))
        throw std::invalid_argument("Invalid automatic film patch");
    return count;
}

FilmSelection selectFilmReference(Geometry geo, const ReconstructionSettings &scanner,
                                  const NativeReference &ref, const FlatProfile *emptyGate, bool clear,
                                  float floor, std::optional<Rectangle> overrideArea,const FilmGrid* mapped) {
    if (overrideArea && !withinCapture(*overrideArea, geo))
        throw std::invalid_argument("Invalid statistics override");
    if (emptyGate && !mapped && (!(emptyGate->config.geometry == geo) ||
                      filmBaseInputKey(emptyGate->config.reconstruction) != filmBaseInputKey(scanner)))
        throw std::invalid_argument("Incompatible empty-gate evidence");
    Grid g(geo, scanner, ref,mapped);
    const auto gate = aperture(g, .055);
    const auto interior = erode(g, gate, 2);
    const auto outer = bounds(g, gate);
    const bool witnessedHolder[] = {outer.left >= 2, outer.top >= 2, outer.right <= g.w - 2,
                                    outer.bottom <= g.h - 2};
    const auto picture = detectPicture(g, gate);
    const auto p = picture.rect;
    const FilmInterior film{g, interior, p};
    const int dx = (15 * (p.right - p.left) + 99) / 100, dy = (15 * (p.bottom - p.top) + 99) / 100;
    const Rectangle inset{p.left + dx, p.top + dy, p.right - dx, p.bottom - dy};
    Mask stats = interior;
    Mask filmEvidence;
    if (!clear && !emptyGate) filmEvidence = interior;
    const auto contains = [](Rectangle outer, Rectangle inner) {
        return inner.left >= outer.left && inner.right <= outer.right && inner.top >= outer.top &&
               inner.bottom <= outer.bottom;
    };
    // Film can establish spatial support without establishing bare-light levels.
    const bool filmFlat = mapped && mapped->filmFlat;
    const auto supported = [&](Rectangle cell) {
        const auto v = mapped ? mapped->valid : emptyGate->flat.diagnostics().validRegion;
        return cell.left >= v[0] * geo.width && cell.top >= v[1] * geo.height &&
               cell.right <= v[2] * geo.width && cell.bottom <= v[3] * geo.height;
    };
    const auto statisticalBounds = overrideArea.value_or(g.nativeRect(inset));
    for (int i = 0; i < g.w * g.h; ++i) {
        const int x = i % g.w, y = i / g.w;
        const auto cell = g.nativeRect({x, y, x + 1, y + 1});
        if (!filmEvidence.empty() && (!contains(inset, {x, y, x + 1, y + 1}) || g.clip[i]))
            filmEvidence[i] = 0;
        if (!contains(statisticalBounds, cell) || g.clip[i])
            stats[i] = 0;
        if (stats[i] && (emptyGate || filmFlat) && !overrideArea && !supported(cell))
            stats[i] = 0;
    }
    const auto safe = largestRectangle(g, stats);
    if (!area(safe) && !(clear && filmFlat))
        throw NoRepresentativeArea("No usable statistics area. Choose another native frame");
    if (!filmEvidence.empty() && !hasPictureStructure(g, filmEvidence))
        throw NoRepresentativeArea("Ambiguous smooth reference. Identify clear film or choose a negative with "
                                "visible image content");
    std::vector<Patch> patches;
    std::vector<Triplet> edgeSamples;
    for (int y = 0; y + 5 <= g.h; y += 3)
        for (int x = 0; x + 5 <= g.w; x += 3) {
            bool valid = true;
            std::vector<Triplet> cells;
            for (int j = y; j < y + 5; ++j)
                for (int i = x; i < x + 5; ++i) {
                    const int k = j * g.w + i;
                    valid = valid && interior[k] && !g.clip[k] && g.minimum[k] > floor;
                    cells.push_back(g.rgb[k]);
                }
            if (!valid)
                continue;
            const auto med = levels(cells, {}, 50), lo = levels(cells, {}, 10), hi = levels(cells, {}, 90);
            const auto r = g.nativeRect({x, y, x + 5, y + 5});
            if (filmFlat && !supported(r))
                continue;
            const auto gain = emptyGate && !mapped ? emptyGate->flat.gainsAt((r.left + r.right) * .5,
                                                                  (r.top + r.bottom) * .5, FlatMode::FullRGB)
                                        : Triplet{1, 1, 1};
            for (int c = 0; c < 3; ++c) {
                if (!(med[c] > 0) || hi[c] - lo[c] > .14 * med[c])
                    valid = false;
                if (emptyGate && med[c] * gain[c] > .70 * emptyGate->flat.diagnostics().gridMean[c])
                    valid = false;
            }
            if (!valid)
                continue;
            int edge = -1;
            if (picture.found[0] && x + 5 <= p.left)
                edge = 0;
            else if (picture.found[1] && y + 5 <= p.top)
                edge = 1;
            else if (picture.found[2] && x >= p.right)
                edge = 2;
            else if (picture.found[3] && y >= p.bottom)
                edge = 3;
            const bool inside = x >= p.left && x + 5 <= p.right && y >= p.top && y + 5 <= p.bottom;
            const bool center = contains(inset, {x, y, x + 5, y + 5});
            if (!clear && edge < 0 && !inside)
                continue;
            if (!clear && looksLikeSplice(film, x + 2, y + 2, med))
                continue;
            if (edge >= 0)
                edgeSamples.push_back(med);
            // With no gate, retain an interior candidate as the incumbent. A
            // stronger peripheral patch can displace it through choosePatch's
            // joint transmission and separated-witness checks.
            const bool preferredContent = emptyGate ? !center : center;
            const int band = clear || edge >= 0 ? 0 : (preferredContent ? 1 : 2);
            Triplet transmission{};
            for (int c = 0; c < 3; ++c)
                transmission[c] = med[c] * gain[c];
            patches.push_back({r, med, transmission, band, edge, x + 2, y + 2});
        }
    if (!clear) {
        // Require two spatially separated, similar samples along the same edge
        // and a brighter exterior patch with attenuation in all three channels.
        // Even a good margin match is still an estimate of the film base.
        std::vector<Patch> admitted;
        for (const auto &patch : patches) {
            if (patch.edge < 0) {
                admitted.push_back(patch);
                continue;
            }
            if (!emptyGate && !witnessedHolder[patch.edge])
                continue;
            const bool attenuated =
                emptyGate || std::any_of(edgeSamples.begin(), edgeSamples.end(), [&](const Triplet &v) {
                    for (int c = 0; c < 3; ++c)
                        if (patch.rgb[c] > .70 * v[c])
                            return false;
                    return true;
                });
            if (!attenuated)
                continue;
            const bool repeated = std::any_of(patches.begin(), patches.end(), [&](const Patch &other) {
                if (patch.edge != other.edge)
                    return false;
                const bool vertical = patch.edge % 2 == 0;
                const int separation = vertical ? std::abs(patch.rect.top - other.rect.top)
                                                : std::abs(patch.rect.left - other.rect.left);
                if (separation < (vertical ? geo.height : geo.width) / 8)
                    return false;
                for (int c = 0; c < 3; ++c)
                    if (std::abs(other.rgb[c] / patch.rgb[c] - 1) > .10)
                        return false;
                return true;
            });
            if (repeated)
                admitted.push_back(patch);
        }
        patches = std::move(admitted);
    }
    if (patches.empty())
        throw NoRepresentativeArea("No coherent measurable film patch. Choose another frame or supply a base");
    const auto &selected = choosePatch(patches, clear, film, !emptyGate);
    Rectangle winner = selected.rect;
    // Preserve the exact historical footprint, including narrow legacy scans.
    if (!mapped && std::int64_t(geo.width)*geo.height<=legacyCapturePixels) {
        const int w = std::min(64, winner.right - winner.left), h = std::min(64, winner.bottom - winner.top);
        winner.left += (winner.right - winner.left - w) / 2;
        winner.top += (winner.bottom - winner.top - h) / 2;
        winner.right = winner.left + w;
        winner.bottom = winner.top + h;
    }
    return {winner, overrideArea.value_or(g.nativeRect(safe)),
            clear ? BaseOrigin::ClearFilm
                  : (selected.band == 0 ? BaseOrigin::EstimatedMargin : BaseOrigin::EstimatedContent)};
}

// Use the existing native analysis grid, independently of negative calibration.
// The caller supplies linear pixels after spatial and optional gate correction.
PointSelection selectReversalPoint(Geometry geo,const NativeReference& linear,bool white,
                                   const FlatProfile* activeFlat,const FilmGrid* mapped)
{
    Grid g(geo,scannerInput(ScannerInputPreset::Native,"Reversal analysis"),linear,mapped);
    const auto lit=aperture(g,.001);
    const auto picture=detectPicture(g,lit);
    const auto p=picture.rect;
    const auto inside=erode(g,lit,2);
    const int w=p.right-p.left,h=p.bottom-p.top;
    const auto inset=[&](int side,int span) {
        const int percent=picture.found[side]?5:15;
        return (span*percent+99)/100;
    };
    const Rectangle safe{p.left+inset(0,w),p.top+inset(1,h),
                         p.right-inset(2,w),p.bottom-inset(3,h)};
    std::vector<double> signals;
    for (int y=safe.top;y<safe.bottom;++y) for (int x=safe.left;x<safe.right;++x) {
        const int i=y*g.w+x;
        const auto& v=g.rgb[i];
        if (inside[i] && !g.clip[i]) signals.push_back((v[0]+v[1]+v[2])/3);
    }
    if (signals.size()<64) throw NoRepresentativeArea("Insufficient film support. Mark an area.");
    const auto lo=quantile(signals,10),hi=quantile(signals,95);
    if (!(hi>0 && hi-lo>.15*hi))
        throw NoRepresentativeArea("Uniform frame. Mark a known film area instead.");
    const double limit=white?quantile(signals,85):quantile(signals,20);
    double best=white ? -1 : std::numeric_limits<double>::infinity();
    PointSelection result{};
    for (int y=2;y<g.h-2;++y) {
        linear.checkCanceled();
        for (int x=2;x<g.w-2;++x) {
            const bool interior=x-2>=safe.left && x+2<safe.right && y-2>=safe.top && y+2<safe.bottom;
            // Accept rebates only near a detected boundary, away from the holder.
            const bool margin=!white && !interior &&
                ((y>=safe.top && y<safe.bottom &&
                  ((picture.found[0] && std::abs(x-p.left)<=w/12) ||
                   (picture.found[2] && std::abs(x-p.right)<=w/12))) ||
                 (x>=safe.left && x<safe.right &&
                  ((picture.found[1] && std::abs(y-p.top)<=h/12) ||
                   (picture.found[3] && std::abs(y-p.bottom)<=h/12))));
            if (!interior && !margin) continue;
            const auto r=g.nativeRect({x-2,y-2,x+3,y+3});
            if (activeFlat) {
                const auto& a=mapped ? mapped->valid : activeFlat->flat.diagnostics().validRegion;
                if (r.left<a[0]*geo.width || r.top<a[1]*geo.height ||
                    r.right>a[2]*geo.width || r.bottom>a[3]*geo.height) continue;
            }
            // Demand local agreement across a 5 by 5 neighborhood. A single
            // bright grain, edge leak or speck cannot set the point.
            std::array<double,25> patch{};
            int n=0;
            for (int j=y-2;j<=y+2;++j) for (int i=x-2;i<=x+2;++i) {
                const int k=j*g.w+i;
                const auto& c=g.rgb[k];
                if (inside[k] && !g.clip[k]) patch[n++]=(c[0]+c[1]+c[2])/3;
            }
            if (n!=25) continue;
            std::sort(patch.begin(),patch.end());
            const double level=patch[12];
            if (!(level>0) || patch[22]-patch[2]>.20*level ||
                (white ? level<limit : level>limit)) continue;
            // A small rebate preference breaks near ties without forcing a
            // brighter border over substantially denser picture material.
            const double score=white ? patch[2] : patch[22]*(margin?.9:1);
            if (white ? score>best : score<best) {
                best=score;
                result={r,margin};
            }
        }
    }
    if (!result.area.right)
        throw NoRepresentativeArea("No consistent film patch. Mark an area or try another frame.");
    return result;
}
} // namespace cineprint
