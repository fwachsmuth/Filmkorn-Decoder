# GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
"""Configure an empty Resolve project from Workspace > Scripts."""
from contextlib import contextmanager
from pathlib import Path
import struct
import sys
import tempfile
import uuid

MODE = None
TRIMS = b""
EMPTY = bytes.fromhex("ea131608001001180120012801300148005001580160016800")
DUAL = "SDR + HDR"


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def targets(mode):
    require(mode in ("SDR", "HDR", DUAL), "Choose a Filmkorn output.")
    hdr = mode != "SDR"
    # Resolve resets dependent controls when the color science changes.
    return dict(colorScienceMode="davinciYRGBColorManagedv2",
                isAutoColorManage="0", rcmPresetMode="Custom",
                separateColorSpaceAndGamma="1",
                colorSpaceInput="Rec.709", colorSpaceInputGamma="Linear",
                colorSpaceTimeline="Rec.709", colorSpaceTimelineGamma="DaVinci Intermediate",
                timelineWorkingLuminanceMode="HDR 1000", timelineWorkingLuminance="1000",
                inputDRT="None", outputDRT="DaVinci",
                colorSpaceOutput="Rec.2020" if hdr else "Rec.709",
                colorSpaceOutputGamma="ST2084 1000 nit" if hdr else "Gamma 2.4",
                useInverseDRT="1", useColorSpaceAwareGradingTools="1",
                useCATransform="1", graphicsWhiteLevel="100", imageResizingGamma="Linear")


def changes(actual, expected):
    return [k for k in expected if actual.get(k) != expected[k]]


def apply(project, values):
    for key, value in values.items():
        if project.GetSetting().get(key) != value:
            require(project.SetSetting(key, value), f"Resolve could not set {key}.")


def trim_record(width, height):
    original = struct.pack(">IQ", 2028, 1520)
    require(TRIMS.count(original) == 2, "The two trim definitions are missing.")
    return TRIMS.replace(original, struct.pack(">IQ", width, height))


def unpack(raw):
    from compression import zstd
    marker = b"\x81\x28\xb5\x2f\xfd"
    require(raw.startswith(b"PresetType: ProjectSettingsPreset\n") and raw.count(marker) == 1,
            "Unrecognized Resolve preset.")
    pos = raw.index(marker)
    size, version, length = struct.unpack(">III", raw[pos-12:pos])
    require(version == 1 and size == length + 8 and pos + length <= len(raw),
            "Unexpected Resolve preset format.")
    return raw[:pos-12], zstd.decompress(raw[pos+1:pos+length]), raw[pos+length:]


def has_trims(data, record):
    # The two entries in Resolve's trim map can come back in either order.
    first = record.index(b"\x42\xfb\x01\x08\x02")
    second = record.index(b"\x42\xfe\x01\x08\x04")
    end = second + 257
    swapped = record[:first] + record[second:end] + record[first:second] + record[end:]
    return record in data or swapped in data


def add_trims(raw, record):
    from compression import zstd
    # Keep Resolve's complete export, including the camera and monitoring setup.
    header, data, tail = unpack(raw)
    require(data.count(EMPTY) == 1, "This project already has trims or uses a different preset format.")
    updated = data.replace(EMPTY, record)
    block = b"\x81" + zstd.compress(updated)
    result = header + struct.pack(">III", len(block) + 8, 1, len(block)) + block + tail
    require(unpack(result) == (header, updated, tail), "Cannot verify the new preset.")
    return result


@contextmanager
def temporary_preset(project, path=None):
    name = "Filmkorn " + uuid.uuid4().hex
    if path is None:
        ok = project.SaveCurrentProjectSettingsAsNewPreset(name)
    else:
        ok = project.ImportProjectSettingsPreset(str(path), name)
    require(ok, "Resolve could not create a temporary preset.")
    try:
        yield name
    finally:
        require(project.DeleteProjectSettingsPreset(name), f"Please delete the temporary preset {name}.")


def export(project, path):
    with temporary_preset(project) as name:
        require(project.ExportProjectSettingsPreset(name, str(path)), "Resolve could not export the settings.")
        return path.read_bytes()


def dual(project, settings, folder):
    record = trim_record(int(settings["timelineOutputResolutionWidth"]),
                         int(settings["timelineOutputResolutionHeight"]))
    raw = export(project, folder / "base.preset")
    if has_trims(unpack(raw)[1], record):
        return
    path = folder / "combined.preset"
    path.write_bytes(add_trims(raw, record))
    with temporary_preset(project, path) as name:
        require(project.SetProjectSettingsPreset(name), "Resolve could not load the two trim passes.")
    final = unpack(export(project, folder / "check.preset"))[1]
    require(has_trims(final, record), "Resolve did not keep both trim passes.")


def unexpected(actual, expected, combined):
    diff = changes(actual, expected)
    if combined:
        # Loading any preset can populate previously blank capture defaults.
        for key in ("videoCaptureCodec", "videoCaptureFormat", "hdrDolbyMasterDisplay"):
            if key in diff and expected[key] == "" and actual.get(key):
                diff.remove(key)
    return diff


def configure(app, mode):
    project = app.GetProjectManager().GetCurrentProject()
    require(project and not project.IsRenderingInProgress(), "Open a project that is not rendering.")
    require(project.GetTimelineCount() == 0, "Start with an empty project before creating a timeline.")
    if mode == DUAL:
        require("Studio" in app.GetProductName(), "SDR + HDR needs Resolve Studio. Choose SDR or HDR in Free.")
        require(app.GetVersion()[:2] == [21, 2], "The two trim passes require Resolve Studio 21.2.")
    before = project.GetSetting()
    values = targets(mode)
    require(before and values.keys() <= before.keys(), "This version of Resolve lacks a required color setting.")
    with temporary_preset(project) as original:
        if mode == DUAL:
            require(before["timelineOutputPixelAspectRatio"] == "square",
                    "The two trim passes require square output pixels.")
            with tempfile.TemporaryDirectory(prefix="Filmkorn-") as directory:
                backup = Path(directory) / "original.preset"
                require(project.ExportProjectSettingsPreset(original, str(backup)), "Cannot check existing trims.")
                data = unpack(backup.read_bytes())[1]
            record = trim_record(int(before["timelineOutputResolutionWidth"]),
                                 int(before["timelineOutputResolutionHeight"]))
            require(EMPTY in data or has_trims(data, record), "This project already has custom trims. Use a fresh project.")
        try:
            apply(project, values)
            if mode == DUAL:
                with tempfile.TemporaryDirectory(prefix="Filmkorn-") as directory:
                    dual(project, before, Path(directory))
            diff = unexpected(project.GetSetting(), {**before, **values}, mode == DUAL)
            require(not diff, "Unexpected settings after setup: " + ", ".join(diff))
        except Exception as error:
            restored = project.SetProjectSettingsPreset(original)
            if not restored or changes(project.GetSetting(), before):
                raise RuntimeError(f"{error} Check the project settings before saving. Restore was incomplete.") from error
            raise RuntimeError(f"{error} Resolve restored the previous settings.") from error
    return project.GetSetting()


def notify(message, failed):
    print(message.encode("ascii", "replace").decode())
    if sys.platform == "darwin":
        import subprocess
        subprocess.run(["/usr/bin/osascript", "-e", 'on run argv', "-e",
                        'display dialog (item 1 of argv) with title "Filmkorn Decoder" buttons {"OK"} default button 1',
                        "-e", "end run", "--", message])
    elif sys.platform == "win32":
        import ctypes
        ctypes.windll.user32.MessageBoxW(None, message, "Filmkorn Decoder", 0x10000 | (16 if failed else 64))


def main(app, mode):
    try:
        result = configure(app, mode)
    except Exception as error:
        notify(str(error), True)
        return
    info = (f"{mode} configured.\n\n"
            f"{result['timelineResolutionWidth']} × {result['timelineResolutionHeight']} at "
            f"{float(result['timelineFrameRate']):g} fps")
    if mode == DUAL:
        info += "\n\nOn the Color page, choose HDR 1000 or SDR Rec.709 under Trim."
    notify(info + "\n\nCheck your camera’s RAW settings before importing footage.", False)


if MODE:
    main(resolve, MODE)
