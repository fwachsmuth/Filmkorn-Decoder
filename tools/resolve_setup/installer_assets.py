# GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
"""Prepare the shared Resolve menu commands and Deliver files for both installers."""
from hashlib import sha256
import json
from pathlib import Path
import build

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
ASSETS = REPO / "assets/resolve"
PRESET_COMMAND = "Install Filmkorn Presets"
NAMES = ("Filmkorn SDR", "Filmkorn HDR", "Filmkorn SDR Master", "Filmkorn HDR Master")


def project_presets(edition):
    modes = {"Studio": ("SDR", "SDR + HDR"), "Free": ("SDR", "HDR")}[edition]
    directory = "Resolve Studio" if edition == "Studio" else "Resolve (Free)"
    sizes = {f"Filmkorn-Scan • {fps} fps {size} • {mode}":
             (4056, 3040) if edition == "Studio" and size == "4K" else (2028, 1520)
             for fps in (18, 24) for size in ("2K", "4K") for mode in modes}
    rows = json.loads((ASSETS / "presets.json").read_text(encoding="utf-8"))["presets"]
    records = {}
    for row in rows:
        if row["targetEdition"] != edition:
            continue
        name = row["name"]
        if name in records or sizes.get(name) != (row["width"], row["height"]):
            raise ValueError(f"Check the {edition} preset name and dimensions for {name}.")
        relative = Path("Project Settings") / directory / (name + ".preset")
        path = ASSETS / relative
        if row["path"] != relative.as_posix() or path.is_symlink():
            raise ValueError(f"Check the preset path for {name}.")
        data = path.read_bytes()
        if sha256(data).hexdigest() != row["sha256"] or name.encode("utf-16-be") not in data:
            raise ValueError(f"Check the original project preset for {name}.")
        records[name] = (data, (*sizes[name], row["sha256"]))
    if records.keys() != sizes.keys():
        raise ValueError(f"Expected eight {edition} project presets.")
    return records


def notices():
    files = {name: (REPO / name).read_bytes() for name in ("NOTICE", "LICENSE.md", "LICENSE.permissions.md")}
    for name in ("Boost-LICENSE.txt", "OpenFX-Headers.txt"):
        files[name] = (HERE / "notices" / name).read_bytes()
    return files


def color_scripts(edition):
    if edition == "Studio":
        return dict(build.studio_scripts())
    if edition == "Free":
        return dict(build.free_scripts())
    raise ValueError("Choose Studio or Free.")


def exports():
    manifest = json.loads((ASSETS / "deliver-presets.json").read_text(encoding="utf-8"))
    rows = manifest["presets"]
    if (len(rows) != 4 or {r["name"] for r in rows} != set(NAMES) or
            manifest["settings"]["renderMode"] != "Single Clip"):
        raise ValueError("Expected the four single-clip Filmkorn exports.")
    files = {}
    for item in rows:
        path = ASSETS / "Deliver" / (item["name"] + ".xml")
        if item["path"] != "Deliver/" + path.name or path.is_symlink():
            raise ValueError(f"Unexpected export path for {item['name']}.")
        data = path.read_bytes()
        if sha256(data).hexdigest() != item["sha256"]:
            raise ValueError(f"Check the original {path.name}.")
        files[path.name] = data
    return files


INTRO = {
    "en": (
        ("Filmkorn Decoder", ", the ofx Plugin to convert negatives to perfect positives, including flat field correction"),
        ("Project Presets", " for 18 and 24 fps, 2K and 4K, SDR and HDR"),
        ("Automatic Color Management", " Setup for your custom Projects"),
        ("Export Presets", " optimized for SDR and HDR archiving and sharing"),
    ),
    "de": (
        ("Filmkorn Decoder", ", das OFX-Plug-in für perfekte Positive aus deinen Negativen, inklusive Flatfield-Korrektur"),
        ("Projektvorgaben", " für 18 und 24 Bilder pro Sekunde, 2K und 4K, SDR und HDR"),
        ("Automatisches Farbmanagement", " für deine eigenen Projekte"),
        ("Exportvorgaben", " zum Archivieren und Teilen deiner Filme in SDR und HDR"),
    ),
}
