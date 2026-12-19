# GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
"""Build standalone color setup scripts for Studio and Free."""
import argparse
from hashlib import sha256
import json
from pathlib import Path
import struct
import shutil

HERE = Path(__file__).resolve().parent
ASSETS = HERE.parents[1] / "assets/resolve"


def definitions():
    try:
        from compression import zstd
    except ImportError:
        import zstandard as zstd
    manifest = json.loads((ASSETS / "presets.json").read_text(encoding="utf-8"))
    preset = next(p for p in manifest["presets"] if p["multiMaster"] and
                  p["fps"] == 24 and p["scan"] == "2K" and p["targetEdition"] == "Studio")
    raw = (ASSETS / preset["path"]).read_bytes()
    if sha256(raw).hexdigest() != preset["sha256"]:
        raise ValueError("Check the original Studio preset.")
    data = zstd.ZstdDecompressor().decompress(raw[raw.index(b"\x28\xb5\x2f\xfd"):])
    # Field 317 holds only the MultiMaster settings. This reference has two
    # named outputs, no extra node graphs and square pixels.
    tag = bytes.fromhex("ea139504080110001800200028003000")
    start = data.index(tag)
    record = data[start:start + 4 + 533]
    if (data.count(tag) != 1 or record.count(struct.pack(">IQ", 2028, 1520)) != 2 or
            not all(s in record for s in (b"HDR 1000", b"SDR Rec.709"))):
        raise ValueError("The reference trim definitions changed.")
    return record


def studio_scripts():
    source = (HERE / "setup_color.py").read_text(encoding="utf-8")
    record = definitions()
    for mode in ("SDR", "HDR", "SDR + HDR"):
        text = source.replace("MODE = None", f"MODE = {mode!r}")
        if mode.endswith("+ HDR"):
            text = text.replace('TRIMS = b""', f'TRIMS = bytes.fromhex("{record.hex()}")')
        yield f"Filmkorn Decoder - {mode}.py", text.encode("utf-8")


def free_scripts():
    from setup_color import targets
    source = (HERE / "setup_color.lua").read_text(encoding="utf-8")
    for mode in ("SDR", "HDR"):
        values = [f'        {{"{key}", "{value}"}},' for key, value in targets(mode).items()]
        text = source.replace("        -- COLOR SETTINGS", "\n".join(values))
        text = text.replace('local mode = "SDR"', f'local mode = "{mode}"')
        yield f"Filmkorn Decoder - {mode}.lua", text.encode("utf-8")


def write_scripts(dest, scripts):
    dest.mkdir(parents=True, exist_ok=True)
    for name, data in scripts:
        (dest / name).write_bytes(data)
        print(dest / name)


def build(dest):
    write_scripts(dest, studio_scripts())


def free(dest):
    write_scripts(dest, free_scripts())


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("destination", type=Path)
    dest = parser.parse_args().destination
    build(dest / "Studio/Utility")
    free(dest / "Free/Utility")
    shutil.copyfile(HERE / "Start here.txt", dest / "Start here.txt")
