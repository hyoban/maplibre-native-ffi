"""Minify OpenGL ES GLSL raw string literals in MapLibre shader headers."""

import re
import sys
from pathlib import Path

RAW_RE = re.compile(r'R"\((.*?)\)"', re.DOTALL)
BLOCK_COMMENT_RE = re.compile(r"/\*.*?\*/", re.DOTALL)
LINE_COMMENT_RE = re.compile(r"//[^\n]*")
OVERDRAW_RE = re.compile(r"#ifdef\s+OVERDRAW_INSPECTOR\b.*?#endif", re.DOTALL)
PUNCT_SPACE_RE = re.compile(r"[ \t]*([{}(),;])[ \t]*")


def minify_glsl(src: str) -> str:
    src = BLOCK_COMMENT_RE.sub("", src)
    src = LINE_COMMENT_RE.sub("", src)
    src = OVERDRAW_RE.sub("", src)
    lines = []
    for raw_line in src.splitlines():
        line = raw_line.strip()
        if not line:
            continue
        if not line.startswith("#"):
            line = re.sub(r"[ \t]+", " ", line)
            line = PUNCT_SPACE_RE.sub(r"\1", line)
        lines.append(line)
    return "\n".join(lines) + "\n"


def main() -> None:
    src_dir = Path(sys.argv[1])
    dst_dir = Path(sys.argv[2])
    dst_dir.mkdir(parents=True, exist_ok=True)
    for path in sorted(src_dir.glob("*.hpp")):
        text = path.read_text(encoding="utf-8")
        minified = RAW_RE.sub(lambda m: f'R"({minify_glsl(m.group(1))})"', text)
        out_path = dst_dir / path.name
        if not out_path.exists() or out_path.read_text(encoding="utf-8") != minified:
            out_path.write_text(minified, encoding="utf-8")


if __name__ == "__main__":
    main()
