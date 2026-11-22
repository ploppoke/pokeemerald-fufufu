#!/usr/bin/env python3
"""Offline opening-book & hand-plan generator for pokeemerald-expansion.

Reads ONLY the tracked repository tree (no arena required) and emits packed C
`static const` arrays in an `.inc` file (Apotris style).

Scopes (identical binary format and O(log N) runtime lookup for all three):
  --scope bosses                       boss trainers (default)
  --scope all                          every non-empty trainer in the region
  --scope ids TRAINER_A,TRAINER_B,...  explicit hand-picked trainer ids

Plan tiers (--tier):
  auto   (default) bosses get FULL plans (+ exact leads); ordinary route
         trainers get the CHEAP plan subset (orientation mixture, gimmick
         timing, one-line lead preference; no exact-lead table)
  full   every selected trainer gets a FULL plan
  cheap  every selected trainer gets a CHEAP plan

No decision entry is ever claimed as verified by this offline pass: the
verified-entries section is emitted as an explicit empty placeholder until
the arena populates and verifies lines.

Examples:
  python3 tools/ai-distill/book/make_book.py
  python3 tools/ai-distill/book/make_book.py --scope all --output /tmp/all.inc
  python3 tools/ai-distill/book/make_book.py --scope ids TRAINER_NORMAN_1,TRAINER_WALLACE
  python3 tools/ai-distill/book/make_book.py --check
"""

import argparse
import collections
import difflib
import glob
import json
import os
import random
import re
import sys
from pathlib import Path

# ---------------------------------------------------------------------------
# Format constants (must match include/battle_ai_book.h)

FORMAT_VERSION = 1

SCOPE_IDS_ENUM = {
    "bosses": 1,
    "all": 2,
    "ids": 3,
}

# Trainer record flags (u8)
FLAG_OFF = 1 << 0
FLAG_DOUBLES = 1 << 1
FLAG_HAS_LEAD_TABLE = 1 << 2
FLAG_FULL_PLAN = 1 << 3
FLAG_VERIFIED = 1 << 4
FLAG_IN_CHAIN = 1 << 5

# Orientations (must match include/constants/ai_intel.h)
ORIENTATIONS = ["SWEEPER", "SETUP", "SWAPPER", "TECHNICAL", "ANCHOR"]
ORIENT_NONE = 7

# Threat classes (4-bit mask per mon in Full Plan)
THREAT_FAST_PHYS = 1 << 0
THREAT_FAST_SPEC = 1 << 1
THREAT_BULKY_WALL = 1 << 2
THREAT_SETUP_SWEEPER = 1 << 3

# Gimmick kinds (3 bits) and timings (2 bits)
GIMMICK_NONE = 0
GIMMICK_MEGA = 1
GIMMICK_Z_MOVE = 2
GIMMICK_DYNAMAX = 3
GIMMICK_TERA = 4

GIMMICK_TIMING_NEVER = 0
GIMMICK_TIMING_ON_ENTRY = 1
GIMMICK_TIMING_WHEN_THREATENED = 2
GIMMICK_TIMING_ACE_FINISH = 3

# Lead preference reasons (3 bits, used in Cheap Plan)
LEAD_REASON_SLOT0 = 0
LEAD_REASON_FASTEST_OFFENSE = 1
LEAD_REASON_TYPE_MATCHUP = 2
LEAD_REASON_SETUP = 3
LEAD_REASON_PIVOT = 4
LEAD_REASON_ANCHOR = 5

EXACT_LEADS_PER_TABLE = 8
RECORD_STRIDE = 8
CHEAP_PLAN_BYTES = 3
FULL_PLAN_HEADER_BYTES = 2
FULL_PLAN_MON_BYTES = 3
LEAD_TABLE_BYTES = EXACT_LEADS_PER_TABLE * 2  # 16 B

# Projected verified-entry cost constants
PROJ_PAYLOAD_BYTES = 6
PROJ_ENTRY_BYTES = 2
PROJ_PAYLOADS_CAP = 12

BOSS_CLASSES = {
    "Leader", "Elite Four", "Champion", "Rival",
    "Aqua Leader", "Magma Leader", "Boss",
}

DEFAULT_METHOD_WEIGHTS = {
    "land_mons": 0.60,
    "water_mons": 0.25,
    "fishing_mons": 0.10,
    "rock_smash_mons": 0.05,
}

STARTERS_PRIOR = {
    "TREECKO": 0.010, "TORCHIC": 0.010, "MUDKIP": 0.010,
    "BULBASAUR": 0.005, "CHARMANDER": 0.005, "SQUIRTLE": 0.005,
}

# Physical/Special split for Pre-Gen 4 (when B_PHYSICAL_SPECIAL_SPLIT < GEN_4)
PRE_GEN4_SPECIAL_TYPES = {
    "FIRE", "WATER", "GRASS", "ELECTRIC", "PSYCHIC", "ICE", "DRAGON", "DARK",
}

STALL_BREAK_EFFECTS = {
    "EFFECT_TAUNT", "EFFECT_ENCORE", "EFFECT_TRICK", "EFFECT_LEECH_SEED",
    "EFFECT_TOXIC", "EFFECT_HAZE", "EFFECT_SUPER_FANG", "EFFECT_KNOCK_OFF",
    "EFFECT_PERISH_SONG", "EFFECT_ROAR", "EFFECT_WHIRLWIND",
}
STALL_BREAK_MOVES = {
    "MOVE_KNOCK_OFF", "MOVE_TOXIC", "MOVE_TAUNT", "MOVE_ENCORE",
    "MOVE_TRICK", "MOVE_SWITCHEROO", "MOVE_LEECH_SEED", "MOVE_SEISMIC_TOSS",
    "MOVE_NIGHT_SHADE", "MOVE_SUPER_FANG",
}
ANTI_SETUP_EFFECTS = {
    "EFFECT_HAZE", "EFFECT_ROAR", "EFFECT_ENCORE", "EFFECT_TAUNT",
    "EFFECT_YAWN", "EFFECT_COUNTER", "EFFECT_MIRROR_COAT",
    "EFFECT_CLEAR_SMOG", "EFFECT_TOPSY_TURVY", "EFFECT_DESTINY_BOND",
}
ANTI_SETUP_MOVES = {
    "MOVE_HAZE", "MOVE_ROAR", "MOVE_WHIRLWIND", "MOVE_DRAGON_TAIL",
    "MOVE_CIRCLE_THROW", "MOVE_ENCORE", "MOVE_TAUNT", "MOVE_YAWN",
    "MOVE_COUNTER", "MOVE_MIRROR_COAT", "MOVE_FAKE_OUT", "MOVE_CLEAR_SMOG",
}

# ---------------------------------------------------------------------------
# Helpers: FNV-1a hashing and file reading


def read_text(tree, rel):
    with open(os.path.join(tree, rel), encoding="utf-8", errors="replace") as f:
        return f.read()


def fnv1a_32_update(h, data):
    for b in data:
        h ^= b
        h = (h * 0x01000193) & 0xFFFFFFFF
    return h


def fnv1a_32(data):
    return fnv1a_32_update(0x811C9DC5, data)


def fnv1a_16_fold(h32):
    return ((h32 ^ (h32 >> 16)) & 0xFFFF)


def u16_le(v):
    v &= 0xFFFF
    return bytes((v & 0xFF, (v >> 8) & 0xFF))


def u32_le(v):
    v &= 0xFFFFFFFF
    return bytes((v & 0xFF, (v >> 8) & 0xFF, (v >> 16) & 0xFF, (v >> 24) & 0xFF))


def is_boss_class(cls_name):
    return any(cls_name == c or cls_name.startswith(c + " ") for c in BOSS_CLASSES)


def strip_c_comments(text):
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    text = re.sub(r"//[^\n]*", "", text)
    return text


# ---------------------------------------------------------------------------
# Config parser & AI_BOOK_GEN_TAG (must stay in sync with include/battle_ai_book.h)


# include/config/test.h force-enables gimmick forms, regional sub-forms and every
# species family in TESTING builds, so a test build fingerprints a different
# config than the ROM build whenever species_enabled.h is narrowed. --testing
# overlays test.h so `make check` and the generated table agree.
TESTING_OVERLAY = False


def parse_configs(tree, region):
    """Parse relevant config macros from include/config/*.h."""
    files = [
        "include/config/general.h",
        "include/config/species_enabled.h",
        "include/config/pokemon.h",
        "include/config/battle.h",
        "include/config/ai.h",
    ]
    raw_defs = {"TRUE": "1", "FALSE": "0"}
    for rel in files:
        text = strip_c_comments(read_text(tree, rel))
        for m in re.finditer(r"^[ \t]*#define[ \t]+([A-Z0-9_]+)[ \t]+([^\n]+)$", text, re.M):
            name, val = m.group(1), m.group(2).strip()
            if "(" in name or not val:
                continue
            raw_defs[name] = val
    if TESTING_OVERLAY:
        text = strip_c_comments(read_text(tree, "include/config/test.h"))
        for m in re.finditer(r"^[ \t]*#define[ \t]+([A-Z0-9_]+)[ \t]+([^\n]+)$", text, re.M):
            name, val = m.group(1), m.group(2).strip()
            if "(" in name or not val or name.startswith("GUARD_"):
                continue
            raw_defs[name] = val
    cache = {}

    def eval_macro(name, depth=0):
        if depth > 16:
            return 0
        if name in cache:
            return cache[name]
        if name not in raw_defs:
            return 0
        expr = raw_defs[name]
        # Substitute known tokens recursively
        def repl(m):
            tok = m.group(0)
            if tok in raw_defs and tok != name:
                return str(eval_macro(tok, depth + 1))
            return tok
        sub = re.sub(r"\b[A-Z_][A-Z0-9_]*\b", repl, expr)
        # Only evaluate safe integer arithmetic expressions
        if re.fullmatch(r"[\s0-9xXa-fA-FuUlL+\-*/()<>!=&|^~?:]+", sub):
            sub_py = re.sub(r"[uUlL]+\b", "", sub)
            try:
                val = int(eval(sub_py, {"__builtins__": None}, {}))
            except Exception:
                val = 0
        else:
            val = 0
        cache[name] = val
        return val

    keys = [
        "GEN_1", "GEN_2", "GEN_3", "GEN_4", "GEN_5", "GEN_6", "GEN_7",
        "GEN_8", "GEN_9", "GEN_CHAMPIONS", "GEN_LATEST",
        "P_GEN_1_POKEMON", "P_GEN_2_POKEMON", "P_GEN_3_POKEMON",
        "P_GEN_4_POKEMON", "P_GEN_5_POKEMON", "P_GEN_6_POKEMON",
        "P_GEN_7_POKEMON", "P_GEN_8_POKEMON", "P_GEN_9_POKEMON",
        "P_REGIONAL_FORMS",
        "P_MEGA_EVOLUTIONS", "P_PRIMAL_REVERSIONS", "P_ULTRA_BURST_FORMS",
        "P_GIGANTAMAX_FORMS", "P_TERA_FORMS",
        "P_UPDATED_TYPES", "P_UPDATED_STATS", "P_UPDATED_ABILITIES",
        "P_LVL_UP_LEARNSETS",
        "B_UPDATED_TYPE_MATCHUPS", "B_UPDATED_MOVE_DATA",
        "B_UPDATED_MOVE_TYPES", "B_PHYSICAL_SPECIAL_SPLIT",
        "B_TERA_ORB_ALWAYS_CHARGED", "B_FLAG_DYNAMAX_BATTLE",
        "B_FLAG_TERA_ORB_CHARGED", "B_MEGA_EVO_TURN_ORDER",
        "AI_ROLL_ATTACKING", "AI_ROLL_DEFENDING",
        "AI_CONSERVE_TERA_CHANCE_PER_MON",
    ]
    cfg = {k: eval_macro(k) for k in keys}
    cfg["IS_FRLG"] = 1 if region == "frlg" else 0
    # Cache all evaluated config macros (including P_FAMILY_*, P_*_CROSS_EVOS, etc.)
    # so species_info preprocessor conditionals match the C build.
    all_macros = {k: eval_macro(k) for k in raw_defs}
    all_macros["IS_FRLG"] = cfg["IS_FRLG"]
    cfg["ALL_MACROS"] = all_macros

    gimmick_mask = (
        ((1 if cfg["P_MEGA_EVOLUTIONS"] != 0 else 0) << 0)
        | ((1 if cfg["P_PRIMAL_REVERSIONS"] != 0 else 0) << 1)
        | ((1 if cfg["P_ULTRA_BURST_FORMS"] != 0 else 0) << 2)
        | ((1 if cfg["P_GIGANTAMAX_FORMS"] != 0 else 0) << 3)
        | ((1 if cfg["P_TERA_FORMS"] != 0 else 0) << 4)
        | ((1 if cfg["B_TERA_ORB_ALWAYS_CHARGED"] != 0 else 0) << 5)
        | ((1 if cfg["B_FLAG_DYNAMAX_BATTLE"] != 0 else 0) << 6)
        | ((1 if cfg["B_FLAG_TERA_ORB_CHARGED"] != 0 else 0) << 7)
    )
    species_gen_mask = (
        ((1 if cfg["P_GEN_1_POKEMON"] != 0 else 0) << 0)
        | ((1 if cfg["P_GEN_2_POKEMON"] != 0 else 0) << 1)
        | ((1 if cfg["P_GEN_3_POKEMON"] != 0 else 0) << 2)
        | ((1 if cfg["P_GEN_4_POKEMON"] != 0 else 0) << 3)
        | ((1 if cfg["P_GEN_5_POKEMON"] != 0 else 0) << 4)
        | ((1 if cfg["P_GEN_6_POKEMON"] != 0 else 0) << 5)
        | ((1 if cfg["P_GEN_7_POKEMON"] != 0 else 0) << 6)
        | ((1 if cfg["P_GEN_8_POKEMON"] != 0 else 0) << 7)
        | ((1 if cfg["P_GEN_9_POKEMON"] != 0 else 0) << 8)
        | ((1 if cfg["P_REGIONAL_FORMS"] != 0 else 0) << 9)
    )
    gen_tag_core = (
        ((gimmick_mask & 0xFF) << 24)
        | ((species_gen_mask & 0x3FF) << 14)
        | ((cfg["P_LVL_UP_LEARNSETS"] & 0xF) << 10)
        | ((cfg["B_UPDATED_TYPE_MATCHUPS"] & 0xF) << 6)
        | ((cfg["B_PHYSICAL_SPECIAL_SPLIT"] & 0xF) << 2)
        | ((1 if cfg["P_UPDATED_TYPES"] >= cfg["GEN_6"] else 0) << 1)
        | (cfg["IS_FRLG"] & 0x1)
    ) & 0xFFFFFFFF
    gen_tag = (
        gen_tag_core
        ^ (((cfg["P_UPDATED_STATS"] & 0xF) * 0x04010041) & 0xFFFFFFFF)
        ^ (((cfg["B_UPDATED_MOVE_DATA"] & 0xF) * 0x08020082) & 0xFFFFFFFF)
        ^ (((cfg["B_UPDATED_MOVE_TYPES"] & 0xF) * 0x10040104) & 0xFFFFFFFF)
    ) & 0xFFFFFFFF

    cfg["GIMMICK_MASK"] = gimmick_mask
    cfg["SPECIES_GEN_MASK"] = species_gen_mask
    cfg["GEN_TAG"] = gen_tag
    return cfg


# ---------------------------------------------------------------------------
# Enum / constant header parsers


def parse_enum_header(tree, rel, prefix):
    """Parse C enum + #define ints (handles aliases, MOVES_COUNT_GEN*, +N, auto-inc)."""
    text = strip_c_comments(read_text(tree, rel))
    all_syms = {}
    # First grab any simple #define INT constants in the header
    for m in re.finditer(r"^\s*#define\s+([A-Z][A-Z0-9_]*)\s+(0[xX][0-9a-fA-F]+|\d+)\b", text, re.M):
        all_syms[m.group(1)] = int(m.group(2), 0)

    # Strip preprocessor lines before scanning enum bodies
    no_pp = "\n".join(l for l in text.splitlines() if not l.lstrip().startswith("#"))
    for em in re.finditer(r"\benum\b[^{;]*\{(.*?)\}", no_pp, re.S):
        body = em.group(1)
        cur = 0
        for raw_item in body.split(","):
            item = raw_item.strip()
            if not item:
                continue
            if "=" in item:
                lhs, rhs = item.split("=", 1)
                name = lhs.strip()
                rhs = rhs.strip().strip("()")
                if not re.fullmatch(r"[A-Za-z_][A-Za-z0-9_]*", name):
                    continue
                if re.fullmatch(r"0[xX][0-9a-fA-F]+|\d+", rhs):
                    val = int(rhs, 0)
                elif rhs in all_syms:
                    val = all_syms[rhs]
                else:
                    mm = re.fullmatch(r"([A-Za-z_][A-Za-z0-9_]*)\s*([+-])\s*(\d+)", rhs)
                    if mm and mm.group(1) in all_syms:
                        delta = int(mm.group(3))
                        val = all_syms[mm.group(1)] + (delta if mm.group(2) == "+" else -delta)
                    else:
                        continue
                all_syms[name] = val
                cur = val + 1
            else:
                name = item
                if not re.fullmatch(r"[A-Za-z_][A-Za-z0-9_]*", name):
                    continue
                all_syms[name] = cur
                cur += 1
    return {k: v for k, v in all_syms.items() if k.startswith(prefix)}

def parse_define_ints(tree, rel, prefix):
    text = strip_c_comments(read_text(tree, rel))
    out = {}
    for m in re.finditer(
        r"^[ \t]*#define[ \t]+(" + re.escape(prefix) + r"[A-Z0-9_]+)[ \t]+(0[xX][0-9a-fA-F]+|\d+)\b",
        text,
        re.M,
    ):
        out[m.group(1)] = int(m.group(2), 0)
    return out


def build_name_lookup(const_map, prefix):
    """Build normalized Showdown-name -> constant-name lookup."""
    by_exact = {}
    by_alnum = {}
    for sym in sorted(const_map):
        tail = sym[len(prefix):]
        by_exact[tail] = sym
        alnum = re.sub(r"[^A-Z0-9]", "", tail)
        by_alnum.setdefault(alnum, sym)
    return by_exact, by_alnum


def resolve_symbol(raw_name, prefix, const_map, by_exact, by_alnum):
    s = raw_name.strip()
    if not s:
        return None
    if s in const_map:
        return s
    up = s.upper()
    if up in const_map:
        return up
    if up.startswith(prefix) and up in const_map:
        return up
    # Normalize spaces/hyphens/apostrophes/dots
    norm = re.sub(r"[^A-Z0-9]+", "_", up).strip("_")
    if prefix + norm in const_map:
        return prefix + norm
    if norm in by_exact:
        return by_exact[norm]
    alnum = re.sub(r"[^A-Z0-9]", "", up)
    if alnum in by_alnum:
        return by_alnum[alnum]
    # Special Showdown forms
    if prefix == "SPECIES_":
        if up.endswith("-F") or up.endswith(" F"):
            cand = prefix + re.sub(r"[^A-Z0-9]+", "_", up[:-2]).strip("_") + "_F"
            if cand in const_map:
                return cand
        if up.endswith("-M") or up.endswith(" M"):
            cand = prefix + re.sub(r"[^A-Z0-9]+", "_", up[:-2]).strip("_") + "_M"
            if cand in const_map:
                return cand
    return None


# ---------------------------------------------------------------------------
# Type chart, moves, items, species, learnsets


def parse_type_chart(tree, cfg):
    """Parse gTypeEffectivenessTable from src/data/types_info.h."""
    text = read_text(tree, "src/data/types_info.h")
    gen_tm = cfg["B_UPDATED_TYPE_MATCHUPS"]
    gen2, gen6 = cfg["GEN_2"], cfg["GEN_6"]
    sym_val = {
        "______": 1.0,
        "X(0.0)": 0.0,
        "X(0.5)": 0.5,
        "X(1.0)": 1.0,
        "X(2.0)": 2.0,
        "STL_RS": 1.0 if gen_tm >= gen6 else 0.5,
        "PSN_RS": 0.5 if gen_tm >= gen2 else 2.0,
        "BUG_RS": 1.0 if gen_tm >= gen2 else 2.0,
        "PSY_RS": 2.0 if gen_tm >= gen2 else 0.0,
        "FIR_RS": 0.5 if gen_tm >= gen2 else 1.0,
    }
    cols = [
        "NONE", "NORMAL", "FIGHTING", "FLYING", "POISON", "GROUND", "ROCK",
        "BUG", "GHOST", "STEEL", "MYSTERY", "FIRE", "WATER", "GRASS",
        "ELECTRIC", "PSYCHIC", "ICE", "DRAGON", "DARK", "FAIRY", "STELLAR",
    ]
    chart = {}
    for m in re.finditer(r"\[TYPE_([A-Z]+)\]\s*=\s*\{([^}]+)\}", text):
        atk = m.group(1)
        entries = [x.strip() for x in m.group(2).split(",") if x.strip()]
        if len(entries) != len(cols):
            continue
        chart[atk] = {cols[i]: sym_val.get(entries[i], 1.0) for i in range(len(cols))}
    return chart


def type_mult(chart, atk_type, def_types):
    row = chart.get(atk_type)
    if not row:
        return 1.0
    m = 1.0
    for dt in def_types:
        m *= row.get(dt, 1.0)
    return m


def _eval_gen_ternary(expr, cfg):
    """Resolve simple C ternaries like `B_UPDATED_MOVE_DATA >= GEN_6 ? 90 : 95`."""
    s = expr.strip()
    m = re.match(r"^\(?([A-Z0-9_]+)\s*(>=|<=|==|>|<)\s*([A-Z0-9_]+)\)?\s*\?\s*([^:]+):\s*(.+)$", s)
    if not m:
        return s
    lhs = cfg.get(m.group(1), 0)
    rhs = cfg.get(m.group(3), int(m.group(3)) if m.group(3).isdigit() else 0)
    op = m.group(2)
    cond = (
        (lhs >= rhs) if op == ">=" else
        (lhs <= rhs) if op == "<=" else
        (lhs == rhs) if op == "==" else
        (lhs > rhs) if op == ">" else
        (lhs < rhs)
    )
    branch = m.group(4) if cond else m.group(5)
    return _eval_gen_ternary(branch, cfg)


def parse_moves_info(tree, cfg):
    """Parse gMovesInfo from src/data/moves_info.h."""
    text = strip_c_comments(read_text(tree, "src/data/moves_info.h"))
    moves = {}
    pat = re.compile(r"\[(MOVE_[A-Z0-9_]+)\]\s*=\s*\{(.*?)\n    \},", re.S)
    phys_spec_split = cfg["B_PHYSICAL_SPECIAL_SPLIT"] >= cfg["GEN_4"]

    for m in pat.finditer(text):
        sym, body = m.group(1), m.group(2)

        def field(name, default):
            mm = re.search(r"\." + name + r"\s*=\s*([^,\n]+)", body)
            if not mm:
                return default
            return _eval_gen_ternary(mm.group(1).strip(), cfg)

        eff = field("effect", "EFFECT_HIT")
        pwr_s = field("power", "0")
        pm = re.search(r"-?\d+", pwr_s)
        power = int(pm.group()) if pm else 0
        mtype_s = field("type", "TYPE_NORMAL")
        tm = re.search(r"TYPE_([A-Z]+)", mtype_s)
        mtype = tm.group(1) if tm else "NORMAL"
        cat_s = field("category", "DAMAGE_CATEGORY_PHYSICAL")
        if "STATUS" in cat_s:
            cat = "STATUS"
        elif not phys_spec_split:
            cat = "SPECIAL" if mtype in PRE_GEN4_SPECIAL_TYPES else "PHYSICAL"
        elif "SPECIAL" in cat_s:
            cat = "SPECIAL"
        else:
            cat = "PHYSICAL"
        tgt_s = field("target", "TARGET_SELECTED")
        tgt_m = re.search(r"TARGET_[A-Z0-9_]+", tgt_s)
        target = tgt_m.group(0) if tgt_m else "TARGET_SELECTED"
        pri_s = field("priority", "0")
        prm = re.search(r"-?\d+", pri_s)
        priority = int(prm.group()) if prm else 0

        moves[sym] = {
            "effect": re.search(r"EFFECT_[A-Z0-9_]+", eff).group(0) if "EFFECT_" in eff else "EFFECT_HIT",
            "power": power,
            "type": mtype,
            "category": cat,
            "target": target,
            "priority": priority,
        }
    return moves


def parse_items_info(tree):
    """Parse holdEffect and secondaryId per ITEM_* from src/data/items.h."""
    text = strip_c_comments(read_text(tree, "src/data/items.h"))
    items = {}
    pat = re.compile(r"\[(ITEM_[A-Z0-9_]+)\]\s*=\s*\{(.*?)\n    \},", re.S)
    for m in pat.finditer(text):
        sym, body = m.group(1), m.group(2)
        he = re.search(r"\.holdEffect\s*=\s*(HOLD_EFFECT_[A-Z0-9_]+)", body)
        sec = re.search(r"\.secondaryId\s*=\s*([A-Z0-9_]+)", body)
        items[sym] = {
            "holdEffect": he.group(1) if he else "HOLD_EFFECT_NONE",
            "secondaryId": sec.group(1) if sec else "",
        }
    return items


def _eval_pp_cond(expr, macros):
    """Evaluate a C #if/#elif integer condition against config macros."""
    s = expr.strip()
    s = re.sub(r"defined\s*\(\s*([A-Za-z_][A-Za-z0-9_]*)\s*\)",
               lambda m: "1" if m.group(1) in macros else "0", s)
    s = re.sub(r"defined\s+([A-Za-z_][A-Za-z0-9_]*)",
               lambda m: "1" if m.group(1) in macros else "0", s)
    s = re.sub(r"\b[A-Za-z_][A-Za-z0-9_]*\b",
               lambda m: str(macros.get(m.group(0), 0)), s)
    s = s.replace("&&", " and ").replace("||", " or ")
    s = re.sub(r"!(?!=)", " not ", s)
    try:
        return bool(eval(s, {"__builtins__": None}, {}))
    except Exception:
        return True


def _preprocess_species_file(text, cfg):
    """Filter #if/#elif/#else/#endif and collect active local #defines."""
    macros = dict(cfg.get("ALL_MACROS", {}))
    local_defs = {}
    out_lines = []
    # Stack of [parent_active, this_active, any_branch_taken]
    stack = []

    def is_active():
        return all(frame[1] for frame in stack)

    for line in text.splitlines():
        s = line.strip()
        if s.startswith("#"):
            m = re.match(r"^#\s*(if|ifdef|ifndef|elif|else|endif|define)\b(.*)$", s)
            if m:
                kw, rest = m.group(1), m.group(2).strip()
                if kw == "if":
                    parent = is_active()
                    cond = _eval_pp_cond(rest, macros) if parent else False
                    stack.append([parent, parent and cond, cond])
                elif kw == "ifdef":
                    parent = is_active()
                    cond = (rest.split()[0] in macros) if (parent and rest) else False
                    stack.append([parent, parent and cond, cond])
                elif kw == "ifndef":
                    parent = is_active()
                    cond = (rest.split()[0] not in macros) if (parent and rest) else False
                    stack.append([parent, parent and cond, cond])
                elif kw == "elif" and stack:
                    parent, _, taken = stack[-1]
                    cond = (not taken and _eval_pp_cond(rest, macros)) if parent else False
                    stack[-1] = [parent, parent and cond, taken or cond]
                elif kw == "else" and stack:
                    parent, _, taken = stack[-1]
                    stack[-1] = [parent, parent and (not taken), True]
                elif kw == "endif" and stack:
                    stack.pop()
                elif kw == "define" and is_active():
                    dm = re.match(r"^([A-Za-z_][A-Za-z0-9_]*)(?:[ \t]+(.+))?$", rest)
                    if dm and "(" not in dm.group(1):
                        dname = dm.group(1)
                        dval = (dm.group(2) or "1").strip()
                        local_defs[dname] = dval
                        if re.fullmatch(r"0[xX][0-9a-fA-F]+|\d+", dval):
                            macros[dname] = int(dval, 0)
            continue
        if is_active():
            out_lines.append(line)
    return "\n".join(out_lines), local_defs


def _resolve_local_expr(expr, local_defs, cfg):
    """Expand local #defines and C ternaries in a species_info field expression."""
    s = expr.strip()
    for _ in range(4):
        changed = False
        def repl(m):
            nonlocal changed
            tok = m.group(0)
            if tok in local_defs:
                changed = True
                return local_defs[tok]
            return tok
        s = re.sub(r"\b[A-Z_][A-Z0-9_]*\b", repl, s)
        if not changed:
            break
    # Resolve any parenthesized or bare ternaries `COND ? A : B`
    def resolve_ternaries(txt):
        # Iteratively resolve inner ternaries
        for _ in range(6):
            m = re.search(
                r"([A-Z0-9_]+(?:\s*(?:>=|<=|==|>|<)\s*[A-Z0-9_]+)?(?:\s*(?:\|\||&&)\s*[A-Z0-9_]+\s*(?:>=|<=|==|>|<)\s*[A-Z0-9_]+)*)\s*\?\s*([^?:,)]+):\s*([^?:,)]+)",
                txt,
            )
            if not m:
                break
            cond_str, a_str, b_str = m.group(1), m.group(2).strip(), m.group(3).strip()
            chosen = a_str if _eval_pp_cond(cond_str, cfg.get("ALL_MACROS", cfg)) else b_str
            txt = txt[:m.start()] + chosen + txt[m.end():]
        return txt
    return resolve_ternaries(s)


def parse_species_info(tree, cfg):
    """Parse base stats, types, abilities, and learnset symbol from species_info.

    Evaluates #if/#else/#endif and local #defines so disabled families (e.g.
    P_GEN_4_POKEMON=FALSE) are omitted and P_UPDATED_TYPES / P_UPDATED_STATS
    match the compiled build.
    """
    stats = {}
    pattern = os.path.join(tree, "src/data/pokemon/species_info/gen_*_families.h")
    entry_re = re.compile(r"\[(SPECIES_[A-Z0-9_]+)\]\s*=\s*\{(.*?)\n    \},", re.S)
    for path in sorted(glob.glob(pattern)):
        with open(path, encoding="utf-8", errors="replace") as f:
            raw_text = strip_c_comments(f.read())
        text, local_defs = _preprocess_species_file(raw_text, cfg)
        for m in entry_re.finditer(text):
            sym, body = m.group(1), m.group(2)

            def gstat(key):
                mm = re.search(r"\." + key + r"\s*=\s*([^,\n]+)", body)
                if not mm:
                    return 0
                val = _resolve_local_expr(mm.group(1), local_defs, cfg)
                dm = re.search(r"\d+", val)
                return int(dm.group()) if dm else 0

            types_m = re.search(r"\.types\s*=\s*([^\n]+)", body)
            if types_m:
                raw_t = _resolve_local_expr(types_m.group(1), local_defs, cfg)
                tlist = []
                for t in re.findall(r"TYPE_([A-Z]+)", raw_t):
                    if t not in tlist:
                        tlist.append(t)
                    if len(tlist) == 2:
                        break
            else:
                tlist = ["NORMAL"]
            abil_m = re.search(r"\.abilities\s*=\s*\{([^}]+)\}", body)
            abils = re.findall(r"ABILITY_[A-Z0-9_]+", abil_m.group(1)) if abil_m else ["ABILITY_NONE"]
            ls_m = re.search(r"\.levelUpLearnset\s*=\s*(s[A-Za-z0-9_]+)", body)
            stats[sym] = {
                "hp": gstat("baseHP"),
                "atk": gstat("baseAttack"),
                "df": gstat("baseDefense"),
                "spa": gstat("baseSpAttack"),
                "spd": gstat("baseSpDefense"),
                "spe": gstat("baseSpeed"),
                "types": tlist if tlist else ["NORMAL"],
                "abilities": abils,
                "learnset": ls_m.group(1) if ls_m else None,
            }
    return stats


def parse_level_up_learnsets(tree, cfg):
    """Parse level-up learnsets for the active P_LVL_UP_LEARNSETS generation."""
    gen_idx = cfg["P_LVL_UP_LEARNSETS"] + 1  # GEN_1=0 -> gen_1.h .. GEN_9=8 -> gen_9.h
    gen_num = max(1, min(9, gen_idx))
    rel = f"src/data/pokemon/level_up_learnsets/gen_{gen_num}.h"
    if not os.path.exists(os.path.join(tree, rel)):
        rel = "src/data/pokemon/level_up_learnsets/gen_9.h"
    text = strip_c_comments(read_text(tree, rel))
    learnsets = {}
    pat = re.compile(
        r"static const struct LevelUpMove\s+(s[A-Za-z0-9_]+)\[\]\s*=\s*\{(.*?)\};",
        re.S,
    )
    mv_re = re.compile(r"LEVEL_UP_MOVE\(\s*(\d+)\s*,\s*(MOVE_[A-Z0-9_]+)\s*\)")
    for m in pat.finditer(text):
        sym = m.group(1)
        entries = [(int(lv), mv) for lv, mv in mv_re.findall(m.group(2))]
        learnsets[sym] = entries
    return learnsets


def default_moves_for_level(learnsets, species_entry, level):
    """Match engine GiveBoxMonInitialMoveset: last 4 distinct moves at <= level."""
    if not species_entry or not species_entry.get("learnset"):
        return []
    entries = learnsets.get(species_entry["learnset"], [])
    slots = []
    for lv, mv in entries:
        if lv == 0 or lv > level:
            continue
        if mv in slots:
            continue
        if len(slots) < 4:
            slots.append(mv)
        else:
            slots = slots[1:] + [mv]
    return slots


# ---------------------------------------------------------------------------
# Orientation classifier (exact mirror of src/ai_intel.c:AiIntel_ClassifyMon)


def parse_orientation_rules(tree):
    text = read_text(tree, "tools/ai-distill/intel_orientation_rules.txt")
    rows = {"effect": {}, "move": {}, "holdEffect": {}, "ability": {}}
    scalars = collections.defaultdict(lambda: [0] * len(ORIENTATIONS))
    strong_power = 90
    for raw in text.splitlines():
        line = raw.split("#", 1)[0].strip()
        if not line:
            continue
        parts = line.split()
        if parts[0] == "power":
            strong_power = int(parts[1])
        elif parts[0] == "scalar":
            ori, name, w = parts[1], parts[2], int(parts[3])
            scalars[name][ORIENTATIONS.index(ori)] = w
        elif parts[0] in ORIENTATIONS and len(parts) == 3:
            ori, sel, w = parts[0], parts[1], int(parts[2])
            kind, sym = sel.split(":", 1)
            row = rows[kind].setdefault(sym, [0] * len(ORIENTATIONS))
            row[ORIENTATIONS.index(ori)] = w
    return rows, scalars, strong_power


def classify_mon(moves_list, item_hold_effect, ability_sym, level, ref_level,
                 sp_stats, band_p75_speed, rules, moves_info):
    """Exact mirror of AiIntel_ClassifyMon (src/ai_intel.c) over the mon's set."""
    rows, scalars, strong_power = rules
    acc = [0] * len(ORIENTATIONS)
    has_set = False

    def add(vec):
        if vec:
            for i in range(len(ORIENTATIONS)):
                acc[i] += vec[i]

    for mv in moves_list:
        if not mv or mv == "MOVE_NONE":
            continue
        w = rows["move"].get(mv)
        mi = moves_info.get(mv)
        if w is None and mi is not None:
            if mi["effect"] == "EFFECT_STAT_CHANGE":
                w = scalars["self_boost"] if mi["target"] == "TARGET_USER" else scalars["foe_drop"]
            else:
                w = rows["effect"].get(mi["effect"])
        add(w)
        has_set = True
        if mi is not None and mi["power"] >= strong_power:
            add(scalars["strong_move"])

    if item_hold_effect and item_hold_effect != "HOLD_EFFECT_NONE":
        add(rows["holdEffect"].get(item_hold_effect))
        has_set = True

    if ability_sym and ability_sym != "ABILITY_NONE":
        add(rows["ability"].get(ability_sym))
        has_set = True

    if not has_set:
        return [0] * len(ORIENTATIONS)

    if sp_stats and sp_stats["spe"] >= band_p75_speed and band_p75_speed > 0:
        add(scalars["outsped"])
    if ref_level and level + 2 >= ref_level:
        add(scalars["level_ahead"])
    if sp_stats:
        bulk = (sp_stats["hp"] + sp_stats["df"] + sp_stats["spd"]) / 3.0
        if bulk >= 90:
            add(scalars["damage_low"])

    total = sum(acc)
    if total == 0:
        return [0] * len(ORIENTATIONS)
    return [min(255, (a * 255) // total) for a in acc]


def encode_orientation_mixture(weights):
    """Pack 5-element orientation mixture into 1 byte: prim(3) | sec(3) | shareQ(2)."""
    total = sum(weights)
    if total == 0:
        return (ORIENT_NONE) | (ORIENT_NONE << 3)
    ranked = sorted(range(len(weights)), key=lambda i: (-weights[i], i))
    p = ranked[0]
    s = ranked[1] if weights[ranked[1]] > 0 else ORIENT_NONE
    share = weights[p] / float(total)
    q = 3 if share >= 0.80 else (2 if share >= 0.60 else (1 if share >= 0.40 else 0))
    return (p & 7) | ((s & 7) << 3) | ((q & 3) << 6)


# ---------------------------------------------------------------------------
# Trainer party parser (exact Showdown syntax)


def parse_trainers_party(tree, region, species_ids, move_ids, item_ids,
                         ability_ids, type_ids):
    """Parse trainers.party (or trainers_frlg.party) into canonical records."""
    rel = "src/data/trainers_frlg.party" if region == "frlg" else "src/data/trainers.party"
    text = re.sub(r"/\*.*?\*/", "", read_text(tree, rel), flags=re.S)

    sp_ex, sp_al = build_name_lookup(species_ids, "SPECIES_")
    mv_ex, mv_al = build_name_lookup(move_ids, "MOVE_")
    it_ex, it_al = build_name_lookup(item_ids, "ITEM_")
    ab_ex, ab_al = build_name_lookup(ability_ids, "ABILITY_")
    ty_ex, ty_al = build_name_lookup(type_ids, "TYPE_")

    trainers = {}
    for block in re.split(r"^=== ", text, flags=re.M)[1:]:
        tid_name = block.split(" ===", 1)[0].strip()
        rest = block.split(" ===", 1)[1]
        paragraphs = re.split(r"\n\s*\n", rest.strip())
        header_lines = [l.strip() for l in paragraphs[0].splitlines() if l.strip()]

        rec = {
            "id_name": tid_name,
            "class": "Pkmn Trainer 1",
            "doubles": False,
            "ai": [],
            "field_items": 0,
            "party": [],
        }
        for line in header_lines:
            if line.startswith("Class:"):
                rec["class"] = line.split(":", 1)[1].strip()
            elif line.startswith("Double Battle:"):
                rec["doubles"] = line.split(":", 1)[1].strip().lower() in ("yes", "double")
            elif line.startswith("Battle Type:"):
                rec["doubles"] = "double" in line.lower()
            elif line.startswith("AI:"):
                rec["ai"] = [x.strip() for x in line.split(":", 1)[1].split("/") if x.strip()]
            elif line.startswith("Items:"):
                rec["field_items"] = max(1, line.count("/") + 1)

        for p in paragraphs[1:]:
            mlines = [l.strip() for l in p.splitlines() if l.strip()]
            if not mlines:
                continue
            head = mlines[0]
            held_item = "ITEM_NONE"
            if "@" in head:
                head_left, item_raw = head.split("@", 1)
                resolved_it = resolve_symbol(item_raw, "ITEM_", item_ids, it_ex, it_al)
                if resolved_it:
                    held_item = resolved_it
            else:
                head_left = head
            # Strip gender markers (M)/(F)
            head_clean = re.sub(r"\s*\([MF]\)\s*$", "", head_left.strip())
            # Handle "Nickname (Species)"
            m_nick = re.search(r"\(([^()]+)\)\s*$", head_clean)
            sp_raw = m_nick.group(1) if m_nick else head_clean
            sp_sym = resolve_symbol(sp_raw, "SPECIES_", species_ids, sp_ex, sp_al)
            if not sp_sym:
                raise ValueError(f"{tid_name}: unresolved species '{sp_raw}' in line '{head}'")

            mon = {
                "species": sp_sym,
                "level": 100,
                "held_item": held_item,
                "ability": "ABILITY_NONE",
                "explicit_moves": [],
                "tera_type": "TYPE_MYSTERY",
                "should_dynamax": False,
                "gigantamax": False,
            }
            for ml in mlines[1:]:
                if ml.startswith("Level:"):
                    mon["level"] = int(re.search(r"\d+", ml).group())
                elif ml.startswith("Ability:"):
                    ab_raw = ml.split(":", 1)[1].strip()
                    ab_sym = resolve_symbol(ab_raw, "ABILITY_", ability_ids, ab_ex, ab_al)
                    if ab_sym:
                        mon["ability"] = ab_sym
                elif ml.startswith("Tera Type:"):
                    ty_raw = ml.split(":", 1)[1].strip()
                    ty_sym = resolve_symbol(ty_raw, "TYPE_", type_ids, ty_ex, ty_al)
                    if ty_sym:
                        mon["tera_type"] = ty_sym
                elif ml.startswith("Dynamax Level:"):
                    mon["should_dynamax"] = True
                elif ml.startswith("Gigantamax:"):
                    if ml.split(":", 1)[1].strip().lower() == "yes":
                        mon["gigantamax"] = True
                        mon["should_dynamax"] = True
                elif ml.startswith("- "):
                    mv_raw = ml[2:].strip()
                    mv_sym = resolve_symbol(mv_raw, "MOVE_", move_ids, mv_ex, mv_al)
                    if not mv_sym:
                        raise ValueError(f"{tid_name}: unresolved move '{mv_raw}'")
                    if len(mon["explicit_moves"]) < 4:
                        mon["explicit_moves"].append(mv_sym)
            rec["party"].append(mon)
        trainers[tid_name] = rec
    return trainers


def canonical_party_hash(rec, cfg, species_ids, move_ids, item_ids,
                         ability_ids, type_ids):
    """FNV-1a-16 over struct Trainer canonical fields + config GEN_TAG.

    Must match src/battle_ai_book.c:AiBook_HashTrainer byte-for-byte.
    """
    buf = bytearray()
    buf.extend(u32_le(cfg["GEN_TAG"]))
    buf.append(len(rec["party"]) & 0xFF)
    buf.append(1 if rec["doubles"] else 0)
    for mon in rec["party"]:
        buf.extend(u16_le(species_ids[mon["species"]]))
        buf.append(mon["level"] & 0xFF)
        buf.extend(u16_le(item_ids[mon["held_item"]]))
        buf.extend(u16_le(ability_ids[mon["ability"]]))
        for i in range(4):
            mv = mon["explicit_moves"][i] if i < len(mon["explicit_moves"]) else "MOVE_NONE"
            buf.extend(u16_le(move_ids[mv]))
        # Default teraType in struct TrainerMon is 0 (TYPE_NONE) when unset in party
        tera_val = 0 if mon["tera_type"] == "TYPE_MYSTERY" else type_ids[mon["tera_type"]]
        buf.append(tera_val & 0xFF)
        gflags = (1 if mon["should_dynamax"] else 0) | ((1 if mon["gigantamax"] else 0) << 1)
        buf.append(gflags)
    return fnv1a_16_fold(fnv1a_32(buf))


# ---------------------------------------------------------------------------
# Player lead distribution prior & chain membership


def parse_encounters(tree):
    with open(os.path.join(tree, "src/data/wild_encounters.json"), encoding="utf-8") as f:
        doc = json.load(f)
    group = doc["wild_encounter_groups"][0]
    rates = {f["type"]: f["encounter_rates"] for f in group["fields"]}
    maps = []
    for enc in group["encounters"]:
        mass = collections.Counter()
        max_level = 0
        for method, weight in sorted(DEFAULT_METHOD_WEIGHTS.items()):
            table = enc.get(method)
            if not table:
                continue
            slots = rates[method]
            total = float(sum(slots))
            for i, mon in enumerate(table["mons"]):
                sp = mon["species"]  # SPECIES_*
                mass[sp] += weight * slots[i] / total
                max_level = max(max_level, mon["max_level"])
        if mass:
            maps.append({"map": enc["map"], "max_level": max_level, "mass": dict(mass)})
    maps.sort(key=lambda m: m["map"])
    return maps


def compute_band_priors(species_info, maps, bands):
    """Deterministic (seed=7) lead distribution & threat prototypes per 5-level band."""
    priors = {}
    for band in sorted(bands):
        reach = [m for m in maps if m["max_level"] <= band + 3]
        mass = collections.Counter()
        for m in reach:
            for sp, v in m["mass"].items():
                if sp in species_info:
                    mass[sp] += v
        for sp_short, w in sorted(STARTERS_PRIOR.items()):
            sp_sym = "SPECIES_" + sp_short
            if sp_sym in species_info:
                mass[sp_sym] += w
        total = sum(mass.values())
        if total <= 0:
            priors[band] = {
                "top_leads": [],
                "p75_speed": 75,
                "phys_types": ["NORMAL", "FIGHTING"],
                "spec_types": ["WATER", "PSYCHIC"],
                "bulky_types": ["WATER", "NORMAL"],
            }
            continue
        order = sorted(((k, v / total) for k, v in mass.items()), key=lambda kv: (-kv[1], kv[0]))
        pop = [kv[0] for kv in order]
        wts = [kv[1] for kv in order]
        rng = random.Random(7)
        lead_counts = collections.Counter()

        def lscore(sp):
            s = species_info[sp]
            return s["spe"] + max(s["atk"], s["spa"])

        for _ in range(4000):
            party = rng.choices(pop, weights=wts, k=6)
            lead_counts[max(party, key=lscore)] += 1

        top_leads = [
            sp for sp, _ in sorted(lead_counts.items(), key=lambda kv: (-kv[1], kv[0]))[:EXACT_LEADS_PER_TABLE]
        ]

        speeds = sorted(species_info[sp]["spe"] for sp in pop)
        p75_speed = speeds[(len(speeds) * 3) // 4] if speeds else 75

        phys_t = collections.Counter()
        spec_t = collections.Counter()
        bulky_t = collections.Counter()
        for sp, w in order:
            s = species_info[sp]
            bulk = (s["hp"] + s["df"] + s["spd"]) / 3.0
            if s["atk"] >= s["spa"] + 10:
                for t in s["types"]:
                    phys_t[t] += w
            if s["spa"] >= s["atk"] + 10:
                for t in s["types"]:
                    spec_t[t] += w
            if bulk >= 75:
                for t in s["types"]:
                    bulky_t[t] += w

        def top_types(counter, fallback):
            if not counter:
                return fallback
            return [t for t, _ in sorted(counter.items(), key=lambda kv: (-kv[1], kv[0]))[:4]]

        priors[band] = {
            "top_leads": top_leads,
            "p75_speed": p75_speed,
            "phys_types": top_types(phys_t, ["NORMAL", "FIGHTING", "GROUND", "FLYING"]),
            "spec_types": top_types(spec_t, ["WATER", "GRASS", "ELECTRIC", "PSYCHIC"]),
            "bulky_types": top_types(bulky_t, ["WATER", "NORMAL", "ROCK", "GRASS"]),
        }
    return priors


def parse_chain_trainers(tree, region):
    """Parse trainer ids belonging to any crony-intel chain (tools/ai-distill/intel.txt)."""
    rel = "tools/ai-distill/intel.txt"
    if not os.path.exists(os.path.join(tree, rel)):
        return set()
    prefixes = []
    for raw in read_text(tree, rel).splitlines():
        line = raw.split("#", 1)[0].strip()
        if not line or not line.startswith("group"):
            continue
        fields = dict(tok.split(":", 1) for tok in line.split()[2:] if ":" in tok)
        if fields.get("region", "emerald") != region:
            continue
        prefixes.extend(m for m in fields.get("maps", "").split(",") if m)
    pat = re.compile(
        r"trainerbattle_(?:single|double|no_intro|rematch)"
        r"(?:_with_2_pokemon)?\s+(TRAINER_[A-Z0-9_]+)"
    )
    members = set()
    for path in sorted(glob.glob(os.path.join(tree, "data/maps/*/scripts.inc"))):
        map_name = os.path.basename(os.path.dirname(path))
        if any(map_name.startswith(p) for p in prefixes):
            with open(path, encoding="utf-8", errors="replace") as f:
                members.update(pat.findall(f.read()))
    return members


def parse_exclude_file(path, trainers):
    """Parse optional exclude.txt (TRAINER_X, class:Leader, boss:, band:>=60)."""
    excluded = set()
    if not path or not os.path.exists(path):
        return excluded
    with open(path, encoding="utf-8", errors="replace") as f:
        for raw in f:
            line = raw.split("#", 1)[0].strip()
            if not line:
                continue
            if line in trainers:
                excluded.add(line)
            elif line == "boss:":
                for tid, r in trainers.items():
                    if is_boss_class(r["class"]):
                        excluded.add(tid)
            elif line.startswith("class:"):
                want = line[6:].replace("_", " ").strip()
                for tid, r in trainers.items():
                    if r["class"] == want or r["class"].startswith(want + " "):
                        excluded.add(tid)
            elif line.startswith("band:>="):
                thr = int(line[7:].strip())
                for tid, r in trainers.items():
                    mx = max((m["level"] for m in r["party"]), default=0)
                    if mx >= thr:
                        excluded.add(tid)
    return excluded


# ---------------------------------------------------------------------------
# Hand plan builder (Full Plan vs Cheap Plan)


def detect_gimmick(mon, moves_list, cfg, items_info, is_ace, is_lead, orient_weights):
    """Determine (gimmick_kind, gimmick_timing) respecting generation configs."""
    he = items_info.get(mon["held_item"], {}).get("holdEffect", "HOLD_EFFECT_NONE")

    # 1. Mega Evolution (requires P_MEGA_EVOLUTIONS enabled)
    if cfg["P_MEGA_EVOLUTIONS"] != 0:
        is_ray_mega = (mon["species"] == "SPECIES_RAYQUAZA" and "MOVE_DRAGON_ASCENT" in moves_list)
        if he == "HOLD_EFFECT_MEGA_STONE" or is_ray_mega:
            if orient_weights[ORIENTATIONS.index("ANCHOR")] >= 128:
                timing = GIMMICK_TIMING_WHEN_THREATENED
            elif is_ace and not is_lead:
                timing = GIMMICK_TIMING_ACE_FINISH
            else:
                timing = GIMMICK_TIMING_ON_ENTRY
            return GIMMICK_MEGA, timing

    # 2. Z-Move (requires Z-Crystal held item and Gen 7+ enabled)
    if cfg["GEN_LATEST"] >= cfg["GEN_7"] and he == "HOLD_EFFECT_Z_CRYSTAL":
        if orient_weights[ORIENTATIONS.index("TECHNICAL")] >= 128:
            timing = GIMMICK_TIMING_WHEN_THREATENED
        else:
            timing = GIMMICK_TIMING_ACE_FINISH
        return GIMMICK_Z_MOVE, timing

    # 3. Dynamax (requires Dynamax/Gigantamax enabled and mon marked shouldDynamax)
    dynamax_cfg_on = (cfg["P_GIGANTAMAX_FORMS"] != 0 or cfg["B_FLAG_DYNAMAX_BATTLE"] != 0)
    if dynamax_cfg_on and mon["should_dynamax"]:
        if is_ace or orient_weights[ORIENTATIONS.index("SETUP")] >= 96:
            timing = GIMMICK_TIMING_ACE_FINISH
        elif orient_weights[ORIENTATIONS.index("ANCHOR")] >= 96:
            timing = GIMMICK_TIMING_WHEN_THREATENED
        else:
            timing = GIMMICK_TIMING_ON_ENTRY
        return GIMMICK_DYNAMAX, timing

    # 4. Terastallization (requires P_TERA_FORMS enabled and mon given a Tera Type)
    tera_cfg_on = (cfg["P_TERA_FORMS"] != 0)
    if tera_cfg_on and mon["tera_type"] != "TYPE_MYSTERY":
        if is_ace or orient_weights[ORIENTATIONS.index("SWEEPER")] >= 128:
            timing = GIMMICK_TIMING_ACE_FINISH
        elif is_lead and orient_weights[ORIENTATIONS.index("SETUP")] >= 96:
            timing = GIMMICK_TIMING_ON_ENTRY
        else:
            timing = GIMMICK_TIMING_WHEN_THREATENED
        return GIMMICK_TERA, timing

    return GIMMICK_NONE, GIMMICK_TIMING_NEVER


def compute_threat_answers(mon, moves_list, sp_stats, prior, type_chart,
                           moves_info, orient_weights, items_info):
    """4-bit threat-answer mask derived from tree species/move/type/split data."""
    if not sp_stats:
        return 0
    mask = 0
    def_types = sp_stats["types"]
    atk_moves = []  # list of (move_type, power, eff_atk_stat)
    has_priority = False
    has_stall_break = False
    has_anti_setup = False
    best_eff_power = 0

    for mv in moves_list:
        mi = moves_info.get(mv)
        if not mi:
            continue
        if mi["power"] > 0:
            eff_atk = sp_stats["atk"] if mi["category"] == "PHYSICAL" else sp_stats["spa"]
            atk_moves.append((mi["type"], mi["power"], eff_atk))
            best_eff_power = max(best_eff_power, mi["power"] * eff_atk)
            if mi["priority"] > 0:
                has_priority = True
        if mi["effect"] in STALL_BREAK_EFFECTS or mv in STALL_BREAK_MOVES:
            has_stall_break = True
        if mi["effect"] in ANTI_SETUP_EFFECTS or mv in ANTI_SETUP_MOVES:
            has_anti_setup = True

    he = items_info.get(mon["held_item"], {}).get("holdEffect", "HOLD_EFFECT_NONE")
    if he == "HOLD_EFFECT_FOCUS_SASH":
        has_anti_setup = True

    # Effective attacking moves (respects B_PHYSICAL_SPECIAL_SPLIT via eff_atk)
    viable_moves = [(mt, pwr, ea) for (mt, pwr, ea) in atk_moves if ea >= 55 and pwr >= 40]
    if not viable_moves:
        viable_moves = atk_moves

    # 1. FAST_PHYS: resists/checks representative physical types or high phys bulk
    phys_incoming = sum(type_mult(type_chart, t, def_types) for t in prior["phys_types"]) / max(1, len(prior["phys_types"]))
    best_vs_phys = max((type_mult(type_chart, mt, [t]) for mt, _, _ in viable_moves for t in prior["phys_types"]), default=0.0)
    if (phys_incoming <= 0.90 or (sp_stats["hp"] + sp_stats["df"]) >= 165 or sp_stats["spe"] >= prior["p75_speed"]) and best_vs_phys >= 1.0:
        mask |= THREAT_FAST_PHYS

    # 2. FAST_SPEC: resists/checks representative special types or high spec bulk
    spec_incoming = sum(type_mult(type_chart, t, def_types) for t in prior["spec_types"]) / max(1, len(prior["spec_types"]))
    best_vs_spec = max((type_mult(type_chart, mt, [t]) for mt, _, _ in viable_moves for t in prior["spec_types"]), default=0.0)
    if (spec_incoming <= 0.90 or (sp_stats["hp"] + sp_stats["spd"]) >= 165 or sp_stats["spe"] >= prior["p75_speed"]) and best_vs_spec >= 1.0:
        mask |= THREAT_FAST_SPEC

    # 3. BULKY_WALL: setup, stall-breaking move, or strong category-matched SE coverage
    best_se_bulky_eff = max(
        (pwr * ea for mt, pwr, ea in atk_moves for t in prior["bulky_types"] if type_mult(type_chart, mt, [t]) >= 2.0),
        default=0,
    )
    if (
        has_stall_break
        or orient_weights[ORIENTATIONS.index("SETUP")] >= 64
        or best_se_bulky_eff >= 4900
        or best_eff_power >= 8000
    ):
        mask |= THREAT_BULKY_WALL

    # 4. SETUP_SWEEPER: priority, anti-setup disruption, or outspeeds p75 with strong category-matched attack
    if (
        has_anti_setup
        or has_priority
        or (sp_stats["spe"] >= prior["p75_speed"] and best_eff_power >= 5950)
    ):
        mask |= THREAT_SETUP_SWEEPER

    return mask


def build_hand_plan(rec, full_tier, has_lead_table, lead_table_idx, cfg,
                    species_info, moves_info, items_info, learnsets,
                    type_chart, orient_rules, prior):
    """Build packed Full Plan or Cheap Plan bytes for one trainer."""
    party = rec["party"]
    n = len(party)
    if n == 0:
        return b""

    ref_level = max(m["level"] for m in party)

    # Resolve moves, orientations, stats, threats per slot
    mon_data = []
    for idx, mon in enumerate(party):
        sp = species_info.get(mon["species"])
        moves = list(mon["explicit_moves"])
        if not moves:
            moves = default_moves_for_level(learnsets, sp, mon["level"])
        he = items_info.get(mon["held_item"], {}).get("holdEffect", "HOLD_EFFECT_NONE")
        ab = mon["ability"]
        if ab == "ABILITY_NONE" and sp and sp["abilities"]:
            ab = sp["abilities"][0]
        ow = classify_mon(moves, he, ab, mon["level"], ref_level, sp,
                          prior["p75_speed"], orient_rules, moves_info)
        tmask = compute_threat_answers(mon, moves, sp, prior, type_chart,
                                       moves_info, ow, items_info)
        bst = (sp["hp"] + sp["atk"] + sp["df"] + sp["spa"] + sp["spd"] + sp["spe"]) if sp else 300
        mon_data.append({
            "idx": idx,
            "mon": mon,
            "sp": sp,
            "moves": moves,
            "ow": ow,
            "orient_byte": encode_orientation_mixture(ow),
            "tmask": tmask,
            "bst": bst,
        })

    # Ace selection: highest level, then held item, then BST, then later slot
    ace_slot = max(
        range(n),
        key=lambda i: (
            mon_data[i]["mon"]["level"],
            1 if mon_data[i]["mon"]["held_item"] != "ITEM_NONE" else 0,
            mon_data[i]["bst"],
            i,
        ),
    )

    # Lead preference: score each mon as opener (prefer slot 0 unless strictly stronger lead)
    def lead_eval(d):
        sp = d["sp"]
        ow = d["ow"]
        spd_off = (sp["spe"] + max(sp["atk"], sp["spa"])) if sp else 0
        bonus = 0
        reason = LEAD_REASON_FASTEST_OFFENSE
        if ow[ORIENTATIONS.index("SWAPPER")] >= 128 or ow[ORIENTATIONS.index("TECHNICAL")] >= 128:
            bonus += 40
            reason = LEAD_REASON_PIVOT
        elif ow[ORIENTATIONS.index("SETUP")] >= 128:
            bonus += 30
            reason = LEAD_REASON_SETUP
        elif ow[ORIENTATIONS.index("ANCHOR")] >= 128:
            bonus += 15
            reason = LEAD_REASON_ANCHOR
        elif bin(d["tmask"]).count("1") >= 3:
            bonus += 25
            reason = LEAD_REASON_TYPE_MATCHUP
        # Small bonus for authored slot 0 to avoid churning good leads
        if d["idx"] == 0:
            bonus += 35
            reason = LEAD_REASON_SLOT0
        return (spd_off + bonus, -d["idx"]), reason

    lead_pref_slot = 0
    lead_pref_reason = LEAD_REASON_SLOT0
    best_lead_key = (-1, 0)
    for d in mon_data:
        k, rsn = lead_eval(d)
        if k > best_lead_key:
            best_lead_key = k
            lead_pref_slot = d["idx"]
            lead_pref_reason = rsn

    # Gimmick timing per mon (config-gated)
    gimmicks = []
    first_gimmick_kind = GIMMICK_NONE
    first_gimmick_timing = GIMMICK_TIMING_NEVER
    for d in mon_data:
        gk, gt = detect_gimmick(
            d["mon"], d["moves"], cfg, items_info,
            is_ace=(d["idx"] == ace_slot),
            is_lead=(d["idx"] == lead_pref_slot),
            orient_weights=d["ow"],
        )
        gimmicks.append((gk, gt))
        if gk != GIMMICK_NONE and first_gimmick_kind == GIMMICK_NONE:
            first_gimmick_kind, first_gimmick_timing = gk, gt

    # Pace: 0 = PRESERVE (structured >=3 mon hand with ace/anchor/setup), 1 = TRADE
    has_structured_role = any(
        d["ow"][ORIENTATIONS.index("ANCHOR")] >= 96 or d["ow"][ORIENTATIONS.index("SETUP")] >= 96
        for d in mon_data
    )
    pace = 0 if (n >= 3 and has_structured_role) else 1

    # --- Cheap Plan (3 bytes fixed) ---
    if not full_tier:
        # Aggregate team orientation mixture weighted by mon level
        agg = [0] * len(ORIENTATIONS)
        for d in mon_data:
            for k in range(len(ORIENTATIONS)):
                agg[k] += d["ow"][k] * max(1, d["mon"]["level"])
        team_orient = encode_orientation_mixture(agg)
        hdr0 = (n & 7) | ((pace & 1) << 3) | ((lead_pref_slot & 7) << 4)  # bit7 = 0 (cheap)
        b1 = team_orient & 0xFF
        b2 = (first_gimmick_timing & 3) | ((first_gimmick_kind & 7) << 2) | ((lead_pref_reason & 7) << 5)
        return bytes((hdr0, b1, b2))

    # --- Full Plan: 2 B header (+ 2 B leadTableIdx if HAS_LEAD_TABLE) + 3 B/mon ---
    # Sacrifice / commit rank: 0 = earliest sacrifice, n-1 = hold last (ace)
    def preserve_value(i):
        d = mon_data[i]
        gk, _ = gimmicks[i]
        return (
            1 if i == ace_slot else 0,
            1 if gk != GIMMICK_NONE else 0,
            bin(d["tmask"]).count("1"),
            d["mon"]["level"],
            d["bst"],
            i,
        )

    order = sorted(range(n), key=preserve_value)
    commit_rank = [0] * n
    for rank, slot in enumerate(order):
        commit_rank[slot] = rank
    first_sac_slot = order[0]

    out = bytearray()
    hdr0 = (n & 7) | ((pace & 1) << 3) | ((ace_slot & 7) << 4) | (1 << 7)  # bit7 = 1 (full)
    has_gimmick_bit = 1 if any(gk != GIMMICK_NONE for gk, _ in gimmicks) else 0
    hdr1 = (lead_pref_slot & 7) | ((first_sac_slot & 7) << 3) | (has_gimmick_bit << 6)
    out.append(hdr0)
    out.append(hdr1)
    if has_lead_table:
        out.extend(u16_le(lead_table_idx))

    for i, d in enumerate(mon_data):
        gk, gt = gimmicks[i]
        is_sac = 1 if (n > 1 and i == first_sac_slot and i != ace_slot) else 0
        is_ace = 1 if i == ace_slot else 0
        b0 = d["orient_byte"]
        b1 = (d["tmask"] & 0xF) | ((commit_rank[i] & 7) << 4) | (is_sac << 7)
        b2 = (gt & 3) | ((gk & 7) << 2) | (is_ace << 5)
        out.extend((b0, b1, b2))
    return bytes(out)


# ---------------------------------------------------------------------------
# Packed C .inc emitter (Apotris style)


def format_c_array(name, ctype, values, per_line=24):
    vals = list(values)
    if not vals:
        return f"static const {ctype} {name}[1] = {{0}};\n"
    lines = []
    for i in range(0, len(vals), per_line):
        lines.append(",".join(str(v) for v in vals[i:i + per_line]) + ",")
    return f"static const {ctype} {name}[] = {{\n" + "\n".join(lines) + "\n};\n"


def compute_source_hash(tree, region, exclude_path):
    """32-bit FNV-1a over all tracked input files that influence the book."""
    party_rel = "src/data/trainers_frlg.party" if region == "frlg" else "src/data/trainers.party"
    rels = [
        party_rel,
        "include/config/general.h",
        "include/config/species_enabled.h",
        "include/config/pokemon.h",
        "include/config/battle.h",
        "include/config/ai.h",
        "tools/ai-distill/intel.txt",
        "tools/ai-distill/intel_orientation_rules.txt",
    ]
    h = 0x811C9DC5
    for rel in rels:
        p = os.path.join(tree, rel)
        if os.path.exists(p):
            h = fnv1a_32_update(h, rel.encode("utf-8") + b"\x00")
            with open(p, "rb") as f:
                h = fnv1a_32_update(h, f.read())
    if exclude_path and os.path.exists(exclude_path):
        h = fnv1a_32_update(h, b"exclude.txt\x00")
        with open(exclude_path, "rb") as f:
            h = fnv1a_32_update(h, f.read())
    return h


# ---------------------------------------------------------------------------
# Main pipeline


def generate(tree, region, scope, ids_arg, tier, exact_leads_mode, budget,
             exclude_path):
    cfg = parse_configs(tree, region)
    opp_rel = "include/constants/opponents_frlg.h" if region == "frlg" else "include/constants/opponents.h"
    trainer_ids = parse_define_ints(tree, opp_rel, "TRAINER_")
    species_ids = parse_enum_header(tree, "include/constants/species.h", "SPECIES_")
    move_ids = parse_enum_header(tree, "include/constants/moves.h", "MOVE_")
    item_ids = parse_enum_header(tree, "include/constants/items.h", "ITEM_")
    ability_ids = parse_enum_header(tree, "include/constants/abilities.h", "ABILITY_")
    type_ids = parse_enum_header(tree, "include/constants/pokemon.h", "TYPE_")

    type_chart = parse_type_chart(tree, cfg)
    moves_info = parse_moves_info(tree, cfg)
    items_info = parse_items_info(tree)
    species_info = parse_species_info(tree, cfg)
    learnsets = parse_level_up_learnsets(tree, cfg)
    orient_rules = parse_orientation_rules(tree)
    encounters = parse_encounters(tree)
    chain_trainers = parse_chain_trainers(tree, region)

    trainers = parse_trainers_party(
        tree, region, species_ids, move_ids, item_ids, ability_ids, type_ids
    )
    excluded = parse_exclude_file(exclude_path, trainers)

    # Select trainers according to --scope
    if scope == "bosses":
        selected_names = [
            t for t, r in trainers.items()
            if r["party"] and is_boss_class(r["class"]) and t in trainer_ids
        ]
    elif scope == "all":
        selected_names = [
            t for t, r in trainers.items()
            if r["party"] and t in trainer_ids
        ]
    elif scope == "ids":
        if not ids_arg:
            raise SystemExit("--scope ids requires a comma-separated trainer list")
        wanted = [x.strip() for x in ids_arg.split(",") if x.strip()]
        missing = [x for x in wanted if x not in trainers or x not in trainer_ids]
        if missing:
            raise SystemExit(f"unknown trainer id(s) for region {region}: {', '.join(missing)}")
        selected_names = list(dict.fromkeys(wanted))
    else:
        raise SystemExit(f"unknown scope: {scope}")

    # Sort strictly by numeric trainerId so runtime binary search is O(log N)
    selected_names.sort(key=lambda name: trainer_ids[name])

    # Precompute player lead priors per 5-level band
    bands = {(max(trainers[t]["party"], key=lambda m: m["level"])["level"] // 5) * 5
             for t in selected_names if trainers[t]["party"]}
    priors = compute_band_priors(species_info, encounters, bands)

    # Pack sections
    out_trainer_ids = []
    out_records = bytearray()
    out_plans = bytearray()
    out_lead_tables = []  # flat u16s, 8 per lead table
    out_payloads = bytearray()  # placeholder: 0 verified entries
    out_entries = bytearray()   # placeholder: 0 verified entries

    full_count = 0
    cheap_count = 0
    full_plan_bytes = 0
    cheap_plan_bytes = 0
    doubles_count = 0
    off_count = 0
    chain_count = 0
    lead_table_count = 0
    verified_entries = 0

    for tname in selected_names:
        tid_num = trainer_ids[tname]
        rec = trainers[tname]
        is_boss = is_boss_class(rec["class"])

        if tier == "full":
            is_full = True
        elif tier == "cheap":
            is_full = False
        else:  # auto
            is_full = is_boss

        if exact_leads_mode == "on":
            want_leads = True
        elif exact_leads_mode == "off":
            want_leads = False
        else:  # auto: exact leads on full-tier plans only
            want_leads = is_full

        max_lvl = max((m["level"] for m in rec["party"]), default=0)
        band = (max_lvl // 5) * 5
        prior = priors[band]

        lead_table_idx = 0
        has_leads = False
        if want_leads and prior["top_leads"]:
            lead_table_idx = lead_table_count
            lead_table_count += 1
            has_leads = True
            for i in range(EXACT_LEADS_PER_TABLE):
                sp = prior["top_leads"][i] if i < len(prior["top_leads"]) else "SPECIES_NONE"
                out_lead_tables.append(species_ids.get(sp, 0))

        plan_offset = len(out_plans)
        if plan_offset >= 0xFFFF:
            raise OverflowError(
                f"plans section offset {plan_offset} exceeds u16 limit (65534) "
                f"under scope={scope} tier={tier}"
            )

        plan_bytes = build_hand_plan(
            rec, is_full, has_leads, lead_table_idx, cfg,
            species_info, moves_info, items_info, learnsets,
            type_chart, orient_rules, prior,
        )
        out_plans.extend(plan_bytes)
        if is_full:
            full_count += 1
            full_plan_bytes += len(plan_bytes)
        else:
            cheap_count += 1
            cheap_plan_bytes += len(plan_bytes)

        flags = 0
        if tname in excluded:
            flags |= FLAG_OFF
            off_count += 1
        if rec["doubles"]:
            flags |= FLAG_DOUBLES
            doubles_count += 1
        if has_leads:
            flags |= FLAG_HAS_LEAD_TABLE
        if is_full:
            flags |= FLAG_FULL_PLAN
        if tname in chain_trainers:
            flags |= FLAG_IN_CHAIN
            chain_count += 1
        # FLAG_VERIFIED is intentionally NEVER set here (no arena run yet).

        phash = canonical_party_hash(
            rec, cfg, species_ids, move_ids, item_ids, ability_ids, type_ids
        )

        out_trainer_ids.append(tid_num)
        # 8-byte packed record:
        #   [0..1] partyHash (u16 LE)
        #   [2..3] planOffset (u16 LE, 0xFFFF = none)
        #   [4..5] entryOffsetDiv2 (u16 LE, 0xFFFF = none)
        #   [6]    entryCount (u8, 0 = no verified entries)
        #   [7]    flags (u8)
        out_records.extend(u16_le(phash))
        out_records.extend(u16_le(plan_offset if plan_bytes else 0xFFFF))
        out_records.extend(u16_le(0xFFFF))
        out_records.append(0)
        out_records.append(flags)

    # Real byte accounting per section
    # Note: empty C arrays emit a 1-element sentinel (1 B for u8, 2 B for u16)
    # so ISO C / -Werror never sees a zero-length array.
    sections = collections.OrderedDict([
        ("index_ids", len(out_trainer_ids) * 2),
        ("index_records", len(out_records)),
        ("plans", len(out_plans)),
        ("lead_tables", len(out_lead_tables) * 2),
        ("payloads", len(out_payloads)),
        ("entries", len(out_entries)),
    ])
    c_sentinel_bytes = (
        (2 if not out_trainer_ids else 0)
        + (1 if not out_records else 0)
        + (1 if not out_plans else 0)
        + (2 if not out_lead_tables else 0)
        + (1 if not out_payloads else 0)
        + (1 if not out_entries else 0)
    )
    total_data_bytes = sum(sections.values())
    total_rom_bytes = total_data_bytes + c_sentinel_bytes

    # Projected sizes once arena-verified entries exist (clearly labelled projected)
    n_trainers = len(out_trainer_ids)
    projections = {}
    for n_per in (8, 24, 64):
        n_pay = min(n_per, PROJ_PAYLOADS_CAP)
        per_trainer_verified = n_pay * PROJ_PAYLOAD_BYTES + n_per * PROJ_ENTRY_BYTES
        projections[f"n={n_per}"] = {
            "entries_per_trainer": n_per,
            "payloads_per_trainer": n_pay,
            "per_trainer_verified_bytes": per_trainer_verified,
            "marginal_per_entry_bytes": PROJ_ENTRY_BYTES,
            "all_selected_verified_bytes": n_trainers * per_trainer_verified,
            "projected_total_bytes": total_data_bytes + n_trainers * per_trainer_verified,
            "bosses_only_verified_bytes": full_count * per_trainer_verified,
            "projected_bosses_verified_total_bytes": total_data_bytes + full_count * per_trainer_verified,
        }

    source_hash = compute_source_hash(tree, region, exclude_path)

    inc = (
        "/* Generated by tools/ai-distill/book/make_book.py; do not edit.\n"
        f" * scope={scope} region={region} tier={tier} trainers={n_trainers} "
        f"full={full_count} cheap={cheap_count} verified_entries={verified_entries}\n"
        " */\n"
        f"#define AI_BOOK_DATA_FORMAT_VERSION    {FORMAT_VERSION}u\n"
        f"#define AI_BOOK_DATA_GEN_TAG           0x{cfg['GEN_TAG']:08X}u\n"
        f"#define AI_BOOK_DATA_SOURCE_HASH       0x{source_hash:08X}u\n"
        f"#define AI_BOOK_DATA_SCOPE             {SCOPE_IDS_ENUM[scope]}u\n"
        f"#define AI_BOOK_DATA_TRAINER_COUNT     {n_trainers}u\n"
        f"#define AI_BOOK_DATA_FULL_PLAN_COUNT   {full_count}u\n"
        f"#define AI_BOOK_DATA_CHEAP_PLAN_COUNT  {cheap_count}u\n"
        f"#define AI_BOOK_DATA_LEAD_TABLE_COUNT  {lead_table_count}u\n"
        f"#define AI_BOOK_DATA_VERIFIED_ENTRIES  {verified_entries}u\n"
        f"#define AI_BOOK_BYTES_INDEX_IDS        {sections['index_ids']}u\n"
        f"#define AI_BOOK_BYTES_INDEX_RECORDS    {sections['index_records']}u\n"
        f"#define AI_BOOK_BYTES_PLANS            {sections['plans']}u\n"
        f"#define AI_BOOK_BYTES_LEAD_TABLES      {sections['lead_tables']}u\n"
        f"#define AI_BOOK_BYTES_PAYLOADS         {sections['payloads']}u\n"
        f"#define AI_BOOK_BYTES_ENTRIES          {sections['entries']}u\n"
        f"#define AI_BOOK_BYTES_TOTAL            {total_data_bytes}u\n"
        "\n"
        + format_c_array("sAiBookTrainerIds", "u16", out_trainer_ids)
        + format_c_array("sAiBookTrainerRecords", "u8", out_records)
        + format_c_array("sAiBookPlans", "u8", out_plans)
        + format_c_array("sAiBookLeadTables", "u16", out_lead_tables)
        + format_c_array("sAiBookPayloads", "u8", out_payloads)
        + format_c_array("sAiBookEntries", "u8", out_entries)
    )

    stats = {
        "region": region,
        "scope": scope,
        "tier": tier,
        "gen_tag": f"0x{cfg['GEN_TAG']:08X}",
        "source_hash": f"0x{source_hash:08X}",
        "budget_bytes": budget,
        "trainers": n_trainers,
        "full_plan_trainers": full_count,
        "cheap_plan_trainers": cheap_count,
        "doubles_trainers": doubles_count,
        "chain_trainers": chain_count,
        "excluded_trainers": off_count,
        "lead_tables": lead_table_count,
        "verified_entries": verified_entries,
        "sections_bytes": dict(sections),
        "c_sentinel_bytes": c_sentinel_bytes,
        "total_data_bytes": total_data_bytes,
        "total_rom_bytes": total_rom_bytes,
        "per_tier": {
            "full_plan_avg_bytes": round(full_plan_bytes / full_count, 2) if full_count else 0.0,
            "full_plan_total_bytes": full_plan_bytes,
            "full_record_plus_plan_plus_lead_avg_bytes": (
                round((full_count * (2 + RECORD_STRIDE) + full_plan_bytes + (lead_table_count * LEAD_TABLE_BYTES if full_count == lead_table_count else 0)) / full_count, 2)
                if full_count else 0.0
            ),
            "cheap_plan_fixed_bytes": CHEAP_PLAN_BYTES,
            "cheap_plan_total_bytes": cheap_plan_bytes,
            "cheap_record_plus_plan_bytes": 2 + RECORD_STRIDE + CHEAP_PLAN_BYTES,
        },
        "projections_unverified": projections,
    }
    return inc, stats


def check_budget(stats):
    """Refuse to emit if over budget; name the scope and overflowing section."""
    budget = stats["budget_bytes"]
    total = stats["total_rom_bytes"]
    if budget <= 0 or total <= budget:
        return None
    # Walk sections in emission order to identify the exact crossing section
    # as well as the single largest contributor.
    running = 0
    crossing = None
    for sec, sz in stats["sections_bytes"].items():
        running += sz
        if crossing is None and running > budget:
            crossing = (sec, sz, running)
    if crossing is None:
        crossing = ("c_sentinels", stats["c_sentinel_bytes"], total)
    largest = max(stats["sections_bytes"].items(), key=lambda kv: kv[1])
    return (
        f"BUDGET EXCEEDED for --scope {stats['scope']} (--tier {stats['tier']}, "
        f"--region {stats['region']}): total={total} B > budget={budget} B "
        f"(overflow by {total - budget} B). "
        f"Budget crossed in section '{crossing[0]}' ({crossing[1]} B, cumulative {crossing[2]} B); "
        f"largest section is '{largest[0]}' ({largest[1]} B). "
        f"Refusing to emit (plans are not silently shrunk)."
    )


def format_report(stats):
    s = stats["sections_bytes"]
    pt = stats["per_tier"]
    lines = [
        f"ai_book: scope={stats['scope']} region={stats['region']} tier={stats['tier']} "
        f"trainers={stats['trainers']} (full={stats['full_plan_trainers']}, "
        f"cheap={stats['cheap_plan_trainers']}, doubles={stats['doubles_trainers']}, "
        f"in_chain={stats['chain_trainers']}, off={stats['excluded_trainers']})",
        f"  gen_tag={stats['gen_tag']} source_hash={stats['source_hash']} verified_entries={stats['verified_entries']} (offline placeholder)",
        "  sections (real bytes):",
        f"    index_ids      : {s['index_ids']:7d} B  ({stats['trainers']} x 2 B, sorted u16 for O(log N) lookup)",
        f"    index_records  : {s['index_records']:7d} B  ({stats['trainers']} x {RECORD_STRIDE} B packed)",
        f"    plans          : {s['plans']:7d} B  (full={pt['full_plan_total_bytes']} B @ {pt['full_plan_avg_bytes']:.2f} B/trainer; cheap={pt['cheap_plan_total_bytes']} B @ {pt['cheap_plan_fixed_bytes']} B/trainer)",
        f"    lead_tables    : {s['lead_tables']:7d} B  ({stats['lead_tables']} x {LEAD_TABLE_BYTES} B)",
        f"    payloads       : {s['payloads']:7d} B  (0 verified payloads; C sentinel={1 if s['payloads'] == 0 else 0} B)",
        f"    entries        : {s['entries']:7d} B  (0 verified entries; C sentinel={1 if s['entries'] == 0 else 0} B)",
        f"    TOTAL data     : {stats['total_data_bytes']:7d} B  (with C sentinels: {stats['total_rom_bytes']} B; budget: {stats['budget_bytes']} B)",
        "  projected size once arena-verified entries exist (NOT verified yet):",
    ]
    for label, p in stats["projections_unverified"].items():
        lines.append(
            f"    {label:4s} ({p['payloads_per_trainer']:2d} payloads x {PROJ_PAYLOAD_BYTES} B + {p['entries_per_trainer']:2d} entries x {PROJ_ENTRY_BYTES} B = +{p['per_trainer_verified_bytes']:3d} B/trainer): "
            f"all_selected={p['projected_total_bytes']:7d} B ({p['projected_total_bytes']/1024:.1f} KiB)"
            + (f", bosses_only_verified={p['projected_bosses_verified_total_bytes']:7d} B ({p['projected_bosses_verified_total_bytes']/1024:.1f} KiB)"
               if stats["cheap_plan_trainers"] > 0 else "")
        )
    return "\n".join(lines)


def main():
    default_tree = str(Path(__file__).resolve().parents[3])
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--tree", default=default_tree, help="pokeemerald worktree root")
    ap.add_argument("--region", choices=["emerald", "frlg"], default="emerald")
    ap.add_argument("--scope", choices=["bosses", "all", "ids"], default="bosses",
                    help="trainer coverage: bosses (default), all, or ids")
    ap.add_argument("ids_pos", nargs="?", default=None,
                    help="optional positional comma-separated trainer ids when --scope ids")
    ap.add_argument("--ids", default=None,
                    help="comma-separated trainer ids when --scope ids")
    ap.add_argument("--tier", choices=["auto", "full", "cheap"], default="auto",
                    help="plan tier: auto (bosses=full, route=cheap), full, or cheap")
    ap.add_argument("--exact-leads", dest="exact_leads", choices=["auto", "on", "off"],
                    default="auto", help="exact-lead tables: auto (full-tier only), on, or off")
    ap.add_argument("--budget", type=int, default=45056,
                    help="maximum allowed ROM bytes (default 45056 = 44 KiB; 0 disables)")
    ap.add_argument("--exclude", default=None,
                    help="path to exclude.txt (default tools/ai-distill/book/exclude.txt if present)")
    ap.add_argument("--output", default=None,
                    help="output .inc path (default src/data/ai_book_data.inc)")
    ap.add_argument("--check", action="store_true",
                    help="regenerate and diff against --output; exit non-zero if stale")
    ap.add_argument("--json", action="store_true", help="print machine-readable JSON stats")
    ap.add_argument("--testing", action="store_true",
                    help="fingerprint the TESTING view (overlay include/config/test.h) "
                         "so `make check` builds match a narrowed config")
    args = ap.parse_args()
    global TESTING_OVERLAY
    TESTING_OVERLAY = args.testing

    ids_arg = args.ids or args.ids_pos
    default_inc = "src/data/ai_book_data_frlg.inc" if args.region == "frlg" else "src/data/ai_book_data.inc"
    out_path = args.output or os.path.join(args.tree, default_inc)
    exclude_path = args.exclude
    if exclude_path is None:
        cand = os.path.join(args.tree, "tools/ai-distill/book/exclude.txt")
        exclude_path = cand if os.path.exists(cand) else None

    inc, stats = generate(
        args.tree, args.region, args.scope, ids_arg, args.tier,
        args.exact_leads, args.budget, exclude_path,
    )

    err = check_budget(stats)
    if args.json:
        print(json.dumps(stats, indent=2, sort_keys=True))
    else:
        print(format_report(stats))
    if err:
        sys.stderr.write(err + "\n")
        return 2

    if args.check:
        if not os.path.exists(out_path):
            sys.stderr.write(f"missing generated file: {out_path}\n")
            return 1
        with open(out_path, encoding="utf-8") as f:
            current = f.read()
        if current != inc:
            diff = difflib.unified_diff(
                current.splitlines(keepends=True),
                inc.splitlines(keepends=True),
                fromfile="current",
                tofile="regenerated",
                n=2,
            )
            sys.stderr.writelines(list(diff)[:80])
            return 1
        return 0

    os.makedirs(os.path.dirname(os.path.abspath(out_path)), exist_ok=True)
    with open(out_path, "w", encoding="utf-8", newline="\n") as f:
        f.write(inc)
    return 0


if __name__ == "__main__":
    sys.exit(main())
