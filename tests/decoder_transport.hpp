// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#pragma once
#include "render.hpp"

namespace filmkorn_test {
// A separately staged build records samples on both sides of Resolve's
// boundary. A second, bypassed Decoder measures the next node's Source.
void checkQuarterAction(void* queue,cineprint::metal::Image source,cineprint::metal::Image output,
                        double time,const cineprint::DecoderState&,const cineprint::DecoderPlan&);
void decoderTransport(void* queue,cineprint::metal::Image image,double time,const char* stage);
}
