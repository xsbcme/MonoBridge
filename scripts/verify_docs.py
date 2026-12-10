"""Check local Markdown/HTML links, bilingual entries and portable SVG assets."""
from pathlib import Path
import argparse
import os
import re
from urllib.parse import unquote
import xml.etree.ElementTree as ET


def verify(root):
    root = root.resolve()
    files = []
    for directory, subdirs, names in os.walk(root):
        subdirs[:] = [name for name in subdirs if not name.startswith(("build", ".git"))
                      and name not in {"bin", "obj", "out", "dist", "__pycache__"}]
        files.extend(Path(directory) / name for name in names if name.endswith((".md", ".svg")))
    links = 0
    internal_prose = re.compile(
        r'本轮|本次文档提交|维护者已.{0,30}授权|私有开发仓库|本地后续源码|未随本次|'
        r'private development repository|documentation publication commit|later local sources|'
        r'[A-Za-z]:[/\\](?:Users|Projects)[/\\]|MeldraUI|D7Lab|network-auth', re.I)
    for path in files:
        text = path.read_text(encoding="utf-8")
        if any(ord(char) < 32 and char not in '\t\r\n' for char in text):
            raise ValueError(f'{path.relative_to(root)}: unexpected control character')
        if internal_prose.search(text):
            raise ValueError(f'{path.relative_to(root)}: internal process or unrelated project content')
        if path.suffix == ".svg":
            tree = ET.fromstring(text)
            assert tree.tag.endswith("svg"), path
            for element in tree.iter():
                assert element.tag.split("}")[-1] not in {"script", "foreignObject"}, path
                for attr, value in element.attrib.items():
                    if attr.split("}")[-1] == "href":
                        assert value.startswith("#"), (path, value)
            continue
        if path.name.endswith(".en.md"):
            counterpart = path.with_name(path.name.replace(".en.md", ".md"))
            assert counterpart.is_file(), f"Missing Chinese counterpart: {path}"
        else:
            counterpart = path.with_name(path.stem + ".en.md")
            assert counterpart.is_file(), f"Missing English counterpart: {path}"
        assert f"]({counterpart.name})" in text or f'href="{counterpart.name}"' in text, path
        prose = re.sub(r"```.*?```", "", text, flags=re.S)
        targets = re.findall(r"\]\(([^)]+)\)", prose)
        targets += re.findall(r'(?:href|src)="([^"]+)"', prose)
        for target in targets:
            target = unquote(target.split("#", 1)[0].strip("<>"))
            if not target or re.match(r"[A-Za-z][A-Za-z0-9+.-]*:", target):
                continue
            resolved = (path.parent / target).resolve()
            assert resolved.is_relative_to(root) and resolved.is_file(), (path, target)
            links += 1
    print(f"documents_and_assets={len(files)} local_links={links} failures=0")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("root", nargs="?", type=Path, default=Path(__file__).resolve().parents[1])
    verify(parser.parse_args().root)
