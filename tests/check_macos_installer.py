# GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
"""Check an expanded Filmkorn Decoder package without running Installer or Resolve."""
import hashlib
from pathlib import Path
import json
import shutil
import sys
import tempfile
import types
import unittest
from unittest.mock import patch


ROOT = Path(sys.argv.pop(1)).resolve()
DATA = ROOT / "Library/Application Support/Filmkorn/Tools/Project Settings"
SCRIPT = ROOT / "Library/Application Support/Blackmagic Design/DaVinci Resolve/Fusion/Scripts/Utility/Install Filmkorn Presets.py"
ASSETS = Path(__file__).resolve().parents[1] / "assets/resolve"
STUDIO = [p for p in json.loads((ASSETS / "presets.json").read_text(encoding="utf-8"))["presets"]
          if p["targetEdition"] == "Studio"]


class Project:
    def __init__(self, module):
        self.rows = {name: (2048, 1556) for name in module.LEGACY}
        self.rows["Filmkorn-Scan - 24fps - 4K copy"] = (900, 600)
        self.rows["Personal"] = (1000, 1000)
        self.studio = True
        self.fail_export = self.fail_check = self.fail_delete = None
        self.imports = []
        self.deliver = ["Personal"]
        self.quick = []
        self.fail_render = None

    def GetRenderPresetList(self):
        return self.deliver

    def GetQuickExportRenderPresets(self):
        return self.quick

    def ImportRenderPreset(self, filename):
        path = Path(filename)
        if not path.is_file() or path.stem == self.fail_render:
            return False
        self.deliver.append(path.stem)
        return True

    def SetQuickExportEnabledForRenderPreset(self, name, on):
        if on and name in self.deliver:
            self.quick.append(name)
            return True
        return False

    def GetVersion(self):
        return [21, 2, 1, 7, ""]

    def IsStudio(self):
        return self.studio

    def GetProjectManager(self):
        return self

    def GetCurrentProject(self):
        return self

    def GetUniqueId(self):
        return "temporary-project"

    def IsRenderingInProgress(self):
        return False

    def GetProjectSettingsPresetList(self):
        return [dict(Name=n, Width=w, Height=h) for n, (w, h) in self.rows.items()]

    def ImportProjectSettingsPreset(self, filename, name):
        if name in self.rows:
            raise AssertionError("Attempted to replace a preset")
        self.imports.append(name)
        if name.startswith("Filmkorn check "):
            if self.fail_check == Path(filename).stem:
                return False
            self.rows[name] = tuple(json.loads(Path(filename).read_text()))
        else:
            item = next(p for p in STUDIO if p["name"] == name)
            self.rows[name] = (item["width"], item["height"])
        return True

    def ExportProjectSettingsPreset(self, name, filename):
        if self.fail_export == name:
            return False
        with Path(filename).open("x") as file:
            json.dump(self.rows[name], file)
        return True

    def DeleteProjectSettingsPreset(self, name):
        if name == self.fail_delete:
            return False
        del self.rows[name]
        return True


class PackageTests(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory(dir=ROOT.parent)
        self.addCleanup(folder.cleanup)
        self.script = types.ModuleType("setup")
        exec(compile(SCRIPT.read_bytes(), str(SCRIPT), "exec"), self.script.__dict__)
        self.script.SOURCE = Path(folder.name) / "source"
        self.script.BACKUPS = Path(folder.name) / "backups"
        shutil.copytree(DATA, self.script.SOURCE)
        shutil.copytree(DATA.parent / "Deliver", self.script.SOURCE.parent / "Deliver")
        self.host = Project(self.script)
        self.original = self.host.rows.copy()

    def install(self, ask=lambda _: True):
        return self.script.install(self.host, ask)

    def test_offline_guide(self):
        sys.path.insert(0, str(ASSETS.parents[1] / "tools/resolve_setup"))
        import offline_readme
        self.assertEqual((DATA.parent / offline_readme.GUIDE).read_bytes(), offline_readme.render())
        self.assertFalse((ROOT / "Applications").exists())
        self.assertFalse((DATA.parent / "Calibration.html").exists())
        for name in ("NOTICE", "LICENSE.md", "LICENSE.permissions.md"):
            self.assertEqual((DATA.parent / name).read_bytes(), (ASSETS.parents[1] / name).read_bytes())
        self.assertIn("Copyright (c) 2023", (DATA.parent / "OpenFX-Headers.txt").read_text())

    def test_menu_and_delivery(self):
        manifest = json.loads((ASSETS / "deliver-presets.json").read_text())
        folder = DATA.parent / "Deliver"
        self.assertEqual(len(list(folder.glob("*.xml"))), 4)
        for row in manifest["presets"]:
            self.assertEqual(hashlib.sha256((folder / (row["name"] + ".xml")).read_bytes()).hexdigest(),
                             row["sha256"])
        self.assertEqual({p.name for p in SCRIPT.parent.iterdir()}, {
            "Install Filmkorn Presets.py", "Filmkorn Decoder - HDR.py",
            "Filmkorn Decoder - SDR.py", "Filmkorn Decoder - SDR + HDR.py"})

    def test_only_studio(self):
        self.assertEqual(len(STUDIO), 8)
        self.assertEqual({f.stem for f in DATA.iterdir()}, {p["name"] for p in STUDIO})
        for item in STUDIO:
            data = (DATA / (item["name"] + ".preset")).read_bytes()
            self.assertEqual(hashlib.sha256(data).hexdigest(), item["sha256"])
            self.assertEqual(data, (ASSETS / item["path"]).read_bytes())

    def test_preserve_and_repeat(self):
        first = STUDIO[0]
        self.host.rows[first["name"]] = (first["width"], first["height"])
        self.install()
        self.assertNotIn(first["name"], self.host.imports)
        for name, value in self.original.items():
            if name in self.script.LEGACY:
                self.assertNotIn(name, self.host.rows)
            else:
                self.assertEqual(value, self.host.rows[name])
        self.assertEqual(len(list(self.script.BACKUPS.rglob("*.preset"))), 4)
        after = self.host.rows.copy()
        self.install(self.fail)
        self.assertEqual(self.host.rows, after)

    def test_cancel(self):
        self.assertIsNone(self.install(lambda _: False))
        self.assertEqual(self.host.rows, self.original)
        self.assertFalse(self.script.BACKUPS.exists())

        self.assertEqual(self.host.deliver, ["Personal"])

    def test_export_retry_and_conflicts(self):
        names = self.script.EXPORTS
        self.host.deliver.extend([names[0], names[1].lower()])
        self.host.fail_render = names[2]
        result = self.install()
        self.assertIn("conflicting", result)
        self.assertIn("codec", result)
        self.assertEqual(self.host.quick, [names[0], names[3]])
        self.host.deliver.remove(names[1].lower())
        self.host.fail_render = None
        self.install(self.fail)
        self.install(self.fail)
        self.assertCountEqual(self.host.deliver, ["Personal", *names])
        self.assertCountEqual(self.host.quick, names)

    def test_quick_export_unavailable(self):
        self.host.GetQuickExportRenderPresets = None
        self.assertIn("Available in Deliver", self.install())
        self.assertCountEqual(self.host.deliver, ["Personal", *self.script.EXPORTS])

    def test_busy(self):
        self.host.IsRenderingInProgress = lambda: True
        with self.assertRaises(RuntimeError):
            self.install()
        self.assertFalse(self.host.imports)
        self.assertEqual(self.host.deliver, ["Personal"])

    def test_free(self):
        self.host.studio = False
        with self.assertRaises(RuntimeError):
            self.install()
        self.assertEqual(self.host.rows, self.original)

    def test_conflicting_size(self):
        self.host.rows[STUDIO[-1]["name"]] = (1920, 1080)
        with self.assertRaises(RuntimeError):
            self.install()
        self.assertFalse(self.host.imports)

    def test_corrupt_file(self):
        (self.script.SOURCE / (STUDIO[-1]["name"] + ".preset")).write_bytes(b"corrupt")
        with self.assertRaises(RuntimeError):
            self.install()
        self.assertEqual(self.host.rows, self.original)

    def test_change_during_confirmation(self):
        def changed(_):
            self.host.rows["New"] = (1, 2)
            return True
        with self.assertRaises(RuntimeError):
            self.install(changed)
        self.assertFalse(self.host.imports)

    def test_backup_failure(self):
        for failure in ("fail_export", "fail_check"):
            with self.subTest(failure):
                self.host = Project(self.script)
                setattr(self.host, failure, self.script.LEGACY[-1])
                with self.assertRaises(RuntimeError):
                    self.install()
                for name, size in self.original.items():
                    self.assertEqual(size, self.host.rows[name])

    def test_interrupted_removal(self):
        self.host.fail_delete = self.script.LEGACY[1]
        with self.assertRaises(RuntimeError):
            self.install()
        self.assertEqual(len(list(self.script.BACKUPS.rglob("*.preset"))), 4)
        self.host.fail_delete = None
        self.install()
        self.assertFalse(set(self.host.rows).intersection(self.script.LEGACY))
        self.assertEqual(len(list(self.script.BACKUPS.rglob("*.preset"))), 7)

    def test_dialog_syntax(self):
        for confirm in (True, False):
            with patch.object(self.script.subprocess, "run") as call:
                call.return_value.stdout = "ok"
                self.assertTrue(self.script.dialog("Test", confirm))
                source = call.call_args.args[0][2]
            self.script.subprocess.run(["osacompile", "-o", self.script.SOURCE / f"{confirm}.scpt",
                                        "-e", source], check=True)


if __name__ == "__main__":
    unittest.main()
