# GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
"""Put a stapled Filmkorn installer and its offline README side by side in Finder."""
import argparse
from pathlib import Path
import shutil
import subprocess
import tempfile

from ds_store import DSStore

from build_installer import DATA, PACKAGE, WORK, digest, finder_icon, offline_readme, require, run


def layout(folder):
    with DSStore.open(str(folder / ".DS_Store"), "w+") as store:
        store["."]["vSrn"] = ("long", 1)
        store["."]["vstl"] = ("type", "icnv")
        store["."]["bwsp"] = {
            "ShowStatusBar": False, "ShowToolbar": False, "ShowTabView": False,
            "ShowPathbar": False, "ShowSidebar": False, "ContainerShowSidebar": False,
            "WindowBounds": "{{260, 200}, {600, 300}}",
        }
        store["."]["icvp"] = {
            "viewOptionsVersion": 1, "arrangeBy": "none", "iconSize": 120.0,
            "gridSpacing": 54.0, "gridOffsetX": 0.0, "gridOffsetY": 0.0,
            "labelOnBottom": True, "showItemInfo": False, "showIconPreview": True,
            "textSize": 12.0, "backgroundType": 0, "scrollPositionX": 0.0, "scrollPositionY": 0.0,
            "backgroundColorRed": 1.0, "backgroundColorGreen": 1.0, "backgroundColorBlue": 1.0,
        }
        store["Read Me.html"]["Iloc"] = (150, 117)
        store[PACKAGE]["Iloc"] = (450, 117)


def build(package, identity):
    package = package.resolve()
    require(package.name == PACKAGE, PACKAGE)
    run("xcrun", "stapler", "validate", package)
    run("pkgutil", "--check-signature", package)
    work = Path(tempfile.mkdtemp(prefix="disk-", dir=WORK))
    print("Working folder", work, flush=True)
    expanded = work / "expanded"
    run("pkgutil", "--expand-full", package, expanded)
    guide = expanded / "presets.pkg/Payload" / DATA.name / "Read Me.html"
    require(guide.read_bytes() == offline_readme.render(), "Rebuild the package with the current README.")
    folder = work / "contents"
    folder.mkdir()
    for source in (guide, package):
        shutil.copyfile(source, folder / source.name)
        require(digest(source) == digest(folder / source.name), source.name)
    finder_icon(folder / PACKAGE)
    layout(folder)
    image = work / "Filmkorn Decoder.dmg"
    run("hdiutil", "create", "-volname", "Filmkorn Decoder", "-fs", "HFS+", "-format", "UDZO",
        "-srcfolder", folder, image)
    if identity:
        run("codesign", "--sign", identity, "--timestamp", "--identifier", "org.filmkorn.tools.disk", image)
        run("codesign", "--verify", "--strict", image)
    run("hdiutil", "verify", image)
    print(digest(image), image)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("package", type=Path)
    parser.add_argument("--application", help="Developer ID Application identity")
    args = parser.parse_args()
    build(args.package, args.application)
