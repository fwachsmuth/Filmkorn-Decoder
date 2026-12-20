# GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
"""Build a standalone x64 MSI from a tested Windows build using Windows CPython 3.12."""
import argparse
import hashlib
from pathlib import Path
import sys
import tempfile
import uuid

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / "tools/resolve_setup"))
import installer_assets as setup
import offline_readme

VERSION = "14.0.3"
PRODUCT = "Filmkorn Decoder"
UPGRADE = "{4E7F4473-AF40-4AA2-93C8-1E7CDEABE62E}"
CUDA_LICENSE_SHA = "e2c71babfd18a8e69542dd7e9ca018f9caa438094001a58e6bc4d8c999bf0d07"
UTILITY = "Blackmagic Design/DaVinci Resolve/Fusion/Scripts/Utility"
ICON = "org.filmkorn.decoder.png"
BUNDLE = "FilmkornDecoder.ofx.bundle"
OFX_PATH = "OFX/Plugins/" + BUNDLE
GUIDES = "Filmkorn/Decoder"


def guid(key):
    return "{" + str(uuid.uuid5(uuid.UUID(UPGRADE), key)).upper() + "}"


def payload(cuda_license, bundle, module_sha):
    cuda = cuda_license.read_bytes()
    if hashlib.sha256(cuda).hexdigest() != CUDA_LICENSE_SHA:
        raise ValueError("Check the NVIDIA CUDA Toolkit 12.6 Update 3 license.")
    contents = bundle / "Contents"
    module = (contents / "Win64/FilmkornDecoder.ofx").read_bytes()
    if (hashlib.sha256(module).hexdigest() != module_sha or module[:2] != b"MZ" or
            module[int.from_bytes(module[60:64], "little"):][:6] != b"PE\0\0\x64\x86" or
            b"useAverageFrame" not in module or b"Filmkorn Decoder Trial" in module):
        raise ValueError("Check the tested x64 Decoder and its SHA-256.")
    icon = (contents / "Resources" / ICON).read_bytes()
    if icon != (REPO / "img/decoder-icon-sm.png").read_bytes():
        raise ValueError("Check the Decoder icon.")
    base = "CommonFiles64Folder/" + OFX_PATH + "/Contents/"
    files = {base + "Win64/FilmkornDecoder.ofx": module, base + "Resources/" + ICON: icon}
    resources = base + "Resources/"
    support = (contents / "Resources/OpenFX-Support-LICENSE.txt").read_bytes()
    if hashlib.sha256(support).hexdigest() != "1e52150d77eb6c335db92ea82cbd7dc8a837a1fd2f08f192b108d89251a8f147":
        raise ValueError("The OpenFX support license changed. Review the notices.")
    files[resources + "OpenFX-Support-LICENSE.txt"] = support
    files[resources + "CUDA-LICENSE.txt"] = cuda
    files[resources + "Khronos-LICENSE.txt"] = (setup.HERE / "notices/Khronos-LICENSE.txt").read_bytes()
    docs = "ProgramFiles64Folder/" + GUIDES + "/"
    for name, data in setup.notices().items():
        files[docs + name] = data
    files[docs + offline_readme.GUIDE] = offline_readme.render()
    for name, data in setup.exports().items():
        files[docs + "Deliver/" + name] = data
    scripts = "CommonAppDataFolder/" + UTILITY + "/"
    files[scripts + setup.PRESET_COMMAND + ".lua"] = (setup.HERE / "install_presets.lua").read_bytes()
    for edition in ("Free", "Studio"):
        for name, (data, _) in setup.project_presets(edition).items():
            filename = edition + " - " + name.replace(" • ", " - ") + ".preset"
            files[docs + "Project Settings/" + filename] = data
        for name, data in setup.color_scripts(edition).items():
            files[scripts + name] = data
    return files


def feature(name):
    if name.endswith(".preset"):
        return name.split(" - ", 1)[0]
    if name.startswith("Filmkorn Decoder - "):
        return "Studio" if name.endswith(".py") else "Free"
    return "Decoder"


def add_ui(db, m):
    icon = m.Binary(str(REPO / "tools/windows/Decoder.ico"))
    m.add_data(db, "Icon", [("Decoder.ico", icon)])
    m.add_data(db, "Binary", [("DecoderIcon", icon)])
    m.add_data(db, "Property", [("ARPPRODUCTICON", "Decoder.ico")])
    m.add_data(db, "TextStyle", [
        ("Normal", "Segoe UI", 9, None, 0), ("Title", "Segoe UI", 16, None, 1),
        ("Label", "Segoe UI", 9, 0x705D12, 1)])

    # Resolve language before showing the wizard. Silent installs skip the UI sequence.
    german = " OR ".join(f"UserLanguageID={code}" for code in (1031, 2055, 3079, 4103, 5127))
    strings = {}

    def local(en, de):
        key = (en, de)
        if key not in strings:
            name = "Caption" + str(len(strings))
            strings[key] = name
            m.add_data(db, "Property", [(name, en)])
            m.add_data(db, "CustomAction", [("Set" + name, 51, name, de)])
            m.add_data(db, "InstallUISequence", [("Set" + name, german, 100 + len(strings))])
        return "[" + strings[key] + "]"

    def page(name, heading, body, first="Finish", cancel="Finish", modal=True):
        dialog = m.Dialog(db, name, 50, 50, 390, 266, 3 if modal else 1,
                          PRODUCT, first or "Bar", first, cancel)
        dialog.control("Logo", "Icon", 18, 12, 36, 36, 0x700003, None, "DecoderIcon", None, None)
        dialog.text("Brand", 64, 13, 308, 14, 3, "{&Label}DaVinci Resolve    /    Windows x64")
        dialog.text("Heading", 63, 28, 312, 28, 3, "{&Title}" + heading)
        if body:
            dialog.text("Body", 20, 72, 350, 123, 3, body)
        dialog.line("Divider", 0, 225, 390, 1)
        return dialog

    def button(dialog, name, x, label, following, result="Return", shield=False):
        control = dialog.pushbutton(name, x, 235, 78, 20, 3 | (0x800000 if shield else 0),
                                    label, following)
        control.event("EndDialog", result, ordering=10)
        return control

    cancel = local("Cancel", "Abbrechen")
    welcome = page("Welcome", PRODUCT, None, "Next", "Cancel")
    for index, (en, de) in enumerate(zip(setup.INTRO["en"], setup.INTRO["de"], strict=True)):
        y = 60 + index * 41
        welcome.text("Label" + str(index), 20, y, 350, 13, 3, "{&Label}•  " + local(en[0], de[0]))
        welcome.text("Detail" + str(index), 29, y + 13, 340, 26, 3, local(en[1].lstrip(", "), de[1].lstrip(", ")))
    welcome.pushbutton("Next", 208, 235, 78, 20, 3, local("&Next", "&Weiter"), "Cancel").event("NewDialog", "Edition")
    button(welcome, "Cancel", 292, cancel, "Next", "Exit")
    choose = page("Edition", local("Choose your Resolve edition", "Welche Version nutzt du?"), local(
        "Save your project and close Resolve. Choose Free or Studio to install for all users. "
        "Free includes SDR and HDR. Studio adds SDR + HDR and needs Python. This installer is unsigned.",
        "Speichere dein Projekt und schließe Resolve. Wähle Free oder Studio für die Installation für alle Benutzer. "
        "Free enthält SDR und HDR. Studio bietet zusätzlich SDR + HDR und braucht Python. Diese MSI-Datei ist unsigniert."),
        "Free", "Cancel")
    for edition, x, following in [("Free", 124, "Studio"), ("Studio", 208, "Cancel")]:
        install = button(choose, edition, x, "&" + edition, following, shield=True)
        install.event("AddLocal", edition, ordering=1)
    button(choose, "Cancel", 292, cancel, "Free", "Exit")
    change = page("Change", local("Repair or remove Decoder", "Reparieren oder entfernen"), local(
        "Close DaVinci Resolve first. Repair restores the plug-in, scripts and offline guide. "
        "Remove uninstalls them for all users. Your projects, scans and saved corrections stay in place.",
        "Schließe zuerst DaVinci Resolve. Reparieren stellt das Plug-in, die Skripte und die Anleitung wieder her. "
        "Entfernen löscht sie für alle Benutzer. Deine Projekte, Scans und Korrekturen bleiben erhalten."), "Repair", "Cancel")
    repair = button(change, "Repair", 124, local("&Repair", "&Reparieren"), "Remove", shield=True)
    repair.event("ReinstallMode", "amus", ordering=1)
    repair.event("Reinstall", "ALL", ordering=2)
    remove = button(change, "Remove", 208, local("&Remove", "&Entfernen"), "Cancel", shield=True)
    remove.event("Remove", "ALL", ordering=1)
    remove.event("[Removing]", "1", ordering=2)
    button(change, "Cancel", 292, cancel, "Repair", "Exit")
    progress = page("Progress", local("Updating Filmkorn Decoder", "Filmkorn Decoder"),
                    local("Windows is applying your changes.", "Windows übernimmt die Änderungen."), None, None, False)
    bar = progress.control("Bar", "ProgressBar", 20, 110, 350, 12, 65537, None, None, None, None)
    bar.mapping("SetProgress", "Progress")
    for name, heading, body in [
        ("Complete", offline_readme.GUIDE, "[GuideFolder]" + offline_readme.GUIDE),
        ("Stopped", local("Setup was cancelled", "Installation abgebrochen"),
         local("Run setup again when you are ready.", "Du kannst die Installation später erneut starten.")),
        ("Failed", local("Setup could not finish", "Installation fehlgeschlagen"),
         local("Follow the instructions in the previous message, then run setup again.",
               "Folge den Hinweisen in der letzten Meldung und starte die Installation erneut."))]:
        dialog = page(name, heading, body)
        if name == "Complete":
            removed = 'Removing OR REMOVE="ALL"'
            for key, y, height, text in [
                    ("Heading", 28, 28, "{&Title}" + local("Decoder was removed", "Decoder wurde entfernt")),
                    ("Body", 72, 123, local("Your projects and saved corrections remain in place.",
                                             "Deine Projekte und Korrekturen bleiben erhalten."))]:
                m.Control(dialog, key).condition("Hide", removed)
                dialog.text(key + "Removed", 63, y, 312, height, 2, text).condition("Show", removed)
            guide = dialog.pushbutton("Open", 20, 111, 130, 21, 3,
                                      local("&Open Read Me.html", "Read Me.html &öffnen"), "Finish")
            guide.condition("Hide", removed)
            guide.event("DoAction", "OpenGuide", "NOT (" + removed + ")")
        button(dialog, "Finish", 292, local("&Finish", "&Fertig"), "Open" if name == "Complete" else "Finish")


def configure(db, m, scripts):
    m.add_data(db, "Property", [
        ("ALLUSERS", "1"), ("UpgradeCode", UPGRADE), ("DefaultUIFont", "Normal"),
        ("SecureCustomProperties", "FK_OLDER;FK_NEWER"),
        ("ARPCOMMENTS", "OpenFX plug-in for DaVinci Resolve with CPU, CUDA and OpenCL support."),
        ("MSIRESTARTMANAGERCONTROL", "DisableShutdown")])
    m.add_data(db, "Upgrade", [
        (UPGRADE, None, VERSION, None, 0, None, "FK_OLDER"),
        (UPGRADE, VERSION, None, None, 258, None, "FK_NEWER")])
    m.add_data(db, "AppSearch", [("ExistingBundle", "Manual"), ("ExistingDocs", "Docs")])
    m.add_data(db, "DrLocator", [
        ("Manual", None, "[CommonFiles64Folder]" + OFX_PATH.replace("/", "\\"), 0),
        ("Docs", None, "[ProgramFiles64Folder]" + GUIDES.replace("/", "\\"), 0)])
    m.add_data(db, "LaunchCondition", [
        ("VersionNT64", "Filmkorn Decoder requires 64-bit Windows."),
        ("Installed OR NOT FK_NEWER", "The same or a newer version of Filmkorn Decoder is already installed."),
        ("Installed OR FK_OLDER OR NOT ExistingBundle",
         "Close Resolve. Move the entire FilmkornDecoder.ofx.bundle folder from [CommonFiles64Folder]OFX\\Plugins "
         "to a backup folder outside the OFX folders. Then run setup again."),
        ("Installed OR FK_OLDER OR NOT ExistingDocs",
         "Move the existing [ProgramFiles64Folder]Filmkorn\\Decoder folder to a safe place and run setup again.")])
    # Resolve reads both Utility folders. Never take ownership of a manual script.
    machine = "[CommonAppDataFolder]" + UTILITY
    user = "[AppDataFolder]" + UTILITY.replace("/Fusion/", "/Support/Fusion/")
    for index, name in enumerate(scripts):
        local, shared, owned = (prefix + str(index) for prefix in ("UserMenu", "MachineMenu", "ManagedMenu"))
        for signature, folder in ((local, user), (shared, machine)):
            m.add_data(db, "Signature", [(signature, name, None, None, None, None, None, None, None)])
            m.add_data(db, "DrLocator", [(signature, None, folder.replace("/", "\\"), 0)])
            m.add_data(db, "AppSearch", [(signature, signature)])
        component = guid("CommonAppDataFolder/" + UTILITY + "/" + name)
        m.add_data(db, "CompLocator", [(owned, component, 1)])
        m.add_data(db, "AppSearch", [(owned, owned)])
        m.add_data(db, "LaunchCondition", [
            (f"Installed OR (NOT {local} AND (NOT {shared} OR (FK_OLDER AND {owned})))",
             f"Move {name} outside Resolve's Scripts folders first. Then run setup again.")])
    # Windows Installer can reorder ADDLOCAL between the wizard and the installer service.
    # Check the resolved feature states after CostFinalize for both interactive and silent setup.
    m.add_data(db, "CustomAction", [
        ("OpenGuide", 34 | 64 | 128, "GuideFolder", '"[WindowsFolder]explorer.exe" "[GuideFolder]Read Me.html"'),
        ("CheckEdition", 19, None,
         "Choose Free or Studio. For silent setup use ADDLOCAL=Decoder,Free or ADDLOCAL=Decoder,Studio.")])
    checks = [("FindRelatedProducts", None, 200), ("AppSearch", None, 400),
              ("LaunchConditions", None, 500), ("CostInitialize", None, 800),
              ("FileCost", None, 900), ("CostFinalize", None, 1000)]
    m.add_data(db, "InstallUISequence", checks + [
        ("Welcome", "NOT Installed", 1100), ("Change", "Installed AND NOT REMOVE AND NOT REINSTALL", 1110),
        ("Progress", None, 1200), ("ExecuteAction", None, 1300),
        ("Complete", None, -1), ("Stopped", None, -2), ("Failed", None, -3)])
    m.add_data(db, "InstallExecuteSequence", checks + [
        ("CheckEdition", "NOT Installed AND NOT ((&Decoder=3) AND ((&Free=3) XOR (&Studio=3)))", 1050),
        ("InstallValidate", None, 1400), ("InstallInitialize", None, 1500),
        ("RemoveExistingProducts", "FK_OLDER", 1510), ("ProcessComponents", None, 1600),
        ("UnpublishFeatures", None, 1800), ("RemoveFiles", None, 3500),
        ("RemoveFolders", None, 3600), ("InstallFiles", None, 4000), ("RegisterUser", None, 6000),
        ("RegisterProduct", None, 6100), ("PublishFeatures", None, 6300),
        ("PublishProduct", None, 6400), ("InstallFinalize", None, 6600)])
    m.add_data(db, "AdminExecuteSequence", [
        ("CostInitialize", None, 800), ("FileCost", None, 900), ("CostFinalize", None, 1000),
        ("InstallValidate", None, 1400), ("InstallInitialize", None, 1500),
        ("InstallAdminPackage", None, 3900), ("InstallFiles", None, 4000), ("InstallFinalize", None, 6600)])
    add_ui(db, m)


def write_msi(files, work):
    import msilib as m
    from msilib import schema
    if not m.AMD64:
        raise RuntimeError("Run the build with x64 CPython 3.12 on Windows.")
    package = work / "Decoder.msi"
    db = m.init_database(str(package), schema, PRODUCT, guid("product/" + VERSION), VERSION, "Filmkorn")
    configure(db, m, [Path(key).name for key in files if key.startswith("CommonAppDataFolder/")])
    m.add_data(db, "Directory", [
        ("TARGETDIR", None, "SourceDir"),
        ("CommonFiles64Folder", "TARGETDIR", "."), ("ProgramFiles64Folder", "TARGETDIR", "."),
        ("Ofx", "CommonFiles64Folder", "OFX"), ("Plugins", "Ofx", "Plugins"),
        ("Bundle", "Plugins", "FILMKO~1.BUN|" + BUNDLE),
        ("Contents", "Bundle", "Contents"), ("Resources", "Contents", "RESOUR~1|Resources"),
        ("Win64", "Contents", "Win64"), ("Company", "ProgramFiles64Folder", "Filmkorn"),
        ("GuideFolder", "Company", "Decoder"), ("Deliver", "GuideFolder", "Deliver"),
        ("ProjectSettings", "GuideFolder", "PROJEC~1|Project Settings"),
        ("CommonAppDataFolder", "TARGETDIR", "."),
        ("Blackmagic", "CommonAppDataFolder", "BLACKM~1|Blackmagic Design"),
        ("Resolve", "Blackmagic", "DAVINC~1|DaVinci Resolve"),
        ("Fusion", "Resolve", "Fusion"), ("Scripts", "Fusion", "Scripts"), ("Utility", "Scripts", "Utility")])
    m.Feature(db, "Decoder", PRODUCT, "Plug-in and offline guide", 0, attributes=16)
    for edition in ("Free", "Studio"):
        m.Feature(db, edition, edition, "Color Setup and project presets for Resolve " + edition, 0, level=2, attributes=16)
    cab = m.CAB("Decoder.cab")
    for index, (relative, data) in enumerate(files.items(), 1):
        path = work / Path(relative).name
        path.write_bytes(data)
        directory = Path(relative).parent.name
        if directory == "Decoder":
            directory = "GuideFolder"
        elif directory == "Project Settings":
            directory = "ProjectSettings"
        key = "File_" + m.make_id(path.name)
        component = "Comp_" + m.make_id(path.name)
        seq, _ = cab.append(str(path), path.name, key)
        short = f"FK{index:06d}" + path.suffix[:4].upper()
        m.add_data(db, "Component", [(component, guid(relative), directory, 256, None, key)])
        m.add_data(db, "FeatureComponents", [(feature(path.name), component)])
        m.add_data(db, "File", [(key, component, short + "|" + path.name, len(data), None, None, 512, seq)])
    cab.commit(db)
    return package


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cuda-license", type=Path, required=True)
    parser.add_argument("output", type=Path)
    parser.add_argument("--bundle", type=Path, required=True)
    parser.add_argument("--module-sha", required=True)
    args = parser.parse_args()
    files = payload(args.cuda_license, args.bundle, args.module_sha)
    with tempfile.TemporaryDirectory(dir=args.output.resolve().parent, ignore_cleanup_errors=True) as temp:
        data = write_msi(files, Path(temp)).read_bytes()
    with args.output.open("xb") as target:
        target.write(data)
    print(hashlib.sha256(data).hexdigest(), args.output)


if __name__ == "__main__":
    main()
