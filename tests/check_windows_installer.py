# GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
"""Check an administrative MSI extraction against the tested build and preset files without installing it."""
import argparse
import hashlib
from pathlib import Path
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools/windows"))
import build_installer as installer


def check(cuda_license, image, bundle, module_sha):
    expected = {Path(key.split("/", 1)[1]): value
                for key, value in installer.payload(cuda_license, bundle, module_sha).items()}
    actual = {p.relative_to(image) for p in image.rglob("*") if p.is_file()}
    packages = [p for p in actual if p.parent == Path(".") and p.suffix.lower() == ".msi"]
    if len(packages) != 1 or len(expected) != 37 or actual - set(packages) != set(expected):
        raise ValueError(f"Unexpected extraction layout. Found {sorted(actual)}")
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
