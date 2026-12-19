// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#pragma once
#include "decoder.hpp"
#include <cstring>

namespace cineprint::record_io {
inline constexpr std::size_t maxRecord = 5*1024*1024;

// Store float bits in little-endian order. A project can move between
// machines, and the digest covers the exact bytes of each measurement.
class Writer {
public:
    std::string bytes;
    void byte(unsigned v) { bytes.push_back(static_cast<char>(v)); }
    void u32(std::uint32_t v) { for (unsigned i=0;i<32;i+=8) byte((v>>i)&255); }
    void real(float v) { std::uint32_t u; std::memcpy(&u,&v,4); u32(u); }
    void time(double v) {
        std::uint64_t u; std::memcpy(&u,&v,8);
        u32(static_cast<std::uint32_t>(u)); u32(static_cast<std::uint32_t>(u>>32));
    }
    void blob(std::string_view s,std::size_t limit=4096) {
        if (s.size()>limit) throw std::invalid_argument("Oversized combined calibration field");
        u32(static_cast<std::uint32_t>(s.size())); bytes.append(s);
    }
    void geometry(Geometry g) { u32(g.width); u32(g.height); }
    void rect(Rectangle r) { u32(r.left); u32(r.top); u32(r.right); u32(r.bottom); }
    void rgb(RGB a) { for (float v:a) real(v); }
    void curve(ChannelCurve c) { real(c.gamma); real(c.scale); real(c.minimumTransmission); }
    void input(const DecoderInput& i) {
        geometry(i.capture); byte(unsigned(i.acquisition)); blob(i.roll);
        signal(i.reconstruction);
    }
    void signal(const ReconstructionSettings& r) {
        blob(r.decodedSource); blob(r.scannerDomain.scannerSetup); blob(r.scannerDomain.channelBasis);
        blob(r.scannerDomain.units); blob(r.scannerDomain.gainExposureConvention);
        byte(unsigned(r.blackLevel)); rgb(r.decodedBlack); real(r.scale); byte(r.inverse.has_value());
        if (r.inverse) for (const auto& row:*r.inverse) rgb(row);
    }
};

class Reader {
public:
    explicit Reader(std::string_view bytes): rest_(bytes) {}
    bool empty() const { return rest_.empty(); }
    unsigned byte() {
        if (empty()) throw std::invalid_argument("Truncated combined calibration");
        const auto v=static_cast<unsigned char>(rest_.front()); rest_.remove_prefix(1); return v;
    }
    bool flag() {
        const auto v=byte();
        if (v>1) throw std::invalid_argument("Invalid calibration flag");
        return v!=0;
    }
    std::uint32_t u32() {
        std::uint32_t v=0;
        for (unsigned i=0;i<32;i+=8) v|=std::uint32_t(byte())<<i;
        return v;
    }
    int coordinate() {
        const auto v=u32();
        if (v>maxCaptureSide) throw std::invalid_argument("Invalid combined capture coordinate");
        return int(v);
    }
    float real() { const auto u=u32(); float v; std::memcpy(&v,&u,4); return v; }
    double time() {
        const std::uint64_t lo=u32();
        const auto u=lo|(std::uint64_t(u32())<<32);
        double v; std::memcpy(&v,&u,8); return v;
    }
    std::string blob(std::size_t limit=4096) {
        const auto n=u32();
        if (n>limit || n>rest_.size()) throw std::invalid_argument("Invalid calibration field length");
        std::string s(rest_.substr(0,n)); rest_.remove_prefix(n); return s;
    }
    Geometry geometry() {
        const Geometry g{0,0,coordinate(),coordinate()};
        if (!supportedRaster(g)) throw std::invalid_argument("Invalid combined capture dimensions");
        return g;
    }
    Rectangle rect() { return {coordinate(),coordinate(),coordinate(),coordinate()}; }
    RGB rgb() { return {real(),real(),real()}; }
    ChannelCurve curve() { return {real(),real(),real()}; }
    DecoderInput input() {
        DecoderInput i;
        i.capture=geometry(); i.acquisition=static_cast<Acquisition>(byte()); i.roll=blob();
        i.reconstruction=signal();
        return i;
    }
    ReconstructionSettings signal() {
        ReconstructionSettings r;
        r.decodedSource=blob(); r.scannerDomain={blob(),blob(),blob(),blob()};
        r.blackLevel=static_cast<BlackLevel>(byte()); r.decodedBlack=rgb(); r.scale=real();
        if (flag()) r.inverse=Matrix3{rgb(),rgb(),rgb()};
        return r;
    }
private:
    std::string_view rest_;
};
}
