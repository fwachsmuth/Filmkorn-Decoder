// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#include <metal_stdlib>
using namespace metal;
// layout.h is prepended at configure time.

bool ordinary(float v) { return abs(v) >= 0x1p-60f && abs(v) <= 0x1p60f; }
bool inWindow(int2 p, constant KernelParams& k) {
    return p.x >= k.x1 && p.x < k.x2 && p.y >= k.y1 && p.y < k.y2;
}
ulong wordOffset(int2 p, int x, int y, int stride) {
    return ulong(p.y-y)*uint(stride) + ulong(p.x-x)*4;
}
void storePixel(device uint* out, ulong i, uint4 v) {
    for (int c=0;c<4;++c) out[i+c]=v[c];
}
uint4 readPixel(device const uint* src, ulong i) {
    return uint4(src[i],src[i+1],src[i+2],src[i+3]);
}
float toeResponse(float z) {
    // Relative accuracy through the origin. At |z| <= 1/8 the first
    // omitted term of the Taylor expansion is below 1.0e-11 relative.
    if (abs(z)>0.125f) return precise::exp(z)-1.f;
    return z*(1.f+z*(0.5f+z*(1.f/6+z*(1.f/24+z*(1.f/120+z*(1.f/720+z/5040))))));
}
float logRatio(float b,float s) {
    // Center at the base to avoid rounding b/s to one. The atanh series
    // converges rapidly for |t| <= 1/8.
    float t=(b-s)/(b+s);
    if (abs(t)>0.125f) return precise::log(b/s);
    float v=t*t;
    return (2*t)*(1.f+v*(1.f/3+v*(1.f/5+v*(1.f/7+v/9))));
}

// Two binary32 components carry the residual through this short polynomial.
// For |u|<1/32 and 1/8<=power<=4, terms beyond degree ten contribute
// below 1e-14 relative. Defer values near a rounding midpoint to the CPU.
float2 pairAdd(float2 a,float2 b) {
    float hi=a.x+b.x, v=hi-a.x;
    float tail=((a.x-(hi-v))+(b.x-v))+(a.y+b.y);
    float sum=hi+tail;
    return float2(sum,(hi-sum)+tail);
}
float2 pairMultiply(float2 a,float2 b) {
    float hi=a.x*b.x;
    float tail=fma(a.x,b.x,-hi)+(a.x*b.y+a.y*b.x);
    float sum=hi+tail;
    return float2(sum,(hi-sum)+tail);
}
// Recover the host's linear binary32 operand before the scanner multiply.
// Pair constants store the leading float and its rounded residual. Reduce
// E/.07329248 to n+t, |t| <= .501. Use the degree-11 Taylor polynomial
// for exp(t ln 2) (truncation < 1e-14). Keep the rounding boundary separate
// from inversion. Defer extremes and uncertain rounding to the CPU repair.
bool recoverInput(float code, thread float& result) {
    if (code==0.f) { result=code; return true; }
    float2 v;
    if (code<=2.7406679466e-02f) { // greatest binary32 <= .02740668
        v=pairMultiply(float2(code,0),float2(9.5746293664e-02f,-3.5366343187e-10f));
    } else {
        if (code>4.f) return false;
        float2 e=pairMultiply(float2(code,0),float2(1.3643964767e+01f,-2.0246930887e-07f));
        float n=rint(e.x);
        float2 t=pairAdd(e,float2(-n,0));
        // Horner coefficients (ln 2)^j / j!
        float2 a=float2(4.4455383819e-10f,-1.0998787340e-17f);
        a=pairAdd(float2(7.0549117659e-09f,-1.4509023230e-16f),pairMultiply(t,a));
        a=pairAdd(float2(1.0178086285e-07f,-2.7565577655e-15f),pairMultiply(t,a));
        a=pairAdd(float2(1.3215486661e-06f,1.2958824823e-14f),pairMultiply(t,a));
        a=pairAdd(float2(1.5252733647e-05f,1.5728424693e-13f),pairMultiply(t,a));
        a=pairAdd(float2(1.5403529687e-04f,7.0606263891e-12f),pairMultiply(t,a));
        a=pairAdd(float2(1.3333557872e-03f,2.7432677657e-11f),pairMultiply(t,a));
        a=pairAdd(float2(9.6181286499e-03f,4.5773804191e-10f),pairMultiply(t,a));
        a=pairAdd(float2(5.5504109710e-02f,-1.0456333577e-09f),pairMultiply(t,a));
        a=pairAdd(float2(2.4022650719e-01f,-2.2778895437e-10f),pairMultiply(t,a));
        a=pairAdd(float2(6.9314718246e-01f,-1.9046542121e-09f),pairMultiply(t,a));
        a=pairAdd(float2(1.0000000000e+00f,0.0000000000e+00f),pairMultiply(t,a));
        float power=as_type<float>(uint(int(n)+120)<<23); // 2^(n-7)
        v=pairAdd(a*power,float2(-7.4999998324e-03f,-1.6763807009e-10f));
    }
    if (!ordinary(v.x)) return false;
    float radius=abs(v.x)*0x1p-38f;
    uint bits=as_type<uint>(v.x);
    float up=abs(as_type<float>(bits+1u)-v.x);
    float down=abs(as_type<float>(bits-1u)-v.x);
    float residual=signbit(v.x) ? -v.y : v.y;
    if (!(residual+radius < .5f*up && residual-radius > -.5f*down)) return false;
    result=v.x;
    return true;
}

float2 interpolate(float2 a, float2 b, float2 w) {
    return pairAdd(a,pairMultiply(pairAdd(b,-a),w));
}
bool correctFlat(device const float4* grid, device const GridCoordinate* axes, int2 p, constant KernelParams& k, thread float3& rgb) {
    GridCoordinate x=axes[p.x], y=axes[k.width+p.y];
    int2 n(k.gridWidth,k.gridHeight), a(x.cell,y.cell), b=min(a+1,n-1);
    float2 wx(x.fraction,x.residual), wy(y.fraction,y.residual);
    float4 tl=grid[a.y*n.x+a.x], tr=grid[a.y*n.x+b.x];
    float4 bl=grid[b.y*n.x+a.x], br=grid[b.y*n.x+b.x];
    for (int c=0;c<3;++c) {
        int ch=k.mode==1 ? c : 3;
        float g0=tl[ch], g1=tr[ch], g2=bl[ch], g3=br[ch];
        float largest=max(max(g0,g1),max(g2,g3)), smallest=min(min(g0,g1),min(g2,g3));
        if (smallest<0x1p-30f || largest>0x1p30f || largest>256.f*smallest) return false;
        if (rgb[c]==0.f) continue;
        if (smallest==largest) {
            // The product of two binary32 significands is exact in binary64.
            rgb[c]*=largest;
            if (!ordinary(rgb[c])) return false;
            continue;
        }
        float2 upper=interpolate(float2(g0,0),float2(g1,0),wx);
        float2 lower=interpolate(float2(g2,0),float2(g3,0),wx);
        float2 value=pairMultiply(float2(rgb[c],0),interpolate(upper,lower,wy));
        if (!ordinary(value.x)) return false;
        // Bound in units of |signal| * max corner. Covers CPU's rounded
        // coordinates, all three reference lerps and the paired operations.
        float radius=(largest*0x1p-38f)*abs(rgb[c]);
        uint bits=as_type<uint>(value.x);
        float up=abs(as_type<float>(bits+1u)-value.x);
        float down=abs(as_type<float>(bits-1u)-value.x);
        float residual=signbit(value.x) ? -value.y : value.y;
        if (!(residual+radius < 0.5f*up && residual-radius > -0.5f*down)) return false;
        rgb[c]=value.x;
    }
    return true;
}

bool smallToe(float delta,float signal,int c,constant KernelParams& k,thread float& result) {
    float u=delta/signal;
    float2 ratio(u,fma(-u,signal,delta)/signal);
    float2 value(0);
    for (int j=9;j>=0;--j) {
        float2 coefficient(k.toeUpper[c][j],k.toeLower[c][j]);
        value=pairAdd(pairMultiply(value,ratio),coefficient);
    }
    value=pairMultiply(value,ratio);
    uint bits=as_type<uint>(value.x);
    float neighbor=as_type<float>(value.y*value.x>0 ? bits+1u : bits-1u);
    float margin=0.5f*abs(neighbor-value.x)-abs(value.y);
    result=value.x;
    return margin>abs(value.x)*1e-10f;
}

bool inverse(float3 signal, constant KernelParams& k, thread float3& result) {
    float sum=0, magnitude=0;
    bool allAnchor=true;
    for (int c=0;c<3;++c) {
        if (k.mono && k.weight[c]==0) continue;
        float b=k.base[c], s=signal[c], gamma=k.gamma[c], scale=k.normalization[c];
        if (!ordinary(b) || !ordinary(s) || s<=0 || s<k.minimum[c] ||
            gamma<0.25f || gamma>8 || scale<0x1p-16f || scale>64) return false;
        float delta=b-s;
        if (delta==0) {
            result[c]=k.toe ? 0.f : scale;
            continue;
        }
        allAnchor=false;
        if (k.toe && !k.mono && abs(delta)<0.03125f*s) {
            float value;
            if (!smallToe(delta,s,c,k,value)) return false;
            result[c]=value;
            continue;
        }
        float z=logRatio(b,s)/gamma;
        if (abs(z)>16) return false;
        if (k.mono) {
            float term=k.weight[c]*z;
            sum+=term;
            magnitude+=abs(term);
        } else {
            float value=k.toe ? toeResponse(z) : precise::exp(z);
            result[c]=scale*value;
        }
    }
    if (k.mono) {
        // Preserve the CPU cancellation branch and the sign near zero.
        // The precise log, rounded ratios, weights and sum contribute error
        // proportional to the sum of absolute terms. Propagate that allowance
        // through exp before accepting against the ordinary output tolerance.
        if (!allAnchor && abs(sum)<=0.0002f*magnitude) return false;
        float expSum=precise::exp(sum);
        float value=k.normalization[0]*(k.toe ? toeResponse(sum) : expSum);
        float uncertainty=k.normalization[0]*expSum*(1.5e-6f*magnitude);
        // The signed Intermediate toe has the largest transfer slope.
        // Tighten the absolute allowance before accepting a weighted sum.
        float absoluteBudget=k.intermediate ? 1e-6f/10.444269f : 1e-6f;
        if (uncertainty>0.75f*(absoluteBudget+1e-5f*abs(value))) return false;
        result=float3(value);
    }
    return true;
}

kernel void process(device const uint* src [[buffer(0)]], device uint* dst [[buffer(1)]],
                    constant KernelParams& k [[buffer(2)]], device const float4* grid [[buffer(3)]],
                    device atomic_uint* counter [[buffer(4)]], device Repair* records [[buffer(5)]],
                    device const GridCoordinate* axes [[buffer(6)]], uint tid [[thread_position_in_grid]]) {
    if (tid>=uint(k.count)) return;
    uint index=tid+uint(k.first);
    int2 pos(int(index%uint(k.width)),int(index/uint(k.width)));
    if (k.operation<2) pos+=int2(k.x1,k.y1);
    ulong dest=0;
    bool write=inWindow(pos,k);
    if (write) dest=wordOffset(pos,k.dstX,k.dstY,k.dstStride);
    uint4 raw=readPixel(src,wordOffset(pos,k.srcX,k.srcY,k.srcStride));
    if (k.operation==1) {
        if (k.prepared) {
            // Explicit reference view. Edge markings travel with the image.
            float4 p=as_type<float4>(raw);
            int band=max(2,k.supportBottom/80);
            if (pos.y<band || pos.y>=k.supportBottom-band)
                p.rgb=((pos.x/band)%2) ? float3(1.f,.65f,.04f) : float3(.02f);
            if (k.intermediate) for (int c=0;c<3;++c)
                p[c]=p[c]<=.00262409f ? p[c]*10.44426855f : (precise::log2(p[c]+.0075f)+7.f)*.07329248f;
            raw=as_type<uint4>(p);
        }
        storePixel(dst,dest,raw); return;
    }
    int2 film(pos.x,k.height-1-pos.y);
    float3 rgb=as_type<float4>(raw).xyz;
    bool ok=true;
    bool picture=film.x>=k.left && film.x<k.right && film.y>=k.top && film.y<k.bottom;
    if ((k.operation==4 || k.operation==5) && (film.x<k.supportLeft || film.y<k.supportTop ||
                            film.x>=k.supportRight || film.y>=k.supportBottom)) {
        if (write) storePixel(dst,dest,k.converting ? uint4(0,0,0,raw.w) : raw);
        return;
    }
    if (!picture && (k.operation==3 || (k.operation==4 && k.converting && !k.mode)))
        rgb=0;
    else {
        ok=k.simpleReconstruction;
        for (int c=0;c<3 && ok;++c) {
            uint mag=raw[c]&0x7fffffffu;
            if (mag>=0x7f800000u && !k.traceRejections) { atomic_store_explicit(counter+1,1u,memory_order_relaxed); return; }
            if (mag>=0x7f800000u || (mag && !ordinary(rgb[c]))) ok=false;
        }
        if (ok && !k.prepared && k.decodeInput) {
            for (int c=0;c<3 && ok;++c) {
                float linear=0;
                ok=recoverInput(rgb[c],linear);
                rgb[c]=linear;
            }
        }
        if (ok && !k.prepared) rgb*=k.scale;
        if (ok && (k.operation==2 || k.operation==4) && k.mode!=0) {
            ok=correctFlat(grid,axes,film,k,rgb);
        }
        if (ok && k.operation==4 && picture && k.photographic) {
            float3 floor=float3(1.f/3839.f);
            if (k.mode) ok=correctFlat(grid,axes,film,k,floor);
            if (ok) rgb=max(rgb,floor);
        }
        if (ok && k.operation==5 && k.reversal) {
            for (int c=0;c<3;++c) {
                rgb[c]*=k.gate[c];
                if (!isfinite(rgb[c]) || (rgb[c]!=0 && !ordinary(rgb[c]))) ok=false;
            }
            if (k.mono) {
                // Keep low bits through the average, especially when the
                // subsequent black subtraction and scale amplify rounding.
                float2 sum=pairAdd(pairAdd(float2(rgb.r,0),float2(rgb.g,0)),float2(rgb.b,0));
                float a=sum.x/3.f;
                float residual=fma(-3.f,a,sum.x)+sum.y;
                float value=a+residual/3.f;
                float tail=fma(-3.f,value,sum.x)+sum.y;
                if (!isfinite(value) || (tail!=0 && abs(tail)>=1.49e-7f*abs(value)) ||
                    (value!=0 && !ordinary(value))) ok=false;
                rgb=float3(value);
            }
            rgb=(rgb-k.black)*k.gain;
            for (int c=0;c<3;++c)
                if (!isfinite(rgb[c]) || (rgb[c]!=0 && !ordinary(rgb[c]))) ok=false;
        }
        if (ok && k.operation==3) {
            float3 result=0;
            ok=inverse(rgb,k,result);
            rgb=result;
        }
        if (ok && (k.operation==3 || k.operation==5) && k.intermediate) {
            for (int c=0;c<3;++c) {
                rgb[c]=rgb[c]<=0.00262409f ? rgb[c]*10.44426855f :
                    (precise::log2(rgb[c]+0.0075f)+7.f)*0.07329248f;
                if (!isfinite(rgb[c])) { ok=false; break; }
            }
        }
    }
    if (!ok) {
        uint slot=atomic_fetch_add_explicit(counter,1u,memory_order_relaxed);
        if (slot<repairCapacity) {
            records[slot].index=index;
            for (int c=0;c<4;++c) records[slot].rgba[c]=raw[c];
        }
    } else if (write) storePixel(dst,dest,uint4(as_type<uint3>(rgb),raw.w));
}
kernel void patch(device uint* dst [[buffer(1)]], constant KernelParams& k [[buffer(2)]],
                  device const Repair* records [[buffer(5)]], uint tid [[thread_position_in_grid]]) {
    if (tid>=uint(k.count)) return;
    uint i=records[tid].index;
    int2 p(int(i%uint(k.width)),int(i/uint(k.width)));
    if (inWindow(p,k)) {
        ulong d=wordOffset(p,k.dstX,k.dstY,k.dstStride);
        for (int c=0;c<4;++c) dst[d+c]=records[tid].rgba[c];
    }
}
