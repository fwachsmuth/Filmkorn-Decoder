// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#include <utility>
#include <ofxImageEffect.h>
#include <ofxMessage.h>
#include <ofxGPURender.h>
#include <functional>
#include <filesystem>
#include "previous_correction.hpp"
#include <ofxMultiThread.h>
#include "flat_render.hpp"
#include "flat_profile.hpp"
#include "scanner_input.hpp"
#include "decoder.hpp"
#include "calibration_record.hpp"
#include <atomic>
#include <chrono>
#include <future>
#include "action_cache.hpp"
#include <thread>
#include <array>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "ofx_module.hpp"
#include <iostream>
#include <map>
#include <string>
#include <variant>
#include <vector>

using Value = std::variant<int,double,std::string,void*>;
using Properties = std::map<std::string,std::vector<Value>>;

auto propertyHandle(Properties& p) { return reinterpret_cast<OfxPropertySetHandle>(&p); }

template<class T>
OfxStatus get(OfxPropertySetHandle handle, const char* name, int index, T* value)
{
    auto& p = *reinterpret_cast<Properties*>(handle);
    const auto found = p.find(name);
    if (found == p.end() || index < 0 || std::size_t(index) >= found->second.size()) return kOfxStatErrUnknown;
    if constexpr (std::is_same_v<T,char*>) {
        auto* v = std::get_if<std::string>(&found->second[index]);
        if (!v) return kOfxStatErrValue;
        *value = v->data();
    } else {
        const auto* v = std::get_if<T>(&found->second[index]);
        if (!v) return kOfxStatErrValue;
        *value = *v;
    }
    return kOfxStatOK;
}

Properties hostProperties{
    {kOfxPropName, {std::string{"Filmkorn action harness"}}},
    {kOfxPropLabel, {std::string{"Filmkorn action harness"}}},
    {kOfxPropAPIVersion, {1,4}}
};
constexpr int width = 32, height = 16, stride = width*16 + 1;
struct Image {
    Properties props;
    std::array<std::byte, stride*height+2> bytes;
    cineprint::Buffer buffer;
    int fetched = 0, released = 0;
    bool available = true;
    std::function<void()> nextFetch;
    OfxRectD canonical{0,0,width,height};
    explicit Image(bool reverse) : buffer{bytes.data()+1+(reverse ? (height-1)*stride : 0),
                                         {0,0,width,height},reverse ? -stride : stride}
    {
        bytes.fill(std::byte{0x5a});
        props = {
            {kOfxImagePropData,{buffer.data}}, {kOfxImageEffectPropPixelDepth,{std::string{kOfxBitDepthFloat}}},
            {kOfxImageEffectPropComponents,{std::string{kOfxImageComponentRGBA}}},
            {kOfxImageEffectPropPreMultiplication,{std::string{kOfxImageOpaque}}},
            {kOfxImagePropRegionOfDefinition,{0,0,width,height}}, {kOfxImagePropBounds,{0,0,width,height}},
            {kOfxImagePropRowBytes,{buffer.rowBytes}}, {kOfxImagePropPixelAspectRatio,{1.0}},
            {kOfxImagePropField,{std::string{kOfxImageFieldNone}}},
            {kOfxImageClipPropFieldOrder,{std::string{kOfxImageFieldNone}}},
            {kOfxImageClipPropConnected,{1}}, {kOfxImagePropUniqueIdentifier,{std::string{"reused"}}},
            {kOfxImageEffectPropRenderScale,{1.0,1.0}}
        };
    }
};
struct Parameter {
    Properties properties;
    Value value;
    int failRead = 0, failWrite = 0, refuseWrite = 0;
    std::function<void()> notify;
};
using AccessTrace=std::vector<std::pair<Parameter*,bool>>; // false = read, true = write
thread_local std::function<void()> onSyncRequest;
thread_local AccessTrace* traceAccess=nullptr;
struct Instance {
    Properties props{{kOfxImageEffectPropContext,{std::string{kOfxImageEffectContextFilter}}}};
    std::map<std::string,Parameter> parameters;
    Properties paramProps;
    std::string persistent;
    Image source, output;
    bool cancel = false;
    std::atomic<bool> pause{false}, rendering{false};
    explicit Instance(bool reverse) : source(reverse), output(!reverse) {}
    OfxImageEffectHandle handle() { return reinterpret_cast<OfxImageEffectHandle>(this); }
};
std::map<OfxPropertySetHandle,Image*> images;
OfxStatus message(void*, const char*, const char*, const char*, ...) { return kOfxStatOK; }

OfxStatus readParameter(OfxParamHandle h, va_list args)
{
    auto& p = *reinterpret_cast<Parameter*>(h);
    if (traceAccess) traceAccess->emplace_back(&p,false);
    if (p.failRead<0 || (p.failRead && --p.failRead == 0)) return kOfxStatFailed;
    if (auto* v = std::get_if<std::string>(&p.value)) *va_arg(args,char**) = v->data();
    else if (auto* v = std::get_if<double>(&p.value)) *va_arg(args,double*) = *v;
    else *va_arg(args,int*) = std::get<int>(p.value);
    return kOfxStatOK;
}
OfxStatus getNow(OfxParamHandle h, ...)
{
    va_list args;
    va_start(args,h);
    auto status = readParameter(h,args);
    va_end(args);
    return status;
}
OfxStatus getAtTime(OfxParamHandle h, double t, ...)
{
    va_list args;
    va_start(args,t);
    auto status = readParameter(h,args);
    va_end(args);
    return status;
}
thread_local std::string actionContext;
thread_local std::vector<std::string> valueWrites;
OfxStatus setNow(OfxParamHandle h, ...)
{
    va_list args;
    va_start(args,h);
    auto& p = *reinterpret_cast<Parameter*>(h);
    valueWrites.push_back(actionContext);
    if (traceAccess) traceAccess->emplace_back(&p,true);
    if (p.refuseWrite<0 || (p.refuseWrite && --p.refuseWrite == 0)) {
        va_end(args);
        return kOfxStatFailed;
    }
    if (std::holds_alternative<std::string>(p.value)) p.value = std::string(va_arg(args,const char*));
    else if (std::holds_alternative<double>(p.value)) p.value = va_arg(args,double);
    else p.value = va_arg(args,int);
    va_end(args);
    if (p.notify) p.notify();
    return p.failWrite && --p.failWrite == 0 ? kOfxStatFailed : kOfxStatOK;
}
OfxPropertySuiteV1 properties{};
OfxImageEffectSuiteV1 effects{};
OfxParameterSuiteV1 params{};
OfxMemorySuiteV1 memory{};
OfxMultiThreadSuiteV1 threads{};
OfxMessageSuiteV1 messages{message};
OfxStatus persistent(void* handle,const char*,const char*,const char* format,...) {
    char text[1024];
    va_list args;
    va_start(args,format);
    std::vsnprintf(text,sizeof(text),format,args);
    va_end(args);
    static_cast<Instance*>(handle)->persistent=text;
    return kOfxStatOK;
}
OfxMessageSuiteV2 messages2{message,persistent,[](void* h) {
    static_cast<Instance*>(h)->persistent.clear(); return kOfxStatOK;
}};

const void* suite(OfxPropertySetHandle, const char* name, int v)
{
    if (v==2 && std::strcmp(name,kOfxMessageSuite)==0) return &messages2;
    if (v != 1) return nullptr;
    if (std::strcmp(name,kOfxPropertySuite) == 0) return &properties;
    if (std::strcmp(name,kOfxImageEffectSuite) == 0) return &effects;
    if (std::strcmp(name,kOfxParameterSuite) == 0) return &params;
    if (std::strcmp(name,kOfxMemorySuite) == 0) return &memory;
    if (std::strcmp(name,kOfxMultiThreadSuite) == 0) return &threads;
    if (std::strcmp(name,kOfxMessageSuite) == 0) return &messages;
    return nullptr;
}

void setup()
{
    for (auto property : {kOfxImageEffectHostPropIsBackground,kOfxImageEffectPropSupportsOverlays,
                         kOfxImageEffectPropSupportsMultiResolution,kOfxImageEffectPropSupportsTiles,
                         kOfxImageEffectPropTemporalClipAccess,kOfxImageEffectPropSupportsMultipleClipDepths,
                         kOfxImageEffectPropSupportsMultipleClipPARs,kOfxImageEffectPropSetableFrameRate,
                         kOfxImageEffectPropSetableFielding,kOfxParamHostPropSupportsStringAnimation,
                         kOfxParamHostPropSupportsCustomInteract,kOfxParamHostPropSupportsChoiceAnimation,
                         kOfxParamHostPropSupportsBooleanAnimation,kOfxParamHostPropSupportsCustomAnimation,
                         kOfxParamHostPropMaxPages,kOfxParamHostPropMaxParameters})
        hostProperties[property] = {0};
    hostProperties[kOfxParamHostPropPageRowColumnCount] = {0,0};
    hostProperties[kOfxImageEffectPropSupportedComponents] = {std::string{kOfxImageComponentRGBA}};
    hostProperties[kOfxImageEffectPropSupportedPixelDepths] = {std::string{kOfxBitDepthFloat}};
    hostProperties[kOfxImageEffectPropSupportedContexts] = {std::string{kOfxImageEffectContextFilter}};
    properties.propGetPointer = get;
    properties.propGetString = get;
    properties.propGetDouble = get;
    properties.propGetInt = get;
    properties.propSetString = [](OfxPropertySetHandle handle,const char* name,int index,const char* value) {
        if (index != 0) return kOfxStatErrBadIndex;
        (*reinterpret_cast<Properties*>(handle))[name] = {std::string(value)};
        return kOfxStatOK;
    };
    properties.propSetInt = [](OfxPropertySetHandle handle,const char* name,int index,int value) {
        if (index != 0) return kOfxStatErrBadIndex;
        (*reinterpret_cast<Properties*>(handle))[name] = {value};
        if (value && std::strcmp(name,kOfxPropParamSetNeedsSyncing)==0 && onSyncRequest) {
            auto callback=std::move(onSyncRequest);
            callback();
        }
        return kOfxStatOK;
    };
    properties.propSetDouble = [](OfxPropertySetHandle handle,const char* name,int index,double value) {
        if (index != 0) return kOfxStatErrBadIndex;
        (*reinterpret_cast<Properties*>(handle))[name] = {value};
        return kOfxStatOK;
    };
    properties.propSetPointer = [](OfxPropertySetHandle handle,const char* name,int index,void* value) {
        if (index != 0) return kOfxStatErrBadIndex;
        (*reinterpret_cast<Properties*>(handle))[name] = {value};
        return kOfxStatOK;
    };
    properties.propGetDimension = [](OfxPropertySetHandle handle,const char* name,int* count) {
        auto& p = *reinterpret_cast<Properties*>(handle);
        auto it = p.find(name);
        *count = it == p.end() ? 0 : int(it->second.size());
        return it == p.end() ? kOfxStatErrUnknown : kOfxStatOK;
    };
    effects.getPropertySet = [](OfxImageEffectHandle h,OfxPropertySetHandle* result) {
        *result = propertyHandle(reinterpret_cast<Instance*>(h)->props);
        return kOfxStatOK;
    };
    effects.getParamSet = [](OfxImageEffectHandle h,OfxParamSetHandle* result) {
        *result = reinterpret_cast<OfxParamSetHandle>(h);
        return kOfxStatOK;
    };
    effects.clipGetHandle = [](OfxImageEffectHandle h,const char* name,OfxImageClipHandle* handle,OfxPropertySetHandle* p) {
        auto& i = *reinterpret_cast<Instance*>(h);
        auto& image = std::strcmp(name,kOfxImageEffectOutputClipName) == 0 ? i.output : i.source;
        *p = propertyHandle(image.props);
        *handle = reinterpret_cast<OfxImageClipHandle>(&image);
        return kOfxStatOK;
    };
    effects.clipGetImage = [](OfxImageClipHandle h,OfxTime,const OfxRectD*,OfxPropertySetHandle* result) {
        auto& image = *reinterpret_cast<Image*>(h);
        if (image.nextFetch) std::exchange(image.nextFetch,{})();
        if (!image.available) return kOfxStatFailed;
        ++image.fetched;
        *result = propertyHandle(image.props);
        return kOfxStatOK;
    };
    effects.clipReleaseImage = [](OfxPropertySetHandle h) { ++images.at(h)->released; return kOfxStatOK; };
    effects.clipGetRegionOfDefinition = [](OfxImageClipHandle h,OfxTime,OfxRectD* r) {
        *r = reinterpret_cast<Image*>(h)->canonical;
        return kOfxStatOK;
    };
    effects.abort = [](OfxImageEffectHandle h) {
        auto& i = *reinterpret_cast<Instance*>(h);
        i.rendering = true;
        while (i.pause.load()) std::this_thread::yield();
        return int(i.cancel);
    };
    params.paramGetHandle = [](OfxParamSetHandle h,const char* name,OfxParamHandle* handle,OfxPropertySetHandle* p) {
        auto& param = reinterpret_cast<Instance*>(h)->parameters.at(name);
        *handle = reinterpret_cast<OfxParamHandle>(&param);
        if (p) *p = propertyHandle(param.properties);
        return kOfxStatOK;
    };
    params.paramGetPropertySet = [](OfxParamHandle handle,OfxPropertySetHandle* p) {
        *p = propertyHandle(reinterpret_cast<Parameter*>(handle)->properties);
        return kOfxStatOK;
    };
    params.paramSetGetPropertySet = [](OfxParamSetHandle h,OfxPropertySetHandle* p) {
        *p = propertyHandle(reinterpret_cast<Instance*>(h)->paramProps);
        return kOfxStatOK;
    };
    params.paramGetValueAtTime = getAtTime;
    params.paramGetValue = getNow;
    params.paramSetValue = setNow;
}

void populate(Instance& i)
{
    auto add = [&](const char* type, Value value, std::initializer_list<const char*> names) {
        for (auto name : names) i.parameters[name] = {{{kOfxParamPropType,{std::string(type)}}}, value};
    };
    add(kOfxParamTypeString,std::string{},{"lockedProfile","lockedBase","status","profilePath","scannerSetup",
        "customReconstruction","setup","custom","flatId","upstreamPath","upstreamBinding"});
    add(kOfxParamTypeBoolean,0,{"hasCalibration","confirmedInput","hasBase","confirmed"});
    add(kOfxParamTypeBoolean,1,{"verifiedUnclipped","verifiedBase"});
    add(kOfxParamTypeChoice,0,{"mode","reconstruction","scannerInput","flatMode","filmType","responseOrigin",
                              "curve","normalizationUnits"});
    add(kOfxParamTypeInteger,0,{"left","top","right","bottom","baseLeft","baseTop","pictureLeft",
                               "pictureTop","pictureRight","pictureBottom"});
    add(kOfxParamTypeInteger,2,{"baseRight","baseBottom"});
    add(kOfxParamTypeDouble,0.,{"minTransmission","rollStops"});
    add(kOfxParamTypeDouble,1.,{"monoGamma","monoK","numericBaseR","numericBaseG","numericBaseB",
        "gammaR","gammaG","gammaB","normalizationR","normalizationG","normalizationB",
        "monoWeightsR","monoWeightsG","monoWeightsB"});
    for (auto* img : {&i.source,&i.output}) images[propertyHandle(img->props)] = img;
}

void populateDecoder(Instance& i)
{
    auto add=[&](const char* type,Value value,std::initializer_list<const char*> names) {
        for (auto name:names) i.parameters[name]={{{kOfxParamPropType,{std::string(type)}}},value};
    };
    add(kOfxParamTypeString,std::string{},{"decoderRecord","inputBinding","initializationDiagnostic","baseProvenance","flatStatus","baseStatus","pictureStatus","lastError","scannerGuide","scanSize","scanNotice","gateDrawing","baseDrawing","pictureDrawing"});
    add(kOfxParamTypeBoolean,0,{"showGateArea","recordLocked","publicationUnsafe","flatEnabled","negative","channelResponse","referenceView"});
    add(kOfxParamTypeBoolean,1,{"referenceVerified"});
    add(kOfxParamTypeChoice,0,{"acquisition","customInput","outputTransfer","viewerRectangle","scannerPreset","filmResponse","viewChoice"});
    add(kOfxParamTypeChoice,1,{"policy"});
    add(kOfxParamTypeDouble,1.,{"linkedGamma"});
    add(kOfxParamTypeInteger,0,{"flatLeft","flatTop"});
    add(kOfxParamTypeInteger,width,{"nativeWidth","flatRight","pictureRight"});
    add(kOfxParamTypeInteger,height,{"nativeHeight","flatBottom","pictureBottom"});
    add(kOfxParamTypeDouble,-3.5,{"exposure"});
    add(kOfxParamTypeDouble,0.,{"brightness"});
    add(kOfxParamTypePushButton,0,{"drawBlank","changeFlat","cancelDrawing","replaceMask","cancelSample","startRoll","useAverageFrame","estimateAndEnable","scanOutput","measureBase","selectBase","markedBlack","markedWhite","markLevel","suggestBlack","suggestWhite","lockNumeric","selectGate","useProfile","saveFlat","resumeDelivery","selectFilmkorn","selectCustom","detectFilmkorn","detectCustom","confirmSize","cancelSize","showProcessed","selectPicture","usePicture","analyzeClear","analyzeAgain","manualFlat","automaticArea","captureFlat","captureBlank","manualBlank","usePrevious","forgetPrevious","recalculateBrightness"});
    add(kOfxParamTypeChoice,0,{"filmPolarity"});
    add(kOfxParamTypeBoolean,0,{"scannerWB","reversalMono"});
    add(kOfxParamTypeDouble,0.,{"reversalStops"});
    add(kOfxParamTypeGroup,0,{"debug","maskGroup","correctionGroup","flatSection","coordinatesSection","baseSection","brightnessSection","positiveSection","numericSection",
                             "pictureSection","limitsSection","wbSection","reversalLevels","levelDetails"});
    add(kOfxParamTypeString,std::string{},{"wbStatus","wbDetails","pointStatus","blackStatus","whiteStatus","levelDrawing",
                                         "blackDetails","whiteDetails"});
    add(kOfxParamTypePushButton,0,{"captureWB","drawWB","markedWB","previousWB","forgetWB","showPoint","showBlack","showWhite","matchGate","acceptPoint","discardPoint","clearBlack","clearWhite","compareLevels"});
    i.parameters.at("scannerInput").value=2;
    i.props[kOfxImageEffectPropProjectPixelAspectRatio]={1.};
    i.props[kOfxImageEffectPropProjectSize]={double(width),double(height)};
    i.props[kOfxImageEffectPropProjectOffset]={0.,0.};
}
// Exercise the historical controls on a saved, unconfigured V7 instance.
void savedV7(Instance& i) {
    using namespace cineprint;
    i.parameters.at("decoderRecord").value=encodeFlatState(DecoderState::fullCapture(DecoderState::FullCaptureVersion::V7).serialize());
    i.parameters.at("recordLocked").value=1;
}
void require(bool ok, const char* message)
{
    if (!ok) throw std::runtime_error(message);
}
const OfxPlugin* plugin;
OfxStatus action(Instance& i, const char* name, Properties args = {})
{
    auto previous=actionContext;
    actionContext=name;
    const auto result=plugin->mainEntry(name,i.handle(),propertyHandle(args),nullptr);
    actionContext=std::move(previous);
    return result;
}
OfxStatus notifyChange(Instance& i, const char* name)
{
    Properties args{{kOfxPropTime,{1.}}, {kOfxImageEffectPropRenderScale,{1.,1.}},
        {kOfxPropChangeReason,{std::string{kOfxChangeUserEdited}}},
        {kOfxPropType,{std::string{kOfxTypeParameter}}},{kOfxPropName,{std::string(name)}}};
    return action(i,kOfxActionInstanceChanged,args);
}
void change(Instance& i,const char* name) {
    require(notifyChange(i,name)==kOfxStatReplyDefault,"changed action");
}
void syncIfRequested(Instance& i) {
    auto& flag=i.paramProps[kOfxPropParamSetNeedsSyncing];
    if (flag==std::vector<Value>{1}) {
        action(i,kOfxActionSyncPrivateData);
        flag={0};
    }
}
bool resolveConvention = false;

OfxStatus render(Instance& i, OfxRectI w, OfxPointD scale={1,1},void* queue=nullptr)
{
    Properties args{{kOfxPropTime,{1.}}, {kOfxImageEffectPropRenderScale,{scale.x,scale.y}},
        {kOfxImageEffectPropRenderWindow,{w.x1,w.y1,w.x2,w.y2}},
        {kOfxImageEffectPropFieldToRender,{std::string{resolveConvention ? kOfxImageFieldBoth : kOfxImageFieldNone}}},
        {kOfxImageEffectPropInteractiveRenderStatus,{0}}};
    if (queue) {
        args[kOfxImageEffectPropMetalEnabled]={1};
        args[kOfxImageEffectPropMetalCommandQueue]={queue};
    }
    return action(i,kOfxImageEffectActionRender,args);
}
using RGBA = std::array<float,4>;
constexpr OfxRectI full{0,0,width,height};
RGBA sample(int x,int y)
{
    return {1,1,1, (x+y)%2 ? .25f : -0.f};
}
void sourcePixel(Instance& i,int x,int y,RGBA p)
{
    std::memcpy(i.source.buffer.address(x,y),p.data(),16);
}
void verify(Instance& i, bool warning)
{
    for (int y=0;y<height;++y) for (int x=0;x<width;++x) {
        const float m = ((x+y)*12/width)%2 == 0 ? 1.f : 0.f;
        const RGBA want = warning ? RGBA{m,0,m,1} : sample(x,y);
        require(std::memcmp(i.output.buffer.address(x,y),want.data(),16) == 0,"wrong output pixel");
    }
    for (auto* img : {&i.source,&i.output}) {
        for (int y=0;y<height;++y) require(img->bytes[(y+1)*stride] == std::byte{0x5a},"row pad");
        require(img->bytes.front() == std::byte{0x5a} && img->bytes.back() == std::byte{0x5a},"guard");
        require(img->fetched == img->released,"image handle leak");
    }
}

void exercise(Instance& i, bool flat)
{
    auto& lock = i.parameters.at(flat ? "lockedProfile" : "lockedBase");
    const char* measure = flat ? "calibrate" : "measureBase";
    for (int y=0;y<height;++y) for (int x=0;x<width;++x) sourcePixel(i,x,y,sample(x,y));
    change(i,measure);
    const auto original = std::get<std::string>(lock.value);
    require(!original.empty(),"no calibration published");
    const std::vector<std::vector<OfxRectI>> partitions{
        {full}, {{0,0,8,height},{8,0,width,height}},
        {{0,0,width,5},{0,5,11,height},{11,5,width,height}}};
    for (auto pos : {OfxPointI{0,0}, OfxPointI{13,7}, OfxPointI{width-1,height-1}}) {
        for (bool bad : {true,false}) {
            auto pixel = sample(pos.x,pos.y);
            if (bad) pixel[0] = flat ? NAN : 0;
            sourcePixel(i,pos.x,pos.y,pixel);
            for (auto windows : partitions) for (int order=0;order<2;++order) {
                i.output.bytes.fill(std::byte{0x5a});
                for (auto w : windows) {
                    const auto before = i.output.bytes;
                    require(render(i,w) == kOfxStatOK,"render window status");
                    for (int y=0;y<height;++y) for (int x=0;x<width;++x) {
                        if (x>=w.x1 && x<w.x2 && y>=w.y1 && y<w.y2) continue;
                        const auto* address = i.output.buffer.address(x,y);
                        require(!std::memcmp(address,before.data()+(address-i.output.bytes.data()),16),
                                "adapter wrote outside requested window");
                    }
                }
                verify(i,bad);
                std::reverse(windows.begin(),windows.end());
            }
        }
    }
    // Same time, identity, buffer and UI on all trials.
    auto& field = i.source.props[kOfxImagePropField];
    field = {std::string{kOfxImageFieldUpper}};
    change(i,measure);
    require(lock.value == Value(original),"fielded calibration replaced active state");
    require(render(i,full) == kOfxStatOK,"fielded warning status");
    verify(i,true);
    field = {std::string{resolveConvention ? "" : kOfxImageFieldNone}};
    i.source.props[kOfxImageClipPropFieldOrder] = {std::string{kOfxImageFieldLower}};
    require(render(i,full) == kOfxStatOK,"field-doubled warning status");
    verify(i,true);
    i.source.props[kOfxImageClipPropFieldOrder] = {std::string{kOfxImageFieldNone}};

    // Failed image construction after a successful host fetch. Both fetch
    // overloads must release the raw handle even when no Image exists.
    i.source.props.erase(kOfxImagePropData);
    change(i,measure);
    require(render(i,full) == kOfxStatOK,"failed Source construction status");
    verify(i,true);
    i.source.props[kOfxImagePropData] = {i.source.buffer.data};
    i.source.available = false;
    require(render(i,full) == kOfxStatOK,"failed Source status");
    verify(i,true);
    i.source.available = true;
    i.output.available = false;
    require(render(i,full) == kOfxStatFailed,"missing Output status");
    i.output.available = true;

    const auto before = i.output.bytes;
    i.cancel = true;
    require(render(i,full) == kOfxStatOK && before == i.output.bytes,"aborted render wrote pixels");
    i.source.available = false;
    require(render(i,full) == kOfxStatFailed && before == i.output.bytes,"aborted warning");
    i.cancel = false;
    i.source.available = true;

    // Change the candidate so an erroneously published replacement is observable.
    for (int y=0;y<height;++y) for (int x=0;x<width;++x) sourcePixel(i,x,y,{.5f,.5f,.5f,1});
    lock.failRead = 2;
    change(i,measure);
    require(lock.value == Value(original),"readback failure lost previous calibration");
    i.parameters.at(flat ? "hasCalibration" : "hasBase").failWrite = 1;
    change(i,measure);
    require(lock.value == Value(original),"marker failure lost previous calibration");
    lock.failRead = 2;
    lock.refuseWrite = 2;  // Candidate written, readback failed, rollback refused.
    change(i,measure);
    require(lock.value != Value(original),"fault injection did not leave candidate active");
    require(std::get<std::string>(i.parameters.at("status").value).find("failed to restore") !=
            std::string::npos,"rollback failure not reported");
    lock.value = original;
    i.parameters.at("status").failWrite = 1;
    change(i,measure);
    require(lock.value != Value(original),"notification failure undid publication");
    const auto status = std::get<std::string>(i.parameters.at("status").value);
    require(status.find(flat ? "Active SHA-256" : "0.5") != std::string::npos,"active state report");

    if (flat) {
        const auto candidate = std::get<std::string>(lock.value);
        const auto path = std::filesystem::temp_directory_path() /
            std::filesystem::u8path(u8"Überprüfung 東京-" + std::to_string(std::random_device{}()) + ".cpf");
        cineprint::saveNewFlatProfile(path,cineprint::decodeFlatState(candidate));
        i.parameters.at("profilePath").value = path.u8string();
        lock.value = original;
        i.source.canonical.x2 = width+1;
        change(i,"loadProfile");
        require(lock.value == Value(original),"wrong raster replaced usable calibration");
        require(render(i,full) == kOfxStatOK,"retained calibration failed to render");
        require(i.output.buffer.pixel(0,0)[0] == .5f,"retained calibration warning");
        i.source.canonical.x2 = width;
        i.source.props[kOfxImageClipPropConnected] = {0};
        change(i,"loadProfile");
        require(lock.value == Value(original),"disconnected replacement lost calibration");
        i.source.props[kOfxImageClipPropConnected] = {1};
        change(i,"loadProfile");
        require(lock.value == Value(candidate),"compatible replacement rejected");
        std::filesystem::remove(path);
    }
    for (int y=0;y<height;++y) for (int x=0;x<width;++x) sourcePixel(i,x,y,sample(x,y));
    change(i,measure);
    require(render(i,full) == kOfxStatOK,"valid recovery status");
    verify(i,false);
}

// Two independently supplied Source rasters for the same frame and setup.
// A thumbnail can succeed after a main action failed on a captured holder pixel.
void exerciseDecoderThumbnailFeedback()
{
    Instance roll(false);
    populate(roll);
    populateDecoder(roll);
    auto& p=roll.parameters;
    p.at("scannerInput").value=0;
    savedV7(roll);
    require(action(roll,kOfxActionCreateInstance)==kOfxStatOK,"create paired render fixture");
    p.at("scannerPreset").value=3; change(roll,"scannerPreset");
    p.at("acquisition").value=2; change(roll,"acquisition");
    p.at("baseProvenance").value=std::string{"known base"};
    change(roll,"lockNumeric");
    p.at("policy").value=1; change(roll,"policy");
    auto legacy=cineprint::DecoderState::fullCapture(cineprint::DecoderState::FullCaptureVersion::V5);
    auto pending=cineprint::DecoderState::deserialize(cineprint::decodeFlatState(std::get<std::string>(p.at("decoderRecord").value)));
    legacy=legacy.configure(pending.settings()).supplyBase({1,1,1},"known base");
    p.at("decoderRecord").value=cineprint::encodeFlatState(legacy.serialize());
    p.at("negative").value=1; change(roll,"negative");
    const auto calibration=p.at("decoderRecord").value;
    roll.source.canonical={0,0,4056,3040};
    roll.props[kOfxImageEffectPropProjectSize]={4056.,3040.};
    const auto draw=[&](int sw,int sh,bool thumbnail,bool badPixel=false) {
        std::vector<RGBA> source(sw*sh,{.00014f,.0002f,.0003f,1}), output(sw*sh);
        if (thumbnail) {
            for (int y=0;y<sh;++y) for (int x=0;x<sw;++x)
                if (std::abs(2*x+1-sw)*3040>sh*4056) source[y*sw+x]={0,0,0,1};
        }
        if (badPixel) source[54]={-1.834987233e-5f,-4.780001728e-9f,-.0001455326128f,1};
        roll.source.props["kOfxImageClipPropThumbnail"]={int(thumbnail)};
        for (auto* image:{&roll.source,&roll.output}) {
            image->props[kOfxImagePropData]={static_cast<void*>((image==&roll.source ? source : output).data())};
            image->props[kOfxImagePropBounds]=image->props[kOfxImagePropRegionOfDefinition]={0,0,sw,sh};
            image->props[kOfxImagePropRowBytes]={sw*16};
        }
        require(render(roll,{0,0,sw,sh},{double(sw)/4056,double(sh)/3040})==kOfxStatOK,
                "paired main/thumbnail render");
        syncIfRequested(roll);
        require(p.at("decoderRecord").value==calibration,"render changed calibration");
        return output;
    };
    const auto frame=draw(507,380,false);
    require(frame[0][1]>0,"valid frame failed");
    require(draw(208,117,false)[0]==RGBA{1,0,1,1},"unflagged stretch accepted");
    require(draw(507,380,false)==frame,"failed geometry changed the next frame");
    const auto checkThumbnail=[&](int w,int h) {
        const auto output=draw(w,h,true);
        require(output[0]==RGBA{0,0,0,1} && output[w/2][1]>0,"wrong thumbnail pixels");
    };
    checkThumbnail(208,117);
    require(std::get<std::string>(p.at("lastError").value).empty() && draw(507,380,false)==frame,
            "thumbnail left a warning or changed frame pixels");
    require(draw(507,380,false,true)[0]==RGBA{1,0,1,1},"Strict failure missing");
    for (int width:{576,208}) {
        checkThumbnail(width,width*9/16);
        require(std::get<std::string>(p.at("status").value).find("Frame failed in Strict")!=std::string::npos &&
                std::get<std::string>(p.at("lastError").value).find("invalid negative transmission")!=std::string::npos,
                "successful thumbnail masked Strict failure");
    }
    require(action(roll,kOfxActionDestroyInstance)==kOfxStatOK,"destroy paired render fixture");
}

void exerciseDecoder(Instance& i)
{
    auto& p=i.parameters;
    require(p.at("exposure").value==p.at("rollStops").value &&
            p.at("filmResponse").value==p.at("curve").value &&
            std::get<int>(p.at("scannerPreset").value)==3,"restored inspector reads original value slots");
    for (int y=0;y<height;++y) for (int x=0;x<width;++x) sourcePixel(i,x,y,sample(x,y));
    require(render(i,full)==kOfxStatOK,"combined bypass"); verify(i,false);
    auto& order=i.source.props[kOfxImageClipPropFieldOrder];
    auto& field=i.source.props[kOfxImagePropField];
    const auto originalField=field;
    if (!resolveConvention) {
        field={std::string{}};
        change(i,"captureFlat");
        require(std::get<std::string>(p.at("decoderRecord").value).empty(),"accepted missing image field");
    }
    for (const auto* invalid : {kOfxImageFieldUpper,kOfxImageFieldLower,kOfxImageFieldBoth,
                                kOfxImageFieldDoubled,"unknown"}) {
        field={std::string{invalid}};
        change(i,"captureFlat");
        require(std::get<std::string>(p.at("decoderRecord").value).empty(),"accepted fielded image");
    }
    field=originalField;
    order={std::string{kOfxImageFieldLower}};
    change(i,"captureFlat");
    require(std::get<std::string>(p.at("decoderRecord").value).empty(),"accepted fielded source");
    order={std::string{kOfxImageFieldNone}};
    change(i,"makePositive");
    require(std::get<int>(p.at("referenceView").value)==1 && std::get<int>(p.at("negative").value)==0,
            "incomplete positive directs owner to the reference");
    require(render(i,full)==kOfxStatOK && i.output.buffer.pixel(0,0)[0]!=sample(0,0)[0],"marked reference view");
    change(i,"captureFlat");
    require(!std::get<std::string>(p.at("decoderRecord").value).empty(),"combined empty gate lock");
    change(i,"scanOutput");
    p.at("flatEnabled").value=1;
    require(render(i,full)==kOfxStatOK,"flat only"); verify(i,false);
    change(i,"measureBase");
    change(i,"makePositive");
    require(std::get<int>(p.at("referenceView").value)==0,"positive exits reference view");
    const auto combined=p.at("decoderRecord").value;
    p.at("viewChoice").value=1; change(i,"viewChoice");
    require(p.at("decoderRecord").value==combined && std::get<int>(p.at("negative").value)==1 &&
            std::get<int>(p.at("referenceView").value)==1,"view original preserves positive and calibration");
    p.at("viewChoice").value=0; change(i,"viewChoice");
    require(p.at("decoderRecord").value==combined && std::get<int>(p.at("referenceView").value)==0,
            "return to processed leaves original calibration intact");
    p.at("negative").value=1;
    p.at("outputTransfer").value=1;
    require(render(i,full)==kOfxStatOK,"combined positive"); verify(i,false);
    p.at("flatEnabled").value=0;
    require(render(i,full)==kOfxStatOK,"changed calibration path"); verify(i,true);
    change(i,"measureBase");
    change(i,"makePositive");
    const auto negative=p.at("decoderRecord").value;
    require(render(i,full)==kOfxStatOK,"negative only"); verify(i,false);
    p.at("outputTransfer").value=0;
    require(render(i,full)==kOfxStatOK && std::abs(i.output.buffer.pixel(0,0)[0]-.5138374f)<1e-5,
            "Intermediate base anchor");
    p.at("outputTransfer").value=1;
    sourcePixel(i,width-1,height-1,{0,0,0,1});
    for (auto w:{OfxRectI{0,0,8,height},OfxRectI{8,0,width,height}})
        require(render(i,w)==kOfxStatOK,"split combined warning");
    verify(i,true);
    sourcePixel(i,width-1,height-1,sample(width-1,height-1));
    p.at("decoderRecord").value=std::string{"7878"};
    require(render(i,full)==kOfxStatOK,"unreadable combined lock"); verify(i,true);
    p.at("negative").value=0;
    for (char version='1'; version<='4'; ++version) {
        auto damaged=cineprint::encodeFlatState("FILMKORN_DECODER "+std::string(1,version)+"\ndamaged");
        p.at("decoderRecord").value=damaged;
        require(render(i,full)==kOfxStatOK,"historical both-off with damaged payload"); verify(i,false);
    }
    p.at("negative").value=1;
    p.at("decoderRecord").value=combined;
    p.at("flatEnabled").value=1;
    require(render(i,full)==kOfxStatOK,"restore earlier record"); verify(i,false);
    p.at("decoderRecord").value=negative;
    p.at("flatEnabled").value=0;
    const auto before=i.output.bytes;
    i.cancel=true;
    require(render(i,full)==kOfxStatOK && before==i.output.bytes,"combined abort");
    i.cancel=false;
    require(render(i,full)==kOfxStatOK,"combined retry"); verify(i,false);
}

void exerciseNegativeNumbers(Instance& i)
{
    auto setRGB = [&](const std::string& name, const RGBA& v) {
        for (int c=0;c<3;++c) i.parameters.at(name+"RGB"[c]).value = double(v[c]);
    };
    auto fill = [&](RGBA p) {
        for (int y=0;y<height;++y) for (int x=0;x<width;++x) sourcePixel(i,x,y,p);
    };
    const float max = std::numeric_limits<float>::max();
    for (int n=-100;n<=100;++n) {
        const float k = std::ldexp(1.f,n);
        const float b = n<0 ? max : max/k;
        const float s = n<0 ? k : 1;
        setRGB("numericBase",{b,b,b,1});
        setRGB("normalization",{k,k,k,1});
        change(i,"lockNumeric");
        fill({s,s,s,1});
        require(render(i,full) == kOfxStatOK && i.output.buffer.pixel(0,0)[0] == max,
                "bundle exact binary32 maximum");
    }
    for (int model : {0,1}) for (int mono : {0,1}) {
        const float b = model ? 9.f : 9.f/16;
        const float s = model ? 1.f : 0x1p-64f;
        const float k = model ? max/2 : 0x1.555554p+96f;
        i.parameters.at("curve").value = model;
        i.parameters.at("filmType").value = mono;
        i.parameters.at("monoGamma").value = 2.;
        setRGB("gamma",{2,2,2,1});
        setRGB("numericBase",{b,b,b,1});
        change(i,"lockNumeric");
        fill({s,s,s,1});
        for (float scale : {k,std::nextafter(k,max),std::nextafter(k,0.f)}) {
            setRGB("normalization",{scale,scale,scale,1});
            i.parameters.at("monoK").value = double(scale);
            require(render(i,full) == kOfxStatOK,"gamma-2 boundary render");
            if (scale > k) {
                verify(i,true);
            } else {
                const float v = float(double(scale)*(model ? 2. : 3.*0x1p30));
                for (int y=0;y<height;++y) for (int x=0;x<width;++x)
                    require(i.output.buffer.pixel(x,y) == RGBA{v,v,v,1},"gamma-2 finite output");
            }
        }
    }
    setRGB("gamma",{1,1,1,1});
    i.parameters.at("monoK").value = 1.;
    setRGB("normalization",{1,1,1,1});
    setRGB("numericBase",{1,1,1,1});
    change(i,"lockNumeric");
    i.parameters.at("filmType").value = 1;
    i.parameters.at("curve").value = 1;
    i.parameters.at("monoGamma").value = 1e-16;
    fill({1.f/256,1.f/256,65536,1});
    require(render(i,full) == kOfxStatOK && i.output.buffer.pixel(0,0) == RGBA{0,0,0,1},
            "bundle exact-zero weighted toe");
    i.parameters.at("filmType").value = 0;
    i.parameters.at("curve").value = 0;
    i.parameters.at("scannerInput").value = 2;
    i.parameters.at("confirmed").value = 1;
    i.parameters.at("setup").value = std::string{"matrix fixture"};
    i.parameters.at("custom").value = std::string{"1 upstream 0 0 0 matrix 1 1 -1 0 1 0 0 0 1"};
    change(i,"lockNumeric");
    fill({0x1p60f,1,0x1p60f,1});
    require(render(i,full) == kOfxStatOK && i.output.buffer.pixel(0,0) == RGBA{1,1,0x1p-60f,1},
            "bundle custom inverse cancellation");
}

#include "decoder_transition_actions.hpp"
#include "decoder_setup_actions.hpp"

int main(int argc, char** argv)
try {
    if (argc != 2 && argc != 3) return 2;
    const bool resolveFree = argc == 3 && std::string(argv[2]) == "resolve-free";
    resolveConvention = resolveFree || (argc == 3 && std::string(argv[2]) == "resolve");
    if (resolveConvention)
        hostProperties[kOfxPropName] = {std::string{resolveFree ? "DaVinciResolveLite" : "DaVinciResolve"}};
    OfxModule module(argv[1]);
    plugin=module.plugin();
    require(std::string_view(plugin->pluginApi)==kOfxImageEffectPluginApi,"wrong OFX API");
    const bool flat = std::string(plugin->pluginIdentifier) == "org.cineprint.flatfield";
    const bool decoder=std::string(plugin->pluginIdentifier)=="org.filmkorn.decoder";
    action_cache::Scratch cache;
    if (decoder) cache.create();
    OfxHost host{propertyHandle(hostProperties),suite};
    setup();
    plugin->setHost(&host);
    require(plugin->mainEntry(kOfxActionLoad,nullptr,nullptr,nullptr) == kOfxStatOK,"load");
    if (argc==3 && !resolveConvention) {
        if (std::string(argv[2])=="setup" || std::string(argv[2])=="downgrade") {
            setupActions(std::string(argv[2])=="downgrade");
            return 0;
        }
        exerciseTransitions(std::string(argv[2])=="transitions" ? "" : argv[2]);
        if (std::string(argv[2])=="capacity") freshCapacityActions();
        return 0;
    }
    Instance a(false), b(true), ui(false);
    for (auto* i : {&a,&b,&ui}) {
        populate(*i);
        if (decoder) populateDecoder(*i);
        if (resolveConvention) {
            i->source.props[kOfxImagePropField] = {std::string{}};
            i->output.props[kOfxImagePropField] = {std::string{}};
        }
        require(action(*i,kOfxActionCreateInstance) == kOfxStatOK,"create");
        if (decoder) exerciseDecoder(*i); else exercise(*i,flat);
    }
    a.pause = b.pause = true;
    a.rendering = b.rendering = false;
    auto active = std::async(std::launch::async,[&] { return render(a,full); });
    auto second = std::async(std::launch::async,[&] { return render(b,full); });
    while (!a.rendering || !b.rendering) std::this_thread::yield();
    change(ui, flat ? "calibrate" : "measureBase");
    a.pause = b.pause = false;
    require(active.get() == kOfxStatOK && second.get() == kOfxStatOK,"overlapping actions");
    for (auto* i : {&a,&b,&ui}) {
        verify(*i,false);
        if (!decoder && !flat && i == &a) exerciseNegativeNumbers(*i);
        require(action(*i,kOfxActionDestroyInstance) == kOfxStatOK,"destroy");
    }
    if (decoder) {
        exerciseDecoderThumbnailFeedback();
        {
            Instance retired(false);
            populate(retired);
            populateDecoder(retired);
            auto& rp=retired.parameters;
            rp.at("scannerInput").value=1;
            rp.at("negative").value=1;
            require(action(retired,kOfxActionCreateInstance)==kOfxStatOK,"retired scanner instance");
            require(render(retired,full)==kOfxStatOK,"retired scanner warning");
            verify(retired,true);
            require(action(retired,kOfxActionDestroyInstance)==kOfxStatOK,"retired scanner cleanup");
        }
        Instance fresh(false);
        populate(fresh);
        populateDecoder(fresh);
        auto& p=fresh.parameters;
        p.at("scannerInput").value=0;
        p.at("filmResponse").value=1;
        savedV7(fresh);
        require(action(fresh,kOfxActionCreateInstance)==kOfxStatOK,"fresh Decoder");
        p.at("negative").value=1; change(fresh,"negative");
        require(p.at("negative").value==Value(0) && p.at("status").value==Value(std::string("Select a scanner first")) &&
                p.at("baseStatus").value==Value(std::string("No mask color")), "unselected scanner feedback and bypass");
        p.at("flatEnabled").value=1; change(fresh,"flatEnabled");
        require(p.at("status").value==Value(std::string("Find an empty gate frame first")),"missing gate guidance");
        p.at("scannerPreset").value=1;
        change(fresh,"scannerPreset");
        require(std::get<int>(p.at("curve").value)==1 && std::get<double>(p.at("rollStops").value)==-3.5 && p.at("policy").value==Value(0),
                "new scanner selection applies photographic trial defaults");
        require(std::get<int>(p.at("negative").value)==0 && std::get<int>(p.at("referenceView").value)==0,
                "new scanner selection leaves production output active");
        p.at("negative").value=1;
        change(fresh,"negative");
        require(render(fresh,full)==kOfxStatOK,"failed first native acquisition");
        verify(fresh,true);
        require(std::get<int>(p.at("negative").value)==1,"failed first request lost intent");
        p.at("negative").value=0;
        change(fresh,"negative");
        p.at("scannerPreset").value=3;
        change(fresh,"scannerPreset");
        require(p.at("policy").value==Value(0),"custom scanner silently enabled Strict");
        for (int preset:{1,2,1,3}) {
            p.at("scannerPreset").value=preset;
            change(fresh,"scannerPreset");
            require(p.at("scannerPreset").value==Value(preset),"managed selection not retained");
            require(p.at("scannerInput").value==Value(preset==3 ? 2 : 4),
                    "wrong input conversion");
            require(p.at("acquisition").value==Value(preset==3 ? 0 : preset==1 ? 2 : 1),
                    "wrong managed capture size");
            for (auto key:{"customInput","acquisition","nativeWidth","nativeHeight"})
                require(p.at(key).properties.at(kOfxParamPropSecret).at(0)==Value(int(preset!=3)),
                        "custom field visibility disagrees with scanner");
            require(p.at("custom").properties.at(kOfxParamPropSecret).at(0)==Value(1),"unexpected custom matrix");

        }
        p.at("setup").value=std::string{"Calibrated input"}; change(fresh,"setup");
        p.at("custom").value=std::string{"1 upstream 0 0 0 identity"};
        p.at("customInput").value=1; change(fresh,"customInput");
        require(p.at("scannerInput").value==Value(3) && p.at("scannerPreset").value==Value(3) &&
                p.at("custom").properties.at(kOfxParamPropSecret).at(0)==Value(0),"custom matrix unavailable");
        p.at("customInput").value=0; change(fresh,"customInput");
        require(p.at("scannerInput").value==Value(2),"linear input not restored");
        p.at("setup").value=std::string{}; change(fresh,"setup");
        for (int preset:{2,1,3}) {
            p.at("scannerPreset").value=preset; change(fresh,"scannerPreset");
            require(p.at("policy").value==Value(0),"ordinary scanner change enabled Strict");
        }
        p.at("policy").value=1; change(fresh,"policy");
        change(fresh,"resetLocks");
        require(p.at("policy").value==Value(1),"reset lost explicitly selected Strict");
        for (int y=0;y<height;++y) for (int x=0;x<width;++x) sourcePixel(fresh,x,y,sample(x,y));
        p.at("rollStops").value=0.; change(fresh,"rollStops");
        p.at("curve").value=0; change(fresh,"curve");
        const auto beforeTransfer=p.at("decoderRecord").value;
        const auto beforeFlat=fresh.source.fetched;
        p.at("outputTransfer").value=1;
        change(fresh,"captureFlat");
        require(p.at("decoderRecord").value==beforeTransfer && fresh.source.fetched==beforeFlat,
                "flat capture adopted an unconfirmed transfer");
        change(fresh,"outputTransfer");
        for (int y=0;y<height;++y) for (int x=0;x<width;++x) sourcePixel(fresh,x,y,{0,0,0,1});
        change(fresh,"captureFlat");
        require(p.at("status").value==Value(std::string("No empty gate detected. See Advanced.")),"optical detection status");
        for (int y=0;y<height;++y) for (int x=0;x<width;++x) sourcePixel(fresh,x,y,sample(x,y));
        change(fresh,"manualFlat");
        p.at("lastError").value=std::string("Prior mask failure");
        change(fresh,"measureBase");
        require(p.at("lastError").value==Value(std::string{}),"successful mask retry left an obsolete diagnostic");
        const int beforeEnable=fresh.source.fetched;
        p.at("negative").value=1;
        change(fresh,"negative");
        require(fresh.source.fetched==beforeEnable+1,"first brightness initialization did not use one native frame");
        p.at("rollStops").value=0.;change(fresh,"rollStops");
        p.at("negative").value=0;change(fresh,"negative");
        p.at("negative").value=1;change(fresh,"negative");
        require(fresh.source.fetched==beforeEnable+1,"repeat toggle fetched a Source reference");
        require(render(fresh,full)==kOfxStatOK,"v3 corrected positive");
        verify(fresh,false);
        // Even with a valid flat and base, a holder pixel can fall below
        // the minimum transmission in Strict mode.
        const auto calibratedStatus=p.at("status").value;
        sourcePixel(fresh,0,0,{-1.834987233e-5f,-4.780001728e-9f,-.0001455326128f,1.f});
        require(render(fresh,full)==kOfxStatOK,"Strict native action");
        verify(fresh,true);
        require(p.at("status").value==calibratedStatus,"render mutated inspector parameters");
        syncIfRequested(fresh);
        require(std::get<std::string>(p.at("lastError").value).find("invalid negative transmission")!=std::string::npos,
                "missing native transmission diagnostic");
        const auto mainError=p.at("lastError").value;
        fresh.source.props["kOfxImageClipPropThumbnail"]={1};
        // The same bad sample also fails Strict in the thumbnail.
        // Its diagnostic must leave the primary render error visible.
        require(render(fresh,full)==kOfxStatOK,"thumbnail action");
        syncIfRequested(fresh);
        require(p.at("lastError").value==mainError,"thumbnail replaced the native diagnostic");
        fresh.source.props["kOfxImageClipPropThumbnail"]={0};
        sourcePixel(fresh,0,0,sample(0,0));
        require(render(fresh,full)==kOfxStatOK,"native recovery");
        syncIfRequested(fresh);
        require(std::get<std::string>(p.at("lastError").value).find("Thumbnail")!=std::string::npos,
                "native success concealed the remaining thumbnail failure");
        const auto corrected=fresh.output.bytes;
        const auto saved=p.at("decoderRecord").value;
        require(std::get<std::string>(saved).find("46494c4d4b4f524e5f4445434f44455220370a")==0,
                "new capture was not saved as v7");
        p.at("flatEnabled").value=0;change(fresh,"flatEnabled");
        require(render(fresh,full)==kOfxStatOK,"v3 raw positive");verify(fresh,false);
        p.at("flatEnabled").value=1;change(fresh,"flatEnabled");
        require(render(fresh,full)==kOfxStatOK && fresh.output.bytes==corrected &&
                p.at("decoderRecord").value==saved,"flat comparison did not restore the exact positive");
        p.at("pictureLeft").value=3;change(fresh,"usePicture");
        require(render(fresh,full)==kOfxStatOK && fresh.output.bytes==corrected &&
                p.at("decoderRecord").value!=saved,"statistical edit affected production pixels");
        auto adjusted=p.at("decoderRecord").value;
        fresh.source.available=false;change(fresh,"analyzeAgain");change(fresh,"captureFlat");
        require(p.at("status").value!=Value(std::string("No empty gate detected. See Advanced.")),
                "unavailable Source misreported as optical detection");
        fresh.source.available=true;
        require(p.at("decoderRecord").value==adjusted && render(fresh,full)==kOfxStatOK &&
                fresh.output.bytes==corrected,"failed replacement lost a working v3 positive");
        require(action(fresh,kOfxActionDestroyInstance)==kOfxStatOK,"destroy fresh Decoder");
    }
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
