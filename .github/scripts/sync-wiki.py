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


def read_pages(directory: Path, labels: dict[Path, str], level: int = 2, parent: str | None = None) -> list[str]:
    """Return the sidebar lines for a docs directory. Each folder adds one heading level."""
    meta_path = directory / "meta.json"
    metadata = json.loads(meta_path.read_text(encoding="utf-8")) if meta_path.exists() else {}
    items = metadata.get("pages") or [path.stem for path in sorted(directory.glob("*.md"))]

    title = metadata.get("title")
    has_markers = any(item.startswith("---") and item.endswith("---") for item in items)
    heading = None
    if not has_markers and directory != DOCS_DIR and title and title != parent:
        heading = f"{'#' * level} {title}"
        level += 1
        parent = title

    groups: list[tuple[str | None, list[str]]] = []
    body: list[str] = []
    section = None

    for item in items:
        if item.startswith("---") and item.endswith("---"):
            groups.append((heading, body))
            section = item[3:-3].strip()
            heading = f"{'#' * level} {section}" if section else None
            parent = section or parent
            body = []
            continue

        page = directory / f"{item}.md"
        if page.is_file():
            body.append(labels[page])
            continue

        subdir = directory / item
        if item != "patches" and subdir.is_dir():
            body.extend(read_pages(subdir, labels, level + 1 if section else level, parent))

    groups.append((heading, body))

    lines: list[str] = []
    for group_heading, group_body in groups:
        if not group_body:
            continue
        if group_heading:
            lines.append(group_heading)
        lines.extend(group_body)
    return lines


def read_title(page: Path, text: str) -> str:
    """Read the page title for the sidebar label."""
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
    pages = sorted(page for page in DOCS_DIR.rglob("*.md") if "patches" not in page.relative_to(DOCS_DIR).parts)
    # Keep names from source paths so nested files with the same stem stay distinct.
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

    labels = {page: f"- [[{titles[page]}|{names[page]}]]" for page in pages}
    lines = read_pages(DOCS_DIR, labels)
    meta_path = DOCS_DIR / "meta.json"
    listed = json.loads(meta_path.read_text(encoding="utf-8")).get("pages", []) if meta_path.exists() else []
    for directory in sorted(DOCS_DIR.iterdir()):
        if directory.is_dir() and directory.name != "patches" and directory.name not in listed:
            lines.extend(read_pages(directory, labels))

    if lines and lines[0].startswith("- "):
        lines.insert(0, "## General")

    sidebar: list[str] = []
    for line in lines:
        if line.startswith("#") and sidebar:
            sidebar.append("")
        sidebar.append(line)

    (WIKI_DIR / "_Sidebar.md").write_text("\n".join(sidebar) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
