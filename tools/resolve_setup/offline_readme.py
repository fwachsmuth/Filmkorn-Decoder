# GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
"""Render the public README without network access or browser dependencies."""
import base64
from hashlib import sha256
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
    def __init__(self, language):
        super().__init__(escape=True)
        self.german = language == "de"
        self.ids = set()

    def heading(self, text, level, **attrs):
        label = html.unescape(re.sub("<[^>]+>", "", text)).lower()
        slug = re.sub(r"[^\w -]", "", label).replace(" ", "-")
        if self.german:
            slug = "de-" + slug
        anchor = slug
        n = 0
        while anchor in self.ids:
            n += 1
            anchor = f"{slug}-{n}"
        self.ids.add(anchor)
        return super().heading(text, level, id=anchor)

    def block_quote(self, text):
        body, count = re.subn(r"^<p>\[!IMPORTANT\](?:\n|</p>\s*<p>)", "<p>", text, count=1)
        if count:
            label = "Wichtig" if self.german else "Important"
            return f'<aside role="note"><strong>{label}</strong>{body}</aside>\n'
        return super().block_quote(text)

    def render_token(self, token, state):
        children = token.get("children", [])
        if token["type"] == "link" and len(children) == 1 and children[0]["type"] == "image":
            url = token["attrs"]["url"]
            label = self.render_token(children[0], state)
            video = re.fullmatch(r"https://youtu\.be/([\w-]{11})", url, re.ASCII)
            if video:
                # Local files cannot supply the HTTP referrer YouTube requires for playback.
                thumbnail = f"https://i.ytimg.com/vi/{video[1]}/maxresdefault.jpg"
                return (f'<a class="tutorial" href="{url}" style="background-image:url({thumbnail})">'
                        f'<span>{label}</span></a><template>'
                        f'<iframe loading="lazy" src="https://www.youtube-nocookie.com/embed/{video[1]}" '
                        f'title="{html.escape(html.unescape(label), quote=True)}" '
                        'referrerpolicy="strict-origin-when-cross-origin" allowfullscreen></iframe></template>')
            if url == "https://www.paypal.me/fwachsmuth":
                return f'<a class="donate" href="{url}">{label}</a>'
        return super().render_token(token, state)

    def image(self, text, url, title=None):
        return text or html.escape(title or "Image")

    def link(self, text, url, title=None):
        if not url:
            return text
        if url.startswith("#"):
            if self.german:
                url = "#de-" + url[1:]
        else:
            base = PROJECT if url.startswith("wiki/") else urljoin(PROJECT, "blob/main/")
            url = urljoin(base, url)
            if urlsplit(url).scheme.lower() not in ("https", "http", "mailto"):
                return text
        return super().link(text, url, title)


def article(path, language):
    if path.resolve() != path or not path.is_file():
        raise ValueError(f"Missing public README or unexpected symbolic link at {path}")
    markdown = path.read_text(encoding="utf-8-sig")
    if not markdown.strip():
        raise ValueError("The public README is empty.")
    return mistune.create_markdown(renderer=Offline(language), plugins=["table", "strikethrough", "url"])(markdown)


def render(root=REPO):
    english = article(source(root), "en")
    german = article(root / "tools/resolve_setup/README.de.md", "de")
    icon = base64.b64encode((root / "img/decoder-icon-sm.png").read_bytes()).decode("ascii")
    template = Path(__file__).with_name("offline.html").read_text(encoding="utf-8")
    script = template.split("<script>")[1].split("</script>")[0]
    script_hash = base64.b64encode(sha256(script.encode()).digest()).decode("ascii")
    return (template.replace("{{script_hash}}", script_hash).replace("{{icon}}", icon)
            .replace("{{de}}", german).replace("{{en}}", english).encode("utf-8"))
