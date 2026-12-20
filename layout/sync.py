#!/usr/bin/env python3
"""Fills the site's shared nav, footer and their CSS into the assembled site.

The repo's pages hold only markers, each replaced by its part:

  <!-- layout:header -->   layout/header.html
  <!-- layout:footer -->   layout/footer.html, then layout/anchors.html on pages with anchors=True (a link button on headings with data-anchor)
  /* layout:css */         layout/layout.css (inside the page's <style>)

`python3 layout/sync.py <site>` fills them in a copy of the site laid out as deployed
(landing at the root, the other pages in their folders); pages.yml runs it on `site/`.
Each served page stays one static file.
`--check` only checks that every page in the repo has each marker once (CI runs it).
"""
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
LAYOUT = ROOT / "layout"
MARK = ROOT / "marketing" / "mascot" / "goldfish-mark.svg"   # the logo, inlined so a page makes no extra request

NOTE = "Goldfish is open source. Don't trust, verify."

# page -> where it is in the nav ("here"), and the footer's note
PAGES = {
    "landing":   dict(root="", here=None, note=NOTE),
    "404":       dict(root="/", here=None, note=NOTE),   # landing/404.html, served for any missing address: links from the root
    "changelog": dict(here="changelog", note=NOTE),
    "wallet":    dict(here="wallet", note=NOTE),
    "parts":     dict(here=None, note=NOTE, help=True, anchors=True),   # the one page whose footer opens with "Need help?" (help.html), and whose headings get link buttons (anchors.html)
    "flasher":   dict(here=None, note="The firmware is copied from this page to the board. Nothing is uploaded."),
    "contribute": dict(here=None, note="Pictures stay in this page until you download them. Nothing is uploaded."),
    "assemble":  dict(here=None, note=NOTE),
    "cards":     dict(here=None, note="Save this page and print it offline."),
    "start":     dict(here=None, note=NOTE),
    "metal":     dict(here=None, note=NOTE),
    "workshop":  dict(here=None, note=NOTE),
    "hands-on":  dict(here=None, note=NOTE),
    "compare":   dict(here=None, note=NOTE),
    "compare/seedsigner": dict(root="../../", here=None, note=NOTE),
    "compare/seedsigner-esp32": dict(root="../../", here=None, note=NOTE),
    "compare/specter-diy": dict(root="../../", here=None, note=NOTE),
    "compare/krux": dict(root="../../", here=None, note=NOTE),
    "compare/kern": dict(root="../../", here=None, note=NOTE),
    "compare/kiss": dict(root="../../", here=None, note=NOTE),
    "compare/jade-diy": dict(root="../../", here=None, note=NOTE),
}

MARKERS = ["<!-- layout:header -->", "<!-- layout:footer -->", "/* layout:css */"]


GITHUB = "https://github.com/getAlby/goldfish"


def nav_links(root, here):
    """The nav's links, then the same ones as the rows of the phone's menu (layout.css shows one or the other)."""
    pages = [("How it works", f"{root}#how", None), ("Get yours", f"{root}parts/", None),
             ("Wallet", "./" if here == "wallet" else f"{root}wallet/", "wallet"),
             ("Blog", f"{root}blog/", "blog")]
    lines, rows = [], []
    if here != "changelog":   # the changelog page is "What's new"
        lines.append(f'    <a class="thought" href="{root}changelog/"><i></i><i></i><span>What\'s new?</span></a>')
    for label, href, key in pages:
        cur = ' aria-current="page"' if key and key == here else ""
        lines.append(f'    <a class="link wide{" here" if cur else ""}" href="{href}"{cur}>{label}</a>')
        rows.append(f'      <a{" class=" + chr(34) + "here" + chr(34) if cur else ""} href="{href}"{cur}>{label}</a>')
    if here != "changelog":
        rows.append(f'      <a class="new" href="{root}changelog/">What\'s new</a>')
    rows.append(f'      <a href="{GITHUB}">GitHub</a>')
    lines.append(f'    <a class="link try" href="{root}#plug">Try it</a>')
    return "\n".join(lines), "\n".join(rows)


def render(cfg):
    root = cfg.get("root", "../")
    mark = re.sub(r"<!--.*?-->\s*", "", MARK.read_text(), flags=re.S).strip()
    mark = mark.replace(' width="282" height="162">', ' aria-hidden="true">')
    header = (LAYOUT / "header.html").read_text().strip().replace("{{mark}}", mark)
    links, rows = nav_links(root, cfg["here"])
    header = header.replace("{{brand_href}}", root or "#").replace("{{links}}", links).replace("{{menu}}", rows)
    header += "\n" + re.sub(r"<!--.*?-->\s*", "", (LAYOUT / "analytics.html").read_text(), flags=re.S).strip()
    footer = (LAYOUT / "footer.html").read_text().strip()
    footer = footer.replace("{{help}}", (LAYOUT / "help.html").read_text() if cfg.get("help") else "")
    footer = footer.replace("{{mark}}", mark).replace("{{brand_href}}", root or "#")
    footer = footer.replace("{{root}}", root).replace("{{note}}", cfg["note"])
    if cfg.get("anchors"):
        footer += "\n" + (LAYOUT / "anchors.html").read_text().strip()   # the headings' link buttons
    css = (LAYOUT / "layout.css").read_text().strip()
    return [header, footer, css]


def where(page):
    """A page's file in the repo, and where it is served in the site."""
    if page == "landing":
        return "landing/index.html", "index.html"
    if page == "404":
        return "landing/404.html", "404.html"
    return f"{page}/index.html", f"{page}/index.html"


def main():
    if sys.argv[1:] == ["--check"]:
        bad = [where(p)[0] for p in PAGES
               if not all((ROOT / where(p)[0]).read_text().count(m) == 1 for m in MARKERS)]
        if bad:
            sys.exit("Needs each layout marker once: " + ", ".join(bad))
        return
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    site = pathlib.Path(sys.argv[1])
    for page, cfg in PAGES.items():
        path = site / where(page)[1]
        text = path.read_text()
        for marker, body in zip(MARKERS, render(cfg)):
            if text.count(marker) != 1:
                sys.exit(f"{path}: needs one {marker}")
            text = text.replace(marker, body)
        path.write_text(text)


if __name__ == "__main__":
    main()
