// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#pragma once
#include "parameters.h"
#include <vector>
#include <cmath>
#include <cstring>

namespace cineprint::windows_gpu {
// Each row stores a center and the coefficients of a degree-six Taylor
// expansion there. Build the three transfers from the current snapshot.
inline void prepareCurves(FilmParams& k,std::vector<double>& data)
{
    if (!k.negative || !k.photographic || !k.toe || k.mono || k.reversal ||
        !k.decode || !k.encode || k.matrix || k.scale!=.23185391f) return;
    for (int c=0;c<3;c++)
        if (k.offset[c]!=0 || !(k.base[c]>=0x1p-16f && k.base[c]<=4.f) ||
            !(k.gammaValue[c]>=.5f && k.gammaValue[c]<=2.f) ||
            !(k.normalization[c]>=0x1p-16f && k.normalization[c]<=64.f)) return;
    k.curveOffset=int(data.size());
    k.curves=1;
    data.resize(data.size()+8*(FILM_INPUT+3*FILM_INVERSE+FILM_OUTPUT));
    double* row=data.data()+k.curveOffset;
    const double ln2=std::log(2.);
    for (int i=0;i<FILM_INPUT;i++,row+=8) {
        double x=(i+.5)/FILM_INPUT;
        double a=std::exp2(x/.07329248-7);
        row[0]=x;
        row[1]=a-.0075;
        for (int j=1;j<=6;j++) {
            a*=ln2/(.07329248*j);
            row[j+1]=a;
        }
    }
    auto center=[](unsigned bin) {
        unsigned bits=(bin<<16)+0x8000;
        float value;
        std::memcpy(&value,&bits,sizeof value);
        return double(value);
    };
    for (int c=0;c<3;c++) {
        const double b=k.base[c],g=k.gammaValue[c],scale=k.normalization[c];
        for (int i=0;i<FILM_INVERSE;i++,row+=8) {
            double x=center(FILM_FIRST+i);
            // Center the interval containing the mask on the mask itself.
            // This preserves the zero and both neighboring signs.
            if (std::abs(x-b)<=x/256) x=b;
            const double z=(std::abs(b-x)<=.5*x ? std::log1p((b-x)/x) : std::log(b)-std::log(x))/g;
            row[0]=x;
            row[1]=scale*std::expm1(z);
            double a=scale*std::exp(z);
            for (int j=1;j<=6;j++) {
                a*=(-1/g-(j-1))/(j*x);
                row[j+1]=a;
            }
        }
    }
    for (int i=0;i<FILM_OUTPUT;i++,row+=8) {
        double x=center(FILM_START+i);
        row[0]=x;
        row[1]=(std::log2(x+.0075)+7)*.07329248;
        double a=.07329248/ln2;
        for (int j=1;j<=6;j++) {
            a/=(x+.0075);
            row[j+1]=a/j;
            a=-a;
        }
    }
}
}

