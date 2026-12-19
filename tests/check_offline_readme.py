# GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
"""Verify the offline guide against both checkout layouts."""
import base64
from html.parser import HTMLParser
from pathlib import Path
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools/resolve_setup"))
import offline_readme as guide


class Resources(HTMLParser):
    def __init__(self):
        super().__init__()
        self.images = []
        self.links = []

    def handle_starttag(self, tag, attrs):
        if tag in {"script", "iframe", "object", "embed", "link", "video"}:
            raise AssertionError(tag)
        for key, value in attrs:
            if key == "src":
                assert tag == "img" and value.startswith("data:image/png;base64,")
                self.images.append(base64.b64decode(value.split(",", 1)[1], validate=True))
            if key == "href":
                assert value.startswith(("https://", "http://", "mailto:", "#"))
                self.links.append(value)


class Guide(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name).resolve()
        (self.root / "img").mkdir()
        (self.root / "img/decoder-icon-sm.png").write_bytes(b"logo")
        self.readme = self.root / "README.md"

    def test_both_layouts(self):
        draft = "# A roll\n\n- **Light**\n- Frame\n\n```sh\nrun <file>\n```\n"
        self.readme.write_text(draft, encoding="utf-8")
        page = guide.render(self.root)
        self.assertIn(b"<strong>Light</strong>", page)
        self.assertIn(b"run &lt;file&gt;", page)
        self.readme.write_text("Internal instructions", encoding="utf-8")
        (self.root / "tools/publication").mkdir(parents=True)
        with self.assertRaises(ValueError):
            guide.render(self.root)
        (self.root / "public").mkdir()
        public = self.root / "public/README.md"
        public.write_text(" ", encoding="utf-8")
        with self.assertRaises(ValueError):
            guide.render(self.root)
        public.write_text(draft, encoding="utf-8")
        self.assertEqual(guide.render(self.root), page)
        public.write_text("# Revised guide", encoding="utf-8")
        self.assertIn(b"Revised guide", guide.render(self.root))

    def test_links(self):
        self.readme.write_text("""## First roll
[one](#first-roll) [setup](wiki/Setup) [how?]()
[![Watch](https://example.org/image)](https://example.org/movie)
<script>alert(1)</script>
""", encoding="utf-8")
        page = guide.render(self.root).decode()
        resources = Resources()
        resources.feed(page)
        self.assertEqual(resources.images, [b"logo"])
        self.assertEqual(resources.links, ["#first-roll", guide.PROJECT + "wiki/Setup", "https://example.org/movie"])
        self.assertIn('id="first-roll"', page)
        self.assertIn(">Watch</a>", page)
        self.assertNotIn("example.org/image", page)

    def test_packaged_readme(self):
        resources = Resources()
        resources.feed(guide.render().decode())
        self.assertEqual(resources.images, [(ROOT / "img/decoder-icon-sm.png").read_bytes()])


if __name__ == "__main__":
    unittest.main()
