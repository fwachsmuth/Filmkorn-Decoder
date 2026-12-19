# GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
"""Render the public README without network access or browser dependencies."""
import base64
import html
from pathlib import Path
import re
from urllib.parse import urljoin, urlsplit

import mistune

REPO = Path(__file__).resolve().parents[2]
PROJECT = "https://github.com/fwachsmuth/Filmkorn-Decoder/"
GUIDE = "Read Me.html"


def source(root):
    # A missing draft in the development checkout must never expose its internal README.
    if (root / "tools/publication").exists() or (root / "public").exists():
        return root / "public/README.md"
    return root / "README.md"


class Offline(mistune.HTMLRenderer):
    def __init__(self):
        super().__init__(escape=True)
        self.ids = set()

    def heading(self, text, level, **attrs):
        label = html.unescape(re.sub("<[^>]+>", "", text)).lower()
        slug = re.sub(r"[^\w -]", "", label).replace(" ", "-")
        anchor = slug
        n = 0
        while anchor in self.ids:
            n += 1
            anchor = f"{slug}-{n}"
        self.ids.add(anchor)
        return super().heading(text, level, id=anchor)

    def image(self, text, url, title=None):
        # A linked thumbnail or badge remains a readable link when offline.
        return text or html.escape(title or "Image")

    def link(self, text, url, title=None):
        if not url:
            return text
        if not url.startswith("#"):
            base = PROJECT if url.startswith("wiki/") else urljoin(PROJECT, "blob/main/")
            url = urljoin(base, url)
            if urlsplit(url).scheme.lower() not in ("https", "http", "mailto"):
                return text
        return super().link(text, url, title)


def render(root=REPO):
    path = source(root)
    if path.resolve() != path or not path.is_file():
        raise ValueError(f"Missing public README or unexpected symbolic link at {path}")
    markdown = path.read_text(encoding="utf-8-sig")
    if not markdown.strip():
        raise ValueError("The public README is empty.")
    body = mistune.create_markdown(renderer=Offline(), plugins=["table", "strikethrough", "url"])(markdown)
    icon = base64.b64encode((root / "img/decoder-icon-sm.png").read_bytes()).decode("ascii")
    template = Path(__file__).with_name("offline.html").read_text(encoding="utf-8")
    return template.replace("{{icon}}", icon).replace("{{body}}", body).encode("utf-8")
