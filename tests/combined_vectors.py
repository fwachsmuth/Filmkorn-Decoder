# GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
"""Independent v1 profile bytes, RGBB interpolation and film-density vectors."""
import hashlib
import math
from pathlib import Path
import struct
import subprocess
import sys
import tempfile


def f(x):
    return struct.unpack("<f", struct.pack("<f", x))[0]


def cell(x, y):
    # Reciprocal gains have mean one over this full capture.
    q = (.75 if x < 128 else 1.25, 1.5 if y < 96 else .5,
         .875 if (x < 128) == (y < 96) else 1.125)
    return [f(1/v) for v in q] + [f(3/sum(q))]


def profile():
    header = """algorithm phase2-area512-median7-gauss2-radius6-grid256
layout top-left-square-unit RGBB-f32le
name "Independent asymmetric field"
acquisition "fixture A"
clipping_evidence "synthetic unclipped"
geometry 2028 1520
region 0 0 2028 1520
decoded_source "Filmkorn Technical RGB v1 / Resolve linear Rec.709 / As Shot / +1 EV"
scanner_setup "test"
channel_basis "scanner RGB"
units "normalized scanner signal"
gain_exposure "test"
black upstream 0 0 0
scale 0.2318539172410965
inverse identity
grid 256 192
valid 0 0 1 1
full_mean 1 1 1
grid_mean 1 1 1
clipped_fraction 0
payload
"""
    data = header.encode() + b"".join(struct.pack("<4f", *cell(x,y))
                                     for y in range(192) for x in range(256))
    return b"CINEPRINT_FLAT 1\n" + hashlib.sha256(data).hexdigest().encode() + b"\n" + data


def gains(cx, cy, mode):
    x = max(0, min(255, cx*256/2028-.5))
    y = max(0, min(191, cy*192/1520-.5))
    i, j = int(x), int(y)
    u, v = x-i, y-j
    result = []
    for c in range(3):
        h = sum(wx*wy*cell(min(i+dx,255),min(j+dy,191))[3 if mode==2 else c]
                for dx,wx in enumerate((1-u,u)) for dy,wy in enumerate((1-v,v)))
        result.append(h if mode else 1.)
    return result


def di(x):
    return f(x*10.44426855 if x <= .00262409 else (math.log2(x+.0075)+7)*.07329248)


def write_vectors(path):
    base = [.125, .25, .375]
    with path.open("w") as out:
        for mode in (0,1,2):
            for invert in (0,1):
                for photographic in (0,1):
                    for toe in (0,1):
                        for mono in (0,1):
                            for encoded in (0,1):
                                for x,y in [(100,170),(1013,759),(1015,758),(1620,1290)]:
                                    for raw in [[.1,1.9,.05],[-.1,-.02,.04],[.003,.0001,.0005]]:
                                        raw = list(map(f,raw))
                                        g = gains(x+.5,y+.5,mode)
                                        signal = [f(f(d*f(.2318539172410965))*h) for d,h in zip(raw,g)]
                                        expected = signal if mode or invert else raw
                                        error = False
                                        if invert:
                                            limits = [f(f(1/3839)*h) for h in g]
                                            j = [max(i,l) if photographic else i for i,l in zip(signal,limits)]
                                            active = [0,2] if mono else [0,1,2]
                                            error = any(j[c] <= 0 for c in active)
                                            if not error:
                                                if mono:
                                                    ratio = ((base[0]/j[0])*(base[2]/j[2])**3)**.25
                                                    expected = [f(.125*(ratio**(1/f(.8))-toe))]*3
                                                else:
                                                    expected = [f(.125*((b/v)**(1/f(gamma))-toe))
                                                                for b,v,gamma in zip(base,j,[.6,.8,1.1])]
                                                if encoded:
                                                    expected = list(map(di,expected))
                                        print(mode,invert,photographic,toe,mono,encoded,x,y,*raw,
                                              int(error),*expected,file=out)


def envelope(payload):
    return b"FILMKORN_DECODER 1\n" + hashlib.sha256(payload).hexdigest().encode() + b"\n" + payload


def measured_record(flat, width=2028, patch_edges=(100,170,102,171), roll="roll A"):
    def blob(data):
        if isinstance(data, str):
            data = data.encode()
        return struct.pack("<I", len(data)) + data

    geometry = struct.pack("<2I", 2028, 1520)
    recipe = (geometry + bytes([1]) + blob("roll A")
              + blob("Filmkorn Technical RGB v1 / Resolve linear Rec.709 / As Shot / +1 EV")
              + blob("test") + blob("scanner RGB") + blob("normalized scanner signal") + blob("test")
              + struct.pack("<B4fB", 1, 0, 0, 0, .2318539172410965, 0))
    flat_id = flat.split(b"\n", 2)[1]
    dependency = hashlib.sha256(recipe + bytes([1]) + blob(flat_id)).hexdigest()
    curves = struct.pack("<9f", .6,.125,0, .8,.125,0, 1.1,.125,0)
    settings = (bytes([1]) + recipe.replace(blob("roll A"),blob(roll),1) + bytes([1,1,1]) + struct.pack("<4I",93,160,1699,1400)
                + bytes([0,1,0]) + curves + bytes([0]) + struct.pack("<3f",1,0,3))
    def corrected(v, factor):
        return f(f(v*f(.2318539172410965))*f(factor))
    patch = struct.pack("<3f", (corrected(.25,4/3)+corrected(.5,4/3))/2,
                        corrected(.5,2/3), corrected(.75,8/7))
    return envelope(settings + bytes([1]) + blob(flat) + bytes([1]) + struct.pack("<2I",width,1520) + patch
                    + blob(dependency) + bytes([1]) + struct.pack("<4Id",*patch_edges,23)
                    + blob("unexposed patch"))


def main():
    with tempfile.TemporaryDirectory() as d:
        d = Path(d)
        flat = profile()
        (d/"flat.cpf").write_bytes(flat)
        (d/"measured.bin").write_bytes(measured_record(flat))
        (d/"false-geometry.bin").write_bytes(measured_record(flat,width=2027))
        (d/"oversized-patch.bin").write_bytes(measured_record(flat,patch_edges=(0,0,513,512)))
        (d/"limit-patch.bin").write_bytes(measured_record(flat,patch_edges=(0,0,1024,256)))
        (d/"stale-large.bin").write_bytes(measured_record(flat,patch_edges=(0,0,513,512),roll="roll B"))
        (d/"stale-geometry.bin").write_bytes(measured_record(flat,width=2027,roll="roll B"))
        write_vectors(d/"vectors")
        # Independent record for the default (unconfigured/bypassed) node.
        body = (bytes(7) + struct.pack("<9f", *([.6,1,0]*3)) + bytes(1)
                + struct.pack("<3f",1,1,1) + bytes(2))
        (d/"empty.bin").write_bytes(envelope(body))
        for name, payload in {"flag": bytes([2])+body[1:], "mode": body[:1]+bytes([255])+body[2:],
                              "trailing": body+b"x", "length": body[:-2]+bytes([1])+bytes([255])*4}.items():
            (d/(name+".bin")).write_bytes(envelope(payload))
        subprocess.run([sys.argv[1],str(d)], check=True)


if __name__ == "__main__":
    main()
