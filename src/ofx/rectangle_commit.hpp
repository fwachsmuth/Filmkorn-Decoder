// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#pragma once
#include <array>
#include <stdexcept>

namespace cineprint {

template<class Read, class Write>
void commitRectangle(const std::array<int,4>& rect, Read read, Write write)
{
    std::array<int,4> old;
    for (std::size_t i=0; i<old.size(); ++i) old[i] = read(i);
    try {
        for (std::size_t i=0; i<rect.size(); ++i) write(i,rect[i]);
        for (std::size_t i=0; i<rect.size(); ++i)
            if (read(i) != rect[i]) throw std::runtime_error("host changed rectangle coordinates");
    } catch (...) {
        for (std::size_t i=0; i<old.size(); ++i)
            try { write(i,old[i]); } catch (...) {}
        for (std::size_t i=0; i<old.size(); ++i)
            if (read(i) != old[i]) throw std::runtime_error("host could not restore rectangle coordinates");
        throw;
    }
}
}
