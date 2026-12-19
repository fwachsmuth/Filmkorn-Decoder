// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#include "decoder.hpp"
#include "scanner_input.hpp"
#include "previous_correction.hpp"
#include "private_cache_file.hpp"
#ifdef _WIN32
#define NOMINMAX
#define NOGDI
#include <windows.h>
#include <sddl.h>
#else
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#endif
#include <future>
#include <algorithm>
#include <cmath>
#include <fstream>
#include <iostream>
#include <limits>
#include <stdexcept>
using namespace cineprint;
namespace {
void require(bool v, const char *why) {
    if (!v)
        throw std::runtime_error(why);
}
template <class F> void reject(F fn) {
    try {
        fn();
    } catch (const std::exception &) {
        return;
    }
    throw std::runtime_error("Expected failed acquisition or record validation");
}
std::string bytes(const std::filesystem::path &path) {
    std::ifstream input(path, std::ios::binary);
    if (!input)
        throw std::runtime_error("Missing fixture");
    return {std::istreambuf_iterator<char>(input), {}};
}
PreviewRequest native(Geometry g) {
    auto h = PreviewRequest::native(g);
    h.verifiedFullQuality = true;
    return h;
}
DecoderSettings settings(Geometry g, ScannerInputPreset preset) {
    DecoderSettings s;
    s.input =
        DecoderInput{g, scannerInput(preset, "test"),
                     g.width == 2028 ? Acquisition::Filmkorn2K12
                                     : (g.width == 4056 ? Acquisition::Filmkorn4K12 : Acquisition::Other),
                     "roll A"};
    if (s.input->acquisition == Acquisition::Other)
        s.policy = InversionPolicy::Strict;
    s.model = FilmCurve::CalibratedToe;
    s.color.fill({1, 1, 0});
    s.output = PositiveOutput::Linear;
    return s;
}

void conveniences(const std::filesystem::path& dir) {
    const Geometry g{0,0,2028,1520};
    auto s=settings(g,ScannerInputPreset::FilmkornTechnicalV1);
    PreviousCorrection store(dir/"remembered");
    const auto input=*s.input;
    auto cpf=bytes(dir/"flat");
    store.remember(input,cpf);
    auto other=input;
    other.roll="second roll";
    require(store.read(other)==cpf,"roll identity restricted compatible reuse");
    other.capture={0,0,4056,3040};
    other.acquisition=Acquisition::Filmkorn4K12;
    require(!store.available(other),"2K map offered for 4K");
    other=input;
    other.reconstruction.scannerDomain.scannerSetup="Other optical setup";
    require(!store.available(other),"same dimensions matched different optical setup");
    reject([&]{store.remember(other,cpf);});
    reject([&]{store.remember(input,cpf.substr(1));});
    auto writer=std::async(std::launch::async,[&]{store.remember(input,cpf);});
    store.remember(input,cpf); writer.get();
    auto embedded=DecoderState::fullCapture(DecoderState::FullCaptureVersion::V6).configure(s).withFlat(store.read(input));
    const auto target=std::filesystem::directory_iterator(dir/"remembered")->path();
    { std::ofstream corrupt(target,std::ios::binary|std::ios::trunc); corrupt<<"incomplete cache"; }
    reject([&]{store.read(input);});
    store.remember(input,cpf);
    namespace fs=std::filesystem;
    const auto cache=target.parent_path();
#ifndef _WIN32
    // Hold the real candidate across Forget. This deterministically exercises
    // the same open/unlink/fstat ordering as the concurrent publishers.
    const int held=open(target.c_str(),O_RDONLY);
    require(held>=0,"open private candidate before Forget");
    store.forget(input);
    bool disappeared=false;
    try { (void)cache_file::readOpenedCandidate(held); }
    catch (const std::system_error& e) { disappeared=e.code()==std::errc::no_such_file_or_directory; }
    close(held);
    require(disappeared,"concurrent Forget reported a trust failure");
    const auto parsed=parseFlatProfile(cpf);
    auto recipe=parsed.config;
    recipe.acquisition="distinct capture";
    const auto second=makeFlatProfile(recipe,parsed.flat);
    require(second!=cpf,"distinct publisher control");
    store.remember(input,cpf);
    std::promise<void> start;
    const auto ready=start.get_future().share();
    auto publish=[&](bool alternate) {
        ready.wait();
        for (int i=0;i<6;++i) {
            if (alternate) store.forget(input);
            store.remember(input,alternate ? second : cpf);
        }
    };
    auto one=std::async(std::launch::async,publish,false);
    auto two=std::async(std::launch::async,publish,true);
    start.set_value();
    for (int i=0;i<15;++i) {
        try {
            auto result=store.read(input);
            require(result==cpf || result==second,"incomplete concurrent correction");
        } catch (const std::system_error& e) {
            if (e.code()!=std::errc::no_such_file_or_directory) throw;
        }
    }
    one.get();two.get();
    require(embedded.flat()->bytes==cpf,"Forget changed project map");
    store.remember(input,cpf);
    fs::permissions(cache,fs::perms::others_write,fs::perm_options::add);
    require(!store.available(input),"offered non-private cache root");
    reject([&]{store.read(input);}); reject([&]{store.remember(input,cpf);});
    fs::permissions(cache,fs::perms::owner_all,fs::perm_options::replace);
    const auto link=dir/"redirected-store";
    fs::create_directory_symlink(cache,link);
    PreviousCorrection redirected(link);
    require(!redirected.available(input),"offered redirected cache root");
    reject([&]{redirected.remember(input,cpf);});
    fs::create_hard_link(target,dir/"second-name");
    require(!store.available(input),"offered multiply linked POSIX candidate");
    reject([&]{store.read(input);});reject([&]{store.remember(input,cpf);});
    fs::remove(dir/"second-name");
    fs::rename(target,dir/"held");
    fs::create_symlink(dir/"held",target);
    require(!store.available(input),"offered linked candidate");
    reject([&]{store.read(input);}); reject([&]{store.remember(input,cpf);}); reject([&]{store.forget(input);});
    fs::remove(target);
    require(::mkfifo(target.c_str(),0600)==0,"FIFO fixture");
    require(!store.available(input),"offered nonregular candidate");
    reject([&]{store.read(input);}); reject([&]{store.remember(input,cpf);});
    fs::remove(target);fs::rename(dir/"held",target);
#else
    // Exercise the file operations directly so profile validation does not
    // hide contention between two instances publishing the same key.
    const std::string first(32768,'a'),second(32768,'b');
    const auto probe=cache/"concurrent.cpf";
    cache_file::replace(probe,first);
    std::promise<void> start;
    const auto ready=start.get_future().share();
    auto publish=[&](const std::string& data) {
        ready.wait();
        for (int i=0;i<64;++i) cache_file::replace(probe,data);
    };
    auto one=std::async(std::launch::async,publish,std::cref(first));
    auto two=std::async(std::launch::async,publish,std::cref(second));
    start.set_value();
    for (int i=0;i<64;++i) {
        const auto data=cache_file::read(probe);
        require(data==first || data==second,"incomplete concurrent Windows correction");
    }
    one.get();two.get();
    cache_file::forget(probe);
    DWORD required=0;
    GetFileSecurityW(cache.c_str(),DACL_SECURITY_INFORMATION,nullptr,0,&required);
    std::vector<BYTE> savedAcl(required);
    require(GetFileSecurityW(cache.c_str(),DACL_SECURITY_INFORMATION,savedAcl.data(),required,&required),
            "save fixture ACL");
    PSECURITY_DESCRIPTOR shared=nullptr;
    require(ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;;FA;;;WD)",SDDL_REVISION_1,
            &shared,nullptr),"create shared fixture ACL");
    require(SetFileSecurityW(cache.c_str(),DACL_SECURITY_INFORMATION,shared),"apply shared fixture ACL");
    LocalFree(shared);
    require(!store.available(input),"offered shared Windows cache root");
    reject([&]{store.remember(input,cpf);});
    require(SetFileSecurityW(cache.c_str(),DACL_SECURITY_INFORMATION,savedAcl.data()),"restore fixture ACL");
    fs::create_hard_link(target,dir/"second-name");
    require(!store.available(input),"offered multiply linked Windows candidate");
    reject([&]{store.read(input);});
    fs::remove(dir/"second-name");
    HANDLE sharedFile=CreateFileW(target.c_str(),GENERIC_READ,FILE_SHARE_READ,nullptr,OPEN_EXISTING,0,nullptr);
    require(sharedFile!=INVALID_HANDLE_VALUE,"open shared Windows candidate");
    bool refused=false;
    try { store.remember(input,cpf); }
    catch (const std::system_error& e) {
        refused=std::string_view(e.what()).find("MoveFileExW")!=std::string_view::npos &&
                (e.code().value()==ERROR_ACCESS_DENIED || e.code().value()==ERROR_SHARING_VIOLATION);
    }
    CloseHandle(sharedFile);
    require(refused && store.read(input)==cpf,"unexpected result from a blocked Windows replacement");
    std::error_code symlinkError;
    fs::create_symlink(target,dir/"candidate-link",symlinkError);
    if (!symlinkError) {
        fs::rename(target,dir/"held");
        fs::create_symlink(dir/"held",target);
        require(!store.available(input),"offered Windows reparse candidate");
        reject([&]{store.remember(input,cpf);});
        fs::remove(target);fs::rename(dir/"held",target);
    }
#endif
    require(store.read(input)==cpf && embedded.flat()->bytes==cpf,"unsafe storage changed embedded correction");
    store.forget(input);
    reject([&]{store.read(input);});
    require(!store.available(input) && embedded.flat()->bytes==cpf,"forget changed embedded correction");

    s=settings(g,ScannerInputPreset::Native);
    s.negative=true;
    auto pending=DecoderState::fullCapture(DecoderState::FullCaptureVersion::V6).configure(s)
        .supplyBase({1,1,1},"known base").withAnalysisArea({64,60,1064,860});
    const auto h=native(g);
    NativeReference ordinary{[](int x,int y) {
        require(x>=64 && x<1064 && y>=60 && y<860,"brightness read beyond inset");
        const float v=x<800?.65f:.02f;
        return Pixel{{v,v,v},1};
    },{},true};
    const auto measured=pending.initializeBrightness(h,ordinary);
    const double high=std::exp2(-3.5)*(1./.02-1.);
    const double expected=-3.5+std::max(-1.,.5*std::log2(1.1/high));
    require(measured.brightnessOrigin()==DecoderState::BrightnessOrigin::RepresentativeFrame &&
            std::abs(measured.brightnessAnchor()-expected)<1.e-6,"brightness quantile gain");
    require(measured.base()->value.rgb==pending.base()->value.rgb &&
            measured.serialize()==DecoderState::deserialize(measured.serialize()).serialize(),"anchor persistence");
    auto wrongVersion=measured.serialize();
    wrongVersion[wrongVersion.find('\n')-1]='5';
    reject([&]{DecoderState::deserialize(wrongVersion);});
    auto invalid=measured.serialize();
    const auto body=invalid.find('\n',invalid.find('\n')+1)+1;
    invalid[invalid.size()-6]=char(3);
    invalid.replace(body-65,64,contentDigest(std::string_view(invalid).substr(body)));
    reject([&]{DecoderState::deserialize(invalid);});
    NativeReference blank{[](int,int){return Pixel{{1,1,1},1};},{},true};
    const auto fallback=pending.initializeBrightness(h,blank);
    require(fallback.brightnessOrigin()==DecoderState::BrightnessOrigin::Fallback &&
            fallback.brightnessAnchor()==-3.5,"unsuitable reference fallback");
    reject([&]{measured.initializeBrightness(h,blank);});
    require(fallback.initializeBrightness(h,ordinary).serialize()==measured.serialize(),"fallback recovery");
    for (const auto& original:{pending,measured}) for (bool inset:{false,true}) {
        const auto start=inset ? original : original.useAutomaticArea();
        const auto saved=start.serialize();
        for (auto invalid:{std::numeric_limits<float>::quiet_NaN(),std::numeric_limits<float>::infinity()}) {
            NativeReference bad{[=](int,int){return Pixel{{invalid,.1f,.1f},1};},{},true};
            bool caught=false;
            try { (void)start.initializeBrightness(h,bad); }
            catch (const std::domain_error& e) { caught=std::string(e.what())=="nonfinite decoded RGB"; }
            require(caught && start.serialize()==saved,"invalid acquisition became a photographic fallback");
        }
        if (start.brightnessOrigin()==DecoderState::BrightnessOrigin::Pending)
            require(start.initializeBrightness(h,blank).brightnessOrigin()==DecoderState::BrightnessOrigin::Fallback,
                    "valid blank did not establish fallback");
        else reject([&]{start.initializeBrightness(h,blank);});
    }
    const auto locked=measured.enableNegative(h,NativeReference{},0,"unused");
    require(locked.serialize()==measured.serialize(),"enabled locked anchor fetched frame");
}
void paired(const std::filesystem::path &dir) {
    Geometry g{0, 0, 2028, 1520};
    auto h = native(g);
    auto s = settings(g, ScannerInputPreset::FilmkornTechnicalV1);
    s.negative = true;
    s.flat = FlatMode::FullRGB;
    auto initial = DecoderState::fullCapture().configure(s).withFlat(bytes(dir / "flat"));
    NativeReference source{
        [](int x, int y) { return Pixel{{(x % 16 + 1) / 16.f, (17 - x % 16) / 16.f, (y % 4 + 1) / 4.f}, 1}; },
        {},
        true};
    Rectangle r{1006, 757, 1022, 761};
    auto a = initial.measureRegion(h, source, r, 17, "manual native");
    require(a.serialize() == bytes(dir / "paired-v5"),
            "independent paired medians, dependencies and wire bytes");
    require(DecoderState::deserialize(a.serialize()).serialize() == a.serialize(), "v5 canonical round trip");
    const auto v3 = bytes(dir / "paired");
    auto historical = DecoderState::deserialize(v3);
    require(!historical.selectsFlatOutput() && historical.serialize() == v3,
            "v3 retains its linear flat contract");
    require(!historical.withoutLocks().selectsFlatOutput() && a.withoutLocks().selectsFlatOutput(),
            "reset preserves the saved output family");
    const auto v4 = bytes(dir / "paired-v4");
    const auto past = DecoderState::deserialize(v4);
    require(!past.usesConfiguredScanner() && past.selectsFlatOutput() && past.serialize()==v4 &&
            !past.withoutLocks().usesConfiguredScanner() && a.withoutLocks().usesConfiguredScanner(),
            "preserve v4 and v5 families across save and reset");
    for (auto record : {v3, v4, a.serialize()}) {
        auto &version = record.at(record.find('\n') - 1);
        version = version == '4' ? '5' : '4';
        reject([&] { DecoderState::deserialize(record); });
    }
    auto flatOnly = s;
    flatOnly.negative = false;
    flatOnly.output = PositiveOutput::Intermediate;
    flatOnly.color.fill({.6f, 42.f, 0});
    const Pixel signal{{-.25f, .001f, 8.f}, -.0f};
    const auto raw = DecoderPlan(historical.configure(flatOnly), h).pixel(signal, 1008, 759);
    auto expected = raw.rgb;
    for (auto &v : expected)
        v = float(v <= .00262409 ? double(v) * 10.44426855 : (std::log2(double(v) + .0075) + 7) * .07329248);
    const auto output = DecoderPlan(initial.configure(flatOnly), h).pixel(signal, 1008, 759);
    require(output.rgb == expected && std::signbit(output.alpha), "signed flat-only transfer without a base");
    flatOnly.flat=FlatMode::Bypass;
    for (auto transfer:{PositiveOutput::Linear,PositiveOutput::Intermediate}) {
        flatOnly.output=transfer;
        const auto scan=a.withoutLocks().configure(flatOnly);
        const auto received=DecoderPlan(past.configure(flatOnly),h).pixel(signal,0,0);
        auto want=signal.rgb;
        for (auto& v:want) {
            v=float(double(v)*s.input->reconstruction.scale);
            if (transfer==PositiveOutput::Intermediate)
                v=float(v<=.00262409 ? double(v)*10.44426855 : (std::log2(double(v)+.0075)+7)*.07329248);
        }
        const auto got=DecoderPlan(scan,h).pixel(signal,0,0);
        require(got.rgb==want && received.rgb==signal.rgb && std::signbit(got.alpha),
                "configured v5 scanner-only versus historical passthrough");
    }
    for (auto file : {"false-median", "wrong-map", "wrong-source", "missing-sample", "nan-sample", "extra",
                      "bad-origin", "oversized"})
        reject([&] { DecoderState::deserialize(bytes(dir / file)); });
    auto historicalLarge = bytes(dir / "large-strict");
    require(DecoderState::deserialize(historicalLarge).serialize() == historicalLarge,
            "valid unretained Strict pair");
    for (auto file : {"large-strict-tiny", "large-strict-floor", "large-strict-corrected-floor"})
        reject([&] { DecoderState::deserialize(bytes(dir / file)); });
    auto strict = s;
    strict.policy = InversionPolicy::Strict;
    auto supplied = initial.configure(strict).supplyBase({1e-10f, .2f, .3f}, "numeric override");
    require(DecoderState::deserialize(supplied.serialize()).serialize() == supplied.serialize(),
            "separate numeric base contract");
    auto unity = s;
    unity.flat = FlatMode::Bypass;
    auto off = a.configure(unity);
    require(off.base()->value.rgb == a.reference()->raw.value.rgb, "unity lock");
    require(off.configure(s).serialize() == a.serialize(), "restore flat settings and exact lock");
    auto other = s;
    other.flat = FlatMode::BrightnessOnly;
    require(a.configure(other).configure(s).serialize() == a.serialize(), "replay effective mode");
    auto shifted = bytes(dir / "flat");
    const auto offset = shifted.find("fixture A");
    shifted[offset + 8] = 'B';
    const auto start = shifted.find('\n', shifted.find('\n') + 1) + 1;
    shifted.replace(start - 65, 64, contentDigest(shifted.substr(start)));
    auto replaced = a.withFlat(shifted);
    require(replaced.reference()->correctedKey != a.reference()->correctedKey &&
                replaced.base()->value.rgb == a.base()->value.rgb,
            "new identity rebind");
    auto different = a.withFlat(bytes(dir / "unity-flat"));
    require(different.base()->value.rgb == a.reference()->raw.value.rgb &&
                different.base()->value.rgb != a.base()->value.rgb,
            "changed gains replay at each native position");
    auto large = a.measureRegion(h, source, {960, 707, 1060, 807}, 17, "manual native");
    require(large.reference()->samples.empty(), "large paired medians without image retention");
    require(DecoderState::deserialize(large.serialize()).configure(unity).configure(s).serialize() ==
                large.serialize(),
            "large pair reopens and toggles");
    DecoderInstance instance;
    instance.publish(instance.snapshot(), large);
    auto prior = instance.snapshot();
    reject([&] { instance.publish(prior, prior->withFlat(shifted)); });
    require(instance.snapshot() == prior, "failed replacement retained prior snapshot");
    reject([&] {
        prior->replaceFlatAndReacquire(shifted, h, source, {960, 707, 1060, 807}, 18, "manual native");
    });
    auto altered = source;
    altered.read = [&](int x, int y) {
        auto pixel = source.read(x, y);
        pixel.rgb[2] *= .5f;
        return pixel;
    };
    reject([&] {
        instance.publish(prior, prior->replaceFlatAndReacquire(shifted, h, altered, {960, 707, 1060, 807}, 17,
                                                               "manual native"));
    });
    require(instance.snapshot() == prior, "changed reference cannot replace working map or either median");
    instance.publish(prior, prior->replaceFlatAndReacquire(shifted, h, source, {960, 707, 1060, 807}, 17,
                                                           "manual native"));
    reject([&] { instance.publish(prior, a); });
    auto canceled = source;
    canceled.read = [](int, int) -> Pixel { throw std::runtime_error("Canceled"); };
    require(a.enableNegative(h, canceled, 999, "other frame").serialize() == a.serialize(),
            "enable with lock must not fetch");
    reject([&] { instance.publish(instance.snapshot(), a.analyzeFilm(h, canceled, 99, "analysis")); });
    auto live = instance.snapshot();
    std::atomic<bool> stop{true};
    reject([&] { instance.publish(live, a, &stop); });
    auto halted = source;
    halted.cancel = &stop;
    reject([&] { instance.publish(live, a.measureRegion(h, halted, r, 18, "canceled")); });
    require(instance.snapshot() == live, "cancellation retains exact live snapshot");
    auto changed = s;
    changed.negative = false;
    changed.flat = FlatMode::Bypass;
    changed.input->roll = "new roll";
    require(!a.configure(changed).base(), "changed roll cannot reactivate old pair");
    auto refused = h;
    refused.verifiedFullQuality = false;
    reject([&] { a.analyzeFilm(refused, source, 1, "reduced"); });
    auto unsafe = source;
    unsafe.clipped.resize(std::size_t(g.width) * g.height);
    unsafe.clipped[std::size_t(r.bottom - 1) * g.width + r.right - 1][2] = true;
    reject([&] { a.measureRegion(h, unsafe, r, 1, "clipped blue"); });
}

void support(Geometry g, double degrees) {
    auto s = settings(g, ScannerInputPreset::Native);
    const double angle = degrees * .017453292519943295;
    const auto lit = [&](int x, int y) {
        const double xx = (x + .5) / g.width * 2 - 1, yy = (y + .5) / g.height * 2 - 1;
        const double u = xx * std::cos(angle) + yy * std::sin(angle),
                     v = -xx * std::sin(angle) + yy * std::cos(angle);
        return std::pow(std::abs(u) / (.81 + .022 * std::sin(12 * v)), 4) + std::pow(v / .58, 4) < 1 &&
               !(u > .42 && v > .24) && !(u > .35 && std::abs(v - .09) < .012);
    };
    NativeReference ref{
        [&](int x, int y) {
            if (!lit(x, y))
                return Pixel{{.0002f, .0003f, .0001f}, 1};
            return Pixel{{.22f + .03f * x / g.width, .77f - .05f * y / g.height, .36f + .02f * y / g.height},
                         1};
        },
        {},
        true};
    FlatProfileConfig config{"automatic", "synthetic gate", "", g, {}, s.input->reconstruction};
    auto initial = DecoderState::fullCapture().configure(s);
    auto flat = initial.acquireEmptyGate(native(g), config, ref, true);
    auto r = flat.flat()->profile.config.region;
    require((r.right - r.left) * (r.bottom - r.top) > g.width * g.height / 12, "useful inscribed area");
    for (int y = r.top; y < r.bottom; y += 3)
        for (int x = r.left; x < r.right; x += 3)
            require(lit(x, y), "fitted reference includes known holder or defect");
    require(flat.settings().flat == FlatMode::FullRGB, "one-click flat activated");
    reject([&] { initial.acquireEmptyGate(native(g), config, ref, false); });
    auto unknown = ref;
    unknown.confirmedUnclipped = false;
    reject([&] { initial.acquireEmptyGate(native(g), config, unknown, true); });
}

void gateDust() {
    // Same 338 x 253 detector and 512 x 384 analysis grids as the 4056 x 3040 case.
    const Geometry g{0, 0, 1014, 760};
    const auto scanner = settings(g, ScannerInputPreset::Native).input->reconstruction;
    const auto row = [&](int j) { return j * g.height / 253; };
    const auto gate = [&](int x, int y) {
        const float u = (x + .5f) / g.width - .5f, v = (y + .5f) / g.height - .5f;
        const float light = y >= row(19) && y < row(234) ? 1 - .6f * (u * u + v * v) : .001f;
        return Pixel{{.44f * light, .21f * light, .09f * light}, 1};
    };
    NativeReference clean{gate, {}, true};
    auto detect = [&](const NativeReference &ref) { return automaticFlatRegion(g, scanner, ref); };
    const auto expected = detect(clean);
    auto same = [&](Rectangle r) {
        return r.left == expected.left && r.top == expected.top && r.right == expected.right &&
               r.bottom == expected.bottom;
    };
    const auto spots = [&](int x, int y) {
        auto p = gate(x, y);
        if ((x >= 72 * 3 && x < 74 * 3 && y >= row(143) && y < row(144)) ||
            (x >= 226 * 3 && x < 228 * 3 && y >= row(144) && y < row(146)))
            for (float &v : p.rgb)
                v *= .5f;
        return p;
    };
    NativeReference dusty{spots, {}, true};
    const auto measured = detect(dusty);
    require(expected.bottom > row(220) && same(measured), "isolated dust truncated the illuminated gate");
    const auto field = FlatField::calibrateDecoded(spots, g, measured, scanner, {}, true);
    const auto control = FlatField::calibrateDecoded(gate, g, expected, scanner, {}, true);
    const auto a = field.gainGrid(), b = control.gainGrid();
    for (std::size_t i = 0; i < a.gains.size(); ++i)
        for (int c = 0; c < 3; ++c)
            require(std::abs(a.gains[i].rgb[c] / b.gains[i].rgb[c] - 1) < .005,
                    "dust imprinted on held-out flat");

    // A separate obstruction forces the top edge onto an otherwise isolated fleck.
    // Exclude that edge without sacrificing the interior or the bottom of the gate.
    NativeReference edge{[&](int x, int y) {
        auto p = spots(x, y);
        if ((x >= 300 && x < 318 && y >= row(28) && y < row(29)) ||
            (x >= 600 && x < 603 && y >= row(30) && y < row(31)))
            for (float &v : p.rgb)
                v *= .5f;
        return p;
    }, {}, true};
    const auto trimmed = detect(edge);
    require(trimmed.top == row(32) && trimmed.bottom == expected.bottom && trimmed.left == expected.left &&
                trimmed.right == expected.right, "dust on the replication edge");

    auto excluded = [&](int width, int height, float factor, bool clipped) {
        const int left = 72 * 3, top = row(143);
        NativeReference ref{[&](int x, int y) {
            auto p = gate(x, y);
            if (x >= left && x < left + width * 3 && y >= top && y < row(143 + height))
                for (float &v : p.rgb)
                    v *= factor;
            return p;
        }, {}, true};
        if (clipped) {
            ref.clipped.resize(g.width * g.height);
            ref.clipped[top * g.width + left][0] = true;
        }
        const auto r = detect(ref);
        require(r.bottom <= top || r.top >= row(143 + height) || r.right <= left ||
                    r.left >= left + width * 3, "unsafe gate defect accepted as dust");
    };
    excluded(3, 1, .5f, false);
    excluded(1, 12, .5f, false);
    excluded(1, 1, .5f, true);
    excluded(1, 1, 1.5f, false);
    excluded(1, 1, 0.f, false);
}

void dustImprints() {
    // The same four rejected cells can conceal very different native footprints.
    // Measure the actual saved correction on a target without the shadow.
    const Geometry g{0, 0, 2028, 1520};
    const auto s = settings(g, ScannerInputPreset::Native);
    const auto scanner = s.input->reconstruction;
    const auto initial = DecoderState::fullCapture().configure(s);
    const auto acquire = [&](double sigma, double depth, int channel, bool tolerate) {
        NativeReference ref{[&](int x, int y) {
            if (x < 101 || x >= 1927 || y < 126 || y >= 1394)
                return Pixel{{0, 0, 0}, 1};
            Pixel p{{.5f, .25f, .125f}, 1};
            const double dx = x + .5 - 1014, dy = y + .5 - 756;
            if (std::max(std::abs(dx), std::abs(dy)) < 100)
                p.rgb[channel] *= float(1 - depth * std::exp(-(dx * dx + dy * dy) / (2 * sigma * sigma)));
            return p;
        }, {}, true};
        const auto gate = initial.acquireEmptyGate(native(g), {"test", "dust", "", g, {}, scanner}, ref, true);
        const auto restored = DecoderState::deserialize(gate.serialize());
        const auto &profile = restored.flat()->profile;
        const auto r = profile.config.region;
        require(r.left == 126 && r.top == 150 && r.bottom == 1369 && r.right == (tolerate ? 1902 : 1002),
                "wrong automatic rectangle for soft dust");
        const auto gain = profile.flat.gainsAt(1014.5, 756.5, FlatMode::FullRGB)[channel];
        if (tolerate)
            require(gain > 1.005 && gain < 1.01, "lost a harmless sub-percent mark");
        else {
            const auto strict = FlatField::calibrateDecoded(ref.read, g, {126, 150, 1002, 1369}, scanner, {}, true);
            require(makeFlatProfile(profile.config, strict) == restored.flat()->bytes,
                    "rejected gains survived fallback");
        }
    };
    acquire(9, .15, 2, false);
    acquire(6, .25, 1, false);
    acquire(4.2, .5, 0, true);

    // The local perimeter alone sits entirely inside this 8% dim shelf.
    const Geometry reducedFrame{0, 0, 1014, 760};
    NativeReference shelf{[](int x, int y) {
        const double d = std::max(std::abs(x + .5 - 507), std::abs(y + .5 - 378));
        const float v = d < 3 ? .25f : d < 30 ? .46f : .5f;
        return Pixel{{v, v, v}, 1};
    }, {}, true};
    require(automaticFlatRegion(reducedFrame, scanner, shelf).right == 501, "broad dust shadow accepted");

    // A remote cut trims the core but leaves a dim fringe along the top.
    // The harmless second speck alone would justify a wider rectangle.
    NativeReference fringe{[](int x, int y) {
        if ((x >= 300 && x < 330 && y >= 90 && y < 93) ||
            (x >= 189 && x < 192 && y >= 500 && y < 503))
            return Pixel{{.25f, .25f, .25f}, 1};
        const double dx = x + .5 - 507, dy = y + .5 - 96;
        const float v = float(.5 * (1 - .13 * std::exp(-(dx * dx + dy * dy) / 72)));
        return Pixel{{v, v, v}, 1};
    }, {}, true};
    require(automaticFlatRegion(reducedFrame, scanner, fringe).left == 195, "trimmed dust fringe accepted");

    // An aligned four-pixel square can overlap 25 of the 49 median inputs.
    const Geometry odd{0, 0, 513, 513};
    NativeReference aligned{[](int x, int y) {
        const float v = x >= 254 && x < 258 && y >= 254 && y < 258 ? .125f : .5f;
        return Pixel{{v, v, v}, 1};
    }, {}, true};
    require(automaticFlatRegion(odd, scanner, aligned).bottom == 253, "analysis grid alignment imprint");

    const Geometry large{0, 0, 4056, 3040};
    for (bool edge : {false, true}) {
        NativeReference ref{[&](int x, int y) {
            float v = x >= 202 && x < 3854 && y >= 253 && y < 2787 ? .5f : 0.f;
            const double dx = x + .5 - 2028, dy = y + .5 - (edge ? 420 : 1513);
            const double d = std::max(std::abs(dx), std::abs(dy));
            if (edge && x >= 1200 && x < 1320 && y >= 360 && y < 372)
                v *= .5f;
            if (edge && d < 240)
                v *= float(1 - .13 * std::exp(-(dx * dx + dy * dy) / (2 * 24 * 24)));
            if (!edge && d < 21)
                v *= .87f; // Adjacent detector cells are only 9.75% dimmer.
            return Pixel{{v, v, v}, 1};
        }, {}, true};
        const auto r = automaticFlatRegion(large, scanner, ref);
        require(edge ? r.top == 444 : r.right == 2004, "soft edge or partial-coverage imprint");
    }
}

void dustTails() {
    const Geometry g{0, 0, 2028, 1520};
    const auto s = settings(g, ScannerInputPreset::Native);
    const auto initial = DecoderState::fullCapture().configure(s);
    const FlatProfileConfig cfg{"test", "taper", "", g, {}, s.input->reconstruction};
    const Pixel clean{{.5f, .25f, .125f}, 1};
    const auto check = [&](bool edge, int length) {
        // The narrow end disappears in the median. The wide end survives
        // below the detector's 10% screen, sometimes at a replicated edge.
        NativeReference ref{[&](int x, int y) {
            const double dx = (x + .5 - 1014) / 6;
            const double dy = (y + .5 - (edge ? 252 : 756)) / 6;
            const double along = edge ? -dy : dx, across = edge ? dx : dy;
            Pixel p = clean;
            if (std::max(std::abs(dx), std::abs(dy)) < 1 ||
                (edge && x >= 600 && x < 660 && y >= 180 && y < 186))
                for (auto &v : p.rgb)
                    v *= .5f;
            else if (along >= 0 && along <= length && std::abs(across) <= 1.5 * (.35 + .65 * along / length))
                p.rgb[2] *= .91f;
            return p;
        }, {}, true};
        const auto gate = initial.acquireEmptyGate(native(g), cfg, ref, true);
        const auto restored = DecoderState::deserialize(gate.serialize());
        const auto r = restored.flat()->profile.config.region;
        require(edge ? r.top == 264 : r.right == 1002, "asymmetric dust shadow admitted");
        const DecoderPlan plan(restored, native(g));
        if (edge)
            require(plan.pixel(clean, 1014, 0).rgb == clean.rgb && plan.pixel(clean, 1014, 120).rgb == clean.rgb,
                    "dust stripe in restored correction");
        else
            require(plan.pixel(clean, 1014 + 6 * length - 18, 756).rgb == clean.rgb,
                    "dust tail in restored correction");
    };
    check(false, 18);
    check(false, 30); // Beyond the outer perimeter.
    check(true, 12);

    // The first measured row can be less than four gain cells from the
    // raster boundary. Starting at the first complete perimeter misses it.
    NativeReference border{[&](int x, int y) {
        const double u = (x + .5) / 6 - 169, v = 11 - (y + .5) / 6;
        auto p = clean;
        if (std::max(std::abs(u), std::abs(v)) < 1)
            for (auto &value : p.rgb)
                value *= .5f;
        else if (v > 0 && std::abs(u) < .35 + 1.15 * v / 7)
            p.rgb[0] *= .965f;
        return p;
    }, {}, true};
    const auto gate = initial.acquireEmptyGate(native(g), cfg, border, true);
    const auto restored = DecoderState::deserialize(gate.serialize());
    require(restored.flat()->profile.config.region.top == 78 &&
                DecoderPlan(restored, native(g)).pixel(clean, 1014, 0).rgb == clean.rgb,
            "unchecked gain row replicated a stripe to the capture boundary");
}

void flatGradients() {
    const Geometry g{0, 0, 1014, 760};
    const auto scanner = settings(g, ScannerInputPreset::Native).input->reconstruction;
    // Same aperture, dust and candidate geometry. A smooth chromatic falloff
    // should survive. Repeated streaks in the added area should stop expansion.
    for (bool streaks : {false, true}) {
        NativeReference ref{[&](int x, int y) {
            const double u = (x + .5) / g.width - .5, v = (y + .5) / g.height - .5;
            const double light = 1 - .6 * (u * u + v * v);
            Pixel p{{float(.5 * light * (1 + .1 * u + .04 * v)), float(.25 * light * (1 - .12 * v)),
                     float(.125 * light * (1 + .15 * v))}, 1};
            if (std::abs(x + .5 - 507) < 3 && std::abs(y + .5 - 378) < 3)
                for (auto &value : p.rgb)
                    value *= .5f;
            if (streaks) {
                const double t = (g.width - 1 - x) / 75.;
                const double wave = std::cos((y + .5) * 3.141592653589793 / 55);
                p.rgb[2] *= float(1 - .06 * std::exp(-t * t) * std::pow(wave, 6));
            }
            return p;
        }, {}, true};
        const auto r = automaticFlatRegion(g, scanner, ref);
        require(r.right == (streaks ? 501 : 1002), "smooth shading or streaks misclassified");
    }
}

void dustAtMargin() {
    // Two small specks on a smooth flat. Only the one near the bottom
    // has a neighboring shadow that survives filtering. A blanket veto
    // would discard the bottom half because of the central speck.
    const Geometry g{0, 0, 1014, 760};
    const auto s = settings(g, ScannerInputPreset::Native);
    const auto scanner = s.input->reconstruction;
    const auto clean = [&](int x, int y) {
        const double u = (x + .5) / g.width - .5, v = (y + .5) / g.height - .5;
        const double light = 1 - .4 * (u * u + v * v);
        return Pixel{{float(.5 * light), float(.25 * light), float(.125 * light)}, 1};
    };
    NativeReference ref{[&](int x, int y) {
        auto p = clean(x, y);
        if ((std::abs(x + .5 - 507) < 3 && std::abs(y + .5 - 378) < 3) ||
            (std::abs(x + .5 - 711) < 3 && std::abs(y + .5 - 675) < 3))
            for (auto &value : p.rgb)
                value *= .5f;
        else if (std::abs(x + .5 - 711) < 6 && std::abs(y + .5 - 717) < 6)
            p.rgb[2] *= .94f;
        return p;
    }, {}, true};
    const auto initial = DecoderState::fullCapture().configure(s);
    const auto gate = initial.acquireEmptyGate(native(g), {"test", "margin", "", g, {}, scanner}, ref, true);
    const auto restored = DecoderState::deserialize(gate.serialize());
    const auto &profile = restored.flat()->profile;
    const auto r = profile.config.region;
    require(r.left == 12 && r.top == 12 && r.right == 1002 && r.bottom == 669,
            "isolated margin failure discarded usable flat or retained the shadow");
    const auto control = FlatField::calibrateDecoded(clean, g, r, scanner, {}, true).gainGrid();
    const auto actual = profile.flat.gainGrid();
    require(actual.gains.size() == control.gains.size(), "wrong retry geometry");
    for (std::size_t k = 0; k < actual.gains.size(); ++k)
        for (int c = 0; c < 3; ++c)
            require(std::abs(double(actual.gains[k].rgb[c]) / control.gains[k].rgb[c] - 1) <= .01,
                    "margin shadow survived in serialized correction");
}

void weakDustCandidate() {
    const Geometry g{0, 0, 513, 513};
    const auto s = settings(g, ScannerInputPreset::Native);
    const auto initial = DecoderState::fullCapture().configure(s);
    const FlatProfileConfig cfg{"test", "weak", "", g, {}, s.input->reconstruction};
    int reads = 0, failAt = 0;
    NativeReference ref{[&](int x, int y) {
        if (++reads == failAt)
            throw FlatSignalError("source read failed");
        const float k = x >= 254 && x < 258 && y >= 254 && y < 258 ? .5f : 1.f;
        const float red = float(.000240 * (1 + .2 * (1 - (x + y + 1.) / g.width)));
        return Pixel{{red * k, .25f * k, .125f * k}, 1};
    }, {}, true};
    const auto gate = initial.acquireEmptyGate(native(g), cfg, ref, true);
    const auto r = gate.flat()->profile.config.region;
    require(r.left == 6 && r.top == 6 && r.right == 506 && r.bottom == 253,
            "weak candidate lost valid strict calibration");
    reads = 0;
    failAt = g.width * g.height + 55;
    try {
        initial.acquireEmptyGate(native(g), cfg, ref, true);
    } catch (const FlatSignalError &e) {
        require(reads == failAt && std::string(e.what()) == "source read failed", "retried failed source");
        return;
    }
    throw std::runtime_error("swallowed candidate source error");
}

void selection() {
    Geometry g{0, 0, 300, 220};
    auto s = settings(g, ScannerInputPreset::Native);
    auto h = native(g);
    auto initial = DecoderState::fullCapture().configure(s);
    auto gate = [](int x, int y) { return x >= 6 && x < 294 && y >= 6 && y < 214; };
    NativeReference empty{[&](int x, int y) {
                              const float v = gate(x, y) ? 1.f : .001f;
                              return Pixel{{v, v, v}, 1};
                          },
                          {},
                          true};
    auto flat =
        initial.acquireEmptyGate(h, {"test", "fixture", "", g, {}, s.input->reconstruction}, empty, true);
    auto stripe = empty;
    stripe.clipped.resize(std::size_t(g.width) * g.height);
    for (int y = 0; y < g.height; ++y)
        for (int x = 133; x < 160; ++x)
            stripe.clipped[y * g.width + x][2] = true;
    auto screened =
        initial.acquireEmptyGate(h, {"test", "stripe", "", g, {}, s.input->reconstruction}, stripe, true);
    auto cleanRegion = screened.flat()->profile.config.region;
    require((cleanRegion.right <= 133 || cleanRegion.left >= 160) &&
                *screened.flat()->profile.flat.diagnostics().clippedFraction == 0,
            "clipped stripe excluded");
    DecoderInstance optical;
    optical.publish(optical.snapshot(), screened);
    const auto retained = optical.snapshot();
    std::fill(stripe.clipped.begin(), stripe.clipped.end(), ClipMask{false, true, true});
    reject([&] {
        optical.publish(retained,
                        retained->acquireEmptyGate(
                            h, {"test", "all clipped", "", g, {}, s.input->reconstruction}, stripe, true));
    });
    require(optical.snapshot() == retained, "unusable flat retains previous correction");
    NativeReference film{[&](int x, int y) {
                             float v = .001f;
                             if (gate(x, y))
                                 v = .16f; // independently known margin
                             if (x >= 27 && x < 273 && y >= 29 && y < 192)
                                 v = x < 150 ? .51f : .34f;
                             if (x >= 10 && x < 22 && y >= 55 && y < 90)
                                 v = 1; // open sprocket
                             if (y == 13 || y == 14)
                                 v = .95f; // narrow transparent scratch
                             return Pixel{{v, v, v}, 1};
                         },
                         {},
                         false};
    auto a = flat.enableNegative(h, film, 99, "ordinary negative");
    require(a.reference()->origin == BaseOrigin::EstimatedContent && a.base()->value.rgb[0] == .51f,
            "corroborated brighter picture contradicts dark margin");
    const auto r = *a.analysisArea();
    require(r.left >= 27 && r.top >= 29 && r.right <= 273 && r.bottom <= 192, "inset within exposed picture");
    auto control = film;
    control.read = [&](int x, int y) {
        auto pixel = film.read(x, y);
        if (pixel.rgb[0] == .51f || pixel.rgb[0] == .34f)
            pixel.rgb = {.09f, .09f, .09f};
        if (y >= 99 && y < 109 && x >= 40 && x < 260)
            pixel.rgb = {.41f, .42f, .44f}; // one long splice
        if (x >= 155 && x < 166 && y >= 70 && y < 82)
            pixel.rgb = {.35f, .38f, .37f}; // isolated defect
        return pixel;
    };
    auto supported = flat.analyzeFilm(h, control, 100, "credible margin plus impostors");
    require(supported.reference()->origin == BaseOrigin::EstimatedMargin &&
                supported.base()->value.rgb[0] == .16f,
            "splice or isolated defect overrode credible margin");
    auto mixed = control;
    mixed.read = [&](int x, int y) {
        auto pixel = control.read(x, y);
        if (x >= 90 && x < 150 && y >= 60 && y < 170)
            pixel.rgb = {.39f, .39f, .14f};
        if (x >= 165 && x < 225 && y >= 60 && y < 170)
            pixel.rgb = {.14f, .39f, .39f};
        return pixel;
    };
    auto joint = flat.analyzeFilm(h, mixed, 101, "incompatible channel peaks");
    require(joint.reference()->origin == BaseOrigin::EstimatedMargin &&
                joint.base()->value.rgb == RGB{.16f, .16f, .16f},
            "different spatial channel maxima cannot veto a supported margin");
    auto smooth = film;
    smooth.read = [&](int x, int y) {
        if (!gate(x, y))
            return Pixel{{.001f, .001f, .001f}, 1};
        const float u = float(x) / 300, v = float(y) / 220;
        return Pixel{{.2f + .1f * u, .7f - .12f * v * v, .35f + .05f * u * v}, 1};
    };
    DecoderInstance working;
    working.publish(working.snapshot(), initial.measureRegion(h, empty, {40, 40, 65, 65}, 3, "prior"));
    const auto prior = working.snapshot();
    reject([&] { working.publish(prior, prior->analyzeFilm(h, smooth, 4, "smooth color gradient")); });
    require(working.snapshot() == prior, "ambiguous gradient preserved calibration");
    auto quiet = smooth;
    quiet.read = [&](int x, int y) {
        auto pixel = smooth.read(x, y);
        if (gate(x, y) && (x / 27 + y / 27) % 2)
            for (float &v : pixel.rgb)
                v *= 1.045f;
        return pixel;
    };
    require(initial.analyzeFilm(h, quiet, 5, "low contrast film").reference()->origin ==
                BaseOrigin::EstimatedContent,
            "low-contrast structure remains usable");
    auto clear = film;
    clear.confirmedUnclipped = true;
    clear.read = [&](int x, int y) {
        float v = !gate(x, y) ? .001f : (x < 70 ? .43f : .17f);
        return Pixel{{v, v, v}, 1};
    };
    auto b = flat.analyzeFilm(h, clear, 1, "identified clear film", true);
    require(b.reference()->origin == BaseOrigin::ClearFilm && b.base()->value.rgb[0] == .17f,
            "representative clear patch");
    require(!a.reference()->samples.empty() && a.reference()->samples.size() <= 4096, "bounded retention");
    reject([&] { flat.analyzeFilm(h, empty, 1, "bare gate"); });
    reject([&] { initial.analyzeFilm(h, empty, 1, "ambiguous blank"); });
    NativeReference noMargin{[](int x, int y) {
                                 const float v = ((x / 32 + y / 32) % 2) ? .24f : .38f;
                                 return Pixel{{v, v, v}, 1};
                             },
                             {},
                             false};
    DecoderInstance instance;
    instance.publish(instance.snapshot(), initial);
    const auto before = instance.snapshot();
    reject([&] { instance.requestNegative(before, h, empty, 1, "ambiguous blank"); });
    const auto pending = instance.snapshot();
    require(pending->settings().negative && !pending->base(), "failed first request retains delivery intent");
    reject([&] { DecoderPlan invalid(*pending, h); });
    instance.requestNegative(pending, h, noMargin, 12, "ordinary");
    require(instance.snapshot()->base() && instance.snapshot()->settings().negative,
            "pending conversion completes");
    instance.publish(instance.snapshot(), instance.snapshot()->configure(s));
    auto off = instance.snapshot();
    require(DecoderPlan(*off, h).pixel({{2, 3, 4}, 1}, 0, 0).rgb == RGB{2, 3, 4},
            "explicitly disabled conversion");
    auto content = initial.analyzeFilm(h, noMargin, 12, "ordinary");
    require(content.reference()->origin == BaseOrigin::EstimatedContent, "content fallback");
    const Rectangle overrideArea{42, 34, 214, 177};
    auto manual = DecoderState::deserialize(content.withAnalysisArea(overrideArea).serialize());
    auto again = manual.analyzeFilm(h, noMargin, 13, "explicit reanalysis");
    const auto box = *again.analysisArea();
    require(again.analysisOverridden() && box.left == 42 && box.top == 34 && box.right == 214 &&
                box.bottom == 177, "persist manual analysis geometry across reanalysis");
    const auto chosen = *again.base()->value.measured, original = *content.base()->value.measured;
    require(chosen.left == original.left && chosen.top == original.top, "statistics edit redirected base discovery");
    auto quietStats = content.withAnalysisArea({68, 68, 82, 82});
    auto quietAgain = quietStats.analyzeFilm(h, noMargin, 14, "uniform statistical override on a structured frame");
    require(quietAgain.base()->value.rgb == content.base()->value.rgb,
            "uniform statistical override hid independent film structure");
    auto peripheral = noMargin;
    const auto peripheralPatch = [&](int x, int y, bool repeated) {
        if (x >= 36 && x < 64 && ((y >= 60 && y < 84) || (repeated && y >= 138 && y < 162)))
            return Pixel{{.55f, .52f, .51f}, 1};
        return noMargin.pixel(x, y);
    };
    peripheral.read = [&](int x, int y) { return peripheralPatch(x, y, false); };
    auto isolated = initial.analyzeFilm(h, peripheral, 15, "isolated peripheral content");
    require(isolated.base()->value.rgb == content.base()->value.rgb, "uncorroborated peripheral patch won");
    peripheral.read = [&](int x, int y) { return peripheralPatch(x, y, true); };
    auto outside = initial.analyzeFilm(h, peripheral, 16, "corroborated peripheral content");
    require(outside.base()->value.measured->right <= outside.analysisArea()->left &&
                outside.base()->value.rgb == RGB{.55f, .52f, .51f},
            "no-flat peripheral evidence outside statistical inset");
    require(!again.useAutomaticArea().analyzeFilm(h, noMargin, 14, "reset to automatic").analysisOverridden(),
            "explicit return to automatic geometry");
}

void extent() {
    Geometry g{0, 0, 2028, 1520};
    auto s = settings(g, ScannerInputPreset::Native);
    s.negative = true;
    auto start = DecoderState::fullCapture().configure(s);
    reject([&] { DecoderPlan plan(start, native(g)); });
    auto ready = start.supplyBase({1, 1, 1}, "manual RGB");
    auto edited = ready.withAnalysisArea({500, 400, 850, 710});
    PreviewRequest thumb = PreviewRequest::native(g);
    thumb.thumbnail = true;
    thumb.source = thumb.output = {0, 0, 184, 92};
    thumb.actionScale = {184. / 2028, 92. / 1520};
    DecoderPlan a(ready, thumb), b(edited, thumb);
    const float floor = float(1. / 3839);
    const Pixel sample{{0, 2, std::nextafter(floor, 1.f)}, -.0f};
    const RGB reference{float(1. / floor - 1), -.5f, float(1. / sample.rgb[2] - 1)};
    for (int y = 0; y < 92; ++y)
        for (int x = 0; x < 184; ++x) {
            const double nx = ((x + .5) - 92.) * 1520. / 92. + 1014.;
            const auto first = a.pixel(sample, x, y), second = b.pixel(sample, x, y);
            require(first.rgb == (nx >= 0 && nx < 2028 ? reference : RGB{}),
                    "thumbnail padding or optical exterior");
            require(first.rgb == second.rgb && std::signbit(first.alpha) && std::signbit(second.alpha),
                    "analysis-only invariance and alpha");
        }
    const auto plan = DecoderPlan(edited, native(g));
    require(plan.pixel(sample, 0, 0).rgb == reference, "opaque native corner");
    reject([&] { plan.pixel({{NAN, 0, 0}, 1}, 0, 0); });
}
} // namespace

int main(int argc, char **argv) {
    try {
        if (argc != 2)
            throw std::invalid_argument("fixture directory required");
        paired(argv[1]);
        conveniences(argv[1]);
        selection();
        gateDust();
        dustImprints();
        dustTails();
        dustAtMargin();
        flatGradients();
        weakDustCandidate();
        extent();
        support({0, 0, 2028, 1520}, 13);
        support({0, 0, 4056, 3040}, 57);
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
