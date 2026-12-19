// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#pragma once
#include <ofxsImageEffect.h>
#include <cstdio>
#include <stdexcept>
#include <string>

namespace cineprint {

inline void requireProgressive(OFX::Clip& source)
{
    if (source.getPropertySet().propGetString(kOfxImageClipPropFieldOrder) != kOfxImageFieldNone)
        throw std::invalid_argument("calibration requires progressive Source field order");
}

inline bool resolveFullFrame()
{
    const auto& name = OFX::getImageEffectHostDescription()->hostName;
    return name == "DaVinciResolve" || name == "DaVinciResolveLite";
}

// Call only after requiring an explicit OfxFieldNone on the Source clip.
// Resolve Studio 21.2.1 and Free 20.0.1 can leave the image field empty.
inline void requireProgressive(OFX::Image& image)
{
    const auto value = image.getPropertySet().propGetString(kOfxImagePropField);
    if (value != kOfxImageFieldNone && !(value.empty() && resolveFullFrame()))
        throw std::invalid_argument("calibration requires a progressive image");
}

inline void requireProgressiveRender(OFX::Clip& source, OFX::Image& input, OFX::Image& output,
                                     OFX::FieldEnum field)
{
    requireProgressive(source);
    requireProgressive(input);
    requireProgressive(output);
    if (field != OFX::eFieldNone && !(field == OFX::eFieldBoth && resolveFullFrame()))
        throw std::invalid_argument("fielded render request");
}

inline void reportCalibrationFailure(OFX::StringParam& status, const std::string& message)
{
    std::fprintf(stderr,"%s\n",message.c_str());
    status.setValue(message);
}

// The payload selects the active calibration. The marker detects lost payloads.
// A suite error can occur after writing. Read back both on publication and undo.
inline void publishState(OFX::StringParam& state, const std::string& next,
                         OFX::BooleanParam* marker = nullptr, bool nextMarker = true)
{
    std::string previous, observed;
    state.getValue(previous);
    const bool marked = marker && marker->getValue();
    try {
        state.setValue(next);
        state.getValue(observed);
        if (observed != next) throw std::runtime_error("embedded value changed during publication");
        if (marker) {
            marker->setValue(nextMarker);
            if (marker->getValue()!=nextMarker) throw std::runtime_error("host lost the calibration marker");
        }
    } catch (...) {
        // Even a throwing setter may have applied the requested write.
        try { state.setValue(previous); } catch (...) {}
        if (marker) try { marker->setValue(marked); } catch (...) {}
        state.getValue(observed);
        if (observed != previous || (marker && marker->getValue() != marked))
            throw std::runtime_error("host failed to restore the previous calibration");
        throw;
    }
}
}
