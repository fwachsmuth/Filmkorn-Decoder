# GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
"""Generate small local Resolve inputs. Python 3 and FFmpeg with float EXR support."""
import argparse
import csv
from array import array
from pathlib import Path
import struct
import subprocess
import sys

W, H = 512, 256
BLACK, WHITE = 256, 4352
PATCHES = (
    ((0, 0, 0), (1/16,)*3, (1/8,)*3, (1/4,)*3),
    ((1/4, 0, 0), (0, 1/4, 0), (0, 0, 1/4), (1/8, 1/4, 1/16)),
    ((-1/8, 1/2, 2), (1, 1, 1), (2, 1/4, 1/2), (1/1024,)*3),
)


def rgb(x, y):
    """Integer indices from the top left of the file."""
    if y < 192:
        return PATCHES[y // 64][x // 128]
    return (x/512, y/256, (x % 8)/8)


def little_bytes(values):
    if sys.byteorder != "little":
        values.byteswap()
    return values.tobytes()


def ffmpeg(args, data=None):
    return subprocess.run(["ffmpeg", "-v", "error", "-nostdin", *args],
                          input=data, stdout=subprocess.PIPE, check=True).stdout


def write_exr(folder):
    planes = [array("f") for _ in range(4)]
    for y in range(H):
        for x in range(W):
            r, g, b = rgb(x, y)
            for plane, value in zip(planes, (g, b, r, 1.0)):
                plane.append(value)
    pixels = b"".join(little_bytes(plane) for plane in planes)
    path = folder / "signal.exr"
    ffmpeg(["-f", "rawvideo", "-pix_fmt", "gbrapf32le", "-s", f"{W}x{H}",
            "-i", "pipe:0", "-frames:v", "1", "-c:v", "exr", "-format", "float",
            "-compression", "zip1", "-update", "1", "-y", str(path)], pixels)
    decoded = ffmpeg(["-i", str(path), "-pix_fmt", "gbrapf32le", "-f", "rawvideo", "pipe:1"])
    if pixels != decoded:
        raise ValueError("EXR float32 readback differs from source planes")


def sensor_code(value, exposure):
    return max(0, min(WHITE, round(BLACK + exposure * (WHITE - BLACK) * value)))


def write_dng(folder, frame, exposure, *, rec709_matrix=False):
    """Single-strip, little-endian 16-bit RGGB DNG. No preview or opcodes."""
    mosaic = array("H")
    for y in range(H):
        for x in range(W):
            channel = (x % 2) + (y % 2)
            mosaic.append(sensor_code(rgb(x, y)[channel], exposure))
    raw = little_bytes(mosaic)
    # TIFF field types BYTE, ASCII, SHORT, LONG, RATIONAL and SRATIONAL.
    types = {1: "B", 2: "c", 3: "H", 4: "I", 5: "II", 10: "ii"}
    tags = {}

    def field(tag, kind, *items):
        fmt = types[kind]
        tags[tag] = (kind, len(items)//len(fmt), struct.pack("<" + fmt*(len(items)//len(fmt)), *items))

    field(254, 4, 0)
    field(256, 4, W)
    field(257, 4, H)
    field(258, 3, 16)
    field(259, 3, 1)
    field(262, 3, 32803)  # CFA
    field(273, 4, 8)      # image begins immediately after the TIFF header
    field(274, 3, 1)
    field(277, 3, 1)
    field(278, 4, H)
    field(279, 4, len(raw))
    field(33421, 3, 2, 2)
    field(33422, 1, 0, 1, 1, 2)
    field(50706, 1, 1, 2, 0, 0)
    field(50707, 1, 1, 1, 0, 0)
    model = b"CinePrint synthetic CFA\0"
    tags[50708] = (2, len(model), model)
    field(50710, 1, 0, 1, 2)
    field(50711, 3, 1)
    field(50714, 5, BLACK, 1)
    field(50717, 4, WHITE)
    # Defined synthetic XYZ-to-camera matrix, unrelated to a physical scanner.
    if rec709_matrix:
        # XYZ D65 to linear BT.709 RGB, stored as nine signed rationals.
        numerators = (3240970, -1537383, -498611, -969244, 1875968, 41555,
                      55630, -203977, 1056972)
        field(50721, 10, *(v for n in numerators for v in (n, 1000000)))
    else:
        field(50721, 10, 3, 1, -3, 2, -1, 2, -1, 1, 2, 1, 0, 1, 0, 1, -1, 4, 5, 4)
    field(50728, 5, 1, 1, 1, 1, 1, 1)
    field(50778, 3, 21)  # D65
    ifd = 8 + len(raw)
    extras_start = ifd + 2 + 12*len(tags) + 4
    entries, extras = bytearray(), bytearray()
    for tag, (kind, count, value) in sorted(tags.items()):
        entries.extend(struct.pack("<HHI", tag, kind, count))
        if len(value) <= 4:
            entries.extend(value.ljust(4, b"\0"))
        else:
            entries.extend(struct.pack("<I", extras_start + len(extras)))
            extras.extend(value)
            if len(extras) % 2:
                extras.append(0)
    path = folder / f"chart_{frame:04d}.dng"
    path.write_bytes(b"II" + struct.pack("<HI", 42, ifd) + raw +
                     struct.pack("<H", len(tags)) + entries + bytes(4) + extras)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    parser.add_argument("--rec709-variant", action="store_true",
                        help="Generate only the ColorMatrix1 control in a separate sequence")
    args = parser.parse_args()
    folder = args.directory
    if args.rec709_variant:
        sequence = folder / "synthetic-raw-rec709"
        sequence.mkdir(parents=True, exist_ok=True)
        for frame, exposure in enumerate((1, 2)):
            write_dng(sequence, frame, exposure, rec709_matrix=True)
        print("Wrote Rec.709 matrix control to", sequence)
        return
    sequence = folder / "synthetic-raw"
    sequence.mkdir(parents=True, exist_ok=True)
    write_exr(folder)
    for frame, exposure in enumerate((1, 2)):
        write_dng(sequence, frame, exposure)
    with (folder / "expected.csv").open("w", newline="") as stream:
        writer = csv.writer(stream)
        writer.writerow(["x_file", "y_file_top", "R_exr", "G_exr", "B_exr", "A_exr",
                         "codes_1x_RGB", "codes_2x_RGB"])
        for y in (32, 96, 160, 224):
            for x in (64, 192, 320, 448):
                color = rgb(x, y)
                codes = [" ".join(str(sensor_code(v, e)) for v in color) for e in (1, 2)]
                writer.writerow([x, y, *color, 1, *codes])
    print("EXR round-trip verified. Wrote float chart, two CFA frames and expected.csv to", folder)


if __name__ == "__main__":
    main()
