# Mini Arcade Console

A single-file firmware for a pocket-sized arcade console built on an
**ESP32 DevKit V1**, driven by a **1.8" ST7735 128×160 SPI TFT** and one
**analog joystick module**.

On top of a retro game launcher with **10 complete games**, the console has a
resident idle companion that lives on a **pure black screen: two glowing
rounded-square eyes and a tiny smile, and nothing else.** It breathes, blinks,
tracks your joystick movements, gets curious, plays, yawns and falls asleep.
Leave the console alone for 15 seconds and it takes over the display; nudge the
joystick and it looks straight at you; press the button and it wakes up and drops
you into the launcher. Every one of those moods is expressed through the eyes
alone — eye height, pupil position and a 5×2 pixel smile.

---

## 1. Features

| Area | What you get |
|------|--------------|
| **Idle companion** | Two rounded-square eyes + a tiny smile on pure black. 10 animation states (breathe, look, curious, happy, sleepy, yawn, sleep, dream, surprise, wake), independent blink cycle, eased gaze tracking, hearts / Z's / sparkles particle effects |
| **Launcher** | Scrolling 10-game list, procedural preview icon per game, category label, per-game best score, idle timeout back to the companion |
| **Games** | 10 full games across 7 genres (see §6) |
| **Framework** | 8 top-level states: `ST_BOOT → ST_PET ⇄ ST_MENU → ST_GAME` |
| **Persistence** | Best scores saved to ESP32 NVS (flash), rate-limited |
| **Rendering** | One static 160×128 RGB565 framebuffer, pushed as a single SPI burst — flicker-free |
| **Performance** | ~30 FPS scheduler (`FRAME_MS 33`), no `delay()`, no heap in gameplay, no recursion, fixed-size pools |

---

## 2. Hardware

### Bill of materials

* ESP32 DevKit V1 (30- or 38-pin board, classic ESP32 dual-core)
* 1.8" SPI TFT, 128×160, **ST7735 / ST7735S** driver (the common "black tab"
  blue-header module)
* Analog joystick module (KY-023 style: VRX, VRY, SW, VCC, GND)
* Breadboard + Dupont wires, or a soldered PCB

### Pin map — **fixed, do not change**

These are hard-coded near the top of `MiniArcadeConsole.ino`.

| Signal | GPIO | Notes |
|--------|------|-------|
| TFT **SCK** | **18** | Hardware VSPI clock — not remappable |
| TFT **MOSI** | **23** | Hardware VSPI data — not remappable |
| TFT **RST** | **4** | Reset |
| TFT **DC** (A0) | **2** | Data/command |
| TFT **CS** | **5** | Chip select |
| TFT VCC | 3V3 | |
| TFT GND | GND | |
| TFT LED/BL | 3V3 | Backlight always on |
| Joystick **VRX** | **34** | Input-only ADC pin (no internal pull) |
| Joystick **VRY** | **35** | Input-only ADC pin (no internal pull) |
| Joystick **SW** | **27** | Active **LOW**, uses internal + module pull-up |
| Joystick VCC | 3V3 | |
| Joystick GND | GND | |

> GPIO 34 and 35 are input-only on the ESP32, which is exactly what the two
> joystick axes need. The joystick switch is read with `INPUT_PULLUP`, so
> pressing it pulls the pin to GND.

---

### Wiring diagram

```mermaid
graph LR
    T["ST7735 TFT 128x160 (SPI)"] -->|"SCK 18 / MOSI 23 / CS 5 / DC 2 / RST 4"| E["ESP32 DevKit<br/>MiniArcadeConsole.ino"]
    J["Analog joystick"] -->|"VRX 34 / VRY 35 (ADC)<br/>SW 27 (active LOW)"| E
    E --> G["10 games + idle pet<br/>top-level state machine"]
```

## 3. Software requirements

### Board support

Install the ESP32 Arduino core via **Boards Manager**:

```
https://raw.githubusercontent.com/espressif/arduino-esp32/gh_pages/package_esp32_index.json
```

Select board **`ESP32 Dev Module`** (aka *ESP32 DevKit V1*).

### Libraries (exact Arduino IDE Library Manager names)

| Library name | Version built against |
|--------------|----------------------|
| **Adafruit GFX Library** | 1.13.0 |
| **Adafruit ST7735 and ST7789 Library** | 1.12.0 |
| **Adafruit BusIO** | 1.17.4 (pulled in automatically by the two above) |

`SPI` and `Preferences` ship with the ESP32 core — do not install them
separately.

### Upload settings

| Setting | Value |
|---------|-------|
| Board | `ESP32 Dev Module` |
| Upload Speed | `921600` (or `115200` if uploads are unreliable) |
| Flash Size | `4MB` (default) |
| Partition Scheme | `Default 4MB with spiffs` (default) |

---

## 4. Getting started

1. Open **`MiniArcadeConsole.ino`** in the Arduino IDE.
2. Install the ESP32 core and the three libraries (§3).
3. Select **Tools → Board → ESP32 Dev Module**, then your COM port.
4. Click **Verify** — the sketch compiles clean with no warnings.
5. Click **Upload**.
6. The console boots, runs a ~2.9 s boot animation (title types itself in,
   progress bar, then the companion's face rises up from the bottom), and then
   the companion screen appears: black background, two rounded-square eyes,
   a tiny smile, and a pulsing **PRESS = PLAY** hint at the bottom.

### If the display looks wrong

The panel offset/mirroring differs between ST7735 batches. Find this line near
the top of the sketch:

```c
#define TFT_TAB_INIT  INITR_BLACKTAB
```

Change it to `INITR_GREENTAB` if colours are garbled or the image is shifted.
A 1–2 px coloured stripe along one edge is normal for these panels and is not
a fault.

### If an axis moves backwards

Your joystick may be mounted rotated. Flip the inverts:

```c
#define JOY_INVERT_X    0
#define JOY_INVERT_Y    1
```

`dirY` convention throughout the firmware: **−1 = up, +1 = down**;
`dirX`: **−1 = left, +1 = right**.

### If the pet seems twitchy or sluggish

Tune the dead zone / engagement thresholds:

```c
#define JOY_ENG_COUNTS  110   // raw ADC counts to engage a direction
#define JOY_REL_COUNTS  60    // raw ADC counts to release a direction
#define JOY_FULL_SCALE  1800  // raw counts that count as full deflection
```

---

## 5. Controls (whole firmware)

| Input | Meaning |
|-------|---------|
| **Joystick** | Navigate / steer / aim |
| **Short press** | Select, act, wake the pet, restart after game over |
| **Long press (hold ≥ 0.9 s)** | Pause overlay in any game → **RESUME** / **EXIT TO MENU** |

The joystick is calibrated automatically during the boot animation, and uses
hysteresis + debounce so one flick never double-triggers and a held direction
auto-repeats only in the menu.

### The idle pet

* **15 s with no input** → Pip takes over the screen (from the launcher).
* **Flick the joystick** while Pip is on screen → Pip's eyes follow you and it
  reacts (`curious`, or just stirs if it was asleep).
* **Short or long press** → Pip plays the wake-up hop animation and hands you
  the launcher. That press is fully consumed — it can never accidentally launch
  a highlighted game.
* Pip **never** takes over while a game is running; the idle timer only runs in
  the launcher and pet states.

Change the idle delay with:

```c
#define IDLE_TIMEOUT_MS 15000UL
```

---

## 6. The ten games

| # | Game | Genre | Controls | Objective |
|---|------|-------|----------|-----------|
| 1 | **Sky Hopper** | Arcade (flappy-style) | `BTN` = flap | Fly through pipe gaps |
| 2 | **Nut Sort** | Puzzle | `UP`/`BTN` = grab, `DOWN`/`BTN` = put | Sort bolts into single-colour stacks within the move limit. Levels are generated and **proved solvable** by a built-in iterative DFS solver, which also sets a fair move budget |
| 3 | **Tiny Quest** | Platformer | `L/R` move, `BTN`/`UP` = jump | 3 hand-made levels: collect coins, stomp foes, reach the flag |
| 4 | **Turbo Rush** | Racing (top-down) | `L/R` steer, `UP` gas, `DOWN` brake | Dodge traffic, build speed |
| 5 | **Pixel Brawl** | Fighting | `L/R` walk, `UP` jump, `DOWN` block, `BTN` hit | Beat the AI opponent to a KO. Has cooldown, hit-stop, knockback, block |
| 6 | **Nova Strike** | Space shooter | `JOYSTICK` move, `BTN` fire | Fixed-size pools, enemy formations, **boss every 3rd wave** |
| 7 | **Flip Drop** | Arcade (gravity) | `BTN` = flip gravity | Squeeze through narrowing passages, grab coins |
| 8 | **Brick Blast** | Arcade (breaker) | `L/R` move paddle, `BTN` launch ball | Clear the brick wall |
| 9 | **Crypt Dash** | Adventure (dungeon) | `JOYSTICK` move, `BTN` use door | Find the key, unlock the door, reach the exit. Patrolling + chasing monsters, spikes, 3 rooms |
| 10 | **2048** | Puzzle | `FLICK` to slide, `BTN` tap twice to restart | Reach the 2048 tile |

**Pause:** hold the button in any game → dimmed overlay with **RESUME** /
**EXIT TO MENU**. (In 2048 a *short* tap starts the two-tap restart confirm, so
the pause gesture there is the same long hold.)

Every game shows its own ready screen with on-screen control reminders, and a
standard game-over overlay with your score, your best, and retry/menu hints.

---

## 7. Project layout

```
MiniArcadeConsole.ino   ← the entire firmware (single self-contained sketch)
README.md               ← this file
VALIDATION.md           ← compile + static validation report
_parts/                 ← the nine sections the sketch is assembled from
_tools/
  build_rooms.py        ← regenerates + verifies the CRYPT DASH room literals
  validate_maps.py      ← proves every level is solvable/reachable
pio_test/               ← PlatformIO project used to compile-verify the sketch
```

`MiniArcadeConsole.ino` is the **only file you need to open**. `_parts/` and
`_tools/` are the working sources used to build and verify it; the sketch is
produced by concatenating `_parts/p1.txt` … `_parts/p9.txt` in order.

To re-assemble after editing the parts:

```powershell
$root = "."
$parts = Get-ChildItem "$root\_parts\p*.txt" | Sort-Object Name
$sb = New-Object System.Text.StringBuilder
foreach ($p in $parts) { [void]$sb.Append((Get-Content $p.FullName -Raw)); [void]$sb.Append("`r`n`r`n") }
[System.IO.File]::WriteAllText("$root\MiniArcadeConsole.ino", $sb.ToString(), (New-Object System.Text.UTF8Encoding($false)))
```

To re-validate the levels:

```bash
python _tools/validate_maps.py
```

---

## 8. Architecture notes

### Memory

The firmware keeps **one** large static buffer: the 160×128 RGB565 framebuffer
(`40 960` bytes). This is comfortably inside the ESP32's ~327 KB of internal
SRAM with Wi-Fi unused, and it buys flicker-free rendering with very simple
game code — every game just draws into `fb`, and `present()` pushes the whole
image in a single SPI burst at 40 MHz (~8–10 ms/frame).

Everything else uses **fixed-size arrays**:

* 12-slot shared particle pool
* per-game pools (shots, enemies, obstacles, bricks, monsters, tiles)
* a bounds-checked RAM copy of the active platformer/dungeon map

There is **no `String`, no `new`/`malloc` in gameplay, no recursion, and no
`delay()`** anywhere. All animation is driven by `millis()` state machines.

### Rendering pipeline

`FrameBuf` subclasses `Adafruit_GFX` and overrides `drawPixel`, `fillScreen`,
`fillRect`, `drawFastHLine` and `drawFastVLine` to target the RAM buffer.
`present()` then issues one `setAddrWindow` + `writePixels` burst. On ESP32
hardware SPI, `writePixels()` endian-swaps on the fly **without** modifying our
buffer, so the framebuffer stays in native RGB565 layout.

Screen shake is applied as a whole-frame jitter at present time and decays to
zero, so it is always a one-shot effect.

### Frame scheduling

`loop()` polls the joystick every iteration (so the button always feels
immediate), then returns early until the 33 ms frame tick arrives. The tick
dispatches one frame for the current state, applies the transition wipe and any
shake, and pushes the frame. This keeps every state — boot, pet, menu, game —
at a stable ~30 FPS.

### Top-level state machine

```
ST_BOOT ──(boot animation done)──▶ ST_PET ◀──(15 s idle)── ST_MENU
                                      │                        ▲
                                      └──(press, wake anim)────┘
                                                              │
                                        ST_MENU ──(select)──▶ ST_GAME
                                          ▲                     │
                                          └──(pause → EXIT)─────┘
```

Best scores are cached in RAM and flushed to NVS (`Preferences`, namespace
`miniarcade`) only when a value actually changed, rate-limited to at most once
every 2 s, and always forced when leaving a game — so flash wear is negligible.

### Extending it

`gameLaunch()` / `gameFrame()` dispatch through a `switch` on `GameId`. To add a
game: add an enum value in `GameId`, a `GameInfo` row (name / category / hint),
a `drawGameIcon()` case, a `gameInit()` case and a `gameFrame()` case, then
implement `yourGameInit` / `yourGameUpdate` / `yourGameDraw`. The shared
`GP_READY / GP_PLAY / GP_OVER / GP_CLEAR / GP_DEAD / GP_WIN` phase codes,
`hudDraw()`, `overOverlay()`, `updateBest()`, `confettiBurst()` and the
particle system are all reusable as-is.

---

## 9. Known limitations

* **No sound.** The hardware has no buzzer and the spec excluded it.
* **No second button, no touch.** Everything is one joystick + one button, so
  some games (notably 2048 and Nut Sort) use tap-count or direction gestures to
  work around the single button.
* **Single player only.** No networking, no second controller.
* **Compile-verified, not upload-verified.** The sketch was compiled and linked
  against the real ESP32 toolchain (see `VALIDATION.md`), but no physical board
  was available in this environment, so it has not been flashed or play-tested
  on hardware. Behaviour on your specific ST7735 batch may need the
  `TFT_TAB_INIT` tweak described in §4.
* **Best scores are per-console.** They live in NVS and survive reset, but there
  is no export/import.

---

**About the author:** I'm Aarav, a 15-year-old developer, and this project is one of my self-taught experiments. Found a bug or have an idea? Open an issue — I'd love to hear it.