# GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
"""Build the Apple silicon package locally. Installation and notarization are separate."""
import argparse
from hashlib import sha256
from pathlib import Path
import plistlib
import re
import shutil
import subprocess
import sys
import tempfile
import xml.etree.ElementTree as ET

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
sys.path.insert(0, str(REPO / "tools/resolve_setup"))
import installer_assets as setup
import offline_readme
WORK = REPO / "build/mac-beta"
OFX = Path("Library/OFX/Plugins/FilmkornDecoder.ofx.bundle")
ICON = "Contents/Resources/org.filmkorn.decoder.png"
DATA = Path("Library/Application Support/Filmkorn/Tools")
UTILITY = Path("Library/Application Support/Blackmagic Design/DaVinci Resolve/Fusion/Scripts/Utility") / (setup.PRESET_COMMAND + ".py")
PACKAGE = "Filmkorn Decoder Installer.pkg"
VERSION = "1.0.8"
LOCATIONS = {"decoder": OFX.parent, "presets": DATA.parent, "utility": UTILITY.parent}


def run(*args):
    subprocess.run(args, check=True)


def require(ok, message):
    if not ok:
        raise ValueError(message)


def digest(path):
    return sha256(path.read_bytes()).hexdigest()


def stage_presets(root):
    folder = root / DATA / "Project Settings"
    folder.mkdir(parents=True)
    records = {}
    for name, (data, record) in setup.project_presets("Studio").items():
        (folder / (name + ".preset")).write_bytes(data)
        records[name] = record
    script = (HERE / "install_presets.py").read_text(encoding="utf-8")
    require(script.count("PRESETS = {}") == 1, "Missing preset list in the script template.")
    target = root / UTILITY
    target.parent.mkdir(parents=True)
    script = script.replace("PRESETS = {}", "PRESETS = " + repr(records))
    require(script.count("EXPORTS = ()") == 1, "Missing export list in the script template.")
    target.write_text(script.replace("EXPORTS = ()", "EXPORTS = " + repr(setup.NAMES)), encoding="utf-8")
    compile(target.read_bytes(), str(target), "exec")
    for name, data in setup.color_scripts("Studio").items():
        compile(data, name, "exec")
        (target.parent / name).write_bytes(data)
    deliver = root / DATA / "Deliver"
    deliver.mkdir()
    for name, data in setup.exports().items():
        (deliver / name).write_bytes(data)
    for name, data in setup.notices().items():
        (root / DATA / name).write_bytes(data)
    (root / DATA / offline_readme.GUIDE).write_bytes(offline_readme.render())


def bundle(root, relative, identifier, binary, identity):
    path = root / relative
    info = plistlib.loads((path / "Contents/Info.plist").read_bytes())
    require(info["CFBundleIdentifier"] == identifier and info["CFBundleExecutable"] == binary, identifier)
    exe = path / "Contents/MacOS" / binary
    require(subprocess.check_output(["lipo", "-archs", exe], text=True).strip() == "arm64", binary)
    version = subprocess.check_output(["xcrun", "vtool", "-show-build", exe], text=True)
    require(re.search(r"\bminos 14\.0\b", version), version)
    run("codesign", "--verify", "--strict", path)
    run("codesign", "--force", "--options", "runtime", "--timestamp" if identity else "--timestamp=none",
        "--sign", identity or "-", path)
    run("codesign", "--verify", "--strict", path)


def installer_resources(resources):
    icon = REPO / "img/decoder-icon-sm.png"
    resources.mkdir()
    run("sips", "-Z", "92", "-s", "dpiHeight", "72", "-s", "dpiWidth", "72",
        icon, "--out", resources / "Decoder.png")
    guide = Path("/") / DATA / offline_readme.GUIDE
    for lang, items in setup.INTRO.items():
        folder = resources / (lang + ".lproj")
        folder.mkdir()
        de = lang == "de"
        for name in ("Welcome.html", "Finish.html"):
            template = (HERE / "resources" / name).read_text(encoding="utf-8")
            page = template.format(
                lang=lang, path=guide, url=guide.as_uri() + "#" + lang,
                platform=("Für DaVinci Resolve auf Macs mit Apple-Chip ab macOS 14." if de else
                          "For DaVinci Resolve on Apple silicon, macOS 14 or later."),
                bullets="\n".join(f"<li><b>{label}</b>{text}</li>" for label, text in items),
                open_guide="Read Me.html öffnen" if de else "Open Read Me.html")
            (folder / name).write_text(page, encoding="utf-8")


def finder_icon(package):
    # Finder stores the icon separately from the signed package bytes.
    run("swift", "-e", """
        import AppKit
        let image = NSImage(contentsOfFile: CommandLine.arguments[1])!
        if !NSWorkspace.shared.setIcon(image, forFile: CommandLine.arguments[2], options: []) {
            exit(1)
        }
    """, REPO / "img/decoder-icon-sm.png", package)


def build(args):
    signed = bool(args.application)
    WORK.mkdir(exist_ok=True, parents=True)
    work = Path(tempfile.mkdtemp(prefix="signed-" if signed else "local-", dir=WORK))
    print("Working folder", work, flush=True)
    root = work / "root"
    stage_presets(root)
    source = args.metal / "ofx" / OFX.name
    require(not source.is_symlink() and not any(p.is_symlink() for p in source.rglob("*")), str(source))
    contents = {
        "Contents/Info.plist", "Contents/MacOS/FilmkornDecoder.ofx",
        "Contents/Resources/OpenFX-Support-LICENSE.txt", "Contents/_CodeSignature/CodeResources"
    }
    require(digest(source / ICON) == digest(REPO / "img/decoder-icon-sm.png"), "Check the Decoder icon.")
    contents.add(ICON)
    require(b"useAverageFrame" in (source / "Contents/MacOS/FilmkornDecoder.ofx").read_bytes(),
            "Build the current Decoder with the new Roll setup controls.")
    require({str(p.relative_to(source)) for p in source.rglob("*") if p.is_file()} == contents,
            "Build the combined plug-in in a clean directory.")
    shutil.copytree(source, root / OFX, copy_function=shutil.copy)
    for path in root.rglob("*"):
        path.chmod(0o755 if path.is_dir() or path.parent.name == "MacOS" else 0o644)
    bundle(root, OFX, "org.filmkorn.decoder", "FilmkornDecoder.ofx", args.application)

    # Keep shared system and Resolve directories out of the component payloads.
    for key, location in LOCATIONS.items():
        flags = []
        if key == "decoder":
            plist = work / (key + ".plist")
            run("pkgbuild", "--analyze", "--root", root / location, plist)
            bundles = plistlib.loads(plist.read_bytes())
            require([b["RootRelativeBundlePath"] for b in bundles] == [OFX.name], str(bundles))
            bundles[0].update(BundleIsRelocatable=False, BundleIsVersionChecked=True,
                              BundleHasStrictIdentifier=True, BundleOverwriteAction="upgrade")
            plist.write_bytes(plistlib.dumps(bundles))
            flags = ["--component-plist", plist]
        run("pkgbuild", "--root", root / location, "--identifier", "org.filmkorn.tools." + key,
            "--version", VERSION, "--install-location", "/" + str(location),
            "--ownership", "recommended", *flags, work / (key + ".pkg"))
    sign = ["--sign", args.installer, "--timestamp"] if signed else []
    output = work / PACKAGE
    resources = work / "resources"
    installer_resources(resources)
    run("productbuild", "--distribution", HERE / "Distribution.xml", "--resources", resources,
        "--package-path", work, *sign, output)
    finder_icon(output)
    verify(work, signed)


def verify(work, signed):
    root = work / "root"
    output = work / PACKAGE
    check = work
    if (work / "expanded").exists() or (work / "verified").exists():
        check = Path(tempfile.mkdtemp(prefix="check-", dir=work))
    expanded = check / "expanded"
    run("pkgutil", "--expand-full", output, expanded)
    dist = ET.parse(expanded / "Distribution")
    require(dist.find("options").get("hostArchitectures") == "arm64", "Expected Apple silicon only.")
    require(dist.find("volume-check/allowed-os-versions/os-version").get("min") == "14.0", "Check OS target.")
    require({ref.get("id") for ref in dist.findall("choice/pkg-ref")} ==
            {"org.filmkorn.tools." + key for key in LOCATIONS}, "Incomplete component selection.")

    def files(directory):
        return {str(p.relative_to(directory)): (digest(p), p.stat().st_mode & 0o777)
                for p in directory.rglob("*") if p.is_file() and p.name != ".DS_Store"}

    require(files(work / "resources") == files(expanded / "Resources"), "Check the localized installer screens.")
    reconstructed = check / "verified"
    for key, location in LOCATIONS.items():
        component = expanded / (key + ".pkg")
        info = ET.parse(component / "PackageInfo").getroot()
        require(info.get("install-location") == "/" + str(location), key)
        shutil.copytree(component / "Payload", reconstructed / location)
    require(len(files(root)) == 27 and files(root) == files(reconstructed), "Installed payload differs from staging.")
    require(dist.find("readme") is None, "Keep the Read Me outside the installer screens.")
    require((reconstructed / DATA / offline_readme.GUIDE).read_bytes() == offline_readme.render(),
            "Check the offline guide.")
    run("codesign", "--verify", "--strict", reconstructed / OFX)
    if signed:
        run("pkgutil", "--check-signature", output)
    print("Verified", len(files(reconstructed)), "payload files")
    print(digest(output), output)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--metal", type=Path, required=True)
    parser.add_argument("--application", help="Developer ID Application identity")
    parser.add_argument("--installer", help="Developer ID Installer identity")
    args = parser.parse_args()
    if bool(args.application) != bool(args.installer):
        parser.error("Provide both Developer ID identities or neither.")
    build(args)
