#!/usr/bin/env python3
# SPDX-License-Identifier: EUPL-1.2
"""Regenerates docs/trebucket-json.md from the built binary's `trebucket schema`.

Usage: python3 -I docs/gen-schema-md.py [path/to/trebucket]
"""
import json
import os
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BIN = sys.argv[1] if len(sys.argv) > 1 else os.path.join(ROOT, "build/src/trebucket")

schema = json.loads(subprocess.run([BIN, "schema"], check=True, capture_output=True, text=True).stdout)
defs = schema.get("$defs", {})

TOP = "trebucket.json (top level)"

# Sections: (name, object schema, intro).
sections = []
queued = set()

INTROS = {
    "version": "One way to run the game: a runner, an executable and where the files come from.",
    "source": "Where the game files come from. `type` picks the mode: `folder` runs in place; "
              "`archive` and `layers` build a throwaway work dir and keep changes in the data dirs.",
    "layer": "One entry of `source.layers`: an archive or a folder laid over the ones before it.",
    "wine": "Wine settings of a `runner: \"wine\"` version.",
    "command": "",
}


def anchor(heading):
    """GitHub's heading slug."""
    return "".join(c for c in heading.lower() if c.isalnum() or c in " -_").replace(" ", "-")


def queue(name, obj, intro=""):
    if name in queued:
        return
    queued.add(name)
    sections.append((name, obj, intro))


def ref_name(ref):
    return ref.rsplit("/", 1)[-1]


def type_of(s, where):
    """Short type text for a table cell; queues nested objects as sections."""
    if "$ref" in s:
        n = ref_name(s["$ref"])
        target = defs.get(n, {})
        if n == "command":
            return "command (array of strings)"
        queue(n, target, INTROS.get(n, ""))
        return f"[{n}](#{anchor(n)})"
    t = s.get("type")
    types = t if isinstance(t, list) else ([t] if t else [])
    if "properties" in s and "object" not in types:
        types = types + ["object"]
    out = []
    for ty in types:
        if ty == "array":
            items = s.get("items", {})
            out.append("array of " + type_of(items, where + "[]"))
        elif ty == "object":
            if "properties" in s:
                queue(where, s)
                out.append(f"[object](#{anchor(where)})")
            elif isinstance(s.get("additionalProperties"), dict):
                out.append("map of name → " + type_of(s["additionalProperties"], where + ".<name>"))
            else:
                out.append("object")
        else:
            out.append(ty)
    return " or ".join(out) if out else "any"


def constraints(s):
    c = []
    if "enum" in s:
        c.append("one of " + ", ".join(f"`{json.dumps(v)}`" for v in s["enum"]))
    if "default" in s:
        c.append(f"default `{json.dumps(s['default'])}`")
    if "minimum" in s and "maximum" in s:
        c.append(f"{s['minimum']}–{s['maximum']}")
    elif "minimum" in s:
        c.append(f"≥ {s['minimum']}")
    elif "maximum" in s:
        c.append(f"≤ {s['maximum']}")
    if s.get("pattern") == "^[0-9a-f]{64}$":
        c.append("64 hex digits")
    elif "pattern" in s:
        c.append(f"pattern `{s['pattern']}`")
    if s.get("minLength"):
        c.append("not empty")
    if s.get("minItems"):
        c.append(f"at least {s['minItems']} item" + ("s" if s["minItems"] > 1 else ""))
    return c


def cell(text):
    return text.replace("|", "\\|").replace("\n", " ")


def render(name, obj, intro):
    lines = []
    title = TOP if name == "" else name
    lines.append(f"## {title}")
    lines.append("")
    desc = obj.get("description") or intro
    if desc:
        lines.append(desc)
        lines.append("")
    req = set(obj.get("required", []))
    lines.append("| Key | Type | Description |")
    lines.append("|---|---|---|")
    for key in sorted(obj.get("properties", {}), key=lambda k: (k not in req, k)):
        s = obj["properties"][key]
        sub = (name + "." if name else "") + key
        ty = type_of(s, sub)
        # Item constraints read better next to the array.
        items = s.get("items", {}) if s.get("type") == "array" else {}
        d = s.get("description", "") or items.get("description", "")
        extra = constraints(s) + [x for x in constraints(items) if "$ref" not in items]
        if extra:
            d = (d + (" " if d else "") + "(" + "; ".join(extra) + ")").strip()
        k = f"`{key}`" + (" **required**" if key in req else "")
        lines.append(f"| {k} | {cell(ty)} | {cell(d)} |")
    for pattern, s in obj.get("patternProperties", {}).items():
        sub = (name + "." if name else "") + pattern
        lines.append(f"| `{pattern}` (pattern) | {cell(type_of(s, sub))} | {cell(s.get('description', ''))} |")
    extra = obj.get("additionalProperties")
    if extra is False:
        lines.append("")
        lines.append("No other keys are allowed.")
    lines.append("")
    return lines


queue("", schema)

out = [
    "# trebucket.json reference",
    "",
    "Generated from `trebucket schema` (JSON Schema "
    + schema.get("$schema", "").rsplit("/", 2)[-2]
    + f", `$id` {schema.get('$id', '')}); regenerate with `python3 -I docs/gen-schema-md.py` after "
    "changing src/core/schema.cpp. `trebucket validate` checks a file against it and against the files "
    "on disk.",
    "",
]
# Depth first: each object is followed by the objects it introduces.
body = []
order = []


def emit(section):
    order.append(section)
    start = len(sections)
    body.extend(render(*section))
    for child in sections[start:]:
        emit(child)


emit(sections[0])
sections = order
out.append("Sections: " + " · ".join(
    f"[{'top level' if n == '' else n}](#{anchor(TOP if n == '' else n)})"
    for n, _, _ in sections))
out.append("")
out += body
out.append("## command")
out.append("")
out.append(defs.get("command", {}).get("description", "") + " The first item is the program: a runner name, "
           "a name on PATH, or a path (relative to the working dir).")
out.append("")

path = os.path.join(ROOT, "docs/trebucket-json.md")
with open(path + ".new", "w") as f:
    f.write("\n".join(out).rstrip("\n") + "\n")
os.replace(path + ".new", path)
