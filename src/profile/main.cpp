// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#include "flat_profile.hpp"
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iostream>
#include <stdexcept>

namespace {
using namespace cineprint;

std::vector<unsigned char> exactFile(const char* path, std::size_t length)
{
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in || in.tellg() != std::streamoff(length)) {
        throw std::invalid_argument(std::string("wrong input size or unreadable file: ") + path);
    }
    std::vector<unsigned char> bytes(length);
    in.seekg(0);
    if (!in.read(reinterpret_cast<char*>(bytes.data()), length) || in.peek() != EOF) {
        throw std::runtime_error(std::string("cannot read complete file: ") + path);
    }
    return bytes;
}

float floatLE(const unsigned char* p)
{
    const std::uint32_t bits = std::uint32_t(p[0]) | std::uint32_t(p[1]) << 8
                            | std::uint32_t(p[2]) << 16 | std::uint32_t(p[3]) << 24;
    float value;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

void create(const char* configPath, const char* referencePath, const char* maskPath, const char* output)
{
    std::ifstream configFile(configPath);
    auto config = readFlatConfig(configFile);
    if (!(configFile >> std::ws).eof()) throw std::invalid_argument("extra calibration configuration");
    const auto count = std::size_t(config.geometry.width) * config.geometry.height;
    const auto reference = exactFile(referencePath, 12 * count);
    const auto* green = reference.data();
    const auto* blue = green + 4 * count;
    const auto* red = blue + 4 * count;
    const bool reviewedUnclipped = std::string_view(maskPath) == "reviewed-unclipped";
    std::vector<ClipMask> clipping;
    if (!reviewedUnclipped) {
        const auto mask = exactFile(maskPath, count);
        clipping.reserve(count);
        for (auto v : mask) {
            if (v > 7) throw std::invalid_argument("clipping mask must use only R/G/B bits 0/1/2");
            clipping.push_back({bool(v & 1), bool(v & 2), bool(v & 4)});
        }
    }
    const auto read = [&](int x, int y) {
        const auto i = std::size_t(y)*config.geometry.width + x;
        return Pixel{{floatLE(red+4*i), floatLE(green+4*i), floatLE(blue+4*i)}, 1};
    };
    auto flat = FlatField::calibrateDecoded(read, config.geometry, config.region,
                                           config.reconstruction, clipping, reviewedUnclipped);
    const auto encoded = makeFlatProfile(config, flat);
    saveNewFlatProfile(output, encoded);
    describeFlatProfile(std::cout, loadFlatProfile(output));
}

} // namespace

int main(int argc, char** argv)
{
    try {
        if (argc == 6 && std::string_view(argv[1]) == "create") {
            create(argv[2], argv[3], argv[4], argv[5]);
        } else if (argc == 3 && std::string_view(argv[1]) == "inspect") {
            describeFlatProfile(std::cout, loadFlatProfile(argv[2]));
        } else {
            throw std::invalid_argument(
                "usage: filmkorn-flat-profile create CONFIG REFERENCE.gbrpf32le MASK|reviewed-unclipped OUTPUT.cpf\n"
                "       filmkorn-flat-profile inspect PROFILE.cpf");
        }
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "Filmkorn Decoder: " << error.what() << '\n';
        return 1;
    }
}
