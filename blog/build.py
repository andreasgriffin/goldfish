#!/usr/bin/env python3
"""Builds the blog into the assembled site: /blog/, a page per post and /blog/feed.xml.

A post is one file, blog/posts/<slug>.html: a few `key: value` lines, a line of `---`,
then the post's HTML (paragraphs, h2, lists, blockquote; no page chrome):

    title: Why we built Goldfish
    date: 2026-12-03
    description: One or two sentences: the page's lede, its meta description and its line on /blog/.
    image: 07_hero_home.png        (one of landing/img/renders: the post's picture, also on its card)
    image_alt: What the picture shows
    author: (optional)
    ---
    <p>...</p>
    <figure><img src="{{renders}}09_new_seed_dice.png" alt="..."><figcaption>...</figcaption></figure>

`python3 blog/build.py <site>` writes the pages into a copy of the site laid out as deployed;
pages.yml runs it on `site/`. `--check` builds everything into a throwaway folder (CI runs it).
Standard library only. The nav, footer and their CSS come from layout/sync.py.
"""
import datetime
import html
import json
import pathlib
import re
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parent.parent
BLOG = ROOT / "blog"
sys.path.insert(0, str(ROOT / "layout"))
import sync  # noqa: E402

SITE = "https://goldfish.getalby.com"
ABOUT = "How we build Goldfish, and why."


def read(path):
    head, sep, body = path.read_text().replace("\r\n", "\n").partition("\n---\n")
    if not sep:
        sys.exit(f"{path}: needs a line of --- after its title, date and description")
    post = dict(slug=path.stem, body=body.strip("\n"), author="")
    for line in head.splitlines():
        if line.strip():
            key, _, value = line.partition(":")
            post[key.strip()] = value.strip()
    for key in ("title", "date", "description", "image", "image_alt"):
        if not post.get(key):
            sys.exit(f"{path}: needs {key}")
    post["day"] = datetime.date.fromisoformat(post["date"])
    return post


def fill(template, root, here=None, **values):
    text = (BLOG / template).read_text()
    for marker, part in zip(sync.MARKERS, sync.render(dict(root=root, here=here, note=sync.NOTE))):
        if text.count(marker) != 1:
            sys.exit(f"blog/{template}: needs one {marker}")
        text = text.replace(marker, part)
    # one pass over the template's own {{key}}s, so a post's text is never read as one
    unfilled = set(re.findall(r"\{\{(\w+)\}\}", text)) - values.keys()
    if unfilled:
        sys.exit(f"blog/{template}: {{{{{', '.join(sorted(unfilled))}}}}} left unfilled")
    text = re.sub(r"\{\{(\w+)\}\}", lambda m: values[m.group(1)], text)
    return text


def words(day):
    return f"{day.day} {day:%B %Y}"


def picture(site, root, name):
    """A render's address from a page `root` below the site: its WebP when the site has one (pages.yml makes them)."""
    if not (ROOT / "landing" / "img" / "renders" / name).exists():
        sys.exit(f"blog: no landing/img/renders/{name}")
    webp = pathlib.Path(name).with_suffix(".webp").name
    return f"{root}img/renders/{webp if (site / 'img' / 'renders' / webp).exists() else name}"


def structured(p, image):
    """A post's schema.org BlogPosting, for search results; written so it can't close its <script>."""
    alby = {"@type": "Organization", "name": "Alby", "url": "https://getalby.com", "sameAs": ["https://x.com/getAlby"]}
    data = {"@context": "https://schema.org", "@type": "BlogPosting", "headline": p["title"], "description": p["description"],
            "image": image, "datePublished": p["date"], "url": f"{SITE}/blog/{p['slug']}/",
            "author": {"@type": "Person", "name": p["author"]} if p["author"] else alby, "publisher": alby}
    return json.dumps(data, ensure_ascii=False).replace("<", "\\u003c")


def card_image(site, name):
    """A post's link preview: its render cut to 1200x630 when the site has one (pages.yml makes them), else the render."""
    jpg = pathlib.Path(name).with_suffix(".jpg").name
    if (site / "img" / "social" / "renders" / jpg).exists():
        return f"{SITE}/img/social/renders/{jpg}"
    return f"{SITE}/img/renders/{name}"


def build(site):
    posts = sorted((read(p) for p in (BLOG / "posts").glob("*.html")), key=lambda p: (p["day"], p["slug"]), reverse=True)
    out = site / "blog"
    for p in posts:
        esc = {k: html.escape(p[k]) for k in ("title", "description", "image_alt")}
        body = re.sub(r"\{\{renders\}\}([\w.-]+)", lambda m: picture(site, "../../", m.group(1)), p["body"])
        page = fill("post.html", "../../", url=f"{SITE}/blog/{p['slug']}/", og_type="article",
                    og_image=card_image(site, p["image"]), image=picture(site, "../../", p["image"]),
                    byline=html.escape(p["author"] or "Alby"), ld=structured(p, card_image(site, p["image"])),
                    date=p["date"], date_words=words(p["day"]),
                    author=" · " + html.escape(p["author"]) if p["author"] else "", body=body, **esc)
        (out / p["slug"]).mkdir(parents=True, exist_ok=True)
        (out / p["slug"] / "index.html").write_text(page)

    def card(p, lead):
        e = {k: html.escape(p[k]) for k in ("title", "description", "image_alt")}
        when = f'<time datetime="{p["date"]}">{words(p["day"])}</time>'
        img = f'<img src="{picture(site, "../", p["image"])}" alt="{e["image_alt"]}">'
        if lead:
            return (f'  <a class="lead" href="{p["slug"]}/">\n    <div><p class="kicker">Latest</p>{when}'
                    f'<h2>{e["title"]}</h2><p>{e["description"]}</p><span class="go">Read →</span></div>\n    {img}\n  </a>')
        return f'    <li><a href="{p["slug"]}/">{img}<div>{when}<h2>{e["title"]}</h2><p>{e["description"]}</p></div></a></li>'

    if posts:
        listing = card(posts[0], True)
        if posts[1:]:
            listing += '\n  <ul class="posts">\n' + "\n".join(card(p, False) for p in posts[1:]) + "\n  </ul>"
    else:
        listing = '  <p class="none">The first post is on its way.</p>'
    out.mkdir(parents=True, exist_ok=True)
    (out / "index.html").write_text(fill("index.html", "../", here="blog", title="Blog", description=ABOUT, url=f"{SITE}/blog/",
                                         og_type="website", og_image=f"{SITE}/img/social/blog.png", posts=listing))
    feed = "\n".join(
        f"  <item><title>{html.escape(p['title'])}</title><link>{SITE}/blog/{p['slug']}/</link>"
        f"<guid>{SITE}/blog/{p['slug']}/</guid><pubDate>{p['day']:%a, %d %b %Y} 00:00:00 +0000</pubDate>"
        f"<description>{html.escape(p['description'])}</description></item>"
        for p in posts)
    (out / "feed.xml").write_text(
        f'<?xml version="1.0" encoding="UTF-8"?>\n<rss version="2.0"><channel>\n  <title>Goldfish blog</title>'
        f"<link>{SITE}/blog/</link><description>{ABOUT}</description>\n{feed}\n</channel></rss>\n")
    return posts


def main():
    args = sys.argv[1:]
    if args == ["--check"]:
        with tempfile.TemporaryDirectory() as tmp:
            build(pathlib.Path(tmp))
        return
    if len(args) != 1:
        sys.exit(__doc__)
    build(pathlib.Path(args[0]))


if __name__ == "__main__":
    main()
