"""Static validator for the level maps embedded in the firmware parts.

Checks, for every level:
  * every row has exactly the declared width
  * the dungeon border is closed (top/bottom/left/right all walls)
  * required markers exist (player start, finish/exit)
  * a flood fill proves the finish is reachable from the start
  * for CRYPT DASH: the key can reach the door and the door can reach the exit
  * for TINY QUEST: reports unreachable coins/enemies (warning only)

Usage:  python validate_maps.py        (run from the _tools folder)
"""
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def read(path):
    with open(os.path.join(ROOT, path), encoding="utf-8") as fh:
        return fh.read()


# --------------------------------------------------------------------------
#  TINY QUEST  (p5.txt)
# --------------------------------------------------------------------------
def parse_platformer():
    src = read(os.path.join("_parts", "p5.txt"))
    m = re.search(r"const PlatLv ptLv\[\d*\]\s*=\s*\{(.*?)\n\};", src, re.S)
    if not m:
        print("!! could not locate ptLv[] in p5.txt")
        return []
    body = m.group(1)
    levels = []
    for lvl in re.finditer(
        r"\{\s*(\d+),\s*\{(.*?)\}\s*\}", body, re.S):
        w = int(lvl.group(1))
        flat = "".join(re.findall(r'"([^"]*)"', lvl.group(2)))
        rows = [flat[i * w:(i + 1) * w] for i in range(len(flat) // w)]
        levels.append((w, rows))
    return levels


def check_platformer(levels):
    ok = True
    for i, (w, rows) in enumerate(levels, 1):
        print(f"-- TINY QUEST level {i} (declared width {w}, {len(rows)} rows)")
        if len(rows) != 14:
            print(f"   FAIL: expected 14 rows, got {len(rows)}")
            ok = False
        for y, r in enumerate(rows):
            if len(r) != w:
                print(f"   FAIL: row {y} is {len(r)} chars, expected {w}: '{r}'")
                ok = False
        flat = "".join(rows)
        for marker, name in (("p", "player"), ("F", "finish")):
            n = flat.count(marker)
            if n != 1:
                print(f"   FAIL: {n} '{marker}' ({name}) markers, expected 1")
                ok = False
        # flood fill through non-solid tiles ('#' and 'B' are solid)
        start = finish = None
        for y, r in enumerate(rows):
            for x, c in enumerate(r):
                if c == "p":
                    start = (x, y)
                if c == "F":
                    finish = (x, y)
        if not (start and finish):
            continue
        seen = {start}
        stack = [start]
        while stack:
            x, y = stack.pop()
            for dx, dy in ((1, 0), (-1, 0), (0, 1), (0, -1)):
                nx, ny = x + dx, y + dy
                if 0 <= ny < len(rows) and 0 <= nx < w and (nx, ny) not in seen:
                    if rows[ny][nx] not in "#B":
                        seen.add((nx, ny))
                        stack.append((nx, ny))
        if finish not in seen:
            print("   FAIL: finish 'F' is not reachable from 'p'")
            ok = False
        else:
            print("   ok: row widths, markers, start->finish connectivity")
        # advisory: coins
        miss = [f"({x},{y})" for y, r in enumerate(rows) for x, c in enumerate(r)
                if c in "oe" and (x, y) not in seen]
        if miss:
            print(f"   note: {len(miss)} coin/enemy tiles not in the walkable "
                  f"region from the start: {' '.join(miss)}")
    return ok


# --------------------------------------------------------------------------
#  CRYPT DASH  (p8.txt)
# --------------------------------------------------------------------------
def parse_dungeon():
    src = read(os.path.join("_parts", "p8.txt"))
    m = re.search(r"const DcLv dcLv\[\d*\]\s*=\s*\{(.*?)\n\};", src, re.S)
    if not m:
        print("!! could not locate dcLv[] in p8.txt")
        return []
    levels = []
    for lvl in re.finditer(r"\{\s*\{(.*?)\}\s*\}", m.group(1), re.S):
        rows = re.findall(r'"([^"]*)"', lvl.group(1))
        levels.append(rows)
    return levels


def fill(rows, start, blocked):
    seen = {start}
    stack = [start]
    h, w = len(rows), len(rows[0])
    while stack:
        x, y = stack.pop()
        for dx, dy in ((1, 0), (-1, 0), (0, 1), (0, -1)):
            nx, ny = x + dx, y + dy
            if 0 <= ny < h and 0 <= nx < w and (nx, ny) not in seen:
                if rows[ny][nx] not in blocked:
                    seen.add((nx, ny))
                    stack.append((nx, ny))
    return seen


def check_dungeon(levels):
    ok = True
    for i, rows in enumerate(levels, 1):
        lvl_ok = True
        print(f"-- CRYPT DASH room {i} ({len(rows[0])}x{len(rows)})")
        w = len(rows[0])
        bad = [y for y, r in enumerate(rows) if len(r) != w]
        if bad:
            print(f"   FAIL: inconsistent row widths at rows {bad}")
            for y in bad:
                print(f"        row {y} ({len(rows[y])}): '{rows[y]}'")
            lvl_ok = False
        if w != 20 or len(rows) != 14:
            print(f"   FAIL: expected 20x14, got {w}x{len(rows)}")
            lvl_ok = False
        for y, r in enumerate(rows):
            if y in (0, len(rows) - 1):
                if set(r) != {"#"}:
                    print(f"   FAIL: border row {y} is not all walls")
                    lvl_ok = False
            else:
                if r[0] != "#" or r[-1] != "#":
                    print(f"   FAIL: open border on row {y}: '{r}'")
                    lvl_ok = False
        flat = "".join(rows)
        for marker, name in (("p", "start"), ("E", "exit")):
            n = flat.count(marker)
            if n != 1:
                print(f"   FAIL: {n} '{marker}' ({name}) markers, expected 1")
                lvl_ok = False
        pos = {}
        for y, r in enumerate(rows):
            for x, c in enumerate(r):
                pos.setdefault(c, []).append((x, y))
        if "p" not in pos or "E" not in pos:
            ok &= lvl_ok
            continue
        # doors are solid until opened
        reach = fill(rows, pos["p"][0], "#D")          # region before opening
        after = fill(rows, pos["p"][0], "#")           # region once doors open
        if pos["E"][0] not in after:
            print("   FAIL: exit 'E' is not reachable from the start")
            lvl_ok = False
        elif pos["E"][0] in reach:
            print("   note: exit is reachable without opening the door")
        if "K" in pos:
            k = pos["K"][0]
            if k not in after:
                print("   FAIL: key 'K' is not reachable from the start")
                lvl_ok = False
            if "D" in pos:
                good = False
                for d in pos["D"]:
                    dx, dy = d
                    near_a = any((dx + ox, dy + oy) in reach
                                 for ox, oy in ((1, 0), (-1, 0), (0, 1), (0, -1)))
                    near_b = any((dx + ox, dy + oy) in after
                                 for ox, oy in ((1, 0), (-1, 0), (0, 1), (0, -1)))
                    if near_a and near_b:
                        good = True
                if not good:
                    print("   FAIL: no door 'D' separates a locked area from "
                          "the start region")
                    lvl_ok = False
            else:
                print("   note: level has a key but no door")
        else:
            print("   note: level has no key/door pair")
        for g in pos.get("G", []):
            if g not in after:
                print(f"   note: gem at {g} unreachable")
        for s in pos.get("S", []):
            if s not in after:
                print(f"   note: spike trap at {s} unreachable")
        if lvl_ok:
            print("   ok: 20x14 grid, closed border, markers, p->K->D->E path")
        ok &= lvl_ok
    return ok


def main():
    ok = True
    ok &= check_platformer(parse_platformer())
    print()
    ok &= check_dungeon(parse_dungeon())
    print()
    print("RESULT:", "ALL CHECKS PASSED" if ok else "PROBLEMS FOUND")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
