#!/usr/bin/env python3
"""把 server/static 下的前端文件生成 C++ 源码，编译进服务二进制。

usage: embed_assets.py <static_dir> <output.cpp>

生成内容：
    const char kData_xxx[] = "\\074\\041...";   // 八进制转义，任何字节都能安全表示
    extern const Asset kAssets[] = { {path, mime, string_view(data, size)}, ... };
"""
import os
import sys

MIME = {
    ".html": "text/html; charset=utf-8",
    ".js": "text/javascript; charset=utf-8",
    ".css": "text/css; charset=utf-8",
    ".json": "application/json",
    ".svg": "image/svg+xml",
    ".png": "image/png",
    ".jpg": "image/jpeg",
    ".jpeg": "image/jpeg",
    ".webp": "image/webp",
    ".ico": "image/x-icon",
    ".txt": "text/plain; charset=utf-8",
}

CHUNK = 512


def c_octal(data: bytes) -> str:
    """把字节串写成 C 字符串字面量（分块拼接，避免超长字面量）。"""
    parts = []
    for start in range(0, len(data), CHUNK):
        chunk = data[start:start + CHUNK]
        escaped = "".join(
            chr(b) if 0x20 <= b < 0x7F and b not in (0x22, 0x5C) else "\\%03o" % b
            for b in chunk
        )
        parts.append('\n    "%s"' % escaped)
    return "".join(parts)


def symbol(path: str) -> str:
    name = path.lstrip("/").replace("/", "_").replace(".", "_").replace("-", "_")
    return "kData_" + name


def main() -> int:
    if len(sys.argv) != 3:
        print(__doc__.strip().splitlines()[0])
        return 2
    static_dir, output = sys.argv[1], sys.argv[2]

    files = []
    for root, _dirs, names in os.walk(static_dir):
        for name in sorted(names):
            full = os.path.join(root, name)
            rel = os.path.relpath(full, static_dir).replace(os.sep, "/")
            files.append(("/" + rel, full))
    files.sort()

    lines = [
        "// 由 server/tools/embed_assets.py 生成，不要手工修改。",
        '#include "assets.hpp"',
        "",
    ]
    for _path, full in files:
        with open(full, "rb") as fp:
            data = fp.read()
        lines.append("namespace {")
        lines.append("const char %s[] =%s;" % (symbol(_path), c_octal(data)))
        lines.append("}  // namespace")
        lines.append("")

    lines.append("extern const Asset kAssets[] = {")
    for _path, full in files:
        ext = os.path.splitext(full)[1].lower()
        mime = MIME.get(ext, "application/octet-stream")
        lines.append(
            '    {"%s", "%s", std::string_view(%s, sizeof %s - 1)},'
            % (_path, mime, symbol(_path), symbol(_path))
        )
    lines.append("};")
    lines.append("")
    lines.append("extern const size_t kAssetCount = sizeof(kAssets) / sizeof(kAssets[0]);")
    lines.append("")

    os.makedirs(os.path.dirname(os.path.abspath(output)), exist_ok=True)
    with open(output, "w", encoding="utf-8") as fp:
        fp.write("\n".join(lines))
    print("embedded %d assets -> %s" % (len(files), output))
    return 0


if __name__ == "__main__":
    sys.exit(main())
