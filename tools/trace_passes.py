"""Turn a frame trace (Ctrl+F12, Logs/frame_trace_<time>.txt) into a pass list.

A pass is a run of consecutive draws writing the same render targets and depth buffer;
compute dispatches between them are grouped by their shader. For each pass: its draws, the
pixel/compute shaders it uses, the images it reads, and which earlier pass wrote each one.
This is the map for replacing the game's passes with host ones, back of the frame first.

    python tools/trace_passes.py <frame_trace.txt> [--frame 1] [--out passes.md]
"""

import argparse
import re
import sys
from collections import Counter, OrderedDict

ITEM = re.compile(r"^(C|D|DI|D\(indexed\)|DI\(indexed\))(\d+) (.*)$")
TARGET = re.compile(r"^  (rt\d+|depth) (0x[0-9a-f]+) (\d+x\d+)x\d+ .*?mips \d+ (\w+)")
IMAGE = re.compile(r"^    (0x[0-9a-f]+) image(\d+) (read|write) (0x[0-9a-f]+) (\d+x\d+)x\d+ .*?mips \d+ (\w+)")
BUFWRITE = re.compile(r"^    (0x[0-9a-f]+) buffer write (0x[0-9a-f]+) size (\d+)")


def read_frame(path, frame):
    lines, inside = [], False
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            if line.startswith("=== frame"):
                inside = line.split()[2] == str(frame)
                continue
            if inside:
                lines.append(line.rstrip("\n"))
    if not lines:
        sys.exit(f"frame {frame} not in {path}")
    return lines


def parse_items(lines):
    items, cur = [], None
    for line in lines:
        m = ITEM.match(line)
        if m:
            kind, index, rest = m.groups()
            fields = dict(kv.split("=", 1) for kv in rest.split() if "=" in kv)
            cur = {"kind": kind, "index": int(index), "fields": fields, "targets": [],
                   "reads": [], "writes": []}
            items.append(cur)
            continue
        if cur is None:
            continue
        if m := TARGET.match(line):
            slot, addr, size, fmt = m.groups()
            cur["targets"].append((slot, addr, size, fmt))
        elif m := IMAGE.match(line):
            _, _, rw, addr, size, fmt = m.groups()
            (cur["reads"] if rw == "read" else cur["writes"]).append((addr, size, fmt))
        elif m := BUFWRITE.match(line):
            cur["writes"].append((m.group(2), "buf", m.group(3)))
    return items


def signature(item):
    if item["kind"] == "C":
        return ("compute", item["fields"].get("cs"))
    return ("draw",) + tuple(sorted((s, a, f) for s, a, _, f in item["targets"]))


def group_passes(items):
    passes = []
    for item in items:
        sig = signature(item)
        if passes and passes[-1]["sig"] == sig:
            passes[-1]["items"].append(item)
        else:
            passes.append({"sig": sig, "items": [item]})
    return passes


def describe(passes):
    last_writer = {}  # (address, size, format) -> pass number
    out = []
    for n, p in enumerate(passes):
        items = p["items"]
        first, last = items[0], items[-1]
        is_compute = p["sig"][0] == "compute"
        shaders = Counter(i["fields"].get("cs" if is_compute else "ps") for i in items)
        vs = Counter(i["fields"].get("vs") for i in items if not is_compute)
        targets = OrderedDict()
        for i in items:
            for slot, addr, size, fmt in i["targets"]:
                targets[(slot, addr)] = (size, fmt)
        reads = OrderedDict()
        for i in items:
            for addr, size, fmt in i["reads"]:
                reads.setdefault(addr, (size, fmt))
        # The game reuses memory for images of other sizes and formats: matched on all three.
        produced_by = {a: last_writer[(a,) + v] for a, v in reads.items()
                       if (a,) + v in last_writer}
        out.append({"n": n, "compute": is_compute, "first": f"{first['kind']}{first['index']}",
                    "last": f"{last['kind']}{last['index']}", "count": len(items),
                    "shaders": shaders, "vs": vs, "targets": targets, "reads": reads,
                    "produced_by": produced_by})
        for i in items:
            for _, addr, size, fmt in i["targets"]:
                last_writer[(addr, size, fmt)] = n
            for addr, size, fmt in i["writes"]:
                last_writer[(addr, size, fmt)] = n
    return out


def collapse_compute(desc):
    """Merges runs of single-dispatch compute passes into one line each, for readability."""
    merged = []
    for d in desc:
        if d["compute"] and merged and merged[-1]["compute"] and merged[-1].get("run"):
            m = merged[-1]
            m["count"] += d["count"]
            m["last"] = d["last"]
            m["shaders"].update(d["shaders"])
            m["ns"].append(d["n"])
            for a, v in d["reads"].items():
                m["reads"].setdefault(a, v)
            m["produced_by"].update(d["produced_by"])
            continue
        d = dict(d, run=d["compute"], ns=[d["n"]])
        merged.append(d)
    return merged


def short(counter, limit=6):
    parts = [f"{h} x{c}" if c > 1 else f"{h}" for h, c in counter.most_common(limit)]
    if len(counter) > limit:
        parts.append(f"+{len(counter) - limit} more")
    return ", ".join(parts)


def render(desc, path, frame):
    lines = [f"# Passes of frame {frame}", "", f"From `{path}`.", "",
             "Draw passes: consecutive draws to the same targets. Compute runs merged.", ""]
    for d in collapse_compute(desc):
        label = "compute" if d["compute"] else "draw"
        ids = f"P{d['ns'][0]}" if len(d["ns"]) == 1 else f"P{d['ns'][0]}-P{d['ns'][-1]}"
        lines.append(f"## {ids} {label}: {d['first']}..{d['last']} ({d['count']} items)")
        if d["targets"]:
            for (slot, addr), (size, fmt) in d["targets"].items():
                lines.append(f"- writes {slot} `{addr}` {size} {fmt}")
        lines.append(f"- {'cs' if d['compute'] else 'ps'}: {short(d['shaders'])}")
        if not d["compute"]:
            lines.append(f"- vs: {short(d['vs'], 4)}")
        if d["reads"]:
            reads = []
            for addr, (size, fmt) in list(d["reads"].items())[:12]:
                src = f" <- P{d['produced_by'][addr]}" if addr in d["produced_by"] else ""
                reads.append(f"`{addr}` {size} {fmt}{src}")
            more = len(d["reads"]) - 12
            lines.append("- reads: " + "; ".join(reads) + (f"; +{more} more" if more > 0 else ""))
        lines.append("")
    return "\n".join(lines)


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("trace")
    ap.add_argument("--frame", type=int, default=1)
    ap.add_argument("--out")
    args = ap.parse_args()
    items = parse_items(read_frame(args.trace, args.frame))
    desc = describe(group_passes(items))
    text = render(desc, args.trace, args.frame)
    if args.out:
        with open(args.out, "w", encoding="utf-8") as f:
            f.write(text)
        print(f"{len(desc)} passes from {len(items)} items -> {args.out}")
    else:
        sys.stdout.write(text)


if __name__ == "__main__":
    main()
