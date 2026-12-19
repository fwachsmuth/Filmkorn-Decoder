# GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
"""Produce independently defined float32 calibration and holdout fields."""
import argparse
from array import array
from pathlib import Path

from make_host_fixtures import ffmpeg, little_bytes

W, H = 512, 256
REGION = (16, 16, 496, 240)


def field(x, y):
    u = (x + .5) / W - .5
    v = (y + .5) / H - .5
    return (.8 * (1 + .35*u + .24*v),
            .7 * (1 - .3*u + .25*v),
            .6 * (1 + .1*u - .4*v))


def config_text():
    return """name "Synthetic asymmetric field"
acquisition "Analytic uniform reference with holder; independently evaluated holdout field"
clipping_evidence "Synthetic linear values with explicitly clear sensor channel mask"
geometry 512 256
region 16 16 496 240
decoded_source "Unmanaged float EXR at native raster"
scanner_setup "Synthetic asymmetric field v1"
channel_basis "Synthetic linear scanner RGB"
units "unit signal range"
gain_exposure "fixed synthetic exposure"
black upstream 0 0 0
scale 1
inverse identity
"""


def write_inputs(folder, exr=False):
    folder.mkdir(parents=True, exist_ok=True)
    (folder / "synthetic.conf").write_text(config_text())
    reference = [array("f") for _ in range(3)]
    holdout = [array("f") for _ in range(3)]
    mask = bytearray()
    for y in range(H):
        for x in range(W):
            rgb = field(x, y)
            inside = REGION[0] <= x < REGION[2] and REGION[1] <= y < REGION[3]
            mask.append(0 if inside else 7)
            for c, (value, factor) in enumerate(zip(rgb, (-.25, .75, 2.5))):
                reference[c].append(value if inside else 1.0)
                holdout[c].append(factor * value)
    for frame, (name, planes) in enumerate((("reference", reference), ("holdout", holdout))):
        gbr = b"".join(little_bytes(planes[c]) for c in (1, 2, 0))
        (folder / f"{name}.gbrpf32le").write_bytes(gbr)
        if exr:
            sequence = folder / "sequence"
            sequence.mkdir(exist_ok=True)
            file = sequence / f"field_{frame:04}.exr"
            ffmpeg(["-f", "rawvideo", "-pix_fmt", "gbrpf32le", "-s", f"{W}x{H}",
                    "-i", "pipe:0", "-frames:v", "1", "-c:v", "exr", "-format", "float",
                    "-compression", "zip1", "-update", "1", "-y", str(file)], gbr)
            readback = ffmpeg(["-i", str(file), "-frames:v", "1", "-pix_fmt", "gbrpf32le",
                               "-f", "rawvideo", "pipe:1"])
            if readback != gbr:
                raise ValueError(f"{file.name} differs from analytical float32 input")
    (folder / "reference.mask").write_bytes(mask)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    parser.add_argument("--exr", action="store_true")
    args = parser.parse_args()
    write_inputs(args.directory, args.exr)
