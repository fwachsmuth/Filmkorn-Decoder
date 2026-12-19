# GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
"""Offline checks for the three Resolve menu scripts."""
import copy
from pathlib import Path
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools/resolve_setup"))
import build
import setup_color as setup


class Project:
    def __init__(self):
        self.settings = dict(setup.targets("SDR"), timelineResolutionWidth="2952",
                             timelineResolutionHeight="2016", timelineFrameRate=25.0,
                             timelinePlaybackFrameRate="25", imageRetimeInterpolation="frameBlend",
                             videoCaptureCodec="custom", colorScienceMode="davinciYRGB")
        self.presets = {"Existing": {}}
        self.timelines = 0
        self.fail = None
        self.side_effect = False

    def GetProjectManager(self): return self
    def GetCurrentProject(self): return self
    def GetProductName(self): return "DaVinci Resolve"
    def IsRenderingInProgress(self): return False
    def GetTimelineCount(self): return self.timelines
    def GetSetting(self): return self.settings.copy()

    def SetSetting(self, key, value):
        if key == self.fail:
            return False
        self.settings[key] = value
        if self.side_effect:
            self.settings["timelineFrameRate"] = 24.0
        return True

    def SaveCurrentProjectSettingsAsNewPreset(self, name):
        self.presets[name] = self.GetSetting()
        return True

    def SetProjectSettingsPreset(self, name):
        self.settings = self.presets[name].copy()
        return True

    def DeleteProjectSettingsPreset(self, name):
        return self.presets.pop(name) is not None


class ColorSetup(unittest.TestCase):
    def setUp(self):
        self.project = Project()
        self.before = self.project.GetSetting()
        self.inventory = copy.deepcopy(self.project.presets)

    def tearDown(self):
        self.assertEqual(self.project.presets, self.inventory)

    def test_sdr_and_hdr(self):
        for mode, space, gamma in [("HDR", "Rec.2020", "ST2084 1000 nit"), ("SDR", "Rec.709", "Gamma 2.4")]:
            result = setup.configure(self.project, mode)
            self.assertEqual(result["colorSpaceOutput"], space)
            self.assertEqual(result["colorSpaceOutputGamma"], gamma)
            self.assertEqual(result["colorSpaceInputGamma"], "Linear")
            self.assertEqual(result["colorSpaceTimelineGamma"], "DaVinci Intermediate")
            self.assertEqual(result["timelineResolutionWidth"], "2952")
            self.assertEqual(result["timelineFrameRate"], 25)
            self.assertEqual(setup.configure(self.project, mode), result)

    def test_failed_write(self):
        self.project.fail = "colorSpaceOutputGamma"
        with self.assertRaisesRegex(RuntimeError, "restored"):
            setup.configure(self.project, "HDR")
        self.assertEqual(self.project.settings, self.before)

    def test_unrelated_change(self):
        self.project.side_effect = True
        with self.assertRaisesRegex(RuntimeError, "timelineFrameRate"):
            setup.configure(self.project, "SDR")
        self.assertEqual(self.project.settings, self.before)

    def test_refuse_timeline_and_free_trims(self):
        with self.assertRaisesRegex(RuntimeError, "Studio"):
            setup.configure(self.project, setup.DUAL)
        self.project.timelines = 1
        with self.assertRaisesRegex(RuntimeError, "timeline"):
            setup.configure(self.project, "HDR")
        self.assertEqual(self.project.settings, self.before)

    def test_capture_settings(self):
        before = {"videoCaptureFormat": "", "videoCaptureCodec": "explicit"}
        after = {"videoCaptureFormat": "mov", "videoCaptureCodec": "changed"}
        self.assertEqual(setup.unexpected(after, before, True), ["videoCaptureCodec"])
        self.assertEqual(len(setup.unexpected(after, before, False)), 2)

    @unittest.skipIf(sys.version_info < (3, 14), "Building the menu scripts requires Python 3.14")
    def test_build_and_trim_roundtrip(self):
        with tempfile.TemporaryDirectory() as d:
            build.build(Path(d))
            files = sorted(Path(d).glob("*.py"))
            self.assertEqual(len(files), 3)
            for path in files:
                code = path.read_text(encoding="utf-8")
                compile(code, str(path), "exec")
                if "+ HDR" in path.name:
                    env = {}
                    exec(code.split("if MODE:")[0], env)
        reference = next((build.ASSETS / "Project Settings/Resolve Studio").glob("*24 fps 2K * SDR.preset"))
        record = env["trim_record"](2952, 2016)
        original = reference.read_bytes()
        updated = setup.add_trims(original, record)
        data = setup.unpack(updated)[1]
        self.assertEqual(setup.unpack(original)[1], data.replace(record, setup.EMPTY))
        self.assertTrue(setup.has_trims(data, record))
        self.assertEqual(record.count(setup.struct.pack(">IQ", 2952, 2016)), 2)
        with self.assertRaises(RuntimeError):
            setup.add_trims(updated, record)
        with self.assertRaises(RuntimeError):
            setup.add_trims(b"unknown", record)


if __name__ == "__main__":
    unittest.main()
