#!/usr/bin/env python3
import json
import re
from pathlib import Path

DOCS_DIR = Path("docs")
WIKI_DIR = Path("wiki-temp")
DOCS_LINK_PREFIX = "/wm/"
FRONTMATTER_RE = re.compile(r"\A---\s*\n.*?^---\s*\n", re.DOTALL | re.MULTILINE)
TITLE_RE = re.compile(r"(?m)^title:\s*(.+?)\s*$")
LINK_RE = re.compile(r"(!?\[[^\]]*\]\()([^)#]+)(#[^)]*)?(\))")


def read_pages(directory: Path) -> list[tuple[Path | None, str | None]]:
    """Read pages in metadata order and preserve section markers."""
    meta_path = directory / "meta.json"
    if not meta_path.exists():
        return [(path, None) for path in sorted(directory.glob("*.md"))]

    metadata = json.loads(meta_path.read_text(encoding="utf-8"))
    entries: list[tuple[Path | None, str | None]] = []

    for item in metadata.get("pages", []):
        # A ---label--- entry in meta.json starts a sidebar section.
        if item.startswith("---") and item.endswith("---"):
            heading = item[3:-3].strip()
            if heading:
                entries.append((None, heading))
            continue

        page = directory / f"{item}.md"
        if page.is_file():
            entries.append((page, None))

    # Nested metadata titles label sections when the page list has no markers.
    has_headings = any(page is None for page, _ in entries)
    if directory != DOCS_DIR and not has_headings and metadata.get("title"):
        entries.insert(0, (None, metadata["title"]))

    return entries


def read_title(page: Path, text: str) -> str:
    """Read the required title used as the sidebar label."""
    frontmatter = FRONTMATTER_RE.match(text)
    title = TITLE_RE.search(frontmatter.group(0)) if frontmatter else None
    if not title:
        raise ValueError(f"Missing frontmatter title in {page}")
    return title.group(1).strip().strip("\"'")



def rewrite_links(text: str, path_to_name: dict[str, str]) -> str:
    def replace(match: re.Match) -> str:
        # Leave links outside this repository's docs path unchanged.
        url = match.group(2)
        if not url.startswith(DOCS_LINK_PREFIX):
            return match.group(0)

        target = url[len(DOCS_LINK_PREFIX):].strip("/")
        target = target.removesuffix(".md")
        name = path_to_name.get(target)
        if name is None:
            return match.group(0)

        return f"{match.group(1)}{name}{match.group(3) or ''}{match.group(4)}"

    return LINK_RE.sub(replace, text)


def main() -> None:
    entries = read_pages(DOCS_DIR)
    for directory in sorted(DOCS_DIR.iterdir()):
        if directory.is_dir() and directory.name != "patches":
            entries.extend(read_pages(directory))

    pages = sorted(page for page in DOCS_DIR.rglob("*.md") if "patches" not in page.relative_to(DOCS_DIR).parts)
    # Keep names based on source paths so nested files with the same stem stay distinct.
    names = {
        page: "Home" if page.stem == "index" else "-".join(page.relative_to(DOCS_DIR).with_suffix("").parts)
        for page in pages
    }

    name_to_page: dict[str, Path] = {}
    for page, name in names.items():
        # Wiki pages share one directory, so duplicate names would overwrite.
        if name in name_to_page:
            raise ValueError(f"Wiki page name collision {name!r}: {name_to_page[name]} and {page}")
        name_to_page[name] = page

    path_to_name = {
        page.relative_to(DOCS_DIR).with_suffix("").as_posix(): name
        for page, name in names.items()
    }
    titles = {page: read_title(page, page.read_text(encoding="utf-8")) for page in pages}

    for page in pages:
        text = page.read_text(encoding="utf-8")
        text = FRONTMATTER_RE.sub("", text, count=1).lstrip("\n")
        text = rewrite_links(text, path_to_name)
        (WIKI_DIR / f"{names[page]}.md").write_text(text, encoding="utf-8")

    sidebar: list[str] = []
    section = None
    for page, heading in entries:
        if heading is not None:
            # Metadata headings apply to following pages until the next marker.
            if sidebar:
                sidebar.append("")
            sidebar.append(f"## {heading}")
            section = heading
        elif page is not None:
            if section is None:
                if sidebar:
                    sidebar.append("")
                directory_meta = page.parent / "meta.json"
                title = None
                if directory_meta.exists() and page.parent != DOCS_DIR:
                    title = json.loads(directory_meta.read_text(encoding="utf-8")).get("title")
                section = title or "General"
                sidebar.append(f"## {section}")
            sidebar.append(f"- [[{names[page]}|{titles[page]}]]")

    (WIKI_DIR / "_Sidebar.md").write_text("\n".join(sidebar) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
