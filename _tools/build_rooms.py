"""Build + verify the CRYPT DASH room literals, then print ready-to-paste C.

Each room is written as two chambers separated by a 1-tile wall column that
may contain the locked door 'D'.  The builder guarantees every row is exactly
20 characters, so the emitted literals can be pasted straight into p8.txt.
"""

R = 14          # rows
W = 20          # columns

# ---- room 1: left chamber (11 wide) | wall | right chamber (6 wide) -------
ROOM1_L = [
    "p..........",
    "....#####..",
    "....#......",
    "....#..G...",
    "...........",
    "...........",
    "...####....",
    ".....K.....",
    "...........",
    "...#####...",
    "...G.......",
    "....m......",
]
ROOM1_R = [
    "......",
    "......",
    "..G...",
    "......",
    "......",
    "......",
    "......",
    "......",
    "..m...",
    "......",
    "..E...",
    "......",
]

# ---- room 2: left chamber (7 wide) | wall | right chamber (10 wide) -------
ROOM2_L = [
    "p....G.",
    ".......",
    ".......",
    "..K....",
    ".......",
    "..####.",
    ".......",
    ".#####.",
    "...m...",
    ".......",
    ".......",
    ".......",
]
ROOM2_R = [
    "....G.....",
    "..####....",
    "..........",
    ".m........",
    "..........",
    ".#####....",
    "..........",      # door row
    ".#####....",
    "..........",
    "....S.....",
    ".........E",
    ".G........",
]

# ---- room 3: left chamber (9 wide) | wall | right chamber (8 wide) --------
ROOM3_L = [
    "p........",
    ".####....",
    ".....#...",
    ".K...#...",
    ".....#...",
    ".....#..m",
    ".........",
    ".######..",
    "...G.....",
    ".........",
    "..S......",
    ".........",
]
ROOM3_R = [
    "........",
    "..G.....",
    "........",
    "####....",
    "....S...",
    "........",        # door row
    ".#####..",
    "........",
    ".....m..",
    "####....",
    "....E...",
    "........",
]


def build2(left, right, door_row):
    rows = ["#" * W]
    for i in range(len(left)):
        div = "D" if i == door_row else "#"
        rows.append("#" + left[i] + div + right[i] + "#")
    rows.append("#" * W)
    return rows

ROOM1 = build2(ROOM1_L, ROOM1_R, 5)   # divider column at x = 11
ROOM2 = build2(ROOM2_L, ROOM2_R, 6)   # divider column at x = 7
ROOM3 = build2(ROOM3_L, ROOM3_R, 5)   # divider column at x = 9


def check(name, rows):
    bad = False
    if len(rows) != R:
        print(f"{name}: FAIL {len(rows)} rows")
        return False
    for y, r in enumerate(rows):
        if len(r) != W:
            print(f"{name}: FAIL row {y} len {len(r)}: '{r}'")
            bad = True
    flat = "".join(rows)
    for m in "pEKD":
        print(f"   {name} '{m}' x{flat.count(m)}")
    return not bad


def emit(name, rows):
    print(f"// ---- {name} ----")
    print(",\n".join('      "' + r + '"' for r in rows))


if __name__ == "__main__":
    for name, rows in (("ROOM1", ROOM1), ("ROOM2", ROOM2), ("ROOM3", ROOM3)):
        check(name, rows)
        emit(name, rows)
        print()
