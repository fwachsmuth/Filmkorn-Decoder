// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#include "decoder.hpp"
#include "record_io.hpp"
#include <limits>
#include <utility>

namespace cineprint {
namespace {
constexpr std::string_view magic = "FILMKORN_DECODER 1\n";
constexpr std::string_view largePatchMagic = "FILMKORN_DECODER 2\n";
constexpr std::string_view fullMagic = "FILMKORN_DECODER 3\n";
constexpr std::string_view selectedOutputMagic = "FILMKORN_DECODER 4\n";
constexpr std::string_view scannerOutputMagic = "FILMKORN_DECODER 5\n";
constexpr std::string_view extendedMagic = "FILMKORN_DECODER 10\n";
constexpr std::string_view whiteMagic = "FILMKORN_DECODER 9\n";
constexpr std::string_view whiteHeader = "FILMKORN_WHITE 1\n";
constexpr std::size_t maxWhite = 96*1024;
constexpr std::string_view reversalMagic = "FILMKORN_DECODER 8\n";
constexpr std::string_view balanceMagic = "FILMKORN_DECODER 7\n";
constexpr std::string_view brightnessMagic = "FILMKORN_DECODER 6\n";
constexpr std::array<std::string_view,7> families{fullMagic,selectedOutputMagic,scannerOutputMagic,
    brightnessMagic,balanceMagic,reversalMagic,whiteMagic};
bool largePatch(const FilmBaseState& base) {
    if (!base.measured) return false;
    const auto r=*base.measured;
    return (r.right-r.left)*(r.bottom-r.top)>512*512;
}
using record_io::Reader;
using record_io::Writer;
using record_io::maxRecord;
}

std::string ScannerWhite::serialize() const
{
    if (cells.size()>32*24) throw std::invalid_argument("Oversized scanner white reference.");
    Writer w;
    w.blob(scannerKey,64); w.blob(source); w.time(frame); w.rect(area);
    w.byte(manual); w.byte(clippingKnown); w.u32(static_cast<std::uint32_t>(cells.size()));
    for (const auto& cell:cells) {
        w.u32(cell.index);
        for (const auto& sample:cell.samples) w.rgb(sample);
    }
    return std::string(whiteHeader)+contentDigest(w.bytes)+"\n"+w.bytes;
}

ScannerWhite ScannerWhite::deserialize(std::string_view bytes)
{
    const auto offset=whiteHeader.size()+65;
    if (bytes.size()>maxWhite || bytes.size()<=offset || bytes.substr(0,whiteHeader.size())!=whiteHeader ||
        bytes[offset-1]!='\n' || bytes.substr(whiteHeader.size(),64)!=contentDigest(bytes.substr(offset)))
        throw std::invalid_argument("Invalid scanner white reference checksum or version.");
    Reader r(bytes.substr(offset));
    ScannerWhite result{};
    result.scannerKey=r.blob(64); result.source=r.blob(); result.frame=r.time(); result.area=r.rect();
    result.manual=r.flag(); result.clippingKnown=r.flag();
    const auto count=r.u32();
    if (count>32*24) throw std::invalid_argument("Oversized scanner white reference.");
    result.cells.resize(count);
    for (auto& cell:result.cells) {
        cell.index=r.u32();
        for (auto& sample:cell.samples) sample=r.rgb();
    }
    if (!r.empty()) throw std::invalid_argument("Trailing scanner white data.");
    return result;
}

std::string DecoderState::baseDependency() const
{
    return dependencyFor(settings_.flat);
}

std::string DecoderState::dependencyFor(FlatMode mode) const
{
    if (!settings_.input) throw std::invalid_argument("Select the scanner before locking a base");
    Writer w;
    w.input(*settings_.input);
    w.byte(unsigned(mode));
    if (mode!=FlatMode::Bypass) {
        if (!flat_) throw std::invalid_argument("Lock an empty gate or turn off flat correction");
        w.blob(flat_->profile.identity);
    }
    return contentDigest(w.bytes);
}

std::string DecoderState::serialize() const
{
    Writer w;
    const auto& s=settings_;
    w.byte(s.input.has_value()); if (s.input) w.input(*s.input);
    w.byte(unsigned(s.flat)); w.byte(s.negative); w.byte(s.picture.has_value()); if (s.picture) w.rect(*s.picture);
    w.byte(unsigned(s.policy)); w.byte(unsigned(s.output)); w.byte(unsigned(s.model));
    for (auto c:s.color) w.curve(c);
    w.byte(s.monochrome.has_value()); if (s.monochrome) w.curve(*s.monochrome);
    w.rgb(s.weights);
    w.byte(bool(flat_)); if (flat_) w.blob(flat_->bytes,maxFlatProfileBytes);
    const auto* lock=pair_?&pair_->raw:(base_?&*base_:nullptr);
    w.byte(lock!=nullptr);
    if (lock) {
        const auto& b=lock->value;
        w.geometry(b.geometry); w.rgb(b.rgb); w.blob(b.inputKey);
        w.byte(b.measured.has_value());
        if (b.measured) { w.rect(*b.measured); w.time(b.measurementTime); }
        w.blob(lock->provenance);
    }
    if (processesFullCapture()) {
        // V10 wraps a complete V3–9 body. Authenticate the inner version
        // and a distinct trailer along with every retained sample.
        const auto finish=[&](unsigned version) {
            auto family=families.at(version-3);
            if (pair_ && pair_->samples.size()>legacyReplayLimit) {
                w.bytes.insert(w.bytes.begin(),char(version));
                w.byte(10);
                family=extendedMagic;
            }
            return std::string(family)+contentDigest(w.bytes)+"\n"+w.bytes;
        };
        w.byte(analysisOverride_?2:unsigned(analysisArea_.has_value()));
        if (analysisArea_) w.rect(*analysisArea_);
        w.byte(bool(pair_));
        if (pair_) {
            w.byte(unsigned(pair_->origin)); w.byte(unsigned(pair_->clipping));
            w.byte(unsigned(pair_->correctedMode));
            if (pair_->corrected) { w.rgb(*pair_->corrected); w.blob(pair_->correctedKey); }
            w.u32(static_cast<std::uint32_t>(pair_->samples.size()));
            for (auto rgb:pair_->samples) w.rgb(rgb);
        }
        // Include the output contract in the authenticated payload as well as
        // the envelope so a changed version digit cannot reinterpret a grade.
        if (supportsBrightnessAnchor()) {
            w.byte(unsigned(brightnessOrigin_));
            w.real(brightnessAnchor_);
            if (supportsBalance()) {
                validateBalance();
                w.byte(unsigned(balanceOrigin_));
                if (balance_) {
                    w.blob(balanceSource_);
                    w.time(balanceFrame_);
                    w.rgb(*balance_);
                }
                if (levels_) {
                    validateReversal();
                    w.byte(s.reversal); w.byte(s.reversalMono); w.real(s.reversalStops);
                    w.byte(levels_->bypass); w.blob(levels_->gateIdentity,64);
                    w.byte(levels_->proposingWhite);
                    for (const auto* slot:{&levels_->black,&levels_->white,&levels_->proposal}) {
                        w.byte(slot->has_value());
                        if (!*slot) continue;
                        const auto& p=**slot;
                        w.rect(p.area); w.blob(p.source); w.blob(p.inputKey,64); w.time(p.frame);
                        w.byte(p.manual); w.byte(p.margin); w.byte(p.clippingKnown);
                        w.u32(static_cast<std::uint32_t>(p.samples.size()));
                        for (const auto& sample:p.samples) w.rgb(sample);
                    }
                    if (levels_->scannerWhite) {
                        w.byte(s.scannerWB);
                        w.blob(levels_->scannerWhite->serialize(),maxWhite);
                        w.byte(9);
                        return finish(9);
                    }
                    w.byte(8);
                    return finish(8);
                }
                w.byte(7);
                return finish(7);
            }
            w.byte(6);
            return finish(6);
        }
        if (usesConfiguredScanner()) {
            w.byte(5);
            return finish(5);
        }
        if (selectsFlatOutput()) w.byte(4);
        return finish(selectsFlatOutput()?4:3);
    }
    return std::string(base_ && largePatch(base_->value) ? largePatchMagic : magic)+contentDigest(w.bytes)+"\n"+w.bytes;
}

DecoderState DecoderState::deserialize(std::string_view bytes)
{
    const bool extended=bytes.substr(0,extendedMagic.size())==extendedMagic;
    const auto prefix=extended?extendedMagic.size():magic.size();
    const auto header=prefix+65;
    if (bytes.size()>maxRecord || bytes.size()<=header || bytes[header-1]!='\n' ||
        bytes.substr(prefix,64)!=contentDigest(bytes.substr(header)))
        throw std::invalid_argument("Unreadable combined calibration version, length or SHA-256");
    auto body=bytes.substr(header);
    auto family=bytes.substr(0,prefix);
    if (extended) {
        if (body.size()<3 || body.front()<3 || body.front()>9 || body.back()!=10)
            throw std::invalid_argument("Invalid extended film-patch envelope");
        family=families[body.front()-3];
        body.remove_prefix(1);
        body.remove_suffix(1);
    }
    const bool wb=family==whiteMagic;
    const bool reversal=wb || family==reversalMagic;
    const bool balanced=reversal || family==balanceMagic;
    const bool anchored=balanced || family==brightnessMagic;
    const bool scanner=family==scannerOutputMagic;
    const bool selected=family==selectedOutputMagic;
    const bool full=anchored || scanner || selected || family==fullMagic;
    const bool version2=family==largePatchMagic;
    if (!full && !version2 && family!=magic) throw std::invalid_argument("Unknown combined calibration version");
    Reader r(body);
    DecoderSettings s;
    if (r.flag()) s.input=r.input();
    s.flat=static_cast<FlatMode>(r.byte()); s.negative=r.flag(); if (r.flag()) s.picture=r.rect();
    s.policy=static_cast<InversionPolicy>(r.byte()); s.output=static_cast<PositiveOutput>(r.byte());
    s.model=static_cast<FilmCurve>(r.byte());
    for (auto& c:s.color) c=r.curve();
    if (r.flag()) s.monochrome=r.curve();
    s.weights=r.rgb();
    DecoderState state;
    if (balanced) state.contract_=Contract::RollBalance;
    else if (anchored) state.contract_=Contract::RollBrightness;
    else if (scanner) state.contract_=Contract::ConfiguredScannerOutput;
    else if (full) state.contract_=selected ? Contract::SelectedFlatOutput : Contract::LinearFlatOutput;
    state=state.configure(std::move(s));
    if (r.flag()) {
        auto flatBytes=r.blob(maxFlatProfileBytes);
        auto profile=parseFlatProfile(flatBytes);
        state.flat_=std::make_shared<const LockedFlat>(LockedFlat{std::move(flatBytes),std::move(profile)});
    }
    if (r.flag()) {
        FilmBaseState b;
        b.geometry=r.geometry(); b.rgb=r.rgb(); b.inputKey=r.blob(64);
        if (r.flag()) { b.measured=r.rect(); b.measurementTime=r.time(); }
        if (!full && !version2 && largePatch(b)) throw std::invalid_argument("Invalid film-base patch in v1 calibration");
        state.restoreBase(std::move(b),r.blob());
    }
    if (version2 && (!state.base_ || !largePatch(state.base_->value)))
        throw std::invalid_argument("Invalid large-patch calibration version");
    if (full) {
        if (state.flat_) {
            if (!state.settings_.input) throw std::invalid_argument("Flat without scanner input");
            const auto& config=state.flat_->profile.config;
            if (!(config.geometry==state.settings_.input->capture) ||
                filmBaseInputKey(config.reconstruction)!=filmBaseInputKey(state.settings_.input->reconstruction))
                throw std::invalid_argument("Incompatible embedded full-capture flat");
        }
        const auto areaKind=r.byte();
        if (areaKind>2) throw std::invalid_argument("Unknown statistical area provenance");
        if (areaKind) {
            state=state.withAnalysisArea(r.rect());
            state.analysisOverride_=areaKind==2;
        }
        if (r.flag()) {
            if (!state.base_ || !state.base_->value.measured) throw std::invalid_argument("Missing native paired film region");
            auto pair=std::make_shared<PairedReference>();
            pair->raw=*state.base_;
            pair->origin=static_cast<BaseOrigin>(r.byte());
            pair->clipping=static_cast<ClipEvidence>(r.byte());
            pair->correctedMode=static_cast<FlatMode>(r.byte());
            if (pair->correctedMode!=FlatMode::Bypass) { pair->corrected=r.rgb(); pair->correctedKey=r.blob(64); }
            const auto n=r.u32();
            const auto& base=pair->raw.value;
            if (n!=retainedFilmSamples(base.geometry,*base.measured,pair->origin) ||
                (n>legacyReplayLimit)!=extended)
                throw std::invalid_argument("Invalid retained reference size for this version");
            pair->samples.reserve(n);
            for (std::uint32_t i=0;i<n;++i) pair->samples.push_back(r.rgb());
            state.pair_=std::move(pair);
        }
    }
    if (extended && !state.pair_) throw std::invalid_argument("Missing extended film patch");
    if (anchored) {
        const auto origin=r.byte();
        const auto anchor=r.real();
        if (origin>2 || !(anchor>=-4.5f && anchor<=-2.5f) ||
            (origin!=1 && anchor!=-3.5f))
            throw std::invalid_argument("Invalid roll brightness anchor");
        state.brightnessOrigin_=static_cast<BrightnessOrigin>(origin);
        state.brightnessAnchor_=anchor;
        if (balanced) {
            const auto kind=r.byte();
            if (kind>unsigned(BalanceOrigin::Fallback)) throw std::invalid_argument("Unknown balance state");
            state.balanceOrigin_=static_cast<BalanceOrigin>(kind);
            if (state.balanceOrigin_==BalanceOrigin::Measured) {
                state.balanceSource_=r.blob();
                state.balanceFrame_=r.time();
                state.balance_=r.rgb();
            }
            state.validateBalance();
        }
        if (reversal) {
            state.settings_.reversal=r.flag();
            state.settings_.reversalMono=r.flag();
            state.settings_.reversalStops=r.real();
            auto l=std::make_shared<ReversalLevels>();
            l->bypass=r.flag(); l->gateIdentity=r.blob(64);
            l->proposingWhite=r.flag();
            for (auto* slot:{&l->black,&l->white,&l->proposal}) {
                if (!r.flag()) continue;
                auto& p=slot->emplace();
                p.area=r.rect(); p.source=r.blob(); p.inputKey=r.blob(64); p.frame=r.time();
                p.manual=r.flag(); p.margin=r.flag(); p.clippingKnown=r.flag();
                const auto count=r.u32();
                if (count>1024) throw std::invalid_argument("Oversized reversal reference");
                p.samples.reserve(count);
                for (std::uint32_t i=0;i<count;++i) p.samples.push_back(r.rgb());
            }
            if (wb) {
                state.settings_.scannerWB=r.flag();
                l->scannerWhite=std::make_shared<const ScannerWhite>(ScannerWhite::deserialize(r.blob(maxWhite)));
            }
            state.deriveLevels(*l);
            state.levels_=std::move(l);
            state.validateReversal();
        }
        if (r.byte()!=(wb?9:reversal?8:balanced?7:6)) throw std::invalid_argument("Invalid roll marker");
    }
    if (scanner && r.byte()!=5) throw std::invalid_argument("Invalid configured scanner output contract");
    if (selected && r.byte()!=4) throw std::invalid_argument("Invalid flat-only output contract");
    if (!r.empty()) throw std::invalid_argument("Trailing combined calibration data");
    // Validate only after loading all response factors. K alone can overflow where K × gain is valid.
    if (full) {
        if (state.pair_) {
            state.validatePair(true);
            state.activatePair();
        } else if (state.base_) {
            if (state.base_->value.measured || !state.baseMatchesInput())
                throw std::invalid_argument("Invalid single-path numeric base");
            state.validateBaseResponse();
        }
    }
    return state;
}
}
