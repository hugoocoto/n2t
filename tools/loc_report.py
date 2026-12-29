"""Write a Markdown report and Shields endpoints for HEAD using docs/code-size.md."""

import argparse
from collections import defaultdict
from datetime import datetime, timezone
import json
from pathlib import Path
from subprocess import check_output
from tempfile import TemporaryDirectory


CATEGORIES = ("Production", "Tests", "Benchmarks", "Examples", "Generated", "Dependencies", "Support")
EXTENSIONS = ".c .h .cpp .hpp .inc .lua .zig .in .sh .py .qml .html .css .mk .yml".split()
SCRIPTS = {
    "tools/n2t-gen",
    "examples/external-app/n2t-counter",
    "examples/external-picker/n2t-alt-picker",
    "examples/external-viewer/n2t-alt-viewer",
}


def classify(p):
    if p.startswith("thirdparty/"):
        return "Dependencies", p.rsplit("/", 1)[0]
    if p.startswith("protocol/n2t_proto."):
        return "Generated", "protocol"
    if (p.startswith(("tests/", "protocol/tests/", "tools/bench/smoke-", "tools/cli/native/test_"))
            or p.startswith("tools/bench/test-") and p.endswith(".py")
            or p == "tools/bench/native/gpu-marker.c"):
        return "Tests", "tests" if p.startswith("tests/") else "/".join(p.split("/")[:2])
    if p.startswith("tools/bench/"):
        return "Benchmarks", "tools/bench"
    if p.startswith(("examples/", "contrib/")):
        return "Examples", p.split("/")[0]
    if p.startswith(("site/", ".github/")) or p.endswith(".mk") or p in {
        "Makefile", "tools/dist.sh", "tools/build-ghostty.sh", "tools/package-binaries.sh",
        "tools/ghostty-notices.py", "tools/loc_report.py", "tools/record-demo.sh",
    }:
        return "Support", "site" if p.startswith("site/") else "build, CI and packaging"
    if p.startswith("tools/gen/") or p == "tools/n2t-gen":
        return "Support", "generator and templates"
    if p.startswith(("plugins/", "tools/cli/")):
        return "Production", "/".join(p.split("/")[:2])
    return "Production", p if p.startswith("tools/") else p.split("/")[0]


def count(rev):
    groups = {}
    lines = 0
    with TemporaryDirectory() as tmp:
        entries = check_output(["git", "ls-tree", "-rz", "--full-tree", rev])
        root = Path(tmp, "source")
        for entry in entries.decode().split("\0")[:-1]:
            meta, p = entry.split("\t", 1)
            _, kind, oid = meta.split()
            if kind != "blob":
                continue
            if p not in SCRIPTS and p != "Makefile" and Path(p).suffix not in EXTENSIONS:
                continue
            name = p.removesuffix(".in")
            if name in groups:
                raise ValueError(f"Duplicate cloc input {name}")
            groups[name] = classify(p)
            data = check_output(["git", "cat-file", "blob", oid])
            dest = root / name
            dest.parent.mkdir(parents=True, exist_ok=True)
            dest.write_bytes(data)
            lines += data.count(b"\n") + int(bool(data) and not data.endswith(b"\n"))

        result = json.loads(check_output([
            "cloc", "--quiet", "--by-file", "--json", "--skip-uniqueness",
            "--timeout=0", "--force-lang=C,inc", ".",
        ], cwd=root))

    total = result.pop("SUM")
    result.pop("header")
    rows = {name.removeprefix("./"): row for name, row in result.items()}
    if rows.keys() != groups.keys():
        raise ValueError(f"Unexpected or missing cloc files {rows.keys() ^ groups.keys()}")
    if sum(total[k] for k in ("blank", "comment", "code")) != lines:
        raise ValueError(f"cloc totals {total} disagree with {lines} physical lines")
    return groups, rows, total["code"]


def table(column, items):
    return [
        f"| {column} | Files | LOC |",
        "| --- | ---: | ---: |",
        *(f"| {name} | {len(values):,} | {sum(values):,} |" for name, values in items),
    ]


def badge(path, label, loc, color):
    message = f"{loc / 1000:.1f}k" if loc >= 1000 else str(loc)
    data = {"schemaVersion": 1, "label": label, "message": message, "color": color}
    path.write_text(json.dumps(data) + "\n", encoding="utf-8")


def main():
    for path in ("tools/record-demo.sh", "tools/package-binaries.sh", "tools/ghostty-notices.py"):
        assert classify(path)[0] == "Support"
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    output = parser.parse_args().output
    rev = check_output(["git", "rev-parse", "HEAD"], text=True).strip()
    groups, rows, total = count(rev)
    categories = {category: [] for category in CATEGORIES}
    components = {category: defaultdict(list) for category in CATEGORIES}
    languages = defaultdict(list)
    for name, row in rows.items():
        category, component = groups[name]
        categories[category].append(row["code"])
        components[category][component].append(row["code"])
        languages[row["language"]].append(row)
    assert sum(map(sum, categories.values())) == total

    date = datetime.now(timezone.utc).date()
    report = [
        "# Code size", "", f"Commit `{rev}` · Generated {date} UTC", "",
        "LOC counts physical lines of code excluding blanks and comments, following `docs/code-size.md`.",
        "", "## By category", "",
        *table("Source category", categories.items()),
        f"| **Total** | **{len(rows):,}** | **{total:,}** |",
        "", "## By component",
    ]
    for category, parts in components.items():
        report.extend(["", f"### {category}", "", *table("Component", sorted(parts.items()))])
    report.extend([
        "", "## By language", "",
        "| Language | Files | Blank | Comment | LOC |",
        "| --- | ---: | ---: | ---: | ---: |",
    ])
    for language, files in sorted(languages.items()):
        blank = sum(row["blank"] for row in files)
        comment = sum(row["comment"] for row in files)
        code = sum(row["code"] for row in files)
        report.append(f"| {language} | {len(files):,} | {blank:,} | {comment:,} | {code:,} |")

    output.mkdir(parents=True, exist_ok=True)
    (output / "loc.md").write_text("\n".join(report) + "\n", encoding="utf-8")
    badge(output / "loc-prod.json", "production LOC", sum(categories["Production"]), "blue")
    badge(output / "loc-total.json", "total LOC", total, "informational")


if __name__ == "__main__":
    main()
