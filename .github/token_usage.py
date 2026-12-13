#!/usr/bin/env python3
"""Measure and report minar.c and embedded --source token usage for CI."""
import argparse
import os
import subprocess
import sys
import tempfile

import tiktoken


def git(*args):
    return subprocess.check_output(["git", *args])


def has_minar_at(ref):
    if not ref or set(ref) == {"0"}:
        return False
    r = subprocess.run(
        ["git", "cat-file", "-e", f"{ref}:minar.c"],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )
    return r.returncode == 0


def minify(src_bytes, tmpdir):
    open(os.path.join(tmpdir, "minar.c"), "wb").write(src_bytes)
    inc = os.path.join(tmpdir, "minar_source.inc")
    if os.path.exists(inc):
        os.remove(inc)
    subprocess.check_call(["make", "-s", "-C", tmpdir, "minar_source.inc"])
    data = open(inc, encoding="utf-8").read().strip()
    return bytes(int(x) for x in data.split(",") if x)


def measure(src_bytes, tmpdir, enc_o200k, enc_cl100k):
    min_bytes = minify(src_bytes, tmpdir)
    raw_txt = src_bytes.decode("utf-8", errors="replace")
    min_txt = min_bytes.decode("utf-8", errors="replace")
    return {
        "raw": {
            "lines": len(raw_txt.splitlines()),
            "bytes": len(src_bytes),
            "o200k": len(enc_o200k.encode(raw_txt, disallowed_special=())),
            "cl100k": len(enc_cl100k.encode(raw_txt, disallowed_special=())),
        },
        "min": {
            "lines": len(min_txt.splitlines()),
            "bytes": len(min_bytes),
            "o200k": len(enc_o200k.encode(min_txt, disallowed_special=())),
            "cl100k": len(enc_cl100k.encode(min_txt, disallowed_special=())),
        },
    }


def fmt_delta(cur, prev, unit=""):
    if prev is None:
        return f"{cur:,}{unit}"
    d = cur - prev
    if d == 0:
        return f"{cur:,}{unit} (±0)"
    return f"{cur:,}{unit} ({d:+,})"


def fmt_diff(cur, prev):
    if prev is None:
        return "—"
    d = cur - prev
    return "±0" if d == 0 else f"{d:+,}"


def build_summary_table(cur, base, base_label):
    b_raw = base["raw"] if base else {}
    b_min = base["min"] if base else {}
    lines = [
        "| Target | Lines | Bytes | `o200k_base` | `cl100k_base` |",
        "| :--- | ---: | ---: | ---: | ---: |",
        (
            f"| `minar.c` (raw) | {fmt_delta(cur['raw']['lines'], b_raw.get('lines'))}"
            f" | {fmt_delta(cur['raw']['bytes'], b_raw.get('bytes'))}"
            f" | **{fmt_delta(cur['raw']['o200k'], b_raw.get('o200k'))}**"
            f" | {fmt_delta(cur['raw']['cl100k'], b_raw.get('cl100k'))} |"
        ),
        (
            f"| `--source` (embedded) | {fmt_delta(cur['min']['lines'], b_min.get('lines'))}"
            f" | {fmt_delta(cur['min']['bytes'], b_min.get('bytes'))}"
            f" | **{fmt_delta(cur['min']['o200k'], b_min.get('o200k'))}**"
            f" | {fmt_delta(cur['min']['cl100k'], b_min.get('cl100k'))} |"
        ),
    ]
    tok_save = 100.0 * (1.0 - cur["min"]["o200k"] / max(1, cur["raw"]["o200k"]))
    byte_save = 100.0 * (1.0 - cur["min"]["bytes"] / max(1, cur["raw"]["bytes"]))
    note = f"> Minification saves **{tok_save:.1f}%** tokens (`o200k_base`) and **{byte_save:.1f}%** bytes."
    if base_label:
        note += f" Base: `{base_label}`."
    lines.append("")
    lines.append(note)
    return "\n".join(lines)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--pr-comment", help="Write compact PR comment markdown to this path")
    ap.add_argument("--history", type=int, default=15, help="Number of recent minar.c commits to show")
    args = ap.parse_args()

    enc_o200k = tiktoken.get_encoding("o200k_base")
    enc_cl100k = tiktoken.get_encoding("cl100k_base")

    with tempfile.TemporaryDirectory() as tmpdir:
        open(os.path.join(tmpdir, "Makefile"), "wb").write(open("Makefile", "rb").read())

        cur = measure(open("minar.c", "rb").read(), tmpdir, enc_o200k, enc_cl100k)

        base_ref = os.environ.get("BASE_SHA", "").strip()
        if not has_minar_at(base_ref):
            base_ref = "HEAD~1" if has_minar_at("HEAD~1") else ""
        base = measure(git("show", f"{base_ref}:minar.c"), tmpdir, enc_o200k, enc_cl100k) if base_ref else None
        base_label = git("rev-parse", "--short", base_ref).decode().strip() if base_ref else ""

        log_out = git(
            "log", f"-n{args.history + 1}", "--format=%H\t%cs\t%s", "--", "minar.c"
        ).decode("utf-8", errors="replace").splitlines()
        rows = []
        for entry in log_out:
            sha, date, subj = entry.split("\t", 2)
            m = measure(git("show", f"{sha}:minar.c"), tmpdir, enc_o200k, enc_cl100k)
            rows.append((sha[:7], date, subj, m))

    table_md = build_summary_table(cur, base, base_label)
    hist_lines = [
        "### Recent `minar.c` history (`o200k_base`)",
        "",
        "| Commit | Date | `minar.c` | `--source` | Δ `--source` | Subject |",
        "| :--- | :--- | ---: | ---: | ---: | :--- |",
    ]
    for i, (short_sha, date, subj, m) in enumerate(rows[: args.history]):
        prev_min = rows[i + 1][3]["min"]["o200k"] if i + 1 < len(rows) else None
        clean_subj = subj.replace("|", "\\|")
        if len(clean_subj) > 64:
            clean_subj = clean_subj[:61] + "..."
        hist_lines.append(
            f"| `{short_sha}` | {date} | {m['raw']['o200k']:,} | {m['min']['o200k']:,}"
            f" | {fmt_diff(m['min']['o200k'], prev_min)} | {clean_subj} |"
        )

    full_md = f"## `minar.c` Token Usage\n\n{table_md}\n\n" + "\n".join(hist_lines) + "\n"
    sys.stdout.write(full_md)

    summary_path = os.environ.get("GITHUB_STEP_SUMMARY")
    if summary_path:
        with open(summary_path, "a", encoding="utf-8") as f:
            f.write(full_md)

    if args.pr_comment:
        pr_md = f"<!-- minar-token-usage -->\n### `minar.c` Token Usage\n\n{table_md}\n"
        with open(args.pr_comment, "w", encoding="utf-8") as f:
            f.write(pr_md)

    gh_out = os.environ.get("GITHUB_OUTPUT")
    if gh_out:
        release_note = (
            f"> **Token footprint (`o200k_base`):** `minar.c` **{cur['raw']['o200k']:,}** tokens"
            f" · `--source` **{cur['min']['o200k']:,}** tokens"
            f" ({cur['raw']['lines']:,} lines, {cur['raw']['bytes'] / 1024:.1f} KB)"
        )
        with open(gh_out, "a", encoding="utf-8") as f:
            f.write(f"release_note={release_note}\n")


if __name__ == "__main__":
    main()
