# GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
"""Check Release/V1 render diagnostics across the full and partitioned actions."""
from collections import Counter
import subprocess
import sys


def main():
    result = subprocess.run(sys.argv[1:], text=True, capture_output=True)
    if result.returncode:
        sys.stderr.write(result.stdout + result.stderr)
        sys.exit(result.returncode)
    lines = Counter(result.stderr.splitlines())
    if "FlatField" in sys.argv[2]:
        expected = {"Filmkorn Flat Field Correction: nonfinite decoded RGB": 9}
    else:
        expected = {
            f"Filmkorn Negative Conversion: picture pixel ({x},{y}) clipped or invalid negative transmission": 3
            for x, y in [(0, 15), (13, 8), (31, 0)]
        }
    # Repeated windows share a diagnostic. The intervening successful frame
    # clears it, so each independent invalid trial must report it again.
    for message, count in expected.items():
        if lines[message] != count:
            raise RuntimeError(f"Expected {count} reports of {message!r}, observed {lines[message]}")


if __name__ == "__main__":
    main()
