#!/usr/bin/env python3
"""Generate src/data/ai_intel_groups.h from tools/ai-distill/intel.txt.

A chain is a set of map-name prefixes plus the boss selectors that read the
record. Membership is derived from the tree's own `trainerbattle_*` commands,
so a hack author never lists trainers by hand.

    python3 tools/ai-distill/intel_groups.py
    python3 tools/ai-distill/intel_groups.py --region frlg
    python3 tools/ai-distill/intel_groups.py --check

Only the compiled region's groups are emitted: trainer ids of the other region
do not exist as macros in this build.
"""

import argparse
import collections
import difflib
import glob
import os
import re
import sys

TRAINER_BATTLE = re.compile(
    r"trainerbattle_(?:single|double|no_intro|rematch)"
    r"(?:_with_2_pokemon)?\s+TRAINER_([A-Z0-9_]+)")


def read(tree, rel):
    with open(os.path.join(tree, rel), encoding="utf-8", errors="replace") as f:
        return f.read()


def party_classes(tree, region="emerald"):
    """TRAINER_ID -> class, from the compiled region's party file."""
    rel = "src/data/trainers_frlg.party" if region == "frlg" else "src/data/trainers.party"
    out = {}
    for block in re.split(r"^=== ", read(tree, rel), flags=re.M)[1:]:
        name = block.split(" ===")[0].strip()
        m = re.search(r"^Class:\s*(.+)$", block, re.M)
        out[name] = m.group(1).strip() if m else "Pkmn Trainer 1"
    return out


def map_trainers(tree):
    """map directory -> {TRAINER_ID} referenced by trainerbattle_* commands."""
    out = {}
    for path in sorted(glob.glob(os.path.join(tree, "data/maps/*/scripts.inc"))):
        map_name = os.path.basename(os.path.dirname(path))
        ids = {"TRAINER_" + t for t in TRAINER_BATTLE.findall(read(tree, path))}
        if ids:
            out[map_name] = ids
    return out


def map_constants(tree):
    """MAP_* constants that exist in the generated map header."""
    text = read(tree, "include/constants/map_groups.h")
    return set(re.findall(r"^\s+(MAP_[A-Z0-9_]+)\s*=", text, re.M))


def map_constant(map_name, constants):
    """PetalburgCity_Gym -> MAP_PETALBURG_CITY_GYM (FRLG dirs drop _Frlg)."""
    name = re.sub(r"_Frlg$", "", map_name)
    segments = [re.sub(r"(?<=[a-z])(?=[A-Z])", "_", s).upper()
                for s in name.split("_")]
    const = "MAP_" + "_".join(segments)
    if const not in constants:
        raise SystemExit(f"cannot resolve map '{map_name}' to a MAP_ constant "
                         f"(tried {const})")
    return const


def parse_sidecar(tree):
    groups = []
    for lineno, raw in enumerate(read(tree, "tools/ai-distill/intel.txt").splitlines(), 1):
        line = raw.split("#", 1)[0].strip()
        if not line:
            continue
        parts = line.split()
        if parts[0] != "group" or len(parts) < 3:
            raise SystemExit(f"{lineno}: bad group line")
        rec = {"id": int(parts[1]), "region": "emerald", "maps": [],
               "read": [], "weight": 0}
        for field in parts[2:]:
            key, _, value = field.partition(":")
            if key == "maps":
                rec["maps"] = [m for m in value.split(",") if m]
            elif key == "read":
                rec["read"] = [m for m in value.split(",") if m]
            elif key == "region":
                rec["region"] = value
            elif key == "weight":
                rec["weight"] = int(value)
            else:
                raise SystemExit(f"{lineno}: unknown field '{key}'")
        if not rec["maps"] or not rec["read"]:
            raise SystemExit(f"{lineno}: group needs maps: and read:")
        if not 0 <= rec["id"] <= 254:
            raise SystemExit(f"{lineno}: group id must fit u8")
        if not 0 <= rec["weight"] <= 255:
            raise SystemExit(f"{lineno}: weight must be 0..255")
        groups.append(rec)
    ids = [g["id"] for g in groups]
    if len(ids) != len(set(ids)):
        raise SystemExit("duplicate group id")
    return groups


def is_reader(trainer, selectors, classes):
    for sel in selectors:
        if sel.startswith("class:"):
            want = sel[len("class:"):].replace("_", " ")
            have = classes.get(trainer, "")
            if have == want or have.startswith(want + " "):
                return True
        elif sel == trainer:
            return True
    return False


def build(tree, region):
    groups = [g for g in parse_sidecar(tree) if g["region"] == region]
    classes = party_classes(tree, region)
    by_map = map_trainers(tree)
    constants = map_constants(tree)
    warnings = []
    members = []   # (trainer, group, role)
    maps = []      # (map constant, group, weight)
    for g in groups:
        writers, readers = set(), set()
        for prefix in g["maps"]:
            hit = [m for m in by_map if m.startswith(prefix)]
            if not hit:
                warnings.append(f"group {g['id']}: no map matches '{prefix}'")
            for map_name in hit:
                maps.append((map_constant(map_name, constants), g["id"], g["weight"]))
                for trainer in by_map[map_name]:
                    if is_reader(trainer, g["read"], classes):
                        readers.add(trainer)
                    else:
                        writers.add(trainer)
        if not readers:
            warnings.append(f"group {g['id']}: no reader matched {g['read']}")
        if not writers:
            warnings.append(f"group {g['id']}: no reporting trainers")
        for trainer in sorted(readers):
            members.append((trainer, g["id"], "AI_INTEL_ROLE_READER"))
        for trainer in sorted(writers):
            members.append((trainer, g["id"], "AI_INTEL_ROLE_WRITER"))
    members.sort(key=lambda m: (m[1], m[2], m[0]))
    maps = sorted(set(maps))
    warnings.sort()
    return groups, members, maps, warnings


def emit(groups, members, maps, warnings):
    max_group = max([g["id"] for g in groups], default=0)
    out = [
        "/* Generated by tools/ai-distill/intel_groups.py; edit",
        " * tools/ai-distill/intel.txt instead. */",
        "",
        "#ifndef GUARD_AI_INTEL_GROUPS_H",
        "#define GUARD_AI_INTEL_GROUPS_H",
        "",
    ]
    for w in warnings:
        out.append(f"// warning: {w}")
    if warnings:
        out.append("")
    out += [
        "// A trainer's chain membership and role.",
        "struct AiIntelGroupInfo",
        "{",
        "    u16 trainerId;",
        "    u8 group;",
        "    u8 role;",
        "};",
        "",
        "// Which maps belong to a chain (the record goes stale when the player",
        "// walks out of them).",
        "struct AiIntelGroupMap",
        "{",
        "    u16 mapId;",
        "    u8 group;",
        "    u8 weight;",
        "};",
        "",
        f"#define AI_INTEL_GROUP_COUNT {max_group}",
        "",
        "static const struct AiIntelGroupInfo sAiIntelGroups[] =",
        "{",
    ]
    for trainer, group, role in members:
        out.append(f"    {{{trainer}, {group}, {role}}},")
    if not members:
        out.append("    {TRAINER_NONE, 0, AI_INTEL_ROLE_NONE},")
    out += [
        "};",
        f"#define AI_INTEL_GROUP_MEMBER_COUNT {len(members)}",
        "",
        "static const struct AiIntelGroupMap sAiIntelGroupMaps[] =",
        "{",
    ]
    for const, group, weight in maps:
        out.append(f"    {{{const}, {group}, {weight}}},")
    if not maps:
        out.append("    {0, 0, 0},")
    out += [
        "};",
        f"#define AI_INTEL_GROUP_MAP_COUNT {len(maps)}",
        "",
        "#endif // GUARD_AI_INTEL_GROUPS_H",
        "",
    ]
    return "\n".join(out)


def main(argv):
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--tree", default=os.path.dirname(os.path.dirname(
        os.path.dirname(os.path.abspath(__file__)))))
    ap.add_argument("--region", default="emerald", choices=("emerald", "frlg"))
    ap.add_argument("--out", default=None)
    ap.add_argument("--check", action="store_true")
    args = ap.parse_args(argv)
    tree = args.tree
    out_rel = args.out or ("src/data/ai_intel_groups_frlg.h" if args.region == "frlg" else "src/data/ai_intel_groups.h")
    text = emit(*build(tree, args.region))
    path = os.path.join(tree, out_rel)
    if args.check:
        old = read(tree, out_rel) if os.path.exists(path) else ""
        if old != text:
            sys.stderr.write("".join(difflib.unified_diff(
                old.splitlines(True), text.splitlines(True),
                "current", "regenerated")))
            return 1
        return 0
    with open(path, "w", encoding="utf-8") as f:
        f.write(text)
    groups, members, maps, warnings = build(tree, args.region)
    for w in warnings:
        sys.stderr.write("warning: " + w + "\n")
    sys.stderr.write(f"{len(groups)} groups, {len(members)} trainers, "
                     f"{len(maps)} maps\n")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
