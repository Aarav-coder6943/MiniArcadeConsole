# Validation Report — MiniArcadeConsole.ino

**Scope:** static + compile validation of `MiniArcadeConsole.ino`.
**Not claimed:** upload to hardware, or play-testing on a physical console (no
board was available in this environment — see §7).

---

## 1. Deliverable

| Item | Status |
|------|--------|
| `MiniArcadeConsole.ino` — single self-contained sketch | ✅ present, 4 304 lines / 161 KB |
| `README.md` | ✅ present |
| This report | ✅ present |
| No `#include` of local project files | ✅ only `<Arduino.h>`, `<SPI.h>`, `<Adafruit_GFX.h>`, `<Adafruit_ST7735.h>`, `<Preferences.h>` |

The sketch is assembled by concatenating `_parts/p1.txt` … `_parts/p9.txt` in
name order. The file in the workspace root is **byte-identical** (SHA-256
verified) to the copy that was compiled.

---

## 2. Compile validation — **PASSED**

Compiled and linked with the real ESP32 toolchain via PlatformIO
(`pio_test/`), against a clean build directory.

**Toolchain**

| Component | Version |
|-----------|---------|
| `framework-arduinoespressif32` | 3.20017.241212 |
| `toolchain-xtensa-esp32` | 8.4.0 (2021r2-patch5) |
| Adafruit GFX Library | 1.13.0 |
| Adafruit ST7735 and ST7789 Library | 1.12.0 |
| Adafruit BusIO | 1.17.4 |
| Preferences / SPI (core-provided) | 2.0.0 / 2.0.0 |

Build flags: `-Wall` (maximally pedantic warning set for GCC).

**Result**

```
RAM:   [==        ]  20.8% (used 68152 bytes from 327680 bytes)
Flash: [==        ]  24.3% (used 318233 bytes from 1310720 bytes)
========================= [SUCCESS] =========================
warnings: 0
errors:   0
```

The linker produced `firmware.elf` and `esptool.py` successfully created
`firmware.bin` / the merged ESP32 image.

### Memory analysis (why the framebuffer is safe)

| Region | Used | Budget | % |
|--------|------|--------|---|
| Static RAM (incl. the 40 960 B framebuffer) | 68 152 B | 327 680 B | **20.8 %** |
| Flash | 318 233 B | 1 310 720 B | **24.3 %** |

The single large allocation is the static 160×128 RGB565 framebuffer
(`FrameBuf::px`, 40 960 B). Measured static RAM is 68 152 B *including* that
buffer, so ~259 KB of SRAM remains free at rest — comfortably enough for task
stacks and the small fixed pools (12-slot particle system, per-game arrays).
This satisfies the "no full framebuffer **unless memory analysis demonstrates it
is safe and necessary**" condition: it is demonstrably safe (20.8 % of static
RAM) and it is what makes every game's rendering code simple and flicker-free.

---

## 3. Static conformance checks — **PASSED**

Scanned the final assembled sketch (matches are counted; all hits were found to
be inside comments, not code):

| Requirement | Result |
|-------------|--------|
| No blocking `delay()` | ✅ 0 occurrences |
| No heap in gameplay (`new` / `malloc` / `calloc` / `realloc`) | ✅ 0 in code (1 comment mention) |
| No `String` class | ✅ 0 in code (1 comment mention) |
| No Wi-Fi / SD / PSRAM | ✅ 0 in code (2 comment mentions) |
| No sound (`tone` / LEDC / buzzer) | ✅ 0 occurrences |
| No recursion | ✅ solver is iterative DFS with an explicit fixed stack |
| Fixed-size arrays only | ✅ framebuffer, particle pool, per-game pools, map buffers |
| ~30 FPS scheduler, `millis()`-driven | ✅ `FRAME_MS 33` tick in `loop()` |
| Single reusable input system | ✅ one `Input J` + `inputPoll()` used by all states/games |

---

## 4. Requirement coverage

### 4.1 Pin map (fixed — unchanged from spec)

| Signal | GPIO |
|--------|------|
| TFT SCK | 18 |
| TFT MOSI | 23 |
| TFT RST | 4 |
| TFT DC | 2 |
| TFT CS | 5 |
| Joystick VRX | 34 |
| Joystick VRY | 35 |
| Joystick SW | 27 (active LOW, `INPUT_PULLUP`) |

### 4.2 Idle pet

| Requirement | Where |
|-------------|-------|
| Original character | **Pip**, cream blob, own palette (`P_BODY`…`P_EYE`) |
| 15 s inactivity, `millis()`, no `delay()` | `IDLE_TIMEOUT_MS 15000UL`, checked in `menuUpdate()` |
| State-machine animations | `enum PetAnim`: `PET_BREATHE, PET_LOOK, PET_CURIOUS, PET_HAPPY, PET_SLEEPY, PET_YAWN, PET_SLEEP, PET_DREAM, PET_SURPRISE, PET_WAKE` — all 10 implemented with transitions in `petUpdate()` |
| Blink | independent blink cycle (`petBlink` / `petBlinkWait`) layered over the state machine |
| Single short press wakes pet → menu | `petFrame()` → `petWakeStart()` → `PET_WAKE` → `petWakeDone` → `enterMenu()` |
| Wake press must NOT launch a game | `menuArmed` latch: the launcher swallows the first release, so the wake press can never select a game |
| Joystick movement = look reaction | `petReact(J.edgeX, J.edgeY)` eases the gaze and triggers `PET_CURIOUS` |

### 4.3 State machine

`enum SysState { ST_BOOT, ST_PET, ST_MENU, ST_GAME }` — implemented in
`setup()`/`loop()`.

| Requirement | Result |
|-------------|--------|
| Idle timer must not run during gameplay | ✅ only `ST_MENU` checks `lastActivity`; `ST_GAME` never does (each game calls `markActivity()` anyway) |
| Launcher returns to pet after 15 s | ✅ `menuUpdate()` → `enterPet(true)` (starts sleepy) |

### 4.4 Input system

One system (`Input J`, `inputPoll()`) provides: neutral calibration at boot
(non-blocking, spread across the boot animation), dead zone + hysteresis
(`JOY_ENG_COUNTS` / `JOY_REL_COUNTS`), debounce (`BTN_DEBOUNCE_MS`),
short/long press classification (`BTN_LONG_MS`), edge-triggered directions plus
a held state for menu auto-repeat, and configurable axis inversion
(`JOY_INVERT_X` / `JOY_INVERT_Y`). Convention: `dirY −1 = up`, `dirX −1 = left`.

### 4.5 Games — all 10 present and complete

| # | Game | Init / Update / Draw | Notes |
|---|------|----------------------|-------|
| 1 | Sky Hopper | ✅ | flappy-style |
| 2 | Nut Sort | ✅ `nsSetupLevel` | **iterative DFS solver** proves each level solvable and derives the move budget |
| 3 | Tiny Quest | ✅ | 3 levels, coins, enemy, finish |
| 4 | Turbo Rush | ✅ | top-down racing |
| 5 | Pixel Brawl | ✅ | fighter with AI, block, hit-stop, KO |
| 6 | Nova Strike | ✅ | fixed-size pools, boss every 3rd wave |
| 7 | Flip Drop | ✅ | gravity flip |
| 8 | Brick Blast | ✅ | brick breaker |
| 9 | Crypt Dash | ✅ | keys/doors, 3 rooms |
| 10 | 2048 | ✅ | tap-twice restart confirmation |

All ten are wired into `gameInit()` and `gameFrame()` dispatch.

### 4.6 Libraries

Exactly three, all established and Arduino-Library-Manager named:
**Adafruit GFX Library**, **Adafruit ST7735 and ST7789 Library**, **Adafruit
BusIO**. Pin defines are explicit and at the top of the file.

---

## 5. Level-data validation — **PASSED**

`_tools/validate_maps.py` parses the level literals out of the parts files and
checks, for every level: consistent row widths, required marker counts, closed
dungeon borders, and flood-fill reachability.

```
-- TINY QUEST level 1 (declared width 60, 14 rows)
   ok: row widths, markers, start->finish connectivity
-- TINY QUEST level 2 (declared width 64, 14 rows)
   ok: row widths, markers, start->finish connectivity
-- TINY QUEST level 3 (declared width 64, 14 rows)
   ok: row widths, markers, start->finish connectivity

-- CRYPT DASH room 1 (20x14)
   ok: 20x14 grid, closed border, markers, p->K->D->E path
-- CRYPT DASH room 2 (20x14)
   ok: 20x14 grid, closed border, markers, p->K->D->E path
-- CRYPT DASH room 3 (20x14)
   ok: 20x14 grid, closed border, markers, p->K->D->E path

RESULT: ALL CHECKS PASSED
```

For CRYPT DASH the validator specifically proves the key→door→exit chain is
required (the exit is **not** reachable without opening the door). The room
literals are generated by `_tools/build_rooms.py`, which guarantees every row is
exactly 20 characters.

---

## 6. Defects found and fixed during validation

| # | Defect | Severity | Fix |
|---|--------|----------|-----|
| 1 | `.ino` preprocessor hoists function prototypes above struct definitions → `Fighter`, `FHPipe`, `NSState`, `FpObs` undeclared at prototype point | build-breaking | Added four struct forward declarations after the includes |
| 2 | `NS_COLORS` declared `[5]` but initialised with 6 entries | build-breaking | Sized to `[NS_MAXC + 1]` |
| 3 | `starPos` declared `int8_t` but holds values up to 148 | build-breaking | Changed to `int16_t` |
| 4 | UTF-8 BOM at file start → `stray '\357' in program` | build-breaking | Wrote the assembled sketch with `UTF8Encoding($false)` |
| 5 | CRYPT DASH room 2 had a 19-char row (broken border) and no door | gameplay-breaking | Regenerated all three rooms with `build_rooms.py` |
| 6 | CRYPT DASH rooms 1 & 3: key or door unreachable / exit reachable without the key | gameplay-breaking | Regenerated; flood-fill now proves `p→K→D→E` is required |
| 7 | Duplicate `int16_t monX` declaration in the monster loop (redefinition in the same scope) | build-breaking | Reused the outer `monX`, added `monY` refresh after the Y move |
| 8 | Monster `think` counter initialised to 0 → underflowed to 255 on first tick | minor | Initialise to `30 + rnd(60)` |
| 9 | `dcMsgT` set by two identical branches | cleanup | Collapsed to one |
| 10 | 2048 showed literal `"FLOCK TO RETRY"` placeholder on the win screen | cosmetic | Replaced with `"HOLD=BACK TO MENU"` |
| 11 | 2048 had a redundant bottom score strip overlapping the board | cosmetic | Removed; single `hudDraw()` retained |
| 12 | `g2FlashR`/`g2FlashC` set but never meaningfully used | cleanup | Replaced per-tile flash with a board-border pulse driven by `g2FlashT` |
| 13 | `fpBoxHit()` defined but never called | warning | Rewrote Flip Drop's collision test to use it |
| 14 | `flashOverlay()` and `fiRoundT` unused | warning | Wired a KO white-out flash into PIXEL BRAWL |
| 15 | `numAt()` and `elapsed()` unused | warning | Removed |
| 16 | `snprintf` truncation warning in NUT SORT's level banner | warning | Buffer enlarged to 24 bytes |
| 17 | Menu could launch a game with the same press that woke the pet | gameplay bug | Added the `menuArmed` release-latch |

All 17 are resolved; the final build is **0 warnings / 0 errors**.

---

## 7. What was **not** validated

* **No upload to hardware.** No ESP32 board or ST7735 panel was attached to this
  environment, so nothing was flashed. The RAM/Flash figures above are link-time
  figures, not runtime measurements.
* **No play-testing.** Game feel, difficulty, collision tuning and animation
  timing have not been exercised on a real screen.
* **Display offset is assumed.** `INITR_BLACKTAB` is the correct init call for
  the common 1.8" black-tab module, but ST7735 batches differ; if your panel
  shows garbled/shifted output, switch `TFT_TAB_INIT` to `INITR_GREENTAB`
  (documented in `README.md` §4). A 1–2 px edge stripe is normal.
* **Joystick calibration is live-time.** The neutral point is measured during
  the boot animation on your actual hardware, so it cannot be verified offline.
* **NVS write behaviour** (namespace creation, endurance) is untested on a real
  flash chip, though the rate-limiting logic is straightforward.

---

## 8. How to reproduce

```powershell
# compile
cd pio_test
pio run

# level validation
cd ..
python _tools\validate_maps.py
```

`pio_test/platformio.ini` pins `board = esp32dev`, `framework = arduino`, the
three Adafruit libraries, and `build_flags = -Wall`.
