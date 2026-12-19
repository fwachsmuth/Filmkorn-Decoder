// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#include "flat_profile.hpp"
#include "raster.hpp"
#include <boost/hash2/sha2.hpp>
#include <cstdio>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <limits>
#include <locale>
#include <sstream>
#include <stdexcept>
#include <utility>

namespace cineprint {
std::string contentDigest(std::string_view bytes)
{
    boost::hash2::sha2_256 hash;
    hash.update(bytes.data(),bytes.size());
    return boost::hash2::to_string(hash.result());
}

namespace {

constexpr char magic[] = "CINEPRINT_FLAT 1\n";
constexpr char algorithm[] = "phase2-area512-median7-gauss2-radius6-grid256";


template<class... Values>
void readLine(std::istream& in, const char* key, Values&&... values)
{
    std::string line, label;
    if (!std::getline(in, line) || line.size() > 4096) {
        throw std::invalid_argument(std::string("missing or oversized profile line: ") + key);
    }
    std::istringstream row(line);
    row.imbue(std::locale::classic());
    if (!(row >> label) || label != key || !(row >> ... >> values)
        || ((row >> std::ws), !row.eof())) {
        throw std::invalid_argument(std::string("invalid profile line: ") + key);
    }
}

void writeConfig(std::ostream& out, const FlatProfileConfig& p)
{
    const auto& g = p.geometry;
    const auto& r = p.region;
    const auto& s = p.reconstruction;
    out << "name " << std::quoted(p.name)
        << "\nacquisition " << std::quoted(p.acquisition)
        << "\nclipping_evidence " << std::quoted(p.clippingEvidence)
        << "\ngeometry " << g.width << ' ' << g.height
        << "\nregion " << r.left << ' ' << r.top << ' ' << r.right << ' ' << r.bottom
        << "\ndecoded_source " << std::quoted(s.decodedSource)
        << "\nscanner_setup " << std::quoted(s.scannerDomain.scannerSetup)
        << "\nchannel_basis " << std::quoted(s.scannerDomain.channelBasis)
        << "\nunits " << std::quoted(s.scannerDomain.units)
        << "\ngain_exposure " << std::quoted(s.scannerDomain.gainExposureConvention)
        << "\nblack " << (s.blackLevel == BlackLevel::RemovedUpstream ? "upstream" : "subtract")
        << ' ' << s.decodedBlack[0] << ' ' << s.decodedBlack[1] << ' ' << s.decodedBlack[2]
        << "\nscale " << s.scale << "\ninverse " << (s.inverse ? "matrix" : "identity");
    if (s.inverse) {
        for (const auto& row : *s.inverse) for (float v : row) out << ' ' << v;
    }
    out << '\n';
}

void writeFloat(std::ostream& out, float v)
{
    static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559);
    std::uint32_t bits;
    std::memcpy(&bits, &v, 4);
    for (unsigned shift = 0; shift < 32; shift += 8) out.put(char((bits >> shift) & 255));
}

float readFloat(std::istream& in)
{
    std::uint32_t bits = 0;
    for (unsigned shift = 0; shift < 32; shift += 8) {
        const int byte = in.get();
        if (byte == EOF) throw std::invalid_argument("truncated flat gain payload");
        bits |= std::uint32_t(byte) << shift;
    }
    float v;
    std::memcpy(&v, &bits, 4);
    return v;
}

} // namespace

FlatProfileConfig readFlatConfig(std::istream& in)
{
    FlatProfileConfig p;
    auto& s = p.reconstruction;
    readLine(in, "name", std::quoted(p.name));
    readLine(in, "acquisition", std::quoted(p.acquisition));
    readLine(in, "clipping_evidence", std::quoted(p.clippingEvidence));
    readLine(in, "geometry", p.geometry.width, p.geometry.height);
    auto& r = p.region;
    readLine(in, "region", r.left, r.top, r.right, r.bottom);
    readLine(in, "decoded_source", std::quoted(s.decodedSource));
    readLine(in, "scanner_setup", std::quoted(s.scannerDomain.scannerSetup));
    readLine(in, "channel_basis", std::quoted(s.scannerDomain.channelBasis));
    readLine(in, "units", std::quoted(s.scannerDomain.units));
    readLine(in, "gain_exposure", std::quoted(s.scannerDomain.gainExposureConvention));
    std::string black;
    readLine(in, "black", black, s.decodedBlack[0], s.decodedBlack[1], s.decodedBlack[2]);
    if (black == "upstream") s.blackLevel = BlackLevel::RemovedUpstream;
    else if (black == "subtract") s.blackLevel = BlackLevel::SubtractDecodedOffset;
    else throw std::invalid_argument("unknown black-offset convention");
    readLine(in, "scale", s.scale);
    std::string line, key, kind;
    std::getline(in, line);
    std::istringstream inverse(line);
    inverse.imbue(std::locale::classic());
    if (line.size() > 4096 || !(inverse >> key >> kind) || key != "inverse") {
        throw std::invalid_argument("missing inverse configuration");
    }
    if (kind == "matrix") {
        s.inverse.emplace();
        for (auto& row : *s.inverse) for (float& v : row) {
            if (!(inverse >> v)) throw std::invalid_argument("expected nine inverse coefficients");
        }
    } else if (kind != "identity") {
        throw std::invalid_argument("inverse must be identity or matrix");
    }
    if (!(inverse >> std::ws).eof()) throw std::invalid_argument("extra inverse coefficients");
    for (const auto* label : {&p.name, &p.acquisition, &p.clippingEvidence, &s.decodedSource,
                              &s.scannerDomain.scannerSetup, &s.scannerDomain.channelBasis,
                              &s.scannerDomain.units, &s.scannerDomain.gainExposureConvention}) {
        if (label->empty() || label->size() > 512 || label->find_first_of("\r\n\0", 0, 3) != std::string::npos) {
            throw std::invalid_argument("missing or invalid calibration metadata");
        }
    }
    if (!supportedRaster(p.geometry) || !withinCapture(r,p.geometry))
        throw std::invalid_argument("invalid capture dimensions or confirmed rectangle");
    ScannerSignalReconstruction validated(s);
    return p;
}

std::string makeFlatProfile(const FlatProfileConfig& p, const FlatField& flat)
{
    if (!supportedRaster(p.geometry) || !withinCapture(p.region,p.geometry))
        throw std::invalid_argument("invalid capture dimensions or confirmed rectangle");
    // The header and gain grid share one digest. A decimal comma or a
    // shortened float in the header would change the profile's identity.
    std::ostringstream body;
    body.imbue(std::locale::classic());
    body << std::setprecision(std::numeric_limits<double>::max_digits10);
    body << "algorithm " << algorithm << "\nlayout top-left-square-unit RGBB-f32le\n";
    writeConfig(body, p);
    const auto grid = flat.gainGrid();
    const auto& d = flat.diagnostics();
    body << "grid " << grid.width << ' ' << grid.height << "\nvalid";
    for (double v : d.validRegion) body << ' ' << v;
    body << "\nfull_mean";
    for (double v : d.fullMean) body << ' ' << v;
    body << "\ngrid_mean";
    for (double v : d.gridMean) body << ' ' << v;
    body << "\nclipped_fraction " << d.clippedFraction.value_or(-1) << "\npayload\n";
    for (const auto& gain : grid.gains) {
        for (float v : gain.rgb) writeFloat(body, v);
        writeFloat(body, gain.brightness);
    }
    const auto bytes = body.str();
    return std::string(magic) + contentDigest(bytes) + "\n" + bytes;
}

std::string readFlatProfileFile(const std::filesystem::path& path)
{
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    const auto size = file.tellg();
    if (size < 0) throw std::runtime_error("cannot open flat profile");
    if (size > std::streamoff(maxFlatProfileBytes)) throw std::invalid_argument("oversized flat profile");
    std::string bytes(static_cast<std::size_t>(size), '\0');
    file.seekg(0);
    if (!file.read(bytes.data(), size) || file.peek() != EOF) {
        throw std::runtime_error("cannot read complete flat profile");
    }
    return bytes;
}

FlatProfile loadFlatProfile(const std::filesystem::path& path, std::string_view expected)
{
    return parseFlatProfile(readFlatProfileFile(path), expected);
}

void saveNewFlatProfile(const std::filesystem::path& path, std::string_view bytes)
{
#ifdef _WIN32
    std::FILE* file = _wfopen(path.c_str(), L"wbx");
#else
    const std::string native = path.string();
    if (std::filesystem::path(native) != path)
        throw std::invalid_argument("profile path cannot be represented in the native narrow encoding");
    std::FILE* file = std::fopen(native.c_str(), "wbx");
#endif
    if (!file) throw std::runtime_error("cannot create new flat profile at the selected path");
    const bool written = std::fwrite(bytes.data(), 1, bytes.size(), file) == bytes.size();
    if (std::fclose(file) != 0 || !written) {
        throw std::runtime_error("failed writing flat profile. Discard the incomplete output");
    }
}

FlatProfile parseFlatProfile(std::string_view content, std::string_view expected)
{
    const auto head = std::string_view(magic).size();
    if (content.size() > maxFlatProfileBytes || content.substr(0, head) != magic
        || content.size() <= head + 65 || content[head+64] != '\n') {
        throw std::invalid_argument("unsupported flat profile version or header");
    }
    const auto payload = content.substr(head + 65);
    const auto identity = contentDigest(payload);
    if (content.substr(head, 64) != identity) throw std::invalid_argument("flat profile SHA-256 mismatch");
    if (!expected.empty() && identity != expected) throw std::invalid_argument("flat profile differs from pinned SHA-256");
    std::istringstream body{std::string(payload)};
    std::string version, layout, encoding;
    readLine(body, "algorithm", version);
    readLine(body, "layout", layout, encoding);
    if (version != algorithm || layout != "top-left-square-unit" || encoding != "RGBB-f32le") {
        throw std::invalid_argument("unsupported flat algorithm or raster layout");
    }
    auto config = readFlatConfig(body);
    FlatGainGrid grid{};
    FlatDiagnostics d{};
    readLine(body, "grid", grid.width, grid.height);
    readLine(body, "valid", d.validRegion[0], d.validRegion[1], d.validRegion[2], d.validRegion[3]);
    const auto spatial = flatLayout(config.geometry,config.region);
    if (grid.width != spatial.gridWidth || grid.height != spatial.gridHeight)
        throw std::invalid_argument("unexpected v1 gain grid dimensions");
    if (d.validRegion != spatial.normalizedRegion)
        throw std::invalid_argument("unexpected v1 effective film rectangle");
    readLine(body, "full_mean", d.fullMean[0], d.fullMean[1], d.fullMean[2]);
    readLine(body, "grid_mean", d.gridMean[0], d.gridMean[1], d.gridMean[2]);
    double clipped;
    readLine(body, "clipped_fraction", clipped);
    if (clipped != -1) d.clippedFraction = clipped;
    std::string marker;
    std::getline(body, marker);
    if (marker != "payload" || grid.width <= 0 || grid.height <= 0
        || grid.width > 512 || grid.height > 512) {
        throw std::invalid_argument("invalid gain payload marker or dimensions");
    }
    const auto count = std::size_t(grid.width) * grid.height;
    if (body.tellg() < 0 || payload.size() - std::size_t(body.tellg()) != count * 16) {
        throw std::invalid_argument("incorrect gain payload length");
    }
    grid.gains.resize(count);
    std::array<double,3> reciprocalLow{}, reciprocalHigh{}, firstHigh{};
    int retained = 0;
    for (std::size_t i = 0; i < count; ++i) {
        auto& gain = grid.gains[i];
        const bool inside = spatial.retainsCenter(int(i % grid.width), int(i / grid.width));
        if (inside) ++retained;
        for (float& v : gain.rgb) v = readFloat(body);
        gain.brightness = readFloat(body);
        // H is monotone in each gain. Enclose the unknown unquantized RGB
        // gains by their binary32 rounding intervals, then round H itself.
        double inverseLow = 0, inverseHigh = 0;
        for (int c = 0; c < 3; ++c) {
            const float v = gain.rgb[c];
            if (!(v > 0 && v <= FlatSettings{}.maximumGain))
                throw std::invalid_argument("invalid flat gain");
            const double lower = 2 / (double(v) + std::nextafter(v,INFINITY));
            const double upper = 2 / (double(v) + std::nextafter(v,0.f));
            inverseLow += upper;
            inverseHigh += lower;
            if (inside) {
                reciprocalLow[c] += lower;
                reciprocalHigh[c] += upper;
                if (retained == 1) firstHigh[c] = upper;
            }
        }
        if (!(gain.brightness >= float(3 / inverseLow) && gain.brightness <= float(3 / inverseHigh)))
            throw std::invalid_argument("inconsistent harmonic brightness flat gain");
    }
    if (!retained) throw std::invalid_argument("film rectangle contains no gain-grid center");
    for (int c = 0; c < 3; ++c) {
        const double lower = reciprocalLow[c] / retained, upper = reciprocalHigh[c] / retained;
        // The writer sums (q_i-q_first) before restoring q_first. The mean
        // absolute summand divided by mu is bounded by mean(q/mu)+q_first/mu.
        // Cover both length-N sums, endpoint divisions and the writer's final
        // divide/add. N <= 512^2, so N*epsilon is well below one.
        const double error = 4 * (retained + 8) * std::numeric_limits<double>::epsilon()
                             * (1 + upper + firstHigh[c]);
        if (lower > 1 + error || upper < 1 - error)
            throw std::invalid_argument("inconsistent mean reciprocal RGB flat gain");
    }
    ScannerSignalReconstruction reconstruction(config.reconstruction);
    auto flat = FlatField::fromGainGrid(config.geometry, reconstruction.domain(), {}, d, std::move(grid));
    return {std::move(config), identity, std::move(reconstruction), std::move(flat)};
}

// Hex keeps the persistent OFX string ASCII and NUL-free. The same binary
// profile and SHA-256 are used for independent save/load and project state.
std::string encodeFlatState(std::string_view bytes)
{
    constexpr char alphabet[] = "0123456789abcdef";
    std::string result;
    result.reserve(bytes.size()*2);
    for (unsigned char b : bytes) {
        result += alphabet[b >> 4];
        result += alphabet[b & 15];
    }
    return result;
}

std::string decodeFlatState(std::string_view text)
{
    return decodeHexState(text,maxFlatProfileBytes);
}

std::string decodeHexState(std::string_view text, std::size_t limit)
{
    if (text.size()%2 || text.size()/2 > limit) {
        throw std::invalid_argument("invalid embedded calibration length");
    }
    auto nibble = [](char ch) {
        if (ch >= '0' && ch <= '9') return ch-'0';
        if (ch >= 'a' && ch <= 'f') return ch-'a'+10;
        throw std::invalid_argument("invalid embedded calibration encoding");
    };
    std::string result(text.size()/2, '\0');
    for (std::size_t i = 0; i < result.size(); ++i)
        result[i] = char(nibble(text[2*i])*16 + nibble(text[2*i+1]));
    return result;
}

void describeFlatProfile(std::ostream& out, const FlatProfile& profile)
{
    out << "SHA-256 " << profile.identity << '\n';
    writeConfig(out, profile.config);
    const auto& d = profile.flat.diagnostics();
    out << "effective_region";
    for (double v : d.validRegion) out << ' ' << v;
    out << "\nfull_mean";
    for (double v : d.fullMean) out << ' ' << v;
    out << "\ngrid_mean";
    for (double v : d.gridMean) out << ' ' << v;
    out << "\nclipped_fraction ";
    if (d.clippedFraction) out << *d.clippedFraction;
    else out << "unknown (reference reviewed independently)";
    out << "\nRGB_gain_ranges";
    for (int c = 0; c < 3; ++c) out << ' ' << d.minimumRGBGain[c] << ".." << d.maximumRGBGain[c];
    out << "\nbrightness_gain_range " << d.minimumBrightnessGain << ".." << d.maximumBrightnessGain << '\n';
}

} // namespace cineprint
