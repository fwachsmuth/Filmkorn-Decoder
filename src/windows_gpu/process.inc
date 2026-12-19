// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
// All three compilers use round to nearest with contraction disabled.
// Return false whenever the reference must decide the result.
FN int narrowValue(double value, float* out)
{
    if (!(fabs(value) <= 0x1.fffffep127)) return 0;
    *out = (float)value;
    return 1;
}

FN double interpolateGain(double a, double b, double f)
{
    return a + (b-a)*f;
}

FN double gainAt(const FilmParams* k, GLOBAL const float* grid, GLOBAL const double* axes,
                 int x, int y, int c)
{
    double u=axes[x], v=axes[k->width+y];
    int i=(int)u, j=(int)v;
    int a=4*(j*k->gridWidth+i)+(k->mode==1 ? c : 3);
    int dx=i+1<k->gridWidth ? 4 : 0;
    int b=a+(j+1<k->gridHeight ? 4*k->gridWidth : 0);
    return interpolateGain(interpolateGain(grid[a],grid[a+dx],u-i),
                           interpolateGain(grid[b],grid[b+dx],u-i),v-j);
}

FN int reconstruct(const FilmParams* k, float* rgb)
{
    float linear[3];
    for (int c=0;c<3;++c) {
        double x=rgb[c];
        if (!isfinite(x)) return 0;
        if (k->decode) {
            double v=x<=.02740668 ? x/10.44426855 : exp2(x/.07329248-7)-.0075;
            if (!narrowValue(v,&linear[c])) return 0;
            // Keep a possible last-bit difference in exp2 away from a
            // binary32 midpoint before subsequent subtraction or inversion.
            if (x>.02740668) {
                double d=fabs(v-(double)linear[c]);
                double gap=fabs((double)NEXT_FLOAT(linear[c],v>linear[c] ? 0x1.fffffep127f : -0x1.fffffep127f)-linear[c]);
                if (d+2.e-14*fabs(v)>=.5*gap) return 0;
            }
        } else linear[c]=rgb[c];
    }
    for (int c=0;c<3;++c) {
        if (!k->matrix && k->offset[c]==0) {
            if (!narrowValue((double)linear[c]*k->scale,&rgb[c])) return 0;
            continue;
        }
        // Match reconstructRow's enclosure. The CPU resolves cancellation.
        double sum=0, magnitude=0;
        for (int i=0;i<3;++i) {
            double m=k->coefficient[c*3+i];
            double a=m*linear[i], b=m*k->offset[i];
            sum+=a-b;
            magnitude+=fabs(a)+fabs(b);
        }
        double error=0x1p-48*magnitude*k->scale;
        double lo=sum*k->scale-error, hi=sum*k->scale+error;
        if (!narrowValue(lo,&rgb[c]) || hi>0x1.fffffep127 ||
            signbit(lo)!=signbit(hi) || rgb[c]!=(float)hi) return 0;
    }
    return 1;
}

FN int invertFilm(const FilmParams* k, float* rgb)
{
    double sum=0, magnitude=0, weights=0;
    for (int c=0;c<3;++c) {
        double w=k->weight[c];
        if (k->mono && w==0) continue;
        double s=rgb[c], b=k->base[c], g=k->gammaValue[c];
        if (!(s>0) || (!k->photographic && s<b*k->minimum[c])) return 0;
        double delta=b-s;
        double density=fabs(delta)<=s*.5 ? log1p(delta/s) : log(b)-log(s);
        if (k->mono) {
            sum=fma(w,density,sum);
            magnitude+=fabs(w*density);
            weights+=w;
        } else {
            double z=density/g;
            if (fabs(z)>64) return 0;
            if (g==1 && !k->toe) {
                double n=(double)k->normalization[c]*b;
                if (n>0x1.fffffep127*s || !narrowValue(n/s,&rgb[c])) return 0;
                continue;
            }
            double value=(double)k->normalization[c]*(k->toe ? expm1(z) : exp(z));
            if (fabs(value)>0x1p125 || !narrowValue(value,&rgb[c])) return 0;
        }
    }
    if (k->mono) {
        double divisor=weights*k->gammaValue[0];
        if (fabs(sum)<.000101*magnitude || magnitude/divisor>1.e6) return 0;
        double z=sum/divisor;
        if (fabs(z)>64) return 0;
        double value=(double)k->normalization[0]*(k->toe ? expm1(z) : exp(z));
        if (fabs(value)>0x1p125 || !narrowValue(value,&rgb[0])) return 0;
        rgb[1]=rgb[2]=rgb[0];
    }
    return 1;
}

FN double curveValue(GLOBAL const double* table, unsigned bin, float x)
{
    GLOBAL const double* row=table+8*bin;
    double d=(double)x-row[0];
    double v=fma(row[7],d,row[6]);
    v=fma(v,d,row[5]);
    v=fma(v,d,row[4]);
    v=fma(v,d,row[3]);
    v=fma(v,d,row[2]);
    return fma(v,d,row[1]);
}

// The decode interval is 1/1024 wide. The degree-six exponential remainder
// is below 2e-20 relative to the exponential. Include table and arithmetic
// rounding in the same midpoint guard used by the general reconstruction.
FN int managedChannel(const FilmParams* k, GLOBAL const double* table, int c, double h, float* value)
{
    float x=*value;
    if (!(x>=-1.f && x<1.f)) return 0;
    float linear;
    if (x>.02740668) {
        double v=curveValue(table,(unsigned)(x*FILM_INPUT),x);
        linear=(float)v;
        float neighbor=TO_FLOAT(TO_UINT(linear)+(v>linear ? 1u : ~0u));
        if (fabs(v-linear)+2.e-14*v>=.5*fabs((double)neighbor-linear)) return 0;
    } else linear=(float)((double)x/10.44426855);
    float signal=(float)((double)linear*k->scale);
    float low=(float)(k->floorStep*h);
    float s=(float)(signal*h);
    if (s<low) s=low;
    unsigned bin=(TO_UINT(s)>>16)-FILM_FIRST;
    if (bin>=FILM_INVERSE) return 0;
    float positive=(float)curveValue(table+8*(FILM_INPUT+c*FILM_INVERSE),bin,s);
    if (positive<=.00262409) *value=(float)(positive*10.44426855);
    else {
        bin=(TO_UINT(positive)>>16)-FILM_START;
        if (bin>=FILM_OUTPUT) return 0;
        *value=(float)curveValue(table+8*(FILM_INPUT+3*FILM_INVERSE),bin,positive);
    }
    return 1;
}


FN int processFilm(const FilmParams* k, GLOBAL const float* grid, GLOBAL const double* axes,
                   int x, int y, float* rgb)
{
    int inside=x>=k->left && x<k->right && y>=k->top && y<k->bottom;
    int captured=x>=k->x0 && x<k->x1 && y>=k->y0 && y<k->y1;
    if (captured && inside && k->curves) {
        // Keep the original RGB intact until all three lookups succeed.
        // A single miss sends the whole pixel through the general path below.
        float result[3];
        int complete=1;
        for (int c=0;c<3;c++) {
            double h=k->mode ? gainAt(k,grid,axes,x,y,c) : 1.;
            result[c]=rgb[c];
            if (!managedChannel(k,axes+k->curveOffset,c,h,&result[c])) {
                complete=0;
                break;
            }
        }
        if (complete) {
            for (int c=0;c<3;c++) rgb[c]=result[c];
            return 1;
        }
    }
    if (captured && (inside || !k->negative || k->mode)) {
        if (!reconstruct(k,rgb)) return 0;
        for (int c=0;c<3;++c) {
            double h=k->mode ? gainAt(k,grid,axes,x,y,c) : 1.;
            if (k->mode && !narrowValue(rgb[c]*h,&rgb[c])) return 0;
            if (inside && k->photographic) {
                float low;
                if (!narrowValue(k->floorStep*h,&low)) return 0;
                if (rgb[c]<low) rgb[c]=low;
            }
        }
    }
    if (!captured || !inside) {
        if (k->negative) rgb[0]=rgb[1]=rgb[2]=0;
        return 1;
    }
    if (k->negative && !invertFilm(k,rgb)) return 0;
    if (k->reversal) {
        for (int c=0;c<3;++c)
            if (!narrowValue((double)rgb[c]*k->gate[c],&rgb[c])) return 0;
        if (k->mono) {
            if (!narrowValue(((double)rgb[0]+rgb[1]+rgb[2])/3,&rgb[0])) return 0;
            rgb[1]=rgb[2]=rgb[0];
        }
        for (int c=0;c<3;++c)
            if (!narrowValue((double)rgb[c]-k->black,&rgb[c]) ||
                !narrowValue((double)rgb[c]*k->gain,&rgb[c])) return 0;
    }
    if (k->encode) for (int c=0;c<3;++c) {
        double v=rgb[c];
        if (!narrowValue(v<=.00262409 ? v*10.44426855 : (log2(v+.0075)+7)*.07329248,&rgb[c])) return 0;
    }
    return 1;
}
