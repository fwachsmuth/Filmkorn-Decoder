# GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
"""Check an administrative MSI extraction against the tested build and preset files without installing it."""
import argparse
import hashlib
from pathlib import Path
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools/windows"))
import build_installer as installer


def check_wizard(package):
    import msilib

    db = msilib.OpenDatabase(str(package), msilib.MSIDBOPEN_READONLY)

    def rows(table, *fields):
        columns = ", ".join(f"`{field}`" for field in fields)
        view = db.OpenView(f"SELECT {columns} FROM `{table}`")
        view.Execute(None)
        while record := view.Fetch():
            yield tuple(record.GetString(i + 1) for i in range(len(fields)))
        view.Close()

    properties = dict(rows("Property", "Property", "Value"))
    actions = dict(rows("CustomAction", "Action", "Target"))
    controls = {(page, name): text for page, name, text in rows("Control", "Dialog_", "Control", "Text")}
    assert properties["ARPPRODUCTICON"] == "Decoder.ico"
    assert ("Decoder.ico",) in rows("Icon", "Name")
    assert ("DecoderIcon",) in rows("Binary", "Name")
    assert ("Welcome", "Next", "NewDialog", "Edition") in rows("ControlEvent", "Dialog_", "Control_", "Event", "Argument")
    for lang, items in installer.setup.INTRO.items():
        def caption(page, name):
            key = controls[page, name].split("[")[-1].removesuffix("]")
            return properties[key] if lang == "en" else actions["Set" + key]

        for index, (title, text) in enumerate(items):
            assert "Studio" not in title + text
            assert controls["Welcome", f"Label{index}"].startswith("{&Label}•")
            assert caption("Welcome", f"Label{index}") == title
            assert caption("Welcome", f"Detail{index}") == text.lstrip(", ")
        assert "Read Me.html" in caption("Complete", "Open")
    assert controls["Complete", "Body"] == "[GuideFolder]Read Me.html"
    assert "[GuideFolder]Read Me.html" in actions["OpenGuide"]


def check(cuda_license, image, bundle, module_sha):
    expected = {Path(key.split("/", 1)[1]): value
                for key, value in installer.payload(cuda_license, bundle, module_sha).items()}
    actual = {p.relative_to(image) for p in image.rglob("*") if p.is_file()}
    packages = [p for p in actual if p.parent == Path(".") and p.suffix.lower() == ".msi"]
    if len(packages) != 1 or len(expected) != 37 or actual - set(packages) != set(expected):
        raise ValueError(f"Unexpected extraction layout. Found {sorted(actual)}")
    check_wizard(image / packages[0])
    for edition in ("Free", "Studio"):
        selected = [p for p in expected if installer.feature(p.name) in ("Decoder", edition)]
        assert len(selected) == (26 if edition == "Free" else 27)
        assert sum(p.suffix == ".preset" and p.name.startswith(edition + " - ") for p in selected) == 8
        assert [p.name for p in selected if p.name.startswith("Install Filmkorn")] == ["Install Filmkorn Presets.lua"]
        assert sum(p.suffix == ".xml" for p in selected) == 4
    for path, data in expected.items():
        if (image / path).read_bytes() != data:
            raise ValueError(f"Unexpected file contents in {path}")
        print(hashlib.sha256(data).hexdigest(), path)
    with tempfile.TemporaryDirectory() as work:
        changed = Path(work) / "changed.txt"
        changed.write_bytes(cuda_license.read_bytes() + b"x")
        try:
            installer.payload(changed, bundle, module_sha)
        except ValueError:
            pass
        else:
            raise ValueError("The builder accepted a modified CUDA license.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cuda-license", type=Path, required=True)
    parser.add_argument("image", type=Path)
    parser.add_argument("--bundle", type=Path, required=True)
    parser.add_argument("--module-sha", required=True)
    args = parser.parse_args()
    check(args.cuda_license, args.image, args.bundle, args.module_sha)
