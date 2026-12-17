// ============================================================================
//  MiniArcadeConsole.ino
//  ---------------------------------------------------------------------------
//  A complete mini arcade console + animated idle pet for:
//    * ESP32 DevKit V1 (Arduino framework)
//    * 1.8" SPI TFT, 128x160, ST7735/ST7735S driver (black-tab variant)
//    * 1 analog joystick module (VRX/VRY/SW)
//
//  Single self-contained sketch.  No Wi-Fi, no SD card, no PSRAM, no sound.
//
//  Libraries required (Arduino IDE Library Manager):
//    - "Adafruit GFX Library"
//    - "Adafruit ST7735 and ST7789 Library"   (pulls in Adafruit BusIO)
//
//  Rendering strategy:
//    All drawing happens into a RAM framebuffer (160x128 RGB565 = 40960 bytes,
//    comfortably within the ESP32's ~270 kB free heap/SRAM with Wi-Fi off).
//    Each frame the finished image is pushed to the TFT in a single SPI burst,
//    which gives flicker-free output.  No per-sprite background saving is
//    needed and no large dynamic allocations are ever made.
//
//  Controls (whole firmware):
//    Joystick ....... navigate / steer / aim
//    Short press .... select / act / wake pet / restart after game over
//    Long press  .... pause overlay in games (RESUME / EXIT TO MENU)
// ============================================================================

#include <Arduino.h>
#include <SPI.h>
#include <Adafruit_GFX.h>
#include <Adafruit_ST7735.h>
#include <Preferences.h>   // ESP32 NVS - used only to store best scores

// ---------------------------------------------------------------------------
//  The Arduino IDE preprocessor auto-generates forward prototypes for every
//  function and injects them at the top of the sketch, *before* our struct
//  definitions.  These forward declarations let that generated code compile.
// ---------------------------------------------------------------------------
struct FHPipe;    // game 1 - pipe segment
struct NSState;   // game 2 - solver state
struct Fighter;   // game 5 - combatant
struct FpObs;     // game 7 - obstacle

// ---------------------------------------------------------------------------
//  1. HARDWARE PIN MAP  (fixed - matches the user's wiring)
// ---------------------------------------------------------------------------
//  TFT (hardware SPI - VSPI pins are fixed on the ESP32 DevKit V1)
#define PIN_TFT_CS    5     // CS   -> GPIO 5
#define PIN_TFT_DC    2     // DC/A0-> GPIO 2
#define PIN_TFT_RST   4     // RES  -> GPIO 4
//  SCK  -> GPIO 18  (hardware SPI, cannot be changed)
//  MOSI -> GPIO 23  (hardware SPI, cannot be changed)
//  VCC  -> 3.3V, GND -> GND, LED/BL -> 3.3V

//  Joystick
#define PIN_JOY_X     34    // VRX  (input-only ADC pin)
#define PIN_JOY_Y     35    // VRY  (input-only ADC pin)
#define PIN_JOY_SW    27    // SW   (active LOW, internal + module pull-up)

// ---------------------------------------------------------------------------
//  2. DISPLAY CONFIGURATION
// ---------------------------------------------------------------------------
//  The panel is 128x160 portrait natively.  Rotation 1 gives a 160x128
//  landscape view, which suits every game much better.
#define SCREEN_W      160
#define SCREEN_H      128
#define TFT_ROTATION  1

//  Most 1.8" 128x160 ST7735S panels (the common "black tab" blue-header
//  modules) initialise correctly with INITR_BLACKTAB.  If your screen shows
//  garbled colours or a shifted image, change the next line to INITR_GREENTAB.
//  (A 1-2 px coloured stripe at one edge is normal for these panels.)
#define TFT_TAB_INIT  INITR_BLACKTAB

//  SPI clock for the display.  40 MHz is fast (full-frame push ~8 ms) and
//  reliable with the short Dupont wiring used here.
#define TFT_SPI_HZ    40000000UL

// ---------------------------------------------------------------------------
//  3. TIMING
// ---------------------------------------------------------------------------
#define FRAME_MS        33        // ~30 FPS target for every state
#define IDLE_TIMEOUT_MS 15000UL   // inactivity before the idle pet takes over

// ---------------------------------------------------------------------------
//  4. JOYSTICK CALIBRATION
// ---------------------------------------------------------------------------
#define JOY_ENG_COUNTS  110       // raw ADC counts to *engage* a direction
#define JOY_REL_COUNTS  60        // raw ADC counts to *release* a direction
#define JOY_FULL_SCALE  1800      // raw counts that count as full deflection
#define BTN_DEBOUNCE_MS 30
#define BTN_LONG_MS     900       // hold time that counts as a "long press"
#define CAL_SAMPLES     96        // neutral calibration samples at boot

//  Flip these if your joystick reports motion "backwards" for your mounting
//  orientation.  Defaults: joystick RIGHT = higher VRX, joystick UP = lower VRY
#define JOY_INVERT_X    0
#define JOY_INVERT_Y    1

// ---------------------------------------------------------------------------
//  5. COLOUR PALETTE  (RGB565, restrained dark-arcade look)
// ---------------------------------------------------------------------------
#define RGB(r,g,b) ( (uint16_t)(((((r)&0xF8)<<8)|(((g)&0xFC)<<3)|((b)>>3))) )

#define C_BLACK    RGB(0,0,0)
#define C_BG       RGB(8,8,16)        // main background
#define C_BG2      RGB(14,14,28)      // slightly lighter band
#define C_PANEL    RGB(22,22,40)      // panel / row background
#define C_PANEL2   RGB(32,32,56)      // panel highlight
#define C_EDGE     RGB(60,60,100)     // panel border
#define C_TEXT     RGB(228,228,240)   // primary text
#define C_DIM      RGB(120,120,150)   // secondary text
#define C_ACCENT   RGB(255,170,40)    // orange accent
#define C_CYAN     RGB(60,220,255)    // selection cyan
#define C_PINK     RGB(255,120,170)
#define C_GREEN    RGB(90,230,120)
#define C_RED      RGB(255,80,80)
#define C_GOLD     RGB(255,215,70)
#define C_PURPLE   RGB(170,110,255)
#define C_BLUE     RGB(70,140,255)

//  Pet palette.  Deliberately tiny: the companion is nothing but two glowing
//  rounded-square eyes and a tiny smile on a pure black field.
#define P_FACE     RGB(240,244,255)   // eye white (very slightly cool)
#define P_PUPIL    RGB(10,10,18)      // pet pupil + the "open" mouth fill
#define P_RIM      RGB(44,58,94)      // soft rim so the eye reads as glassy
#define P_MOUTH    RGB(206,216,238)   // the tiny smile
#define P_EYE      RGB(52,38,44)      // dark eye dot used by the game sprites

// ---------------------------------------------------------------------------
//  5b. HARDWARE SELF-TEST HELPERS
// ---------------------------------------------------------------------------
//  BTN_TEST_DOT   1 -> a 4x4 live indicator in the bottom-left corner of the
//                      pet screen: dim = switch line idle, green = the
//                      firmware can see the button being pressed.  Set to 0
//                      once your wiring is confirmed.
//  BTN_SERIAL_DBG 1 -> every button edge is echoed to the Serial Monitor
//                      (115200 baud) as "[btn] PRESS t=..." / "... RELEASE".
#define BTN_TEST_DOT   1
#define BTN_SERIAL_DBG 1

// ---------------------------------------------------------------------------
//  6. FRAMEBUFFER  (single full-screen RGB565 buffer, no double buffering)
// ---------------------------------------------------------------------------
//  Memory:  160 * 128 * 2 = 40960 bytes, statically allocated.  This is well
//  inside the ESP32's internal SRAM (~270 kB free heap after boot with no
//  Wi-Fi) and is the only large buffer in the firmware.  It buys us
//  flicker-free rendering with very simple game code.
class FrameBuf : public Adafruit_GFX {
public:
  uint16_t px[SCREEN_W * SCREEN_H];

  FrameBuf(void) : Adafruit_GFX(SCREEN_W, SCREEN_H) {}

  void drawPixel(int16_t x, int16_t y, uint16_t color) override {
    if ((x < 0) || (y < 0) || (x >= SCREEN_W) || (y >= SCREEN_H)) return;
    px[(int32_t)y * SCREEN_W + x] = color;
  }

  void fillScreen(uint16_t color) override {
    uint32_t n = (uint32_t)SCREEN_W * SCREEN_H;
    uint16_t *p = px;
    while (n--) *p++ = color;
  }

  void fillRect(int16_t x, int16_t y, int16_t w, int16_t h, uint16_t color) override {
    if ((w <= 0) || (h <= 0)) return;
    int16_t x1 = x, y1 = y, x2 = x + w - 1, y2 = y + h - 1;
    if (x1 < 0) x1 = 0;
    if (y1 < 0) y1 = 0;
    if (x2 > SCREEN_W - 1) x2 = SCREEN_W - 1;
    if (y2 > SCREEN_H - 1) y2 = SCREEN_H - 1;
    w = x2 - x1 + 1; h = y2 - y1 + 1;
    if ((w <= 0) || (h <= 0)) return;
    uint16_t *row = &px[(int32_t)y1 * SCREEN_W + x1];
    while (h--) {
      uint16_t *p = row;
      int16_t n = w;
      while (n--) *p++ = color;
      row += SCREEN_W;
    }
  }

  void drawFastHLine(int16_t x, int16_t y, int16_t w, uint16_t color) override {
    fillRect(x, y, w, 1, color);
  }
  void drawFastVLine(int16_t x, int16_t y, int16_t h, uint16_t color) override {
    fillRect(x, y, 1, h, color);
  }
};

FrameBuf fb;
Adafruit_ST7735 tft = Adafruit_ST7735(PIN_TFT_CS, PIN_TFT_DC, PIN_TFT_RST);
Preferences prefs;

//  Push the finished framebuffer to the TFT in one bulk SPI burst.
//  On ESP32 hardware SPI, writePixels() endian-swaps on the fly (it does NOT
//  modify our buffer) and moves data in DMA-sized chunks: a full 160x128
//  frame takes roughly 8-10 ms at 40 MHz, which is flicker-free in practice.
static void present(void) {
  tft.startWrite();
  tft.setAddrWindow(0, 0, SCREEN_W, SCREEN_H);
  tft.writePixels(fb.px, (uint32_t)SCREEN_W * SCREEN_H);
  tft.endWrite();
}

// ---------------------------------------------------------------------------
//  7. SMALL SHARED HELPERS
// ---------------------------------------------------------------------------
static uint16_t rnd(uint16_t n) {           // 0 .. n-1, hardware RNG
  return (uint16_t)(esp_random() % (n ? n : 1));
}
static int16_t clampi(int16_t v, int16_t lo, int16_t hi) {
  return (v < lo) ? lo : (v > hi ? hi : v);
}

// ---------------------------------------------------------------------------
//  8. JOYSTICK INPUT SYSTEM  (shared by every state / game)
// ---------------------------------------------------------------------------
//  * automatic neutral calibration at start-up
//  * hysteresis + dead zone on both axes
//  * debounced button with short-press / long-press / release events
//  * edge-triggered directions so one flick never repeats,
//    plus "held" state so the menu can implement auto-repeat itself
struct Input {
  int16_t  rawX = 2048, rawY = 2048;   // latest raw ADC readings
  int16_t  cx   = 2048, cy   = 2048;   // calibrated neutral centre
  int16_t  ax   = 0,    ay   = 0;      // analogue deflection, -127..127
  int8_t   dirX = 0,    dirY = 0;      // digital direction (hysteresis)
  int8_t   edgeX = 0,   edgeY = 0;     // newly engaged this poll (-1/0/+1)
  bool     btn = false;                // debounced button state (true = held)
  bool     press = false;              // button went down this poll
  bool     release = false;            // button came up this poll
  bool     shortPress = false;         // clean short press (< BTN_LONG_MS)
  bool     longPress = false;          // fired once when held >= BTN_LONG_MS
  bool     lvlHigh = true;             // raw switch line level (true = HIGH)
  bool     activeHigh = false;         // polarity, auto-detected during boot
  // internals
  bool     rawBtn = false, stableBtn = false, longFired = false;
  uint32_t dbTime = 0, pressT = 0;
};
Input J;

static int8_t applyHyst(int16_t v, int8_t prev) {
  int16_t a = (v < 0) ? -v : v;
  if (a < JOY_REL_COUNTS) return 0;
  int8_t s = (v > 0) ? 1 : -1;
  if (prev == s) return s;
  if (a < JOY_ENG_COUNTS) return 0;
  return s;
}

//  Poll the joystick.  Called every loop iteration (not every frame) so the
//  button always feels immediate.
static void inputPoll(void) {
  uint32_t now = millis();

  J.rawX = analogRead(PIN_JOY_X);
  J.rawY = analogRead(PIN_JOY_Y);

  int16_t dx = J.rawX - J.cx;
  int16_t dy = J.rawY - J.cy;
#if JOY_INVERT_X
  dx = -dx;
#endif
#if JOY_INVERT_Y
  dy = -dy;
#endif
  // analogue deflection, clamped to +-127
  int32_t sx = ((int32_t)dx * 127) / JOY_FULL_SCALE;
  int32_t sy = ((int32_t)dy * 127) / JOY_FULL_SCALE;
  J.ax = (int16_t)clampi((int16_t)sx, -127, 127);
  J.ay = (int16_t)clampi((int16_t)sy, -127, 127);

  int8_t prevX = J.dirX, prevY = J.dirY;
  J.dirX = applyHyst(dx, prevX);   // +1 = right, -1 = left
  J.dirY = applyHyst(dy, prevY);   // +1 = down,  -1 = up
  J.edgeX = (J.dirX && (J.dirX != prevX)) ? J.dirX : 0;
  J.edgeY = (J.dirY && (J.dirY != prevY)) ? J.dirY : 0;

  // ---- button: debounce + short/long press classification ----
  //  Polarity: a normal KY-023 pulls SW to GND when pressed (active LOW, the
  //  internal pull-up is the only resistor needed).  A few clone modules ship
  //  with a pull-down and switch SW up to VCC instead; the boot animation
  //  detects that case and flips J.activeHigh, so no code edit is required.
  J.press = J.release = J.shortPress = J.longPress = false;
  bool lvl = (digitalRead(PIN_JOY_SW) == HIGH);   // raw electrical level
  J.lvlHigh = lvl;
  bool rb = J.activeHigh ? lvl : !lvl;            // logical "pressed"
  if (rb != J.rawBtn) { J.rawBtn = rb; J.dbTime = now; }
  if ((now - J.dbTime) >= BTN_DEBOUNCE_MS && J.stableBtn != J.rawBtn) {
    J.stableBtn = J.rawBtn;
    J.btn = J.rawBtn;
    if (J.btn) { J.press = true; J.pressT = now; J.longFired = false; }
    else {
      J.release = true;
      if (!J.longFired && (now - J.pressT) < BTN_LONG_MS) J.shortPress = true;
    }
#if BTN_SERIAL_DBG
    Serial.printf("[btn] %s  t=%lu ms  (SW pin reads %s)\n",
                  J.btn ? "PRESS  " : "RELEASE",
                  (unsigned long)now, lvl ? "HIGH" : "LOW");
#endif
  }
  if (J.btn && !J.longFired && (now - J.pressT) >= BTN_LONG_MS) {
    J.longPress = true;
    J.longFired = true;
  }
}

//  True when the user did something worth resetting the idle timer for.
//  Deliberately ignores analogue noise (only edge events count).
static bool inputMeaningful(void) {
  return (J.edgeX || J.edgeY || J.press || J.release ||
          J.shortPress || J.longPress) ? true : false;
}

//  Non-blocking neutral calibration performed during the boot animation.
static void inputCalibrateStart(void) {
  J.cx = 2048; J.cy = 2048;
}
static void inputCalibrateSample(uint32_t *accX, uint32_t *accY, uint16_t n) {
  *accX += analogRead(PIN_JOY_X);
  *accY += analogRead(PIN_JOY_Y);
}
static void inputCalibrateFinish(uint32_t accX, uint32_t accY, uint16_t n) {
  if (n == 0) return;
  int32_t cx = (int32_t)(accX / n);
  int32_t cy = (int32_t)(accY / n);
  // sanity: a sane neutral sits comfortably inside the ADC range
  if (cx > 700 && cx < 3400) J.cx = (int16_t)cx;
  if (cy > 700 && cy < 3400) J.cy = (int16_t)cy;
}
// ============================================================================
//  PART 2 - Shared UI helpers, particle system, and the idle pet "PIP"
// ============================================================================

// ---------------------------------------------------------------------------
//  Forward declarations for the top-level state machine (defined in PART 9)
// ---------------------------------------------------------------------------
enum SysState : uint8_t { ST_BOOT = 0, ST_PET, ST_MENU, ST_GAME };
void enterMenu(void);
void enterPet(bool startSleepy);
void gameLaunch(uint8_t id);
void gameFrame(void);        // runs the active game for one frame

// ---------------------------------------------------------------------------
//  9. TEXT + SHAPE HELPERS  (GFX font is 6x8 px cells at size 1)
// ---------------------------------------------------------------------------
static void textAt(int16_t x, int16_t y, const char *s, uint16_t color, uint8_t size) {
  fb.setTextColor(color);
  fb.setTextSize(size);
  fb.setCursor(x, y);
  fb.print(s);
}
static void textCenter(int16_t y, const char *s, uint16_t color, uint8_t size) {
  int16_t w = (int16_t)(strlen(s) * 6) * size - size;
  textAt((SCREEN_W - w) / 2, y, s, color, size);
}
static void textCenterX(int16_t x, int16_t y, const char *s, uint16_t color, uint8_t size) {
  int16_t w = (int16_t)(strlen(s) * 6) * size - size;
  textAt(x - w / 2, y, s, color, size);
}
//  Print an integer centred on X (small stack buffer, no String class)
static void numCenter(int16_t y, int32_t v, uint16_t color, uint8_t size) {
  char b[12];
  snprintf(b, sizeof(b), "%ld", (long)v);
  textCenter(y, b, color, size);
}

//  Rounded "cartridge" panel used by the menu and overlays
static void panel(int16_t x, int16_t y, int16_t w, int16_t h, uint16_t fill, uint16_t edge) {
  fb.fillRoundRect(x, y, w, h, 3, fill);
  fb.drawRoundRect(x, y, w, h, 3, edge);
}

//  Progress / health style bar
static void barDraw(int16_t x, int16_t y, int16_t w, int16_t h,
                    int16_t full, uint16_t col, uint16_t back) {
  fb.fillRect(x, y, w, h, back);
  if (full > 0) fb.fillRect(x, y, full, h, col);
  fb.drawRect(x - 1, y - 1, w + 2, h + 2, C_EDGE);
}

//  Soft full-screen dim used behind overlays (single pass over the buffer)
static void dimScreen(uint8_t shift) {
  uint32_t n = (uint32_t)SCREEN_W * SCREEN_H;
  uint16_t *p = fb.px;
  while (n--) {
    uint16_t c = *p;
    uint8_t r = (uint8_t)((c >> 11) & 0x1F);
    uint8_t g = (uint8_t)((c >> 5) & 0x3F);
    uint8_t b = (uint8_t)(c & 0x1F);
    r >>= shift; g >>= shift; b >>= shift;
    *p++ = (uint16_t)((r << 11) | (g << 5) | b);
  }
}

//  Quick white flash for impacts (drawn as translucent-ish checker)
static void flashOverlay(uint8_t amount) {  // amount 0..8
  if (amount == 0) return;
  uint32_t n = (uint32_t)SCREEN_W * SCREEN_H;
  uint16_t *p = fb.px;
  uint16_t add = (uint16_t)(amount * 41);   // per-channel lift
  while (n--) {
    uint16_t c = *p;
    uint8_t r = (uint8_t)((c >> 11) & 0x1F);
    uint8_t g = (uint8_t)((c >> 5) & 0x3F);
    uint8_t b = (uint8_t)(c & 0x1F);
    r = (uint8_t)clampi((int16_t)(r + (add >> 5)), 0, 31);
    g = (uint8_t)clampi((int16_t)(g + (add >> 4)), 0, 63);
    b = (uint8_t)clampi((int16_t)(b + (add >> 5)), 0, 31);
    *p++ = (uint16_t)((r << 11) | (g << 5) | b);
  }
}

//  Screen shake: whole-frame jitter applied at present() time
int8_t shakeX = 0, shakeY = 0;
static void shakeAdd(int8_t mag) {
  shakeX = (int8_t)((int8_t)(rnd(2 * mag + 1)) - mag);
  shakeY = (int8_t)((int8_t)(rnd(2 * mag + 1)) - mag);
}

// ---------------------------------------------------------------------------
//  10. TINY SHARED PARTICLE SYSTEM  (fixed pool, no allocation, ever)
// ---------------------------------------------------------------------------
enum PartType : uint8_t { PT_HEART = 0, PT_STAR, PT_Z, PT_SPARK, PT_COIN, PT_SMOKE };
#define PART_MAX 12
struct Particle {
  int16_t x, y;
  int8_t  vx, vy;
  uint8_t life, maxLife;
  uint8_t type;
};
Particle parts[PART_MAX];

static void partsClear(void) { memset(parts, 0, sizeof(parts)); }
static void partsSpawn(uint8_t type, int16_t x, int16_t y, int8_t vx, int8_t vy, uint8_t life) {
  for (uint8_t i = 0; i < PART_MAX; i++) {
    if (parts[i].life == 0) {
      parts[i].type = type; parts[i].x = x; parts[i].y = y;
      parts[i].vx = vx; parts[i].vy = vy;
      parts[i].life = life; parts[i].maxLife = life;
      return;
    }
  }
}
static void partsUpdate(void) {
  for (uint8_t i = 0; i < PART_MAX; i++) {
    if (parts[i].life) {
      parts[i].x = (int16_t)(parts[i].x + parts[i].vx);
      parts[i].y = (int16_t)(parts[i].y + parts[i].vy);
      if (--parts[i].life == 0) parts[i].vx = parts[i].vy = 0;
    }
  }
}
static void drawHeartS(int16_t x, int16_t y, uint16_t c) {
  fb.fillCircle(x - 2, y, 3, c);
  fb.fillCircle(x + 2, y, 3, c);
  fb.fillTriangle(x - 5, y, x + 5, y, x, y + 6, c);
}
static void drawStarS(int16_t x, int16_t y, uint16_t c) {
  fb.drawPixel(x, y - 3, c); fb.drawPixel(x, y + 3, c);
  fb.drawPixel(x - 3, y, c); fb.drawPixel(x + 3, y, c);
  fb.drawPixel(x - 1, y - 1, c); fb.drawPixel(x + 1, y - 1, c);
  fb.drawPixel(x - 1, y + 1, c); fb.drawPixel(x + 1, y + 1, c);
  fb.drawPixel(x, y, 0xFFFF);
}
static void drawSparkS(int16_t x, int16_t y, uint16_t c) {
  fb.drawFastHLine(x - 2, y, 5, c);
  fb.drawFastVLine(x, y - 2, 5, c);
}
static void partsDraw(void) {
  for (uint8_t i = 0; i < PART_MAX; i++) {
    Particle *p = &parts[i];
    if (!p->life) continue;
    switch (p->type) {
      case PT_HEART: drawHeartS(p->x, p->y, C_PINK); break;
      case PT_STAR:  drawStarS(p->x, p->y, C_GOLD); break;
      case PT_Z:     textAt(p->x, p->y, "z", C_DIM, 1); break;
      case PT_SPARK: drawSparkS(p->x, p->y, 0xFFFF); break;
      case PT_COIN:  fb.fillCircle(p->x, p->y, 3, C_GOLD);
                     fb.drawCircle(p->x, p->y, 3, RGB(180,120,0)); break;
      case PT_SMOKE: fb.fillCircle(p->x, p->y, (p->life > 8) ? 3 : 2, RGB(150,150,160)); break;
    }
  }
}

// ---------------------------------------------------------------------------
//  11. THE IDLE PET  "PIP"
// ---------------------------------------------------------------------------
//  An original bean-shaped desk companion built entirely from primitives:
//  expressive eyes with gaze + blinking, squash & stretch, breathing,
//  curiosity, happiness, sleepiness, yawning, sleeping, dreaming and a
//  wake-up animation.  All timing is millis()-based and non-blocking.
//
//  Pip is shown at power-on and after 15 s of inactivity.  A short button
//  press wakes it and opens the launcher (that press is fully consumed here).
// ---------------------------------------------------------------------------
enum PetAnim : uint8_t {
  PET_BREATHE = 0, PET_LOOK, PET_CURIOUS, PET_HAPPY,
  PET_SLEEPY, PET_YAWN, PET_SLEEP, PET_DREAM, PET_SURPRISE, PET_WAKE
};

#define PET_CX       80    // centre X of the face
#define PET_FACE_CY  56    // vertical centre of the eyes
#define PET_BASE    108    // lower area: hearts / Z's rise from around here
#define PET_EYE_SEP  16    // eye centre offset from PET_CX
#define PET_EYE_W    20    // eye width fully open
#define PET_EYE_H    16    // eye height fully open (petEyeOpen 16 -> 16 px)

uint8_t  petAnim   = PET_BREATHE;
uint32_t petT      = 0;    // ms in current animation
uint32_t petDur    = 0;    // ms the current animation lasts (0 = until changed)
uint8_t  petPhase  = 0;    // breathing phase 0..63
int8_t   petGx = 0, petGy = 0;      // gaze target   (-2..2)
int8_t   petGcx = 0, petGcy = 0;    // eased gaze
uint8_t  petBlink  = 0;    // frames of blink remaining (0 = eyes open)
uint16_t petBlinkWait = 60;
uint8_t  petEyeOpen = 12;  // 0 (closed) .. 12 (wide)
uint8_t  petMouth  = 0;    // 0 none, 1 smile, 2 open, 3 yawn, 4 line
bool     petIdle   = false; // true once the 15 s idle timeout fired
bool     petWakeDone = false;
uint16_t petHeartT = 0;
uint16_t petZT     = 0;
int8_t   petHop    = 0;    // vertical hop offset during wake-up

static void petSet(uint8_t anim, uint32_t dur) {
  petAnim = anim; petT = 0; petDur = dur;
}

//  Reset everything and place Pip on screen (called from enterPet()).
void petInit(bool startSleepy) {
  partsClear();
  petIdle = startSleepy;
  petGx = petGy = petGcx = petGcy = 0;
  petBlink = 0; petBlinkWait = 30 + (uint16_t)rnd(40);
  petHeartT = 0; petZT = 0; petHop = 0;
  petEyeOpen = 12; petMouth = 1;
  if (startSleepy) petSet(PET_SLEEPY, 1200 + rnd(900));
  else             petSet(PET_BREATHE, 2000 + rnd(2000));
}

//  Weighted random pick of the next behaviour.
static uint8_t petChooseNext(void) {
  uint16_t r = rnd(100);
  if (petIdle) {                       // sleepy palette
    if (r < 18) return PET_LOOK;
    if (r < 40) return PET_SLEEPY;
    if (r < 58) return PET_CURIOUS;
    if (r < 74) return PET_BREATHE;
    if (r < 90) return PET_HAPPY;
    return PET_LOOK;
  }
  if (r < 24) return PET_LOOK;         // awake palette
  if (r < 46) return PET_BREATHE;
  if (r < 68) return PET_CURIOUS;
  if (r < 88) return PET_HAPPY;
  return PET_SURPRISE;
}

//  Called when the user flicks the joystick while Pip is on screen.
void petReact(int8_t dx, int8_t dy) {
  if (petAnim == PET_WAKE) return;
  petGx = (int8_t)clampi(dx, -2, 2);
  petGy = (int8_t)clampi(dy, -2, 2);
  if (petAnim == PET_SLEEP || petAnim == PET_DREAM) {
    petZT = 0;                                  // sleeping: just stir
  } else if (petAnim != PET_YAWN && petAnim != PET_SLEEPY) {
    petSet(PET_CURIOUS, 1100 + rnd(700));
  }
}

//  Button press: play the wake-up animation, then jump to the launcher.
void petWakeStart(void) {
  partsClear();
  petHop = 0;
  petSet(PET_WAKE, 950);
}

static void petUpdate(void) {
  uint32_t dt = 33;                       // fixed frame step
  petT += dt;
  petPhase = (uint8_t)((petPhase + ((petAnim == PET_SLEEP || petAnim == PET_DREAM) ? 1 : 2)) & 63);

  // ease the gaze toward its target
  if (petGcx < petGx) petGcx++; else if (petGcx > petGx) petGcx--;
  if (petGcy < petGy) petGcy++; else if (petGcy > petGy) petGcy--;

  // independent blink cycle (never while asleep - eyes already closed)
  if (petAnim != PET_SLEEP && petAnim != PET_DREAM && petAnim != PET_YAWN &&
      petAnim != PET_WAKE && petAnim != PET_SURPRISE) {
    if (petBlink) {
      if (--petBlink == 0) petBlinkWait = 50 + (uint16_t)rnd(120);
    } else if (petBlinkWait) {
      petBlinkWait--;
    } else {
      petBlink = 4 + (uint8_t)rnd(3);
    }
  }

  // per-state eye / mouth targets
  uint8_t eyeTarget = 12;
  switch (petAnim) {
    case PET_BREATHE: petMouth = 1; break;
    case PET_LOOK:    petMouth = 1; break;
    case PET_CURIOUS: petMouth = 1; eyeTarget = 13; break;
    case PET_HAPPY:   petMouth = 2; break;
    case PET_SLEEPY:  petMouth = 4; eyeTarget = 5; break;
    case PET_YAWN:    petMouth = 3; eyeTarget = 2; break;
    case PET_SLEEP:   petMouth = 4; eyeTarget = 0; break;
    case PET_DREAM:   petMouth = 4; eyeTarget = 0; break;
    case PET_SURPRISE:petMouth = 3; eyeTarget = 16; break;
    case PET_WAKE:    petMouth = 2; eyeTarget = 16; break;
  }
  if (petBlink && petAnim != PET_SLEEP && petAnim != PET_DREAM &&
      petAnim != PET_YAWN) eyeTarget = 1;
  if (petEyeOpen < eyeTarget) petEyeOpen++; else if (petEyeOpen > eyeTarget) petEyeOpen--;

  // happiness emits hearts, sleep emits Z's
  if (petAnim == PET_HAPPY) {
    if (++petHeartT >= 14) { petHeartT = 0;
      partsSpawn(PT_HEART, PET_CX - 20 + (int16_t)rnd(40), PET_BASE - 52,
                 (int8_t)((int8_t)rnd(3) - 1), -1, 30); }
  }
  if (petAnim == PET_SLEEP || petAnim == PET_DREAM) {
    if (++petZT >= 40) { petZT = 0;
      partsSpawn(PT_Z, PET_CX + 18, PET_BASE - 46, 0, -1, 46); }
  }
  if (petIdle && rnd(90) == 0 && petAnim != PET_SLEEP && petAnim != PET_DREAM) {
    partsSpawn(PT_SPARK, 10 + (int16_t)rnd(140), 18 + (int16_t)rnd(70), 0, 0, 18);
  }

  // state progression
  if (petDur && petT >= petDur) {
    switch (petAnim) {
      case PET_SLEEPY: petSet(PET_YAWN, 1000); petGx = petGy = 0; break;
      case PET_YAWN:   petSet(PET_SLEEP, 8000 + rnd(6000)); break;
      case PET_SLEEP:  if (rnd(100) < 35) petSet(PET_DREAM, 2200);
                       else petSet(PET_SLEEP, 6000 + rnd(5000)); break;
      case PET_DREAM:  petSet(PET_SLEEP, 6000 + rnd(5000)); break;
      case PET_SURPRISE: petGx = 0; petSet(PET_BREATHE, 2000 + rnd(2000)); break;
      case PET_WAKE:   petWakeDone = true; break;
      default:         petSet(petChooseNext(), 1800 + rnd(2600)); break;
    }
  }
  // auto-wake after a long sleep so the pet never stays frozen forever
  if (petAnim == PET_SLEEP && petT > 15000 && rnd(60) == 0) {
    petSet(PET_YAWN, 900);
  }

  // wake-up hop
  if (petAnim == PET_WAKE) {
    if (petT < 260)      petHop = -(int8_t)(petT / 30);
    else if (petT < 420) petHop = -(int8_t)(8 - (petT - 260) / 20);
    else petHop = 0;
  } else petHop = 0;

  partsUpdate();
}

//  breathing / squash-stretch value for the current frame
static int16_t petBob(void) {
  int16_t v = (petPhase < 32) ? (int16_t)petPhase : (int16_t)(64 - petPhase); // 0..32
  int16_t amp = 10;
  if (petAnim == PET_SLEEP || petAnim == PET_DREAM || petAnim == PET_SLEEPY) amp = 6;
  if (petAnim == PET_WAKE || petAnim == PET_SURPRISE) amp = 14;
  return (v * amp) / 32 - amp / 2;   // -amp/2 .. +amp/2
}

// ---------------------------------------------------------------------------
//  11b. THE FACE - two rounded-square eyes and a tiny smile, nothing else
// ---------------------------------------------------------------------------
//  Everything the companion expresses is carried by the eyes: their height
//  (blink / squint / widen), the pupil offset (gaze) and a 2 px float, plus
//  a 5x2 px smile.  No body, no ears, no background - pure black field.
//
//  h = eye height in pixels:  0/1 = closed, 16 = wide open.
static void petEye(int16_t x, int16_t y, int16_t h, bool sleepCurl) {
  if (h <= 1) {                       // closed: a short, soft lid
    if (sleepCurl) {                  // sleeping lids droop gently downwards
      fb.drawPixel((int16_t)(x - 6), (int16_t)(y - 1), P_MOUTH);
      fb.drawFastHLine((int16_t)(x - 5), y, 11, P_MOUTH);
      fb.drawPixel((int16_t)(x + 6), (int16_t)(y - 1), P_MOUTH);
    } else {                          // a blink reads as a flat rounded bar
      fb.fillRoundRect((int16_t)(x - 6), (int16_t)(y - 1), 13, 3, 1, P_FACE);
    }
    return;
  }
  if (h > PET_EYE_H) h = PET_EYE_H;
  int16_t w = (int16_t)(PET_EYE_W - (PET_EYE_H - h) / 2);   // squishes a bit
  int16_t r = (int16_t)(h >> 1); if (r > 5) r = 5;          // rounded corners

  fb.fillRoundRect((int16_t)(x - w / 2), (int16_t)(y - h / 2), w, h, r, P_FACE);
  fb.drawRoundRect((int16_t)(x - w / 2), (int16_t)(y - h / 2), w, h, r, P_RIM);

  // pupil: a smaller rounded square that drifts with the eased gaze
  int16_t ph = (int16_t)(h - 9); if (ph < 3) ph = 3;
  int16_t pw = 9; if (pw > w - 4) pw = (int16_t)(w - 4);
  int16_t px = (int16_t)(x + petGcx);
  int16_t py = (int16_t)(y + petGcy);
  fb.fillRoundRect((int16_t)(px - pw / 2), (int16_t)(py - ph / 2), pw, ph, 2,
                   P_PUPIL);
  fb.drawPixel((int16_t)(px - pw / 2 + 1), (int16_t)(py - ph / 2 + 1), 0xFFFF);
}

static void petDrawFace(int16_t cx, int16_t cy, bool sleeping) {
  int16_t eh = petEyeOpen;               // 0 (shut) .. 16 (wide)
  int16_t ey = (int16_t)(cy - 3);
  for (int8_t s = -1; s <= 1; s += 2) {
    petEye((int16_t)(cx + s * PET_EYE_SEP), ey, eh, sleeping);
  }

  // --- the mouth: tiny by design -------------------------------------------
  int16_t my = (int16_t)(cy + 13);
  switch (petMouth) {
    case 2:   // happy - the smile opens a little
      fb.fillRoundRect((int16_t)(cx - 4), my, 9, 4, 2, P_MOUTH);
      fb.fillRect((int16_t)(cx - 2), (int16_t)(my + 2), 5, 2, P_PUPIL);
      break;
    case 3:   // yawn / surprise - a tiny "o"
      fb.fillCircle(cx, (int16_t)(my + 1), 3, P_MOUTH);
      fb.fillCircle(cx, (int16_t)(my + 1), 1, P_PUPIL);
      break;
    case 4:   // sleepy - a flat 3 px dash
      fb.drawFastHLine((int16_t)(cx - 1), my, 3, P_MOUTH);
      break;
    default:  // 1 = the tiny smile, 0 = nothing at all
      if (petMouth == 1) {
        fb.drawPixel((int16_t)(cx - 2), my, P_MOUTH);
        fb.drawPixel((int16_t)(cx - 1), (int16_t)(my + 1), P_MOUTH);
        fb.drawPixel(cx, (int16_t)(my + 1), P_MOUTH);
        fb.drawPixel((int16_t)(cx + 1), (int16_t)(my + 1), P_MOUTH);
        fb.drawPixel((int16_t)(cx + 2), my, P_MOUTH);
      }
      break;
  }
}

//  Held for a suspiciously long time on the pet screen -> almost certainly a
//  wiring problem rather than a real 5 second press, so say so on screen.
static bool btnLooksStuck(void) {
  static uint32_t heldSince = 0;
  if (!J.btn) { heldSince = 0; return false; }
  if (!heldSince) { heldSince = millis(); return false; }
  return (millis() - heldSince) > 5000UL;
}

static void petDraw(void) {
  // --- background: nothing at all, pure black ---
  fb.fillScreen(C_BLACK);

  bool sleeping = (petAnim == PET_SLEEP || petAnim == PET_DREAM);
  int16_t bob = (int16_t)(petBob() / 2);          // gentle +/-2 px float
  int16_t cy  = (int16_t)(PET_FACE_CY + bob + petHop);   // petHop is negative = up

  petDrawFace(PET_CX, cy, sleeping || petAnim == PET_YAWN || petEyeOpen <= 2);

  // --- floating state glyphs (kept faint so the field stays black) ---
  if (petAnim == PET_CURIOUS) {
    textAt((int16_t)(PET_CX + 34), (int16_t)(cy - 24), "?", RGB(60,110,160), 2);
  } else if (petAnim == PET_SURPRISE) {
    textAt((int16_t)(PET_CX + 34), (int16_t)(cy - 26), "!", RGB(150,128,54), 2);
  }

  partsDraw();

  // --- hint: always on screen, slow pulse, so the button is obviously live ---
  if (petAnim != PET_WAKE) {
    uint16_t col = ((millis() / 400) & 1) ? RGB(158,164,192) : RGB(92,98,126);
    textCenter(116, "PRESS = PLAY", col, 1);
  }

  // --- wiring self-test (see README: "the joystick button does nothing") ---
#if BTN_TEST_DOT
  // 4x4 dot, bottom-left: dim = switch line idle, green = press detected.
  fb.fillRect(4, 121, 4, 4,
              ((J.lvlHigh == J.activeHigh) ? C_GREEN : RGB(38,44,62)));
#endif
  if (btnLooksStuck() && petAnim != PET_WAKE) {
    textCenter(104, "SW STUCK? CHECK WIRING", C_GOLD, 1);
  }
}
// ============================================================================
//  PART 3 - Game catalogue, boot animation, launcher menu, transitions
// ============================================================================

// ---------------------------------------------------------------------------
//  12. GAME CATALOGUE
// ---------------------------------------------------------------------------
enum GameId : uint8_t {
  G_SKY = 0, G_NUT, G_QUEST, G_RACE, G_BRAWL,
  G_SPACE, G_FLIP, G_BRICK, G_CRYPT, G_2048,
  GAME_COUNT
};

struct GameInfo { const char *name; const char *cat; const char *hint; };
const GameInfo gameInfo[GAME_COUNT] = {
  { "SKY HOPPER",  "ARCADE",    "BTN=FLAP"        },  // flappy-style
  { "NUT SORT",    "PUZZLE",    "BTN=GRAB/PUT"    },  // colour-match puzzle
  { "TINY QUEST",  "PLATFORM",  "BTN/UP=JUMP"     },  // platformer
  { "TURBO RUSH",  "RACING",    "UP=GAS DOWN=BRK" },  // top-down racing
  { "PIXEL BRAWL", "FIGHTING",  "BTN=ATTACK"      },  // mini fighter
  { "NOVA STRIKE", "SHOOTER",   "BTN=FIRE"        },  // space shooter
  { "FLIP DROP",   "ARCADE",    "BTN=FLIP GRAVITY"},  // gravity flip
  { "BRICK BLAST", "ARCADE",    "BTN=LAUNCH BALL" },  // brick breaker
  { "CRYPT DASH",  "ADVENTURE", "BTN=USE DOOR"    },  // dungeon escape
  { "2048",        "PUZZLE",    "BTN=RESTART"     }   // 2048
};

uint16_t bestScore[GAME_COUNT];   // session best (loaded/saved via NVS)

// ---------------------------------------------------------------------------
//  13. GLOBAL TIMING / TRANSITION STATE
// ---------------------------------------------------------------------------
uint32_t lastActivity = 0;        // last meaningful joystick interaction
uint32_t wipeT = 0;               // state-transition wipe start time
static void markActivity(void) { lastActivity = millis(); }

//  Diagonal-ish closing/opening bars drawn on top of any state for ~250 ms.
static void drawWipe(void) {
  uint32_t t = millis() - wipeT;
  if (t > 250) return;
  int16_t w = (int16_t)(80 - (t * 80) / 250);
  if (w > 0) {
    fb.fillRect(0, 0, w, SCREEN_H, C_BLACK);
    fb.fillRect(SCREEN_W - w, 0, w, SCREEN_H, C_BLACK);
  }
}

// ---------------------------------------------------------------------------
//  14. BOOT ANIMATION  (also finishes joystick calibration, non-blocking)
// ---------------------------------------------------------------------------
static const char BOOT_TITLE[] = "MINI ARCADE";
uint32_t bootT = 0;
uint32_t calAccX = 0, calAccY = 0;
uint16_t calN = 0;
uint32_t calLast = 0;
//  joystick switch polarity self test (both levels seen => normal active LOW)
bool swLowSeen = false, swHighSeen = false;

void bootUpdateAndDraw(void) {
  // collect calibration samples every 4 ms for ~400 ms
  if (calN < CAL_SAMPLES && (millis() - calLast) >= 4) {
    calLast = millis();
    inputCalibrateSample(&calAccX, &calAccY, calN);
    calN++;
    if (calN == CAL_SAMPLES) inputCalibrateFinish(calAccX, calAccY, calN);
  }

  // switch polarity self test: remember every level the SW pin showed during
  // boot.  A healthy KY-023 shows only HIGH while idle (internal pull-up).
  if (digitalRead(PIN_JOY_SW) == LOW) swLowSeen = true; else swHighSeen = true;

  uint32_t t = millis() - bootT;
  fb.fillScreen(C_BG);

  // subtle grid backdrop
  for (int16_t x = 0; x < SCREEN_W; x += 16) fb.drawFastVLine(x, 0, SCREEN_H, RGB(14, 14, 30));
  for (int16_t y = 0; y < SCREEN_H; y += 16) fb.drawFastHLine(0, y, SCREEN_W, RGB(14, 14, 30));

  // phase A: title types itself in, one letter every 85 ms
  uint8_t shown = (uint8_t)((t / 85) + 1);
  if (shown > 11) shown = 11;
  char buf[13];
  memcpy(buf, BOOT_TITLE, shown);
  buf[shown] = 0;
  textCenter(36, buf, C_ACCENT, 2);
  textCenter(56, "ARCADE SYSTEM v1", RGB(70, 70, 110), 1);

  // phase B: progress bar (600..1900 ms)
  int16_t pw = 0;
  if (t > 600) {
    pw = (int16_t)(((t > 1900) ? 1900 : t) - 600);
    pw = (int16_t)((pw * 116) / 1300);
  }
  fb.drawRect(21, 72, 118, 8, C_EDGE);
  if (pw > 0) {
    fb.fillRect(23, 74, pw, 4, C_CYAN);
    fb.drawPixel((int16_t)(23 + pw), 75, 0xFFFF);
  }

  // phase C: the companion's face rises into view (1900..2800 ms)
  if (t > 1900) {
    int16_t ph = (int16_t)((t - 1900) / 20);          // 0 .. 47
    if (ph > 32) ph = 32;
    int16_t d = (int16_t)(32 - ph);
    int16_t py = (int16_t)(100 + (d * d) / 10);       // eases up to y = 100
    if (py > 150) py = 150;
    int16_t eh = 16;
    if (ph >= 27 && ph < 30) eh = 5;                  // tiny squash on landing
    petEye((int16_t)(80 - PET_EYE_SEP), py, eh, false);
    petEye((int16_t)(80 + PET_EYE_SEP), py, eh, false);
    // the same 5x2 tiny smile the pet screen uses
    fb.drawPixel(78, (int16_t)(py + 12), P_MOUTH);
    fb.drawPixel(79, (int16_t)(py + 13), P_MOUTH);
    fb.drawPixel(80, (int16_t)(py + 13), P_MOUTH);
    fb.drawPixel(81, (int16_t)(py + 13), P_MOUTH);
    fb.drawPixel(82, (int16_t)(py + 12), P_MOUTH);
    if (t > 2450 && ((millis() / 200) & 1)) drawSparkS(110, (int16_t)(py - 12), C_GOLD);
  }

  if (t > 2850) {
    // Polarity decision.  A clone joystick module that pulls SW *down* at
    // rest and switches it up to VCC needs the opposite logic level; detect
    // it here instead of asking the user to edit code.  (A SW wire shorted
    // straight to GND looks identical - the green/dim indicator dot and the
    // "SW STUCK? CHECK WIRING" banner on the pet screen expose that.)
    if (swLowSeen && !swHighSeen) J.activeHigh = true;
    Serial.printf("[boot] joystick SW polarity: %s  (low=%d high=%d)\n",
                  J.activeHigh ? "ACTIVE-HIGH" : "ACTIVE-LOW",
                  (int)swLowSeen, (int)swHighSeen);
    enterPet(false);   // hand over to the companion screen
  }
}

// ---------------------------------------------------------------------------
//  15. LAUNCHER MENU
// ---------------------------------------------------------------------------
#define MENU_ROWS 5
uint8_t  menuSel = 0;
uint8_t  menuTop = 0;         // first visible row
int16_t  menuHiY = 18;        // animated highlight Y
//  Select is disarmed until the joystick button has been seen released once,
//  so the very press that woke the pet (or exited a game) can never also
//  launch whatever happens to be highlighted.
bool menuArmed = false;

static int8_t menuNavRepeat(void) {           // edge + auto-repeat helper
  static int8_t repDir = 0;
  static uint32_t repT = 0;
  int8_t d = 0;
  if (J.edgeY) { d = J.edgeY; repDir = d; repT = millis() + 400; }
  else if (J.dirY && repDir == J.dirY && (int32_t)(millis() - repT) >= 0) {
    d = J.dirY; repT = millis() + 115;
  }
  if (!J.dirY) repDir = 0;
  return d;
}

//  Small procedural preview icon for each game, drawn around (cx, cy).
static void drawGameIcon(uint8_t id, int16_t cx, int16_t cy) {
  switch (id) {
    case G_SKY:   // bird + pipe + cloud
      fb.fillCircle((int16_t)(cx - 8), (int16_t)(cy - 2), 5, C_GOLD);
      fb.drawCircle((int16_t)(cx - 8), (int16_t)(cy - 2), 5, RGB(160, 110, 0));
      fb.drawPixel((int16_t)(cx - 6), (int16_t)(cy - 4), P_EYE);
      fb.fillTriangle((int16_t)(cx - 2), (int16_t)(cy - 3), (int16_t)(cx - 2), (int16_t)(cy + 1),
                      (int16_t)(cx + 3), (int16_t)(cy - 1), C_ACCENT);
      fb.fillRect((int16_t)(cx + 9), (int16_t)(cy - 16), 6, 12, C_GREEN);
      fb.fillRect((int16_t)(cx + 8), (int16_t)(cy - 16), 8, 3, RGB(60, 180, 80));
      fb.fillRect((int16_t)(cx + 9), (int16_t)(cy + 6), 6, 10, C_GREEN);
      fb.fillCircle((int16_t)(cx - 14), (int16_t)(cy - 11), 3, RGB(90, 90, 130));
      fb.fillCircle((int16_t)(cx - 10), (int16_t)(cy - 11), 4, RGB(90, 90, 130));
      break;
    case G_NUT: {  // bolt with stacked coloured nuts
      fb.fillRect((int16_t)(cx - 2), (int16_t)(cy - 14), 5, 28, RGB(150, 150, 170));
      static const uint16_t cols[3] = { C_RED, C_CYAN, C_GOLD };
      for (uint8_t i = 0; i < 3; i++) {
        int16_t y = (int16_t)(cy + 8 - i * 9);
        fb.fillRoundRect((int16_t)(cx - 11), y, 22, 7, 3, cols[i]);
        fb.fillRoundRect((int16_t)(cx - 11), y, 22, 7, 3, cols[i]);
        fb.fillRect((int16_t)(cx - 1), (int16_t)(y + 1), 3, 5, C_BG);
      }
      break;
    }
    case G_QUEST:  // flag on a block
      fb.fillRect((int16_t)(cx - 16), (int16_t)(cy + 6), 32, 8, RGB(130, 80, 40));
      fb.fillRect((int16_t)(cx - 16), (int16_t)(cy + 6), 32, 3, C_GREEN);
      fb.fillRect((int16_t)(cx + 6), (int16_t)(cy - 12), 2, 18, C_TEXT);
      fb.fillTriangle((int16_t)(cx + 8), (int16_t)(cy - 12), (int16_t)(cx + 8), (int16_t)(cy - 6),
                      (int16_t)(cx + 17), (int16_t)(cy - 9), C_RED);
      fb.fillRect((int16_t)(cx - 12), (int16_t)(cy - 4), 7, 8, C_CYAN);
      fb.drawPixel((int16_t)(cx - 6), (int16_t)(cy - 2), P_EYE);
      break;
    case G_RACE:   // top-down car
      fb.fillRoundRect((int16_t)(cx - 7), (int16_t)(cy - 13), 14, 26, 4, C_RED);
      fb.fillRoundRect((int16_t)(cx - 5), (int16_t)(cy - 8), 10, 8, 2, RGB(160, 220, 255));
      fb.fillRoundRect((int16_t)(cx - 5), (int16_t)(cy + 3), 10, 5, 2, RGB(160, 220, 255));
      fb.fillRect((int16_t)(cx - 9), (int16_t)(cy - 10), 2, 5, C_TEXT);
      fb.fillRect((int16_t)(cx + 7), (int16_t)(cy - 10), 2, 5, C_TEXT);
      fb.fillRect((int16_t)(cx - 9), (int16_t)(cy + 6), 2, 5, C_TEXT);
      fb.fillRect((int16_t)(cx + 7), (int16_t)(cy + 6), 2, 5, C_TEXT);
      break;
    case G_BRAWL:  // two gloves
      fb.fillCircle((int16_t)(cx - 8), (int16_t)(cy), 7, C_CYAN);
      fb.fillCircle((int16_t)(cx + 8), (int16_t)(cy), 7, C_RED);
      fb.fillRect((int16_t)(cx - 11), (int16_t)(cy + 5), 6, 4, RGB(40, 120, 160));
      fb.fillRect((int16_t)(cx + 5), (int16_t)(cy + 5), 6, 4, RGB(160, 40, 40));
      fb.drawPixel((int16_t)(cx), (int16_t)(cy - 10), C_GOLD);
      break;
    case G_SPACE:  // ship + stars
      fb.fillTriangle((int16_t)(cx - 9), (int16_t)(cy + 10), (int16_t)(cx + 9), (int16_t)(cy + 10),
                      (int16_t)(cx), (int16_t)(cy - 12), C_CYAN);
      fb.fillTriangle((int16_t)(cx - 3), (int16_t)(cy + 10), (int16_t)(cx + 3), (int16_t)(cy + 10),
                      (int16_t)(cx), (int16_t)(cy + 2), C_RED);
      fb.drawPixel((int16_t)(cx - 13), (int16_t)(cy - 10), 0xFFFF);
      fb.drawPixel((int16_t)(cx + 12), (int16_t)(cy - 4), 0xFFFF);
      fb.drawPixel((int16_t)(cx - 11), (int16_t)(cy + 4), C_GOLD);
      fb.fillCircle((int16_t)(cx + 12), (int16_t)(cy - 12), 2, C_PURPLE);
      break;
    case G_FLIP:   // up/down arrows around a block
      fb.fillRect((int16_t)(cx - 6), (int16_t)(cy - 4), 12, 8, RGB(120, 120, 150));
      fb.fillTriangle((int16_t)(cx), (int16_t)(cy - 16), (int16_t)(cx - 6), (int16_t)(cy - 8),
                      (int16_t)(cx + 6), (int16_t)(cy - 8), C_CYAN);
      fb.fillTriangle((int16_t)(cx), (int16_t)(cy + 16), (int16_t)(cx - 6), (int16_t)(cy + 8),
                      (int16_t)(cx + 6), (int16_t)(cy + 8), C_PINK);
      break;
    case G_BRICK:  // bricks + ball + paddle
      for (uint8_t r = 0; r < 3; r++)
        for (uint8_t c = 0; c < 3; c++)
          fb.fillRect((int16_t)(cx - 15 + (int16_t)c * 11), (int16_t)(cy - 14 + (int16_t)r * 7),
                      10, 6, (r & 1) ? C_ACCENT : C_PINK);
      fb.fillCircle((int16_t)(cx + 2), (int16_t)(cy + 6), 2, 0xFFFF);
      fb.fillRect((int16_t)(cx - 8), (int16_t)(cy + 13), 16, 3, C_CYAN);
      break;
    case G_CRYPT:  // key + door
      fb.fillRect((int16_t)(cx - 14), (int16_t)(cy - 12), 14, 26, RGB(70, 70, 100));
      fb.fillRect((int16_t)(cx - 11), (int16_t)(cy - 8), 8, 20, RGB(30, 30, 50));
      fb.fillCircle((int16_t)(cx + 8), (int16_t)(cy - 6), 4, C_GOLD);
      fb.fillRect((int16_t)(cx + 7), (int16_t)(cy - 3), 2, 9, C_GOLD);
      fb.fillRect((int16_t)(cx + 7), (int16_t)(cy + 3), 4, 2, C_GOLD);
      fb.fillRect((int16_t)(cx + 7), (int16_t)(cy + 6), 3, 2, C_GOLD);
      break;
    case G_2048: { // tile with number
      fb.fillRoundRect((int16_t)(cx - 15), (int16_t)(cy - 15), 30, 30, 4, C_ACCENT);
      fb.drawRoundRect((int16_t)(cx - 15), (int16_t)(cy - 15), 30, 30, 4, RGB(255, 230, 160));
      textCenterX(cx, (int16_t)(cy - 4), "2048", RGB(40, 20, 0), 2);
      break;
    }
  }
}

void menuDraw(void) {
  fb.fillScreen(C_BG);

  // title bar
  fb.fillRect(0, 0, SCREEN_W, 16, C_PANEL2);
  fb.fillRect(0, 15, SCREEN_W, 1, C_ACCENT);
  textAt(4, 4, "PIXEL ARCADE", C_ACCENT, 1);
  textAt(110, 4, "10 GAMES", C_DIM, 1);
  // little blinking power dot
  if ((millis() / 400) & 1) fb.fillCircle(154, 8, 2, C_GREEN);

  // keep selection in view
  if (menuSel < menuTop) menuTop = menuSel;
  if (menuSel >= menuTop + MENU_ROWS) menuTop = (uint8_t)(menuSel - MENU_ROWS + 1);

  // ---- left: game list ----
  for (uint8_t i = 0; i < MENU_ROWS; i++) {
    uint8_t idx = (uint8_t)(menuTop + i);
    if (idx >= GAME_COUNT) break;
    int16_t y = (int16_t)(18 + i * 17);
    bool sel = (idx == menuSel);
    if (sel) {
      fb.fillRoundRect(1, y, 101, 15, 3, C_PANEL2);
      fb.fillRoundRect(1, y, 3, 15, 1, C_CYAN);
    }
    // index number
    char nb[3];
    snprintf(nb, sizeof(nb), "%u", (unsigned)(idx + 1));
    textAt(8, (int16_t)(y + 4), nb, sel ? C_CYAN : RGB(70, 70, 110), 1);
    textAt(20, (int16_t)(y + 4), gameInfo[idx].name, sel ? 0xFFFF : C_TEXT, 1);
    if (bestScore[idx] && !sel) {
      textAt(88, (int16_t)(y + 4), "*", C_GOLD, 1);   // "has a best score"
    }
  }
  // scroll indicator
  if (menuTop > 0) textAt(96, 18, "^", C_DIM, 1);
  if (menuTop + MENU_ROWS < GAME_COUNT) textAt(96, 96, "v", C_DIM, 1);

  // animated highlight frame around the selected row
  int16_t targetY = (int16_t)(18 + (menuSel - menuTop) * 17);
  if (menuHiY < targetY) menuHiY++; else if (menuHiY > targetY) menuHiY--;
  fb.drawRoundRect(1, menuHiY, 101, 15, 3, C_CYAN);

  // ---- right: preview panel ----
  panel(105, 18, 53, 88, C_PANEL, C_EDGE);
  int16_t iy = (int16_t)(((millis() / 400) & 1) ? 0 : -2);   // gentle bob
  drawGameIcon(menuSel, 131, (int16_t)(42 + iy));
  fb.drawFastHLine(111, 62, 41, C_EDGE);
  textCenterX(131, 66, gameInfo[menuSel].cat, C_CYAN, 1);
  if (bestScore[menuSel]) {
    textCenterX(131, 78, "BEST", C_DIM, 1);
    char b[8];
    snprintf(b, sizeof(b), "%u", (unsigned)bestScore[menuSel]);
    textCenterX(131, 88, b, C_GOLD, 1);
  } else {
    textCenterX(131, 78, "NO BEST", RGB(80, 80, 120), 1);
    textCenterX(131, 88, "YET", RGB(80, 80, 120), 1);
  }

  // ---- bottom hint bar ----
  fb.fillRect(0, 108, SCREEN_W, 20, C_PANEL);
  fb.fillRect(0, 108, SCREEN_W, 1, C_EDGE);
  textAt(4, 111, gameInfo[menuSel].hint, C_ACCENT, 1);
  if ((millis() / 500) & 1) textAt(4, 120, "PRESS=PLAY  HOLD IN GAME=PAUSE", C_DIM, 1);
  else                     textAt(4, 120, "UP/DOWN=LIST  L/R=JUMP 5", C_DIM, 1);
}

void menuUpdate(void) {
  // navigation
  int8_t d = menuNavRepeat();
  if (d) {
    markActivity();
    int16_t s = (int16_t)menuSel + d;
    if (s < 0) s = GAME_COUNT - 1;
    if (s >= GAME_COUNT) s = 0;
    menuSel = (uint8_t)s;
  }
  if (J.edgeX) {                     // left/right jump by half a page
    markActivity();
    int16_t s = (int16_t)menuSel + (J.edgeX > 0 ? 5 : -5);
    if (s < 0) s = 0;
    if (s >= GAME_COUNT) s = GAME_COUNT - 1;
    menuSel = (uint8_t)s;
  }
  if (J.shortPress) {
    if (!menuArmed) { menuArmed = true; markActivity(); return; }
    markActivity();
    gameLaunch(menuSel);
    return;
  }
  if (!J.btn) menuArmed = true;   // button up: next press selects a game
  // idle timeout -> back to the companion
  if ((millis() - lastActivity) >= IDLE_TIMEOUT_MS) enterPet(true);
}
// ============================================================================
//  PART 4 - Shared game scaffolding + GAME 1 "SKY HOPPER" + GAME 2 "NUT SORT"
// ============================================================================

//  Common phase codes used by every game's internal state machine
#define GP_READY  0    // attract screen, press to start
#define GP_PLAY   1
#define GP_OVER   2    // game over / defeat
#define GP_CLEAR  3    // level clear (multi-level games)
#define GP_DEAD   4    // death animation (before respawn / game over)
#define GP_WIN    5    // full victory (all levels cleared)

#define HUD_H     12   // top status bar height in every game

//  Right-aligned integer text
static void numRight(int16_t rx, int16_t y, int32_t v, uint16_t color, uint8_t size) {
  char b[12];
  snprintf(b, sizeof(b), "%ld", (long)v);
  int16_t w = (int16_t)(strlen(b) * 6) * size - size;
  textAt(rx - w, y, b, color, size);
}

//  Standard in-game status bar: game name left, score right.
static void hudDraw(const char *name, int32_t score) {
  fb.fillRect(0, 0, SCREEN_W, HUD_H, C_PANEL);
  fb.fillRect(0, HUD_H - 1, SCREEN_W, 1, C_EDGE);
  textAt(3, 3, name, C_ACCENT, 1);
  numRight(SCREEN_W - 3, 3, score, 0xFFFF, 1);
}

//  Standard game-over / defeat overlay shared by all games.
static void overOverlay(const char *title, int32_t score, uint16_t best, uint16_t titleCol) {
  dimScreen(2);
  panel(12, 30, 136, 70, C_PANEL, titleCol);
  textCenter(38, title, titleCol, 2);
  textAt(30, 60, "SCORE", C_DIM, 1);
  numRight(130, 60, score, 0xFFFF, 2);
  if (best) {
    textAt(30, 78, "BEST", C_DIM, 1);
    numRight(130, 78, best, C_GOLD, 1);
  }
  if ((millis() / 500) & 1) textCenter(88, "PRESS=RETRY  HOLD=MENU", C_CYAN, 1);
}

//  Update a session best; returns true if it is a new record.
static bool updateBest(uint8_t id, uint16_t score) {
  if (score > bestScore[id]) { bestScore[id] = score; return true; }
  return false;
}

//  Confetti burst used on wins / level clears.
static void confettiBurst(int16_t x, int16_t y) {
  for (uint8_t i = 0; i < 8; i++) {
    partsSpawn((i & 1) ? PT_STAR : PT_HEART,
               x, y, (int8_t)((int8_t)rnd(5) - 2), (int8_t)((int8_t)rnd(3) - 3), 40);
  }
}

// ===========================================================================
//  GAME 1 - SKY HOPPER   (original flappy-bird-style flyer)
//    * gravity + impulse flight        * scrolling pipe obstacles
//    * parallax clouds + scrolling ground
//    * increasing speed / shrinking gap * score, session best, retry
// ===========================================================================
#define FH_PIPES   3
#define FH_W       13          // bird hitbox width
#define FH_H       9           // bird hitbox height
#define FH_BX      30          // bird screen X
#define FH_GROUND  118         // top of the ground strip

struct FHPipe { int16_t x; int16_t gapY; int16_t gapH; bool scored; };
FHPipe fhPipe[FH_PIPES];
int32_t fhY = 40 * 8;          // bird Y, 1/8 px units
int32_t fhV = 0;               // velocity, 1/8 px per frame
uint8_t fhPhase = GP_READY;
uint16_t fhScore = 0;
uint16_t fhBest = 0;
int16_t fhSpeed = 12;          // 1/8 px per frame (12 = 1.5 px/frame)
uint8_t fhAnim = 0;
uint8_t fhDieT = 0;
int16_t fhCloudX[3] = { 20, 90, 150 };
int16_t fhGroundX = 0;
uint8_t fhFlash = 0;

static void fhNewGap(FHPipe *p, int16_t gapH) {
  p->gapH = gapH;
  p->gapY = (int16_t)(30 + rnd((uint16_t)(FH_GROUND - 34 - gapH)));
  p->scored = false;
}

static void fhInit(void) {
  fhPhase = GP_READY; fhScore = 0; fhY = 52 * 8; fhV = 0; fhDieT = 0; fhFlash = 0;
  fhSpeed = 12; fhBest = bestScore[G_SKY];
  partsClear();
  for (uint8_t i = 0; i < FH_PIPES; i++) {
    fhPipe[i].x = (int16_t)(SCREEN_W + 20 + i * 68);
    fhNewGap(&fhPipe[i], 46);
  }
}

static void fhDrawBird(int16_t x, int16_t y, uint8_t frame, bool dead) {
  // body
  fb.fillEllipse((int16_t)(x + 6), (int16_t)(y + 4), 7, 5, C_GOLD);
  fb.drawEllipse((int16_t)(x + 6), (int16_t)(y + 4), 7, 5, RGB(170, 115, 0));
  // wing (3 flap positions)
  int16_t wy = (frame == 0) ? (int16_t)(y + 1) : ((frame == 2) ? (int16_t)(y + 7) : (int16_t)(y + 4));
  fb.fillEllipse((int16_t)(x + 5), wy, 4, 2, RGB(235, 175, 40));
  // beak
  fb.fillTriangle((int16_t)(x + 12), (int16_t)(y + 2), (int16_t)(x + 12), (int16_t)(y + 6),
                  (int16_t)(x + 17), (int16_t)(y + 5), C_ACCENT);
  // eye
  if (dead) {
    fb.drawPixel((int16_t)(x + 9), (int16_t)(y + 2), P_EYE);
    fb.drawPixel((int16_t)(x + 10), (int16_t)(y + 3), P_EYE);
    fb.drawPixel((int16_t)(x + 10), (int16_t)(y + 2), P_EYE);
    fb.drawPixel((int16_t)(x + 9), (int16_t)(y + 3), P_EYE);
  } else {
    fb.fillCircle((int16_t)(x + 9), (int16_t)(y + 2), 2, 0xFFFF);
    fb.drawPixel((int16_t)(x + 10), (int16_t)(y + 2), P_EYE);
  }
}

static void fhUpdate(void) {
  if (fhPhase == GP_READY) {
    // idle bob, wait for a press
    fhY = (int32_t)(52 * 8 + ((millis() / 12) % 20) - 10);
    fhAnim = (uint8_t)((millis() / 150) % 3);
    if (J.shortPress) {
      fhPhase = GP_PLAY; fhV = -11; markActivity();
    }
    return;
  }

  if (fhPhase == GP_OVER) {
    // bird sinks to the ground, then the overlay appears
    if (fhDieT < 40) {
      fhDieT++;
      fhV += 3; if (fhV > 44) fhV = 44;
      fhY += fhV;
      if ((fhY >> 3) + FH_H >= FH_GROUND) { fhY = (int32_t)((FH_GROUND - FH_H) * 8); fhV = 0; fhDieT = 40; }
    }
    if (J.shortPress) { fhInit(); markActivity(); }
    return;
  }

  // ---- GP_PLAY ----
  if (J.press) { fhV = -11; }                              // flap (on button-down)
  if (J.shortPress) markActivity();

  fhV += 3; if (fhV > 44) fhV = 44;
  fhY += fhV;
  fhAnim = (uint8_t)((fhAnim + 1) % 3);

  // difficulty ramp
  fhSpeed = (int16_t)(12 + ((fhScore > 24) ? 6 : (fhScore / 4)));
  int16_t gapH = (int16_t)(46 - ((fhScore > 30) ? 10 : (fhScore / 3)));

  // pipes
  int16_t maxX = -100;
  for (uint8_t i = 0; i < FH_PIPES; i++) {
    FHPipe *p = &fhPipe[i];
    p->x = (int16_t)(p->x - fhSpeed);
    if (p->x > maxX) maxX = p->x;
    if (p->x < -26) {
      fhNewGap(p, gapH);
      p->x = (int16_t)(maxX + 68);
      maxX = p->x;
    }
    if (!p->scored && p->x + 24 < FH_BX) {
      p->scored = true;
      fhScore++;
      fhFlash = 6;
    }
  }

  // background scrolls
  fhGroundX = (int16_t)(fhGroundX - fhSpeed);
  if (fhGroundX <= -16) fhGroundX += 16;
  for (uint8_t i = 0; i < 3; i++) {
    fhCloudX[i] = (int16_t)(fhCloudX[i] - (fhSpeed >> 2));
    if (fhCloudX[i] < -30) fhCloudX[i] = (int16_t)(SCREEN_W + 10 + rnd(30));
  }

  // ---- collision ----
  int16_t by = (int16_t)(fhY >> 3);
  bool dead = false;
  if (by + FH_H >= FH_GROUND) { fhY = (int32_t)((FH_GROUND - FH_H) * 8); dead = true; }
  if (by < HUD_H) { fhY = (int32_t)(HUD_H * 8); if (fhV < 0) fhV = 0; }
  for (uint8_t i = 0; i < FH_PIPES && !dead; i++) {
    FHPipe *p = &fhPipe[i];
    if (FH_BX + FH_W > p->x && FH_BX < p->x + 24) {
      if (by < p->gapY || by + FH_H > p->gapY + p->gapH) dead = true;
    }
  }
  if (dead) {
    fhPhase = GP_OVER; fhDieT = 0; fhV = -8; fhFlash = 8;
    updateBest(G_SKY, fhScore);
  }
  if (fhFlash) fhFlash--;
}

static void fhDraw(void) {
  // sky bands
  fb.fillScreen(RGB(16, 24, 52));
  fb.fillRect(0, HUD_H, SCREEN_W, 30, RGB(20, 30, 62));
  fb.fillRect(0, HUD_H + 30, SCREEN_W, 40, RGB(26, 38, 74));

  // parallax clouds
  for (uint8_t i = 0; i < 3; i++) {
    int16_t x = fhCloudX[i], y = (int16_t)(30 + i * 14);
    fb.fillCircle(x, y, 5, RGB(70, 84, 130));
    fb.fillCircle((int16_t)(x + 6), (int16_t)(y - 2), 6, RGB(70, 84, 130));
    fb.fillCircle((int16_t)(x + 12), y, 5, RGB(70, 84, 130));
    fb.fillRect(x, y, 13, 5, RGB(70, 84, 130));
  }

  // pipes
  for (uint8_t i = 0; i < FH_PIPES; i++) {
    FHPipe *p = &fhPipe[i];
    if (p->x > SCREEN_W || p->x < -26) continue;
    fb.fillRect(p->x, HUD_H, 24, p->gapY - HUD_H, C_GREEN);
    fb.fillRect(p->x + 2, HUD_H, 3, p->gapY - HUD_H, RGB(150, 255, 170));
    fb.fillRect(p->x + 19, HUD_H, 3, p->gapY - HUD_H, RGB(30, 140, 60));
    fb.fillRect((int16_t)(p->x - 2), (int16_t)(p->gapY - 8), 28, 8, C_GREEN);
    fb.fillRect((int16_t)(p->x - 2), (int16_t)(p->gapY - 8), 28, 2, RGB(150, 255, 170));
    int16_t g2 = (int16_t)(p->gapY + p->gapH);
    fb.fillRect(p->x, g2, 24, (int16_t)(FH_GROUND - g2), C_GREEN);
    fb.fillRect(p->x + 2, g2, 3, (int16_t)(FH_GROUND - g2), RGB(150, 255, 170));
    fb.fillRect(p->x + 19, g2, 3, (int16_t)(FH_GROUND - g2), RGB(30, 140, 60));
    fb.fillRect((int16_t)(p->x - 2), g2, 28, 8, C_GREEN);
    fb.fillRect((int16_t)(p->x - 2), g2, 28, 2, RGB(150, 255, 170));
  }

  // ground
  fb.fillRect(0, FH_GROUND, SCREEN_W, SCREEN_H - FH_GROUND, RGB(110, 80, 40));
  fb.fillRect(0, FH_GROUND, SCREEN_W, 3, RGB(70, 170, 70));
  for (int16_t x = fhGroundX; x < SCREEN_W + 16; x += 16) {
    fb.fillRect(x, (int16_t)(FH_GROUND + 4), 8, 3, RGB(140, 104, 56));
  }

  // bird
  int16_t by = (int16_t)(fhY >> 3);
  fhDrawBird(FH_BX, by, (fhPhase == GP_PLAY) ? fhAnim : (uint8_t)((millis() / 180) % 3),
             fhPhase == GP_OVER);
  partsDraw();

  // score (big, top-right)
  if (fhPhase == GP_PLAY && fhFlash) {
    numRight(SCREEN_W - 4, 16, fhScore, C_GOLD, 2);
  } else {
    numRight(SCREEN_W - 4, 16, fhScore, 0xFFFF, 2);
  }
  hudDraw("SKY HOPPER", fhScore);

  if (fhPhase == GP_READY) {
    dimScreen(1);
    panel(24, 44, 112, 40, C_PANEL, C_EDGE);
    textCenter(50, "SKY HOPPER", C_ACCENT, 2);
    if ((millis() / 400) & 1) textCenter(70, "PRESS TO FLY", C_CYAN, 1);
    textCenter(78, "BTN = FLAP", C_DIM, 1);
  } else if (fhPhase == GP_OVER && fhDieT >= 40) {
    overOverlay("GAME OVER", fhScore, fhBest, C_RED);
  }
}

// ===========================================================================
//  GAME 2 - NUT SORT   (original nuts-and-bolts colour-matching puzzle)
//    * bolts with stacked coloured nuts, top-nut-only moves
//    * grab with UP/BTN, place with DOWN/BTN
//    * every generated level is verified solvable by a small DFS solver,
//      and the move budget is derived from the solver's solution length
//    * levels get bigger, win / out-of-moves screens, retry, progression
// ===========================================================================
#define NS_MAXB   6           // maximum bolts
#define NS_CAP    4           // nuts per bolt
#define NS_MAXC   5           // maximum colours

uint8_t  nsBoard[NS_MAXB][NS_CAP];   // [bolt][0=bottom .. CAP-1=top], 0 = empty
uint8_t  nsCnt[NS_MAXB];
uint8_t  nsBolts = 4, nsColors = 3, nsPPC = 3;   // pieces per colour
uint8_t  nsCursor = 0;
uint8_t  nsHand = 0;          // colour held in hand (0 = nothing)
uint8_t  nsPhase = GP_READY;
uint8_t  nsLevel = 1;
uint16_t nsMoves = 0, nsMovesMax = 0;
uint8_t  nsFlash = 0;         // invalid-move flash counter
uint8_t  nsFlashBolt = 0;
uint16_t nsClearScore = 0;

static const uint16_t NS_COLORS[NS_MAXC + 1] = { 0, C_RED, C_CYAN, C_GOLD, C_GREEN, C_PURPLE };

// ---- solver: iterative DFS, fixed stack, no recursion, no heap ----
#define NSD_STACK  60
#define NSD_LIMIT  40
#define NS_VIS     512
struct NSState { uint8_t cnt[NS_MAXB]; uint8_t cell[NS_MAXB][NS_CAP]; };
NSState nsStack[NSD_STACK];
uint8_t nsStackD[NSD_STACK];
static uint16_t nsVis[NS_VIS];

static uint16_t nsHash(const NSState *s) {
  uint16_t h = 0x1D3F;
  for (uint8_t b = 0; b < NS_MAXB; b++) {
    h = (uint16_t)(h * 31 + s->cnt[b]);
    for (uint8_t k = 0; k < NS_CAP; k++) h = (uint16_t)(h * 31 + s->cell[b][k]);
  }
  return h;
}
static bool nsVisAdd(uint16_t h) {
  if (h == 0xFFFF) h = 0xFFFE;
  uint16_t i = (uint16_t)(h & (NS_VIS - 1));
  for (uint8_t n = 0; n < 8; n++) {
    if (nsVis[i] == 0xFFFF) { nsVis[i] = h; return true; }
    if (nsVis[i] == h) return false;
    i = (uint16_t)((i + 1) & (NS_VIS - 1));
  }
  return true;   // table fragment: allow (may re-explore a little)
}
static bool nsGoal(const NSState *s) {
  for (uint8_t b = 0; b < NS_MAXB; b++) {
    if (s->cnt[b] == 0) continue;
    uint8_t c = s->cell[b][0];
    for (uint8_t k = 1; k < s->cnt[b]; k++) if (s->cell[b][k] != c) return false;
  }
  return true;
}
//  Returns solvability + a (not necessarily minimal) solution length.
static bool nsSolve(const NSState *start, uint8_t *depthOut) {
  memset(nsVis, 0xFF, sizeof(nsVis));
  uint16_t sp = 0;
  nsStack[0] = *start; nsStackD[0] = 0; sp = 1;
  uint32_t budget = 30000;
  while (sp && budget--) {
    NSState cur = nsStack[--sp];
    uint8_t d = nsStackD[sp];
    if (nsGoal(&cur)) { *depthOut = d; return true; }
    if (d >= NSD_LIMIT) continue;
    if (!nsVisAdd(nsHash(&cur))) continue;
    for (uint8_t a = 0; a < NS_MAXB; a++) {
      if (cur.cnt[a] == 0) continue;
      uint8_t col = cur.cell[a][cur.cnt[a] - 1];
      // skip bolts that are already a finished single-colour stack
      bool monoFull = true;
      for (uint8_t k = 0; k < cur.cnt[a]; k++) if (cur.cell[a][k] != col) { monoFull = false; break; }
      if (monoFull && cur.cnt[a] == nsPPC) continue;
      for (uint8_t b = 0; b < NS_MAXB; b++) {
        if (b == a || cur.cnt[b] >= NS_CAP) continue;
        if (cur.cnt[b] && cur.cell[b][cur.cnt[b] - 1] != col) continue;
        NSState nxt = cur;
        nxt.cell[b][nxt.cnt[b]] = col;
        nxt.cnt[b]++;
        nxt.cnt[a]--;
        nxt.cell[a][nxt.cnt[a]] = 0;
        if (sp < NSD_STACK) { nsStack[sp] = nxt; nsStackD[sp] = (uint8_t)(d + 1); sp++; }
      }
    }
  }
  return false;
}

//  Build a level: solved layout -> random mixing transfers -> verify solvable.
static bool nsGenerate(uint8_t level) {
  nsColors = (uint8_t)(2 + ((level + 1) / 2)); if (nsColors > NS_MAXC) nsColors = NS_MAXC;
  nsPPC    = (level >= 4) ? 4 : 3;
  nsBolts  = (uint8_t)(nsColors + 1 + ((level >= 3) ? 1 : 0));
  if (nsBolts > NS_MAXB) nsBolts = NS_MAXB;

  for (uint8_t attempt = 0; attempt < 4; attempt++) {
    // start solved
    memset(nsBoard, 0, sizeof(nsBoard));
    memset(nsCnt, 0, sizeof(nsCnt));
    uint8_t placed = 0;
    for (uint8_t b = 0; b < NS_MAXB && placed < nsColors * nsPPC; b++) {
      uint8_t col = (uint8_t)(1 + (b % nsColors));
      for (uint8_t k = 0; k < nsPPC && placed < nsColors * nsPPC; k++) {
        nsBoard[b][k] = col; nsCnt[b]++; placed++;
      }
    }
    // random mixing transfers (respect capacity; force colour mixing)
    uint8_t mixN = (uint8_t)(8 + nsColors * 3 + level);
    if (mixN > 26) mixN = 26;
    for (uint8_t m = 0; m < mixN + attempt * 4; m++) {
      uint8_t a = (uint8_t)rnd(nsBolts), b = (uint8_t)rnd(nsBolts);
      if (a == b || nsCnt[a] == 0 || nsCnt[b] >= NS_CAP) continue;
      uint8_t c = nsBoard[a][nsCnt[a] - 1];
      // prefer moving onto a different colour to guarantee mixing
      if (nsCnt[b] && nsBoard[b][nsCnt[b] - 1] == c && rnd(100) < 70) continue;
      nsBoard[b][nsCnt[b]] = c; nsCnt[b]++;
      nsCnt[a]--; nsBoard[a][nsCnt[a]] = 0;
    }
    // quick reject: already solved after scrambling
    NSState st;
    memcpy(st.cnt, nsCnt, sizeof(nsCnt));
    memcpy(st.cell, nsBoard, sizeof(nsBoard));
    uint8_t depth = 0;
    if (nsGoal(&st)) continue;
    if (nsSolve(&st, &depth)) {
      nsMovesMax = (uint16_t)(depth + 6 + depth / 2);
      return true;
    }
  }
  // Fallback: very light scramble, generous budget (practically always solvable)
  nsMovesMax = 30;
  return false;
}

static void nsSetupLevel(uint8_t level) {
  nsGenerate(level);
  nsCursor = 0; nsHand = 0; nsPhase = GP_READY;
  nsMoves = 0; nsFlash = 0; nsClearScore = 0;
  partsClear();
}

static bool nsSolved(void) {
  NSState st;
  memcpy(st.cnt, nsCnt, sizeof(nsCnt));
  memcpy(st.cell, nsBoard, sizeof(nsBoard));
  return nsGoal(&st);
}

static bool nsPlace(uint8_t b) {
  if (!nsHand) return false;
  if (nsCnt[b] >= NS_CAP) return false;
  if (nsCnt[b] && nsBoard[b][nsCnt[b] - 1] != nsHand) return false;
  nsBoard[b][nsCnt[b]] = nsHand;
  nsCnt[b]++;
  nsHand = 0;
  nsMoves++;
  return true;
}

static void nsUpdate(void) {
  if (nsPhase == GP_READY) {
    if (J.shortPress) { nsPhase = GP_PLAY; markActivity(); }
    return;
  }
  if (nsPhase == GP_CLEAR) {
    partsUpdate();
    if (J.shortPress) { nsLevel++; nsSetupLevel(nsLevel); markActivity(); }
    return;
  }
  if (nsPhase == GP_OVER) {
    if (J.shortPress) { nsSetupLevel(nsLevel); markActivity(); }
    return;
  }

  // ---- GP_PLAY ----
  if (J.edgeX) {
    nsCursor = (uint8_t)((nsCursor + NS_MAXB + J.edgeX) % nsBolts);
    markActivity();
  }
  bool grab = J.edgeY ? (J.edgeY < 0) : false;    // UP = grab
  bool put  = J.edgeY ? (J.edgeY > 0) : false;    // DOWN = place
  if (J.shortPress) {                             // BTN = grab if empty, else place
    if (nsHand) put = true; else grab = true;
    markActivity();
  }
  if (grab && !nsHand) {
    if (nsCnt[nsCursor]) {
      nsHand = nsBoard[nsCursor][nsCnt[nsCursor] - 1];
      nsCnt[nsCursor]--;
      nsBoard[nsCursor][nsCnt[nsCursor]] = 0;
    } else {
      nsFlash = 8; nsFlashBolt = nsCursor;
    }
  } else if (put && nsHand) {
    if (!nsPlace(nsCursor)) { nsFlash = 8; nsFlashBolt = nsCursor; }
    else if (nsSolved()) {
      nsPhase = GP_CLEAR;
      nsClearScore = (uint16_t)(100 + nsLevel * 25 + (nsMovesMax > nsMoves ? (nsMovesMax - nsMoves) * 5 : 0));
      updateBest(G_NUT, (uint16_t)(nsLevel * 100));
      confettiBurst(80, 60); confettiBurst(40, 40); confettiBurst(120, 40);
    } else if (nsMoves >= nsMovesMax) {
      nsPhase = GP_OVER;
    }
  } else if (grab && nsHand) {
    nsFlash = 8; nsFlashBolt = nsCursor;   // hands already full
  }
  if (nsFlash) nsFlash--;
  partsUpdate();
}

static void nsDrawBolt(uint8_t i, int16_t x) {
  int16_t base = 112;
  // post + base plate
  fb.fillRect((int16_t)(x - 1), (int16_t)(base - NS_CAP * 11 - 6), 3,
              (int16_t)(NS_CAP * 11 + 6), RGB(120, 120, 150));
  fb.fillRect((int16_t)(x - 9), base, 18, 4, RGB(90, 90, 120));
  // nuts, bottom to top
  for (uint8_t k = 0; k < nsCnt[i]; k++) {
    uint8_t c = nsBoard[i][k];
    int16_t y = (int16_t)(base - (k + 1) * 11);
    uint16_t col = NS_COLORS[c];
    fb.fillRoundRect((int16_t)(x - 9), y, 18, 10, 3, col);
    fb.drawRoundRect((int16_t)(x - 9), y, 18, 10, 3, RGB(40, 40, 60));
    fb.fillRect((int16_t)(x - 6), (int16_t)(y + 2), 4, 2, RGB(255, 255, 255));  // shine
    fb.fillRect((int16_t)(x - 2), (int16_t)(y + 3), 4, 5, C_BG);                 // hole
  }
  // cursor ring
  bool sel = (i == nsCursor);
  if (sel) {
    uint16_t c = (nsFlash && nsFlashBolt == i) ? C_RED : C_CYAN;
    uint8_t ph = (uint8_t)((millis() / 150) & 1);
    int16_t top = (int16_t)(base - NS_CAP * 11 - 8);
    fb.drawFastVLine((int16_t)(x - 11), top, (int16_t)(NS_CAP * 11 + 20), c);
    fb.drawFastVLine((int16_t)(x + 11), top, (int16_t)(NS_CAP * 11 + 20), c);
    fb.drawFastHLine((int16_t)(x - 11), (int16_t)(top + (ph ? 0 : 1)), 3, c);
    fb.drawFastHLine((int16_t)(x + 9), (int16_t)(top + (ph ? 0 : 1)), 3, c);
    fb.drawFastHLine((int16_t)(x - 5), (int16_t)(base + 8), 11, c);
  }
}

static void nsDraw(void) {
  fb.fillScreen(C_BG);
  hudDraw("NUT SORT", nsLevel * 100);

  // moves-left gauge (left of the HUD line below)
  textAt(60, 3, "MOVES", C_DIM, 1);
  numRight(157, 3, (int32_t)nsMovesMax - nsMoves, (nsMovesMax - nsMoves <= 3) ? C_RED : C_GREEN, 1);

  // bolts
  for (uint8_t i = 0; i < nsBolts; i++) {
    nsDrawBolt(i, (int16_t)(16 + i * (160 - 32) / (nsBolts - 1)));
  }

  // nut in hand, floating above the board
  if (nsHand) {
    int16_t hx = (int16_t)(16 + nsCursor * (160 - 32) / (nsBolts - 1));
    int16_t hy = (int16_t)(24 + ((millis() / 200) & 1));
    fb.fillRoundRect((int16_t)(hx - 9), hy, 18, 10, 3, NS_COLORS[nsHand]);
    fb.drawRoundRect((int16_t)(hx - 9), hy, 18, 10, 3, 0xFFFF);
    fb.fillRect((int16_t)(hx - 2), (int16_t)(hy + 3), 4, 5, C_BG);
    fb.drawFastVLine(hx, (int16_t)(hy + 10), 6, RGB(80, 80, 120));
  } else {
    textCenter(26, "UP/BTN=GRAB  DOWN/BTN=PUT", C_DIM, 1);
  }
  partsDraw();

  if (nsPhase == GP_READY) {
    dimScreen(1);
    panel(20, 40, 120, 48, C_PANEL, C_EDGE);
    textCenter(46, "NUT SORT", C_ACCENT, 2);
    char b[24];
    snprintf(b, sizeof(b), "LEVEL %u  %u COLOURS", (unsigned)nsLevel, (unsigned)nsColors);
    textCenter(66, b, C_TEXT, 1);
    if ((millis() / 400) & 1) textCenter(78, "PRESS TO START", C_CYAN, 1);
  } else if (nsPhase == GP_CLEAR) {
    dimScreen(2);
    panel(16, 36, 128, 56, C_PANEL, C_GREEN);
    textCenter(44, "ALL SORTED!", C_GREEN, 2);
    textCenter(64, "BONUS", C_DIM, 1);
    numCenter(74, nsClearScore, C_GOLD, 2);
    if ((millis() / 400) & 1) textCenter(84, "PRESS=NEXT LEVEL", C_CYAN, 1);
  } else if (nsPhase == GP_OVER) {
    dimScreen(2);
    panel(16, 36, 128, 56, C_PANEL, C_RED);
    textCenter(44, "OUT OF MOVES", C_RED, 2);
    textCenter(64, "LEVEL", C_DIM, 1);
    numCenter(74, nsLevel, 0xFFFF, 2);
    if ((millis() / 400) & 1) textCenter(84, "PRESS=RETRY LEVEL", C_CYAN, 1);
  }
}
// ============================================================================
//  PART 5 - GAME 3 "TINY QUEST" (platformer) + GAME 4 "TURBO RUSH" (racing)
// ============================================================================

// ===========================================================================
//  GAME 3 - TINY QUEST   (original 8-bit style side-scrolling platformer)
//    * run / variable-height jump (button or UP), coyote time + jump buffer
//    * 3 hand-designed tile-map levels, camera scrolling
//    * coins, patrolling enemies (stomp to kill), spikes, finish flag
//    * lives, score, level progression, victory screen
//  Map legend:  '#' ground   'B' block   'o' coin   'e' enemy
//               'p' player   'F' finish  '^' spikes  '.' empty
//  Rows are written as ten-character chunks so the grid stays readable;
//  the loader copies them into a bounds-checked RAM map (pad with '.').
// ===========================================================================
#define PT_TILE 8
#define PT_ROWS 14
#define PT_MAXW 64
#define PT_EN   4
#define PT_COIN 24

struct PlatLv { uint8_t w; const char *rows[PT_ROWS]; };

const PlatLv ptLv[3] = {
  /* ---------------- LEVEL 1 : 60 tiles wide ---------------- */
  { 60, {
    ".........." ".........." ".........." ".........." ".........." "..........",
    ".........." ".........." ".........." ".........." ".........." "..........",
    ".........." ".........." ".........." ".........." ".........." "..........",
    ".........." ".........." ".........." ".........." ".........." "..........",
    ".........." ".........." ".........." ".........." ".........." "..........",
    ".........." ".........." ".........." ".........." ".........." "..........",
    ".........." ".........." ".........." ".........." ".........." "..........",
    ".........." ".........." ".........." ".........." ".........." "..........",
    ".........." ".........." ".........." ".........." ".........." "..........",
    ".........." ".oo.....oo" ".........." ".........." ".oo......." "...oo.....",
    ".........." "BBBB...BBB" "BB........" ".........." "BBBB......" "..BBBB....",
    "..p......." ".........." "........e." ".........." "......e..." ".......F..",
    "##########" "########.." ".#########" "###...####" "#######..#" "##########",
    "##########" "########.." ".#########" "###...####" "#######..#" "##########" } },
  /* ---------------- LEVEL 2 : 64 tiles wide ---------------- */
  { 64, {
    ".........." ".........." ".........." ".........." ".........." ".........." "....",
    ".........." ".........." ".........." ".........." ".........." ".........." "....",
    ".........." ".........." ".........." ".........." ".........." ".........." "....",
    ".........." ".........." ".........." ".........." ".........." ".........." "....",
    ".........." ".........." ".........." ".........." ".........." ".........." "....",
    ".........." ".........." ".........." ".........." ".........." ".........." "....",
    ".........." ".........." ".........." ".........." ".........." ".........." "....",
    ".........." "...oooo..." ".........." ".........." ".........." ".........." "....",
    ".........." "..BBBBBB.." ".........." ".........." ".........." ".........." "....",
    ".........." ".........." "....ooo..." ".........." ".........." "..ooo....." "....",
    ".........." "BB........" "...BBBBB.." ".........." "........BB" "BBB......." "....",
    "..p.....BB" "BB........" ".........." "^^....e..." ".........." "e......e.." ".F..",
    "##########" "##########" "####...###" "##########" "####..####" "##########" "####",
    "##########" "##########" "####...###" "##########" "####..####" "##########" "####" } },
  /* ---------------- LEVEL 3 : 64 tiles wide ---------------- */
  { 64, {
    ".........." ".........." ".........." ".........." ".........." ".........." "....",
    ".........." ".........." ".........." ".........." ".........." ".........." "....",
    ".........." ".........." ".........." ".........." ".........." ".........." "....",
    ".........." ".........." ".........." ".........." ".........." ".........." "....",
    ".........." ".........." ".........." ".........." ".........." ".........." "....",
    ".........." ".........." ".........." ".........." ".........." ".........." "....",
    ".........." ".........." ".........." ".........." ".........." ".........." "....",
    ".........." ".........." ".........." ".........." ".........." ".........." "....",
    ".........." ".........." ".........." ".........." ".........." ".........." "....",
    ".........." "....ooo..." "........oo" "o........." "..ooo....." "........oo" "....",
    ".........." "...BBBBB.." ".......BBB" "BB........" ".BBBBB...." ".........." "....",
    "..p......." ".........." "^^^..e...." ".......e.." ".........." "^^^...e..." ".F..",
    "##########" "####...###" "########.." ".#########" "##...#####" "##########" "####",
    "##########" "####...###" "########.." ".#########" "##...#####" "##########" "####" } }
};

//  Bounds-checked RAM copy of the active level map (14 * 64 = 896 bytes).
char ptMap[PT_ROWS][PT_MAXW];

uint8_t  ptPhase = GP_READY;
uint8_t  ptLevel = 0;
uint8_t  ptLives = 3;
uint16_t ptScore = 0;
uint8_t  ptW = 60;
int16_t  ptPx = 16, ptPy = 80;
int8_t   ptVx = 0, ptVy = 0;
bool     ptOnGround = false, ptFace = true, ptJumpCut = false;
uint8_t  ptAnim = 0, ptCoyote = 0, ptJumpBuf = 0, ptDeadT = 0;
int16_t  ptCam = 0, ptFx = 0, ptFy = 0;
struct PtEnemy { int16_t x, y; int8_t dir; bool alive; };
PtEnemy ptEn[PT_EN];
uint8_t ptEnN = 0;
struct PtCoin { int16_t x, y; bool alive; };
PtCoin ptCoinA[PT_COIN];
uint8_t ptCoinN = 0;

static char ptTile(int16_t tx, int16_t ty) {
  if (tx < 0) return '#';                 // solid wall at level start
  if (tx >= ptW) return '#';              // solid wall at level end
  if (ty < 0) return '.';                 // open sky
  if (ty >= PT_ROWS) return '.';          // open pit (fall = death)
  return ptMap[ty][tx];
}
static bool ptSolid(int16_t tx, int16_t ty) {
  char c = ptTile(tx, ty);
  return (c == '#' || c == 'B');
}

static void ptLoadLevel(uint8_t lvl) {
  ptW = ptLv[lvl].w;
  // bounds-checked copy: short rows pad with '.', long rows truncate
  for (uint8_t y = 0; y < PT_ROWS; y++) {
    const char *src = ptLv[lvl].rows[y];
    for (uint8_t x = 0; x < PT_MAXW; x++) {
      char c = (x < ptW) ? src[x] : '.';
      if (c == 0) c = '.';
      ptMap[y][x] = c;
    }
  }
  ptEnN = 0; ptCoinN = 0;
  ptPx = 16; ptPy = 80; ptVx = 0; ptVy = 0;
  ptDeadT = 0; ptJumpBuf = 0; ptCoyote = 0;
  for (uint8_t y = 0; y < PT_ROWS; y++) {
    for (uint8_t x = 0; x < ptW; x++) {
      char c = ptMap[y][x];
      int16_t sx = (int16_t)(x * PT_TILE);
      int16_t sy = (int16_t)(12 + y * PT_TILE);
      if (c == 'p') { ptPx = sx; ptPy = (int16_t)(sy + 8); }
      else if (c == 'F') { ptFx = sx; ptFy = sy; }
      else if (c == 'e' && ptEnN < PT_EN) {
        ptEn[ptEnN].x = sx; ptEn[ptEnN].y = sy; ptEn[ptEnN].dir = -1;
        ptEn[ptEnN].alive = true; ptEnN++;
      } else if (c == 'o' && ptCoinN < PT_COIN) {
        ptCoinA[ptCoinN].x = (int16_t)(sx + 4); ptCoinA[ptCoinN].y = (int16_t)(sy + 4);
        ptCoinA[ptCoinN].alive = true; ptCoinN++;
      }
    }
  }
}

static void ptInit(void) {
  ptLevel = 0; ptLives = 3; ptScore = 0;
  partsClear();
  ptLoadLevel(0);
  ptPhase = GP_READY;
}

static bool ptOverlap(int16_t ax, int16_t ay, int16_t aw, int16_t ah,
                      int16_t bx, int16_t by, int16_t bw, int16_t bh) {
  return (ax < bx + bw && ax + aw > bx && ay < by + bh && ay + ah > by);
}

static void ptKillPlayer(void) {
  if (ptPhase != GP_PLAY) return;
  ptPhase = GP_DEAD; ptDeadT = 0; ptVy = -4;
  partsSpawn(PT_SMOKE, (int16_t)(ptPx + 4), (int16_t)(ptPy - 5), 0, 0, 20);
}

static void ptUpdate(void) {
  if (ptPhase == GP_READY) {
    if (J.shortPress) { ptLoadLevel(ptLevel); ptPhase = GP_PLAY; markActivity(); }
    return;
  }
  if (ptPhase == GP_OVER) {
    if (J.shortPress) { ptInit(); markActivity(); }
    return;
  }
  if (ptPhase == GP_WIN) {
    partsUpdate();
    if (J.shortPress) { ptInit(); markActivity(); }
    return;
  }
  if (ptPhase == GP_CLEAR) {
    partsUpdate();
    if (J.shortPress) {
      ptLevel++;
      if (ptLevel >= 3) { ptPhase = GP_WIN; confettiBurst(80, 60); }
      else { ptLoadLevel(ptLevel); ptPhase = GP_PLAY; }
      markActivity();
    }
    return;
  }
  if (ptPhase == GP_DEAD) {
    ptDeadT++;
    ptVy = (int8_t)(ptVy + 1); if (ptVy > 6) ptVy = 6;
    ptPy = (int16_t)(ptPy + ptVy);
    partsUpdate();
    if (ptDeadT > 26) {
      if (ptLives > 1) { ptLives--; ptLoadLevel(ptLevel); ptPhase = GP_PLAY; }
      else { ptLives = 0; ptPhase = GP_OVER; updateBest(G_QUEST, ptScore); }
    }
    return;
  }

  // ---- GP_PLAY ----
  markActivity();   // an active game counts as activity (no idle timeout in game)

  // horizontal input with acceleration / friction
  int8_t want = 0;
  if (J.dirX < 0) want = -1;
  if (J.dirX > 0) want = 1;
  if (want) {
    ptFace = (want > 0);
    ptVx = (int8_t)clampi((int16_t)(ptVx + want), -2, 2);
  } else {
    if (ptVx > 0) ptVx--; else if (ptVx < 0) ptVx++;
  }

  // jump: button-down or UP edge, with coyote time + variable height
  if (J.press || J.edgeY < 0) ptJumpBuf = 6;
  if (ptJumpBuf) ptJumpBuf--;
  if (ptCoyote) ptCoyote--;
  if (ptJumpBuf && (ptOnGround || ptCoyote)) {
    ptVy = -7; ptOnGround = false; ptJumpBuf = 0; ptCoyote = 0;
    ptJumpCut = false;
  }
  // variable jump height: release (BTN or UP) halves the upward velocity once
  bool jumpHeld = J.btn || (J.dirY < 0);
  if (!jumpHeld && !ptJumpCut && ptVy < 0) { ptVy >>= 1; ptJumpCut = true; }

  ptVy = (int8_t)(ptVy + 1); if (ptVy > 6) ptVy = 6;

  // --- horizontal move + collide ---
  // player box: width 7, height 10, with ptPy = feet position
  int16_t nx = (int16_t)(ptPx + ptVx);
  int16_t x0 = (int16_t)(nx / PT_TILE), x1 = (int16_t)((nx + 6) / PT_TILE);
  int16_t y0 = (int16_t)((ptPy - 10) / PT_TILE), y1 = (int16_t)((ptPy - 1) / PT_TILE);
  bool hitX = false;
  for (int16_t ty = y0; ty <= y1 && !hitX; ty++)
    for (int16_t tx = x0; tx <= x1; tx++)
      if (ptSolid(tx, ty)) { hitX = true; break; }
  if (!hitX) ptPx = nx;
  else ptVx = 0;

  // --- vertical move + collide ---
  int16_t ny = (int16_t)(ptPy + ptVy);
  x0 = (int16_t)(ptPx / PT_TILE); x1 = (int16_t)((ptPx + 6) / PT_TILE);
  y0 = (int16_t)(ny / PT_TILE); y1 = (int16_t)((ny + 9) / PT_TILE);
  bool hitY = false, landed = false;
  for (int16_t ty = y0; ty <= y1 && !hitY; ty++)
    for (int16_t tx = x0; tx <= x1; tx++)
      if (ptSolid(tx, ty)) { hitY = true; landed = (ptVy > 0); break; }
  if (!hitY) ptPy = ny;
  else {
    if (landed) ptPy = (int16_t)(y0 * PT_TILE);      // feet snap on top of tile
    ptVy = 0;
  }
  bool wasAir = !ptOnGround;
  ptOnGround = landed;
  if (ptOnGround && wasAir) ptCoyote = 6;
  if (ptOnGround && ptVx) ptAnim = (uint8_t)(ptAnim + 1);

  // fall out of the world
  if (ptPy > 145) { ptKillPlayer(); return; }

  // spikes (body + feet columns)
  int16_t sc1 = ptTile((int16_t)((ptPx + 3) / PT_TILE), (int16_t)(ptPy / PT_TILE));
  int16_t sc2 = ptTile((int16_t)((ptPx + 3) / PT_TILE), (int16_t)((ptPy - 2) / PT_TILE));
  if (sc1 == '^' || sc2 == '^') { ptKillPlayer(); return; }

  // coins
  for (uint8_t i = 0; i < ptCoinN; i++) {
    if (!ptCoinA[i].alive) continue;
    if (ptOverlap(ptPx, (int16_t)(ptPy - 10), 7, 10,
                  (int16_t)(ptCoinA[i].x - 3), (int16_t)(ptCoinA[i].y - 3), 6, 6)) {
      ptCoinA[i].alive = false;
      ptScore = (uint16_t)(ptScore + 10);
      partsSpawn(PT_COIN, ptCoinA[i].x, ptCoinA[i].y, 0, -1, 16);
    }
  }

  // enemies
  for (uint8_t i = 0; i < ptEnN; i++) {
    PtEnemy *e = &ptEn[i];
    if (!e->alive) continue;
    int16_t mx = (int16_t)(e->x + e->dir);
    int16_t ahead = (int16_t)((mx + (e->dir > 0 ? 8 : 0)) / PT_TILE);
    int16_t wallY = (int16_t)((e->y + 4) / PT_TILE);
    int16_t footY = (int16_t)((e->y + 9) / PT_TILE);
    if (ptSolid(ahead, wallY) || !ptSolid(ahead, footY)) e->dir = (int8_t)-e->dir;
    else e->x = mx;

    if (ptOverlap(ptPx, (int16_t)(ptPy - 10), 7, 10, e->x, e->y, 8, 8)) {
      if (ptVy > 0 && ptPy < e->y + 6) {          // stomp from above
        e->alive = false; ptVy = -4; ptScore = (uint16_t)(ptScore + 25);
        partsSpawn(PT_SMOKE, (int16_t)(e->x + 4), (int16_t)(e->y + 4), 0, -1, 14);
      } else { ptKillPlayer(); return; }
    }
  }

  // finish flag
  if (ptOverlap(ptPx, (int16_t)(ptPy - 10), 7, 10, ptFx, (int16_t)(ptFy - 6), 8, 22)) {
    ptScore = (uint16_t)(ptScore + 100);
    ptPhase = GP_CLEAR;
    confettiBurst((int16_t)(ptFx + 4), (int16_t)(ptFy + 4));
  }

  // camera
  ptCam = (int16_t)clampi((int16_t)(ptPx - 64), 0, (int16_t)(ptW * PT_TILE - SCREEN_W));
  partsUpdate();
}

static void ptDrawHero(int16_t x, int16_t feetY, bool face, bool inAir, uint8_t anim) {
  int16_t y = (int16_t)(feetY - 10);
  // head
  fb.fillRect((int16_t)(x + 1), y, 6, 4, RGB(255, 214, 176));
  fb.fillRect((int16_t)(x + 1), y, 6, 1, RGB(90, 60, 30));       // hair
  fb.drawPixel((int16_t)(x + (face ? 5 : 2)), (int16_t)(y + 2), P_EYE);
  // body
  fb.fillRect(x, (int16_t)(y + 4), 7, 4, C_BLUE);
  fb.fillRect(x, (int16_t)(y + 4), 7, 1, RGB(110, 170, 255));
  // legs
  if (inAir) {
    fb.fillRect(x, (int16_t)(y + 8), 3, 2, RGB(40, 60, 140));
    fb.fillRect((int16_t)(x + 4), (int16_t)(y + 8), 3, 2, RGB(40, 60, 140));
  } else if (anim & 2) {
    fb.fillRect(x, (int16_t)(y + 8), 2, 2, RGB(40, 60, 140));
    fb.fillRect((int16_t)(x + 5), (int16_t)(y + 8), 2, 2, RGB(40, 60, 140));
  } else {
    fb.fillRect((int16_t)(x + 1), (int16_t)(y + 8), 2, 2, RGB(40, 60, 140));
    fb.fillRect((int16_t)(x + 4), (int16_t)(y + 8), 2, 2, RGB(40, 60, 140));
  }
}

static void ptDraw(void) {
  fb.fillScreen(RGB(18, 20, 44));
  // parallax hills
  for (uint8_t i = 0; i < 6; i++) {
    int16_t hx = (int16_t)(i * 40 - (ptCam >> 2) % 40);
    fb.fillCircle(hx, 110, 16, RGB(28, 32, 62));
  }
  fb.fillRect(0, 108, SCREEN_W, 20, RGB(24, 26, 52));

  // visible tiles only
  int16_t c0 = (int16_t)(ptCam / PT_TILE);
  for (int16_t tx = c0; tx <= c0 + 21 && tx < ptW; tx++) {
    if (tx < 0) continue;
    int16_t sx = (int16_t)(tx * PT_TILE - ptCam);
    for (int16_t ty = 0; ty < PT_ROWS; ty++) {
      char c = ptMap[ty][tx];
      int16_t sy = (int16_t)(12 + ty * PT_TILE);
      if (c == '#') {
        fb.fillRect(sx, sy, PT_TILE, PT_TILE, RGB(110, 76, 42));
        if (!ptSolid(tx, ty - 1)) fb.fillRect(sx, sy, PT_TILE, 3, RGB(80, 180, 80));
        fb.drawPixel((int16_t)(sx + 2), (int16_t)(sy + 5), RGB(88, 60, 34));
        fb.drawPixel((int16_t)(sx + 6), (int16_t)(sy + 3), RGB(88, 60, 34));
      } else if (c == 'B') {
        fb.fillRect(sx, sy, PT_TILE, PT_TILE, RGB(190, 110, 50));
        fb.drawRect(sx, sy, PT_TILE, PT_TILE, RGB(120, 66, 28));
        fb.drawFastHLine(sx, (int16_t)(sy + 4), PT_TILE, RGB(150, 86, 38));
        fb.drawFastVLine((int16_t)(sx + 3), sy, 4, RGB(150, 86, 38));
        fb.drawFastVLine((int16_t)(sx + 7), (int16_t)(sy + 4), 4, RGB(150, 86, 38));
      } else if (c == '^') {
        fb.fillTriangle((int16_t)(sx + 1), (int16_t)(sy + 8), (int16_t)(sx + 3), (int16_t)(sy + 1),
                        (int16_t)(sx + 5), (int16_t)(sy + 8), RGB(190, 195, 215));
        fb.fillTriangle((int16_t)(sx + 4), (int16_t)(sy + 8), (int16_t)(sx + 6), (int16_t)(sy + 2),
                        (int16_t)(sx + 8), (int16_t)(sy + 8), RGB(160, 165, 190));
      }
    }
  }

  // finish flag
  int16_t fxs = (int16_t)(ptFx - ptCam);
  if (fxs > -14 && fxs < SCREEN_W) {
    fb.fillRect((int16_t)(fxs + 1), (int16_t)(ptFy - 6), 2, 24, C_TEXT);
    uint8_t ph = (uint8_t)((millis() / 250) & 1);
    fb.fillTriangle((int16_t)(fxs + 3), (int16_t)(ptFy - 6),
                    (int16_t)(fxs + 3), (int16_t)(ptFy + 1),
                    (int16_t)(fxs + 12 - ph), (int16_t)(ptFy - 2), C_RED);
    fb.fillCircle((int16_t)(fxs + 2), (int16_t)(ptFy - 7), 2, C_GOLD);
  }

  // coins (animated spin)
  for (uint8_t i = 0; i < ptCoinN; i++) {
    if (!ptCoinA[i].alive) continue;
    int16_t sx = (int16_t)(ptCoinA[i].x - ptCam);
    if (sx < -6 || sx > SCREEN_W + 6) continue;
    uint8_t ph = (uint8_t)(((millis() / 120) + i) & 3);
    int16_t wdt = (ph < 2) ? 3 : (ph == 2 ? 2 : 1);
    fb.fillEllipse(sx, ptCoinA[i].y, wdt, 3, C_GOLD);
    fb.drawEllipse(sx, ptCoinA[i].y, wdt, 3, RGB(180, 130, 0));
  }

  // enemies
  for (uint8_t i = 0; i < ptEnN; i++) {
    PtEnemy *e = &ptEn[i];
    if (!e->alive) continue;
    int16_t sx = (int16_t)(e->x - ptCam);
    if (sx < -10 || sx > SCREEN_W + 10) continue;
    int16_t bob = (int16_t)(((millis() / 200) + i) & 1);
    fb.fillEllipse((int16_t)(sx + 4), (int16_t)(e->y + 4 - bob), 5, 4, C_RED);
    fb.drawEllipse((int16_t)(sx + 4), (int16_t)(e->y + 4 - bob), 5, 4, RGB(140, 30, 30));
    fb.drawPixel((int16_t)(sx + (e->dir > 0 ? 6 : 2)), (int16_t)(e->y + 3 - bob), 0xFFFF);
    fb.fillRect((int16_t)(sx + 1), (int16_t)(e->y + 7), 2, 1, RGB(90, 20, 20));
    fb.fillRect((int16_t)(sx + 6), (int16_t)(e->y + 7), 2, 1, RGB(90, 20, 20));
  }

  // player (blink while dying)
  if (!(ptPhase == GP_DEAD && (ptDeadT & 2))) {
    ptDrawHero((int16_t)(ptPx - ptCam), ptPy, ptFace, !ptOnGround, ptAnim);
  }
  partsDraw();

  // HUD
  hudDraw("TINY QUEST", ptScore);
  for (uint8_t i = 0; i < ptLives; i++) drawHeartS((int16_t)(124 + i * 9), 6, C_PINK);
  char lb[8];
  snprintf(lb, sizeof(lb), "L%u", (unsigned)(ptLevel + 1));
  textAt(66, 3, lb, C_CYAN, 1);

  if (ptPhase == GP_READY) {
    dimScreen(1);
    panel(20, 40, 120, 48, C_PANEL, C_EDGE);
    textCenter(46, "TINY QUEST", C_ACCENT, 2);
    textCenter(66, "BTN/UP=JUMP STOMP FOES", C_TEXT, 1);
    if ((millis() / 400) & 1) textCenter(78, "PRESS TO START", C_CYAN, 1);
  } else if (ptPhase == GP_CLEAR) {
    dimScreen(2);
    panel(24, 44, 112, 40, C_PANEL, C_GREEN);
    textCenter(50, "LEVEL CLEAR!", C_GREEN, 2);
    if ((millis() / 400) & 1) textCenter(70, "PRESS=NEXT", C_CYAN, 1);
  } else if (ptPhase == GP_WIN) {
    dimScreen(2);
    panel(16, 36, 128, 56, C_PANEL, C_GOLD);
    textCenter(44, "YOU ESCAPED!", C_GOLD, 2);
    textAt(38, 64, "TOTAL", C_DIM, 1);
    numRight(124, 64, ptScore, 0xFFFF, 2);
    if ((millis() / 400) & 1) textCenter(84, "PRESS=PLAY AGAIN", C_CYAN, 1);
  } else if (ptPhase == GP_OVER) {
    overOverlay("GAME OVER", ptScore, bestScore[G_QUEST], C_RED);
  }
}

// ===========================================================================
//  GAME 4 - TURBO RUSH   (original top-down arcade racer)
//    * 3-lane scrolling road, accelerating traffic, coins
//    * gas / brake, steering, crash sequence, distance score, best
// ===========================================================================
#define TR_ROAD_L 26
#define TR_ROAD_R 134
#define TR_CARS   5
#define TR_COINS  4

struct TrCar { int16_t x, y; int16_t spd; uint16_t col; bool alive; };
TrCar trCar[TR_CARS];
struct TrCoin { int16_t x, y; bool alive; };
TrCoin trCoinA[TR_COINS];
uint8_t trPhase = GP_READY;
int16_t trX = 74, trSpeed = 3, trDist = 0;
uint16_t trScore = 0, trCoins = 0;
uint16_t trBest = 0;
int16_t trScroll = 0;
uint8_t trSpawnT = 0, trCoinT = 0;
uint8_t trFlash = 0;

static void trInit(void) {
  trPhase = GP_READY; trX = 74; trSpeed = 3; trDist = 0;
  trScore = 0; trCoins = 0; trBest = bestScore[G_RACE];
  trSpawnT = 0; trCoinT = 0; trFlash = 0;
  memset(trCar, 0, sizeof(trCar));
  memset(trCoinA, 0, sizeof(trCoinA));
  partsClear();
}

static void trDrawCar(int16_t x, int16_t y, uint16_t body, bool player) {
  fb.fillRoundRect(x, y, 13, 18, 3, body);
  fb.fillRoundRect((int16_t)(x + 2), (int16_t)(y + 3), 9, 5, 2, RGB(170, 220, 255));
  fb.fillRoundRect((int16_t)(x + 2), (int16_t)(y + 11), 9, 4, 2, RGB(120, 170, 210));
  fb.fillRect((int16_t)(x - 1), (int16_t)(y + 3), 2, 4, RGB(30, 30, 40));   // wheels
  fb.fillRect((int16_t)(x + 12), (int16_t)(y + 3), 2, 4, RGB(30, 30, 40));
  fb.fillRect((int16_t)(x - 1), (int16_t)(y + 12), 2, 4, RGB(30, 30, 40));
  fb.fillRect((int16_t)(x + 12), (int16_t)(y + 12), 2, 4, RGB(30, 30, 40));
  if (player) {
    fb.fillRect((int16_t)(x + 1), y, 3, 1, 0xFFFF);              // headlights
    fb.fillRect((int16_t)(x + 9), y, 3, 1, 0xFFFF);
  } else {
    fb.fillRect((int16_t)(x + 1), (int16_t)(y + 17), 3, 1, C_RED);   // tail lights
    fb.fillRect((int16_t)(x + 9), (int16_t)(y + 17), 3, 1, C_RED);
  }
}

static void trUpdate(void) {
  if (trPhase == GP_READY) {
    if (J.shortPress) { trPhase = GP_PLAY; markActivity(); }
    return;
  }
  if (trPhase == GP_OVER) {
    partsUpdate();
    if (J.shortPress) { trInit(); markActivity(); }
    return;
  }

  // ---- GP_PLAY ----
  markActivity();

  // speed: gas up to 7, brake down to 2, coast 4
  int16_t want = 4;
  if (J.dirY < 0) want = 7;
  if (J.dirY > 0) want = 2;
  if (trSpeed < want) trSpeed++; else if (trSpeed > want) trSpeed--;

  trDist = (int16_t)(trDist + trSpeed);
  trScroll = (int16_t)(trScroll + trSpeed);
  if (trScroll > 31) trScroll = (int16_t)(trScroll - 32);
  trScore = (uint16_t)(trDist / 8 + trCoins * 25);

  // steering (digital -> responsive, clamped to road)
  if (J.dirX < 0) trX = (int16_t)(trX - 3);
  if (J.dirX > 0) trX = (int16_t)(trX + 3);
  trX = (int16_t)clampi(trX, TR_ROAD_L + 2, TR_ROAD_R - 15);

  // difficulty ramp: more traffic over distance
  uint8_t spawnGap = (uint8_t)(46 - trDist / 260);
  if (spawnGap < 18) spawnGap = 18;

  // spawn traffic
  if (++trSpawnT >= spawnGap) {
    trSpawnT = 0;
    uint8_t aliveN = 0;
    for (uint8_t i = 0; i < TR_CARS; i++) if (trCar[i].alive) aliveN++;
    if (aliveN < (uint8_t)(2 + trDist / 900 > TR_CARS ? TR_CARS : 2 + trDist / 900)) {
      for (uint8_t i = 0; i < TR_CARS; i++) {
        if (!trCar[i].alive) {
          trCar[i].x = (int16_t)(TR_ROAD_L + 4 + rnd(3) * 34);
          trCar[i].y = HUD_H - 22;
          trCar[i].spd = (int16_t)(1 + rnd(3));
          trCar[i].col = (uint16_t)(C_BLUE + rnd(5) * 3000);
          trCar[i].alive = true;
          break;
        }
      }
    }
  }
  // spawn coins
  if (++trCoinT >= 70) {
    trCoinT = 0;
    for (uint8_t i = 0; i < TR_COINS; i++) {
      if (!trCoinA[i].alive) {
        trCoinA[i].x = (int16_t)(TR_ROAD_L + 6 + rnd(94));
        trCoinA[i].y = HUD_H - 12;
        trCoinA[i].alive = true;
        break;
      }
    }
  }

  // traffic: scroll toward the player, collide
  for (uint8_t i = 0; i < TR_CARS; i++) {
    if (!trCar[i].alive) continue;
    trCar[i].y = (int16_t)(trCar[i].y + trSpeed - trCar[i].spd);
    if (trCar[i].y > SCREEN_H + 4) { trCar[i].alive = false; continue; }
    if (trX + 12 > trCar[i].x && trX < trCar[i].x + 13 &&
        117 > trCar[i].y && 100 < trCar[i].y + 18) {
      trPhase = GP_OVER; trFlash = 14;
      updateBest(G_RACE, trScore);
      shakeAdd(4);
      for (uint8_t k = 0; k < 5; k++)
        partsSpawn(PT_SMOKE, (int16_t)(trX + 6), 104, (int8_t)((int8_t)rnd(5) - 2),
                   (int8_t)((int8_t)rnd(3) - 2), 24);
    }
  }
  // coins: collect
  for (uint8_t i = 0; i < TR_COINS; i++) {
    if (!trCoinA[i].alive) continue;
    trCoinA[i].y = (int16_t)(trCoinA[i].y + trSpeed);
    if (trCoinA[i].y > SCREEN_H + 6) { trCoinA[i].alive = false; continue; }
    if (trX + 12 > trCoinA[i].x && trX < trCoinA[i].x + 7 &&
        118 > trCoinA[i].y && 100 < trCoinA[i].y + 7) {
      trCoinA[i].alive = false;
      trCoins++;
      partsSpawn(PT_COIN, (int16_t)(trCoinA[i].x + 3), (int16_t)(trCoinA[i].y + 3), 0, -1, 14);
    }
  }
  if (trFlash) trFlash--;
  partsUpdate();
}

static void trDraw(void) {
  fb.fillScreen(RGB(22, 60, 34));                                    // grass
  fb.fillRect(TR_ROAD_L, 0, TR_ROAD_R - TR_ROAD_L, SCREEN_H, RGB(46, 46, 56));  // asphalt
  fb.fillRect(TR_ROAD_L, 0, 2, SCREEN_H, RGB(180, 180, 190));
  fb.fillRect((int16_t)(TR_ROAD_R - 2), 0, 2, SCREEN_H, RGB(180, 180, 190));
  // dashed lane markers
  for (int16_t y = (int16_t)(HUD_H - 32 + trScroll); y < SCREEN_H + 16; y += 32) {
    if (y > HUD_H) fb.fillRect(59, y, 2, 14, RGB(210, 210, 220));
    if (y > HUD_H) fb.fillRect(95, y, 2, 14, RGB(210, 210, 220));
  }

  for (uint8_t i = 0; i < TR_COINS; i++) {
    if (!trCoinA[i].alive) continue;
    uint8_t ph = (uint8_t)(((millis() / 120) + i) & 3);
    fb.fillEllipse((int16_t)(trCoinA[i].x + 3), (int16_t)(trCoinA[i].y + 3),
                   (ph < 2) ? 3 : 1, 3, C_GOLD);
  }
  for (uint8_t i = 0; i < TR_CARS; i++)
    if (trCar[i].alive) trDrawCar(trCar[i].x, trCar[i].y, trCar[i].col, false);

  if (!(trPhase == GP_OVER && (trFlash & 1))) trDrawCar(trX, 100, C_RED, true);
  partsDraw();

  hudDraw("TURBO RUSH", trScore);
  // speed gauge
  fb.fillRect(44, 3, 44, 6, RGB(30, 30, 46));
  fb.fillRect(44, 3, (int16_t)(trSpeed * 6), 6, (trSpeed >= 6) ? C_GOLD : C_CYAN);
  textAt(90, 3, "SPD", C_DIM, 1);

  if (trPhase == GP_READY) {
    dimScreen(1);
    panel(18, 36, 124, 56, C_PANEL, C_EDGE);
    textCenter(42, "TURBO RUSH", C_ACCENT, 2);
    textCenter(62, "L/R=STEER UP=GAS", C_TEXT, 1);
    textCenter(70, "DOWN=BRAKE", C_TEXT, 1);
    if ((millis() / 400) & 1) textCenter(82, "PRESS TO RACE", C_CYAN, 1);
  } else if (trPhase == GP_OVER) {
    overOverlay("CRASH!", trScore, trBest, C_RED);
  }
}
// ============================================================================
//  PART 6 - GAME 5 "PIXEL BRAWL" (fighter) + GAME 6 "NOVA STRIKE" (shooter)
// ============================================================================

// ===========================================================================
//  GAME 5 - PIXEL BRAWL   (simplified 2D fighter, one-button controls)
//    * player vs AI: walk, jump, attack, block, knockback, hit-flash
//    * attack cooldown + hitstop for readable combat feedback
//    * health bars, KO sequence, victory / defeat, rematch
//  Controls: L/R walk, UP jump, DOWN block, BTN attack
// ===========================================================================
#define FI_GROUND  104
#define FI_STATES  7
#define FI_IDLE 0
#define FI_WALK 1
#define FI_JUMP 2
#define FI_ATK  3
#define FI_BLK  4
#define FI_HIT  5
#define FI_KO   6

struct Fighter {
  int16_t x, y;         // centre X, feet Y
  int8_t  vx, vy;
  uint8_t hp;
  uint8_t state;
  uint8_t animT;        // frames in current state
  uint8_t atkCd;
  int8_t  face;         // +1 = facing right
  uint8_t flash;        // white flash frames when hit
  bool    hitDone;      // current attack already connected?
  uint8_t walkT;
};
Fighter fP, fO;
uint8_t fiPhase = GP_READY;
uint8_t fiHitStop = 0;
uint8_t fiAiT = 0;
uint8_t fiRoundT = 0;
bool    fiPlayerWon = false;

static void fiReset(void) {
  fP.x = 44;  fP.y = FI_GROUND; fP.hp = 100; fP.state = FI_IDLE; fP.face = 1;
  fO.x = 116; fO.y = FI_GROUND; fO.hp = 100; fO.state = FI_IDLE; fP.face = 1;
  fO.face = -1;
  fP.vx = fP.vy = fO.vx = fO.vy = 0;
  fP.animT = fO.animT = 0; fP.atkCd = fO.atkCd = 0;
  fP.flash = fO.flash = 0; fP.walkT = fO.walkT = 0;
  fP.hitDone = fO.hitDone = false;
  fiHitStop = 0; fiAiT = 0; fiRoundT = 0;
  partsClear();
}
static void fiInit(void) {
  fiReset();
  fiPhase = GP_READY;
}

static void fiStartAttack(Fighter *f) {
  if (f->atkCd || f->state == FI_HIT || f->state == FI_KO || f->state == FI_ATK) return;
  if (f->state == FI_BLK) return;
  f->state = FI_ATK; f->animT = 0; f->hitDone = false;
  f->atkCd = 26;
}
static void fiApplyHit(Fighter *victim, int8_t dir, uint8_t dmg) {
  bool blocked = (victim->state == FI_BLK && victim->y >= FI_GROUND);
  uint8_t real = blocked ? (uint8_t)(dmg / 5) : dmg;
  if (victim->hp > real) victim->hp = (uint8_t)(victim->hp - real); else victim->hp = 0;
  victim->flash = 5;
  victim->state = blocked ? FI_BLK : FI_HIT;
  victim->animT = 0;
  if (!blocked) {
    victim->vx = (int8_t)(dir * 4);
    victim->vy = -2;
    fiHitStop = 5;
    shakeAdd(3);
    for (uint8_t i = 0; i < 4; i++)
      partsSpawn(PT_SPARK, (int16_t)(victim->x), (int16_t)(victim->y - 16),
                 (int8_t)((int8_t)rnd(5) - 2), (int8_t)((int8_t)rnd(3) - 1), 14);
  } else {
    victim->vx = (int8_t)(dir * 1);
    for (uint8_t i = 0; i < 2; i++)
      partsSpawn(PT_SPARK, (int16_t)(victim->x + dir * -6), (int16_t)(victim->y - 14),
                 (int8_t)(dir * -1), 0, 10);
  }
}

//  Returns true when the attack connects (checks both directions).
static bool fiTryHit(Fighter *atk, Fighter *def) {
  if (atk->hitDone || atk->state != FI_ATK) return false;
  if (atk->animT < 4 || atk->animT > 9) return false;
  int16_t hx = (int16_t)(atk->x + atk->face * 6);
  int16_t hw = 16;
  int16_t hy = (int16_t)(atk->y - 22), hh = 16;
  if (hx < def->x + 7 && hx + hw > def->x - 7 &&
      hy < def->y && hy + hh > def->y - 24) {
    atk->hitDone = true;
    fiApplyHit(def, atk->face, 10);
    return true;
  }
  return false;
}

static void fiFighterPhysics(Fighter *f) {
  // gravity
  if (f->y < FI_GROUND || f->vy < 0) {
    f->vy = (int8_t)(f->vy + 1); if (f->vy > 5) f->vy = 5;
    f->y = (int16_t)(f->y + f->vy);
    if (f->y >= FI_GROUND) { f->y = FI_GROUND; f->vy = 0; if (f->state == FI_JUMP) f->state = FI_IDLE; }
  } else f->vy = 0;
  // horizontal
  f->x = (int16_t)(f->x + f->vx);
  if (f->vx && f->y >= FI_GROUND && f->state != FI_HIT) {
    if (f->vx > 0) f->vx--; else f->vx++;
  } else if (f->state != FI_HIT && f->y >= FI_GROUND) {
    f->vx = 0;
  }
  f->x = (int16_t)clampi(f->x, 10, 150);
  if (f->atkCd) f->atkCd--;
  if (f->flash) f->flash--;
  f->animT++;
  // state timeouts
  if (f->state == FI_ATK && f->animT > 16) { f->state = FI_IDLE; f->animT = 0; }
  if (f->state == FI_HIT && f->animT > 14) { f->state = FI_IDLE; f->animT = 0; }
}

static void fiAI(void) {
  if (fO.state == FI_KO || fO.state == FI_HIT) return;
  // keep walking continuously between decisions (velocity decays each frame)
  if (fO.state == FI_WALK && fO.y >= FI_GROUND) fO.vx = (int8_t)(fO.face * 2);
  int16_t d = (int16_t)(fP.x - fO.x);
  int16_t ad = (d < 0) ? -d : d;
  if (fP.x != fO.x) fO.face = (d > 0) ? 1 : -1;

  if (--fiAiT) return;
  fiAiT = (uint8_t)(14 + rnd(14));

  bool playerAtk = (fP.state == FI_ATK && fP.animT < 10);
  if (playerAtk && ad < 30 && rnd(100) < 55 && fO.y >= FI_GROUND && fO.atkCd > 8) {
    fO.state = FI_BLK; fO.animT = 0;                       // block the incoming hit
    return;
  }
  if (ad > 26) {                                           // approach
    fO.state = FI_WALK;
    fO.vx = (int8_t)(fO.face * 2);
    if (rnd(100) < 8 && fO.y >= FI_GROUND) { fO.vy = -5; fO.state = FI_JUMP; }
  } else if (ad < 13 && rnd(100) < 25) {                   // create space
    fO.state = FI_WALK;
    fO.vx = (int8_t)(-fO.face * 2);
  } else if (fO.atkCd == 0 && rnd(100) < 70) {             // strike
    fiStartAttack(&fO);
    fO.state = FI_WALK;
  } else if (fO.state == FI_WALK && ad < 20) {
    fO.state = FI_IDLE;
  }
}

static void fiUpdate(void) {
  if (fiPhase == GP_READY) {
    if (J.shortPress) { fiReset(); fiPhase = GP_PLAY; markActivity(); }
    return;
  }
  if (fiPhase == GP_OVER) {
    partsUpdate();
    fiFighterPhysics(&fP);
    fiFighterPhysics(&fO);
    if (J.shortPress) { fiReset(); fiPhase = GP_PLAY; markActivity(); }
    return;
  }

  // ---- GP_PLAY ----
  markActivity();

  if (fiHitStop) { fiHitStop--; partsUpdate(); return; }   // brief combat freeze

  // --- player control ---
  bool pGrounded = (fP.y >= FI_GROUND);
  if (fP.state != FI_HIT && fP.state != FI_ATK && fP.state != FI_KO) {
    if (J.dirY > 0 && pGrounded) {                        // block
      if (fP.state != FI_BLK) { fP.state = FI_BLK; fP.animT = 0; }
      fP.vx = 0;
    } else if (fP.state == FI_BLK) {
      fP.state = FI_IDLE; fP.animT = 0;
    } else if (J.dirX && pGrounded) {
      fP.state = FI_WALK;
      fP.vx = (int8_t)(J.dirX * 2);
      fP.face = (J.dirX > 0) ? 1 : -1;
      fP.walkT++;
    } else if (pGrounded && fP.state == FI_WALK) {
      fP.state = FI_IDLE; fP.animT = 0;
    }
    if (J.press) fiStartAttack(&fP);
    if ((J.edgeY < 0) && pGrounded && fP.state != FI_BLK) {
      fP.vy = -5; fP.state = FI_JUMP; fP.animT = 0;
    }
  }

  // --- AI ---
  fiAI();

  // --- physics ---
  fiFighterPhysics(&fP);
  fiFighterPhysics(&fO);

  // keep fighters from overlapping
  if (fP.x + 8 > fO.x - 8 && fP.y >= FI_GROUND && fO.y >= FI_GROUND) {
    int16_t push = (int16_t)((fP.x + fO.x) / 2);
    fP.x = (int16_t)clampi((int16_t)(push - 8), 10, 150);
    fO.x = (int16_t)clampi((int16_t)(push + 8), 10, 150);
  }

  // --- hits ---
  fiTryHit(&fP, &fO);
  fiTryHit(&fO, &fP);
  partsUpdate();

  // --- KO check ---
  if (fO.hp == 0 && fO.state != FI_KO) {
    fO.state = FI_KO; fO.animT = 0; fO.vy = -3;
    fiPlayerWon = true; fiPhase = GP_OVER; fiRoundT = 6;
    updateBest(G_BRAWL, 1);
    confettiBurst(fO.x, (int16_t)(fO.y - 10));
  }
  if (fP.hp == 0 && fP.state != FI_KO) {
    fP.state = FI_KO; fP.animT = 0; fP.vy = -3;
    fiPlayerWon = false; fiPhase = GP_OVER; fiRoundT = 6;
  }
  if (fiRoundT) fiRoundT--;       // KO white-flash countdown
}

static void fiDrawFighter(Fighter *f, uint16_t body, uint16_t trim) {
  int16_t x = f->x, feet = f->y;
  if (f->flash && (f->flash & 1)) { body = 0xFFFF; trim = 0xFFFF; }
  int16_t lean = 0;
  if (f->state == FI_HIT) lean = (int16_t)(-f->face * 2);
  if (f->state == FI_ATK && f->animT >= 4 && f->animT <= 9) lean = (int16_t)(f->face * 1);

  if (f->state == FI_KO) {
    // lying down
    fb.fillRoundRect((int16_t)(x - 12), (int16_t)(feet - 8), 24, 8, 3, body);
    fb.fillCircle((int16_t)(x - f->face * 12), (int16_t)(feet - 6), 5, RGB(255, 214, 176));
    return;
  }

  int16_t hx = (int16_t)(x + lean);
  // legs
  if (f->state == FI_JUMP) {
    fb.fillRect((int16_t)(hx - 4), (int16_t)(feet - 7), 3, 4, trim);
    fb.fillRect((int16_t)(hx + 1), (int16_t)(feet - 7), 3, 4, trim);
  } else if (f->state == FI_WALK && (f->walkT & 4)) {
    fb.fillRect((int16_t)(hx - 5), (int16_t)(feet - 7), 3, 7, trim);
    fb.fillRect((int16_t)(hx + 2), (int16_t)(feet - 7), 3, 7, trim);
  } else {
    fb.fillRect((int16_t)(hx - 4), (int16_t)(feet - 7), 3, 7, trim);
    fb.fillRect((int16_t)(hx + 1), (int16_t)(feet - 7), 3, 7, trim);
  }
  // torso
  fb.fillRect((int16_t)(hx - 5), (int16_t)(feet - 19), 10, 13, body);
  fb.fillRect((int16_t)(hx - 5), (int16_t)(feet - 19), 10, 2, trim);
  // head + headband
  fb.fillRect((int16_t)(hx - 4), (int16_t)(feet - 27), 8, 8, RGB(255, 214, 176));
  fb.fillRect((int16_t)(hx - 4), (int16_t)(feet - 27), 8, 2, trim);
  fb.drawPixel((int16_t)(hx + f->face * 2), (int16_t)(feet - 23), P_EYE);
  // arms / attack / block
  if (f->state == FI_ATK && f->animT >= 4 && f->animT <= 9) {
    fb.fillRect((int16_t)(hx + f->face * 4), (int16_t)(feet - 17), 8, 4, body);
    fb.fillCircle((int16_t)(hx + f->face * 13), (int16_t)(feet - 15), 3, trim);
  } else if (f->state == FI_BLK) {
    fb.fillRect((int16_t)(hx + f->face * 3), (int16_t)(feet - 20), 4, 13, trim);
    fb.fillRect((int16_t)(hx + f->face * 6), (int16_t)(feet - 18), 3, 9, body);
  } else if (f->state == FI_ATK) {
    fb.fillRect((int16_t)(hx + f->face * 3), (int16_t)(feet - 17), 4, 8, body);
  } else {
    fb.fillRect((int16_t)(hx + f->face * 5), (int16_t)(feet - 18), 4, 9, body);
    fb.fillRect((int16_t)(hx - f->face * 7), (int16_t)(feet - 18), 4, 9, body);
  }
}

static void fiDraw(void) {
  fb.fillScreen(RGB(16, 12, 26));
  // dojo backdrop: wall + floor + lanterns
  fb.fillRect(0, 12, SCREEN_W, FI_GROUND - 12, RGB(30, 22, 44));
  for (uint8_t i = 0; i < 4; i++) {
    fb.fillRect((int16_t)(6 + i * 42), 26, 26, 20, RGB(38, 28, 56));
    fb.drawRect((int16_t)(6 + i * 42), 26, 26, 20, RGB(50, 38, 70));
  }
  fb.fillRect(0, FI_GROUND, SCREEN_W, SCREEN_H - FI_GROUND, RGB(70, 48, 34));
  fb.fillRect(0, FI_GROUND, SCREEN_W, 2, RGB(96, 68, 46));
  for (int16_t x = 0; x < SCREEN_W; x += 20) fb.drawFastVLine(x, (int16_t)(FI_GROUND + 2), 12, RGB(58, 40, 30));
  // lanterns
  uint8_t lp = (uint8_t)((millis() / 300) & 1);
  fb.fillCircle(20, 20, 4, lp ? C_RED : RGB(200, 90, 60));
  fb.fillRect(19, 14, 3, 3, C_GOLD);
  fb.fillCircle(140, 20, 4, lp ? RGB(200, 90, 60) : C_RED);
  fb.fillRect(139, 14, 3, 3, C_GOLD);

  fiDrawFighter(&fO, C_RED, RGB(140, 40, 60));
  fiDrawFighter(&fP, C_CYAN, RGB(40, 110, 150));
  partsDraw();

  // HUD: health bars
  fb.fillRect(0, 0, SCREEN_W, 11, C_PANEL);
  fb.fillRect(0, 11, SCREEN_W, 1, C_EDGE);
  textAt(2, 2, "YOU", C_CYAN, 1);
  textAt(144, 2, "RIV", C_RED, 1);
  barDraw(20, 3, 54, 6, (int16_t)(fP.hp * 54 / 100),
          (fP.hp > 40) ? C_GREEN : (fP.hp > 20 ? C_GOLD : C_RED), RGB(40, 40, 56));
  barDraw(86, 3, 54, 6, (int16_t)(fO.hp * 54 / 100),
          (fO.hp > 40) ? C_GREEN : (fO.hp > 20 ? C_GOLD : C_RED), RGB(40, 40, 56));
  fb.drawFastHLine(80, 0, 1, C_EDGE);
  fb.drawFastVLine(79, 0, 11, C_EDGE);
  fb.drawFastVLine(81, 0, 11, C_EDGE);
  // versus diamond
  fb.fillCircle(80, 5, 2, C_GOLD);

  if (fiPhase == GP_READY) {
    dimScreen(1);
    panel(16, 36, 128, 56, C_PANEL, C_EDGE);
    textCenter(42, "PIXEL BRAWL", C_ACCENT, 2);
    textCenter(62, "L/R MOVE UP JUMP", C_TEXT, 1);
    textCenter(70, "DOWN BLOCK BTN HIT", C_TEXT, 1);
    if ((millis() / 400) & 1) textCenter(82, "PRESS TO FIGHT", C_CYAN, 1);
  } else if (fiPhase == GP_OVER) {
    if (fiRoundT) flashOverlay(fiRoundT);        // KO impact white-out
    dimScreen(2);
    panel(20, 40, 120, 48, C_PANEL, fiPlayerWon ? C_GREEN : C_RED);
    textCenter(46, fiPlayerWon ? "VICTORY!" : "DEFEAT...",
               fiPlayerWon ? C_GREEN : C_RED, 2);
    textCenter(66, fiPlayerWon ? "K.O.!" : "TRY AGAIN", C_DIM, 1);
    if ((millis() / 400) & 1) textCenter(78, "PRESS=REMATCH", C_CYAN, 1);
  }
}

// ===========================================================================
//  GAME 6 - NOVA STRIKE   (original space shooter with boss waves)
//    * fixed-size pools for ships, player shots, enemy shots (no heap)
//    * enemy formations that shift + descend, wave progression
//    * boss every 3rd wave, lives with invincibility blink, score
//  Controls: joystick moves, BTN fires (one shot per press; tap fast)
// ===========================================================================
#define SS_PSHOTS 6
#define SS_ESHOTS 8
#define SS_EN     12

struct SsShot { int16_t x, y; int8_t vx, vy; bool mine; bool alive; };
SsShot ssShot[SS_PSHOTS + SS_ESHOTS];
struct SsEn { int16_t x, y; uint8_t type; uint8_t hp; bool alive; };
SsEn ssEn[SS_EN];
uint8_t ssPhase = GP_READY;
int16_t ssPX = 74, ssPY = 106;
uint8_t ssLives = 3, ssWave = 1;
uint16_t ssScore = 0;
uint8_t ssFireCd = 0, ssInv = 0, ssSpawnT = 0;
int16_t ssFormX = 0;         // formation horizontal offset
int8_t  ssFormDir = 1;
int16_t ssFormT = 0;         // descent accumulator
uint8_t ssWaveGap = 0;       // pause between waves
bool    ssBoss = false;
int16_t ssBossX = 60, ssBossY = 26;
uint8_t ssBossHp = 0, ssBossMax = 0, ssBossT = 0;
uint8_t ssDeadT = 0;

static void ssClearShots(void) { memset(ssShot, 0, sizeof(ssShot)); }

static bool ssFire(bool mine, int16_t x, int16_t y, int8_t vx, int8_t vy) {
  uint8_t n = mine ? SS_PSHOTS : SS_ESHOTS;
  uint8_t off = mine ? 0 : SS_PSHOTS;
  for (uint8_t i = 0; i < n; i++) {
    if (!ssShot[off + i].alive) {
      ssShot[off + i].alive = true;
      ssShot[off + i].mine = mine;
      ssShot[off + i].x = x; ssShot[off + i].y = y;
      ssShot[off + i].vx = vx; ssShot[off + i].vy = vy;
      return true;
    }
  }
  return false;
}

static void ssSpawnWave(uint8_t wave) {
  memset(ssEn, 0, sizeof(ssEn));
  ssBoss = false;
  if (wave % 3 == 0) {                       // boss wave
    ssBoss = true;
    ssBossMax = (uint8_t)(20 + wave * 5);
    ssBossHp = ssBossMax;
    ssBossX = 60; ssBossY = 24; ssBossT = 0;
    return;
  }
  uint8_t rows = (wave >= 3) ? 3 : 2;
  uint8_t cols = 4;
  uint8_t typeBase = (uint8_t)((wave - 1) / 2);
  for (uint8_t r = 0; r < rows; r++) {
    for (uint8_t c = 0; c < cols; c++) {
      uint8_t i = (uint8_t)(r * cols + c);
      if (i >= SS_EN) break;
      ssEn[i].alive = true;
      ssEn[i].type = (uint8_t)((r + typeBase) % 3);
      ssEn[i].hp = (uint8_t)(1 + (ssEn[i].type == 2 && wave > 2 ? 1 : 0));
      ssEn[i].x = (int16_t)(30 + c * 28);
      ssEn[i].y = (int16_t)(24 + r * 20);
    }
  }
  ssFormX = 0; ssFormDir = 1; ssFormT = 0;
}

static void ssInit(void) {
  ssPhase = GP_READY; ssPX = 74; ssPY = 106; ssLives = 3; ssWave = 1;
  ssScore = 0; ssFireCd = 0; ssInv = 0; ssWaveGap = 0; ssDeadT = 0;
  ssClearShots();
  ssSpawnWave(1);
  partsClear();
}

static void ssHitPlayer(void) {
  if (ssInv || ssPhase != GP_PLAY) return;
  ssLives--;
  ssInv = 90; ssDeadT = 0;
  shakeAdd(3);
  for (uint8_t i = 0; i < 5; i++)
    partsSpawn(PT_SMOKE, (int16_t)(ssPX + 5), (int16_t)(ssPY + 4),
               (int8_t)((int8_t)rnd(5) - 2), (int8_t)((int8_t)rnd(3) - 1), 20);
  if (ssLives == 0) { ssPhase = GP_OVER; updateBest(G_SPACE, ssScore); }
}

static void ssUpdate(void) {
  if (ssPhase == GP_READY) {
    if (J.shortPress) { ssPhase = GP_PLAY; markActivity(); }
    return;
  }
  if (ssPhase == GP_OVER) {
    partsUpdate();
    if (J.shortPress) { ssInit(); markActivity(); }
    return;
  }

  // ---- GP_PLAY ----
  markActivity();

  if (ssWaveGap) {                       // inter-wave breather
    ssWaveGap--;
    partsUpdate();
    return;
  }

  if (ssFireCd) ssFireCd--;
  if (ssInv) ssInv--;

  // movement (digital, 8 directions)
  int8_t mx = J.dirX, my = J.dirY;
  ssPX = (int16_t)clampi((int16_t)(ssPX + mx * 3), 2, SCREEN_W - 13);
  ssPY = (int16_t)clampi((int16_t)(ssPY + my * 3), 16, SCREEN_H - 11);

  // fire (one shot per press, short cooldown)
  if (J.press && ssFireCd == 0) {
    if (ssFire(true, (int16_t)(ssPX + 5), ssPY, 0, -4)) ssFireCd = 8;
    else ssFireCd = 8;
  }

  // ---- boss ----
  if (ssBoss) {
    ssBossT++;
    ssBossX = (int16_t)(44 + ((ssBossT & 63) < 32 ? (ssBossT & 31) * 2 : (63 - (ssBossT & 63)) * 2) / 1);
    ssBossX = (int16_t)clampi(ssBossX, 6, SCREEN_W - 52);
    if ((ssBossT % (uint8_t)(46 - (ssBossHp > ssBossMax / 2 ? 0 : 10))) == 0) {
      ssFire(false, (int16_t)(ssBossX + 16), (int16_t)(ssBossY + 20), 0, 3);
      ssFire(false, (int16_t)(ssBossX + 16), (int16_t)(ssBossY + 20), -2, 3);
      ssFire(false, (int16_t)(ssBossX + 16), (int16_t)(ssBossY + 20), 2, 3);
    }
  } else {
    // formation: shift side to side, descend slowly
    ssFormX = (int16_t)(ssFormX + ssFormDir);
    if (ssFormX > 18) { ssFormDir = -1; ssFormT += 4; }
    if (ssFormX < -18) { ssFormDir = 1; ssFormT += 4; }
    // enemies shoot
    if ((uint8_t)rnd(90) < (uint8_t)(2 + ssWave)) {
      uint8_t cand[SS_EN]; uint8_t n = 0;
      for (uint8_t i = 0; i < SS_EN; i++) if (ssEn[i].alive) cand[n++] = i;
      if (n) {
        uint8_t pick = cand[rnd(n)];
        // only bottom-most of each column fires (classic feel)
        bool bottom = true;
        for (uint8_t i = 0; i < SS_EN; i++)
          if (ssEn[i].alive && ssEn[i].x == ssEn[pick].x && ssEn[i].y > ssEn[pick].y) bottom = false;
        if (bottom) ssFire(false, (int16_t)(ssEn[pick].x + 4), (int16_t)(ssEn[pick].y + 8), 0, 2);
      }
    }
  }

  // ---- shots ----
  for (uint8_t i = 0; i < SS_PSHOTS + SS_ESHOTS; i++) {
    SsShot *s = &ssShot[i];
    if (!s->alive) continue;
    s->x = (int16_t)(s->x + s->vx);
    s->y = (int16_t)(s->y + s->vy);
    if (s->y < 10 || s->y > SCREEN_H + 4 || s->x < -4 || s->x > SCREEN_W + 4) { s->alive = false; continue; }

    if (s->mine) {
      // vs boss
      if (ssBoss && s->x + 2 > ssBossX && s->x < ssBossX + 46 &&
          s->y + 3 > ssBossY && s->y < ssBossY + 22) {
        s->alive = false;
        if (ssBossHp) ssBossHp--;
        partsSpawn(PT_SPARK, s->x, s->y, 0, 0, 8);
        if (ssBossHp == 0) {
          ssScore = (uint16_t)(ssScore + 500);
          shakeAdd(4);
          for (uint8_t k = 0; k < 8; k++)
            partsSpawn(PT_SMOKE, (int16_t)(ssBossX + rnd(46)), (int16_t)(ssBossY + rnd(22)),
                       (int8_t)((int8_t)rnd(5) - 2), (int8_t)((int8_t)rnd(3) - 1), 26);
          ssBoss = false;
          ssScore = (uint16_t)(ssScore + 100);
          ssWave++;
          ssWaveGap = 50;
          ssSpawnWave(ssWave);
        }
        continue;
      }
      // vs enemies
      for (uint8_t e = 0; e < SS_EN; e++) {
        if (!ssEn[e].alive) continue;
        int16_t ex = (int16_t)(ssEn[e].x + ssFormX);
        if (s->x + 2 > ex && s->x < ex + 9 && s->y + 3 > ssEn[e].y && s->y < ssEn[e].y + 9) {
          s->alive = false;
          if (ssEn[e].hp) ssEn[e].hp--;
          if (ssEn[e].hp == 0) {
            ssEn[e].alive = false;
            ssScore = (uint16_t)(ssScore + (ssEn[e].type == 2 ? 40 : (ssEn[e].type == 1 ? 30 : 20)));
            for (uint8_t k = 0; k < 3; k++)
              partsSpawn(PT_SPARK, (int16_t)(ex + 4), (int16_t)(ssEn[e].y + 4),
                         (int8_t)((int8_t)rnd(3) - 1), 0, 12);
            // wave cleared?
            bool any = false;
            for (uint8_t q = 0; q < SS_EN; q++) if (ssEn[q].alive) any = true;
            if (!any) {
              ssScore = (uint16_t)(ssScore + 100);
              ssWave++;
              ssWaveGap = 50;
              ssSpawnWave(ssWave);
            }
          }
          break;
        }
      }
    } else {
      // enemy shot vs player
      if (s->x + 2 > ssPX && s->x < ssPX + 11 && s->y + 3 > ssPY && s->y < ssPY + 9) {
        s->alive = false;
        ssHitPlayer();
      }
    }
  }

  // body collisions
  if (!ssInv) {
    for (uint8_t e = 0; e < SS_EN; e++) {
      if (!ssEn[e].alive) continue;
      int16_t ex = (int16_t)(ssEn[e].x + ssFormX);
      if (ssPX + 11 > ex && ssPX < ex + 9 && ssPY + 9 > ssEn[e].y && ssPY < ssEn[e].y + 9) {
        ssHitPlayer(); ssEn[e].alive = false; break;
      }
      if (ssEn[e].y + (ssFormT >> 4) > SCREEN_H - 4) { ssHitPlayer(); }
    }
    if (ssBoss && ssPX + 11 > ssBossX && ssPX < ssBossX + 46 &&
        ssPY + 9 > ssBossY && ssPY < ssBossY + 22) ssHitPlayer();
  }

  // formation slow descent over the course of the wave is applied in draw
  partsUpdate();
}

static void ssDrawEnemy(int16_t x, int16_t y, uint8_t type, uint8_t frame) {
  uint16_t col = (type == 0) ? C_PINK : ((type == 1) ? C_CYAN : C_GREEN);
  if (type == 0) {
    fb.fillRect(x, y + 2, 9, 5, col);
    fb.fillRect((int16_t)(x + 2), y, 5, 9, col);
    fb.drawPixel((int16_t)(x + 2 + frame), (int16_t)(y + 4), P_EYE);
    fb.drawPixel((int16_t)(x + 6 - frame), (int16_t)(y + 4), P_EYE);
    fb.fillRect(x, (int16_t)(y + 8), 2, 1, col);
    fb.fillRect((int16_t)(x + 7), (int16_t)(y + 8), 2, 1, col);
  } else if (type == 1) {
    fb.fillRect((int16_t)(x + 1), y + 1, 7, 6, col);
    fb.fillRect(x, (int16_t)(y + 3), 9, 3, col);
    fb.drawPixel((int16_t)(x + 3), (int16_t)(y + 3), P_EYE);
    fb.drawPixel((int16_t)(x + 6), (int16_t)(y + 3), P_EYE);
    fb.fillRect(x, (int16_t)(y + 7), 2, 2, col);
    fb.fillRect((int16_t)(x + 7), (int16_t)(y + 7), 2, 2, col);
  } else {
    fb.fillRect((int16_t)(x + 2), y, 5, 3, col);
    fb.fillRect(x, (int16_t)(y + 3), 9, 4, col);
    fb.fillRect((int16_t)(x + 1), (int16_t)(y + 7), 2, 2, col);
    fb.fillRect((int16_t)(x + 6), (int16_t)(y + 7), 2, 2, col);
    fb.drawPixel((int16_t)(x + 4), (int16_t)(y + 4), P_EYE);
  }
}

static void ssDraw(void) {
  fb.fillScreen(RGB(6, 6, 18));
  // starfield (two parallax layers, pseudo-random but fixed)
  for (uint8_t i = 0; i < 24; i++) {
    uint8_t sx = (uint8_t)((i * 37 + 5) % SCREEN_W);
    uint8_t sy = (uint8_t)((i * 53 + 11) % SCREEN_H);
    uint16_t c = ((millis() / 250 + i) & 1) ? RGB(190, 190, 230) : RGB(90, 90, 140);
    uint8_t spd = (i & 1) ? 22 : 60;      // two parallax speeds while playing
    uint8_t fall = (ssPhase == GP_PLAY) ? (uint8_t)((millis() / spd) % SCREEN_H) : 0;
    fb.drawPixel(sx, (int16_t)((sy + fall) % SCREEN_H), c);
  }

  // enemies
  uint8_t frame = (uint8_t)((millis() / 300) & 1);
  for (uint8_t e = 0; e < SS_EN; e++) {
    if (!ssEn[e].alive) continue;
    int16_t ex = (int16_t)(ssEn[e].x + ssFormX);
    int16_t ey = (int16_t)(ssEn[e].y + (ssFormT >> 4) * 3);
    ssDrawEnemy(ex, ey, ssEn[e].type, frame);
  }

  // boss
  if (ssBoss) {
    fb.fillRoundRect(ssBossX, ssBossY, 46, 20, 5, RGB(120, 60, 200));
    fb.drawRoundRect(ssBossX, ssBossY, 46, 20, 5, C_PURPLE);
    fb.fillCircle((int16_t)(ssBossX + 12), (int16_t)(ssBossY + 10), 3, C_RED);
    fb.fillCircle((int16_t)(ssBossX + 34), (int16_t)(ssBossY + 10), 3, C_RED);
    fb.fillRect((int16_t)(ssBossX + 18), (int16_t)(ssBossY + 14), 10, 3, RGB(60, 30, 110));
    // boss health bar under HUD
    barDraw(30, 14, 100, 4, (int16_t)(ssBossHp * 100 / ssBossMax), C_PURPLE, RGB(40, 40, 56));
  }

  // shots
  for (uint8_t i = 0; i < SS_PSHOTS + SS_ESHOTS; i++) {
    if (!ssShot[i].alive) continue;
    if (ssShot[i].mine) fb.fillRect(ssShot[i].x, ssShot[i].y, 2, 5, C_GOLD);
    else fb.fillRect(ssShot[i].x, ssShot[i].y, 3, 5, C_PINK);
  }

  // player ship (blink while invincible)
  if (!(ssInv && (ssInv & 3))) {
    int16_t x = ssPX, y = ssPY;
    fb.fillTriangle((int16_t)(x + 5), y, x, (int16_t)(y + 9), (int16_t)(x + 10), (int16_t)(y + 9), C_CYAN);
    fb.fillRect((int16_t)(x + 4), (int16_t)(y + 4), 3, 4, RGB(30, 80, 120));
    fb.fillTriangle((int16_t)(x + 3), (int16_t)(y + 9), (int16_t)(x + 7), (int16_t)(y + 9),
                    (int16_t)(x + 5), (int16_t)(y + 13 - ((millis() / 90) & 1) * 2), C_ACCENT);
  }
  partsDraw();

  hudDraw("NOVA STRIKE", ssScore);
  for (uint8_t i = 0; i < ssLives; i++)
    fb.fillTriangle((int16_t)(118 + i * 8), 2, (int16_t)(115 + i * 8), 8,
                    (int16_t)(121 + i * 8), 8, C_CYAN);
  char wb[8];
  snprintf(wb, sizeof(wb), "W%u", (unsigned)ssWave);
  textAt(64, 3, wb, C_CYAN, 1);

  if (ssWaveGap) {
    if ((millis() / 200) & 1) {
      textCenter(56, ssBoss ? "BOSS INCOMING" : "WAVE CLEARED!", C_GOLD, 2);
    }
  }
  if (ssPhase == GP_READY) {
    dimScreen(1);
    panel(18, 36, 124, 56, C_PANEL, C_EDGE);
    textCenter(42, "NOVA STRIKE", C_ACCENT, 2);
    textCenter(62, "JOYSTICK=MOVE", C_TEXT, 1);
    textCenter(70, "BTN=FIRE (TAP FAST)", C_TEXT, 1);
    if ((millis() / 400) & 1) textCenter(82, "PRESS TO LAUNCH", C_CYAN, 1);
  } else if (ssPhase == GP_OVER) {
    overOverlay("GAME OVER", ssScore, bestScore[G_SPACE], C_RED);
  }
}
// ============================================================================
//  PART 7 - GAME 7 "FLIP DROP" (gravity flip) + GAME 8 "BRICK BLAST"
// ============================================================================

// ===========================================================================
//  GAME 7 - FLIP DROP   (original gravity-flipping obstacle runner)
//    * ride floor or ceiling, BTN flips gravity
//    * procedural obstacles (floor / ceiling / narrowing combos), coins
//    * scrolling tunnel, increasing speed, distance score, game over
// ===========================================================================
#define FP_CEIL  18
#define FP_FLOOR 118
#define FP_OBS   4

struct FpObs { int16_t x; int16_t th; int16_t bh; int8_t coin; };  // th/bh = block heights
FpObs fpObs[FP_OBS];
uint8_t fpPhase = GP_READY;
int16_t fpY = FP_FLOOR - 8;
int8_t  fpG = 1;          // gravity direction: +1 down, -1 up
int8_t  fpVy = 0;
int16_t fpSpeed = 2;
int32_t fpDist = 0;
uint16_t fpScore = 0, fpCoins = 0;
uint8_t fpFlash = 0;
int16_t fpTrail[3][2];

static void fpRecycle(FpObs *o, int16_t spawnX) {
  o->x = spawnX;
  uint8_t playH = (uint8_t)(FP_FLOOR - FP_CEIL);
  bool dbl = (rnd(100) < 22 && fpDist > 400);
  if (dbl) {
    // narrowing passage: a block from the ceiling AND one from the floor
    uint8_t h1 = (uint8_t)(16 + rnd(14));
    uint8_t h2 = (uint8_t)(16 + rnd(14));
    if ((int16_t)(h1 + h2) > playH - 38) h2 = (uint8_t)(playH - 38 - h1);
    o->th = h1;
    o->bh = h2;
    o->coin = (int8_t)(FP_CEIL + h1 + 10 + rnd(30));
    return;
  }
  bool top = (rnd(100) < 50);
  uint8_t h = (uint8_t)(22 + rnd(16) + (fpDist > 900 ? 6 : 0));
  if (h > 46) h = 46;
  o->th = top ? (int16_t)h : 0;
  o->bh = top ? 0 : (int16_t)h;
  o->coin = (rnd(100) < 45) ? (int8_t)(FP_CEIL + 14 + rnd(66)) : -1;
}

static void fpInit(void) {
  fpPhase = GP_READY; fpY = FP_FLOOR - 8; fpG = 1; fpVy = 0;
  fpSpeed = 2; fpDist = 0; fpScore = 0; fpCoins = 0; fpFlash = 0;
  memset(fpTrail, 0, sizeof(fpTrail));
  for (uint8_t i = 0; i < FP_OBS; i++) fpRecycle(&fpObs[i], (int16_t)(SCREEN_W + 30 + i * 84));
  partsClear();
}

static bool fpBoxHit(int16_t x, int16_t y, int16_t w, int16_t h) {
  return (38 > x && 30 < x + w && fpY + 8 > y && fpY < y + h);
}

static void fpUpdate(void) {
  if (fpPhase == GP_READY) {
    if (J.shortPress) { fpPhase = GP_PLAY; markActivity(); }
    return;
  }
  if (fpPhase == GP_OVER) {
    partsUpdate();
    if (J.shortPress) { fpInit(); markActivity(); }
    return;
  }

  // ---- GP_PLAY ----
  markActivity();

  if (J.press) {                       // flip gravity
    fpG = (int8_t)-fpG;
    fpVy = (int8_t)(fpG * 1);
    fpFlash = 3;
    partsSpawn(PT_SPARK, 34, (int16_t)(fpY + 4), 0, 0, 8);
  }

  // physics
  fpVy = (int8_t)(fpVy + fpG);
  if (fpVy > 5) fpVy = 5;
  if (fpVy < -5) fpVy = -5;
  fpY = (int16_t)(fpY + fpVy);
  if (fpG > 0 && fpY + 8 >= FP_FLOOR) { fpY = FP_FLOOR - 8; fpVy = 0; }
  if (fpG < 0 && fpY <= FP_CEIL)      { fpY = FP_CEIL; fpVy = 0; }

  // scroll + difficulty
  fpDist += fpSpeed;
  fpSpeed = (int16_t)(2 + fpDist / 700);
  if (fpSpeed > 4) fpSpeed = 4;
  fpScore = (uint16_t)(fpDist / 6 + fpCoins * 25);

  int16_t maxX = -60;
  for (uint8_t i = 0; i < FP_OBS; i++) {
    FpObs *o = &fpObs[i];
    o->x = (int16_t)(o->x - fpSpeed);
    if (o->x > maxX) maxX = o->x;
    int16_t th = o->th, bh = o->bh;
    // collisions (player box 30..38, fpY..fpY+8) vs the top / bottom blocks
    if (th && fpBoxHit(o->x, FP_CEIL, 16, th))   { fpPhase = GP_OVER; shakeAdd(4); }
    if (bh && fpBoxHit(o->x, (int16_t)(FP_FLOOR - bh), 16, bh)) { fpPhase = GP_OVER; shakeAdd(4); }
    if (fpPhase == GP_OVER) {
      updateBest(G_FLIP, fpScore);
      for (uint8_t k = 0; k < 5; k++)
        partsSpawn(PT_SMOKE, 34, (int16_t)(fpY + 4), (int8_t)((int8_t)rnd(5) - 2),
                   (int8_t)((int8_t)rnd(3) - 1), 20);
      return;
    }
    // coin pickup
    if (o->coin >= 0 && 38 > o->x - 6 && 30 < o->x + 16) {
      int16_t cy = o->coin;
      if (fpY + 8 > cy - 4 && fpY < cy + 4) {
        o->coin = -1;
        fpCoins++;
        partsSpawn(PT_COIN, 34, cy, 0, -1, 14);
      }
    }
    // recycle past the left edge
    if (o->x < -40) fpRecycle(o, (int16_t)(maxX + 76 + rnd(30)));
  }
  if (fpFlash) fpFlash--;

  // trail
  fpTrail[2][0] = fpTrail[1][0]; fpTrail[2][1] = fpTrail[1][1];
  fpTrail[1][0] = fpTrail[0][0]; fpTrail[1][1] = fpTrail[0][1];
  fpTrail[0][0] = 34; fpTrail[0][1] = (int16_t)(fpY + 4);
  partsUpdate();
}

static void fpDraw(void) {
  fb.fillScreen(RGB(10, 8, 24));
  // scrolling grid backdrop
  int16_t gx = (int16_t)(-(fpDist % 24));
  for (int16_t x = gx; x < SCREEN_W; x += 24) fb.drawFastVLine(x, FP_CEIL, FP_FLOOR - FP_CEIL, RGB(22, 18, 44));
  for (int16_t y = FP_CEIL; y < FP_FLOOR; y += 24) fb.drawFastHLine(0, y, SCREEN_W, RGB(22, 18, 44));

  // surfaces (rails with teeth)
  fb.fillRect(0, 0, SCREEN_W, FP_CEIL, RGB(40, 34, 70));
  fb.fillRect(0, FP_FLOOR, SCREEN_W, SCREEN_H - FP_FLOOR, RGB(40, 34, 70));
  fb.fillRect(0, FP_CEIL - 2, SCREEN_W, 2, C_PURPLE);
  fb.fillRect(0, FP_FLOOR, SCREEN_W, 2, C_PURPLE);
  for (int16_t x = (int16_t)(-(fpDist % 10)); x < SCREEN_W; x += 10) {
    fb.fillRect(x, (int16_t)(FP_CEIL - 6), 5, 4, RGB(70, 60, 120));
    fb.fillRect(x, (int16_t)(FP_FLOOR + 2), 5, 4, RGB(70, 60, 120));
  }

  // obstacles (neon blocks)
  for (uint8_t i = 0; i < FP_OBS; i++) {
    FpObs *o = &fpObs[i];
    if (o->x > SCREEN_W || o->x < -40) continue;
    int16_t th = o->th, bh = o->bh;
    if (th) {
      fb.fillRect(o->x, FP_CEIL, 16, th, RGB(150, 60, 190));
      fb.fillRect(o->x, (int16_t)(FP_CEIL + th - 3), 16, 3, C_PINK);
      fb.drawFastVLine((int16_t)(o->x + 3), FP_CEIL, th, RGB(190, 110, 230));
    }
    if (bh) {
      fb.fillRect(o->x, (int16_t)(FP_FLOOR - bh), 16, bh, RGB(150, 60, 190));
      fb.fillRect(o->x, (int16_t)(FP_FLOOR - bh), 16, 3, C_PINK);
      fb.drawFastVLine((int16_t)(o->x + 3), (int16_t)(FP_FLOOR - bh), bh, RGB(190, 110, 230));
    }
    // coin
    if (o->coin >= 0) {
      uint8_t ph = (uint8_t)(((millis() / 120) + i) & 3);
      fb.fillEllipse((int16_t)(o->x + 8), o->coin, (ph < 2) ? 3 : 1, 3, C_GOLD);
      fb.drawEllipse((int16_t)(o->x + 8), o->coin, (ph < 2) ? 3 : 1, 3, RGB(180, 130, 0));
    }
  }

  // player cube + trail
  for (uint8_t t = 2; t > 0; t--) {
    if (fpTrail[t][0] || fpTrail[t][1])
      fb.fillRect((int16_t)(fpTrail[t][0] - 3), (int16_t)(fpTrail[t][1] - 3), 6, 6, RGB(30, 60, 90));
  }
  uint16_t cubeCol = (fpFlash) ? 0xFFFF : C_CYAN;
  fb.fillRoundRect(30, fpY, 8, 8, 2, cubeCol);
  fb.drawRoundRect(30, fpY, 8, 8, 2, RGB(20, 70, 100));
  // eye looks toward gravity
  int16_t ey = (int16_t)(fpG > 0 ? fpY + 5 : fpY + 2);
  fb.fillCircle(34, ey, 2, 0xFFFF);
  fb.drawPixel(35, ey, P_EYE);
  partsDraw();

  hudDraw("FLIP DROP", fpScore);
  textAt(58, 3, "COIN", C_DIM, 1);
  numRight(104, 3, fpCoins, C_GOLD, 1);
  // gravity direction indicator
  if (fpG > 0) fb.fillTriangle(146, 5, 143, 1, 149, 1, C_CYAN);
  else         fb.fillTriangle(146, 1, 143, 5, 149, 5, C_CYAN);

  if (fpPhase == GP_READY) {
    dimScreen(1);
    panel(18, 36, 124, 56, C_PANEL, C_EDGE);
    textCenter(42, "FLIP DROP", C_ACCENT, 2);
    textCenter(62, "BTN=FLIP GRAVITY", C_TEXT, 1);
    textCenter(70, "RIDE FLOOR + CEILING", C_TEXT, 1);
    if ((millis() / 400) & 1) textCenter(82, "PRESS TO START", C_CYAN, 1);
  } else if (fpPhase == GP_OVER) {
    overOverlay("SPLAT!", fpScore, bestScore[G_FLIP], C_RED);
  }
}

// ===========================================================================
//  GAME 8 - BRICK BLAST   (paddle + ball + brick rows)
//    * angled paddle deflection, brick hit flashes, 3 lives
//    * 3 levels with tougher layouts, win screen, restart
// ===========================================================================
#define BB_COLS 10
#define BB_ROWS 5
#define BB_BW   15
#define BB_BH   8
#define BB_BX   1          // left margin
#define BB_BY   18

uint8_t  bbBrick[BB_ROWS][BB_COLS];   // 0 = gone, 1..2 = hits left
uint8_t  bbPhase = GP_READY;
int16_t  bbPX = 67;                   // paddle left X
int32_t  bbBX = 80 * 8, bbBY = 100 * 8;   // ball pos in 1/8 px
int32_t  bbVX = 0, bbVY = 0;              // ball vel in 1/8 px/frame
int8_t   bbMag = 20;                  // speed magnitude (1/8 px/frame)
uint8_t  bbLives = 3, bbLevel = 1;
uint16_t bbScore = 0;
bool     bbStuck = true;
uint8_t  bbHitFlash = 0;
int16_t  bbFlashR = -1, bbFlashC = -1;

static void bbBuildLevel(uint8_t lvl) {
  for (uint8_t r = 0; r < BB_ROWS; r++)
    for (uint8_t c = 0; c < BB_COLS; c++) {
      uint8_t hp = 1;
      if (lvl >= 2 && r < 2) hp = 2;          // tougher top rows
      if (lvl >= 3 && r < 3) hp = 2;
      if (lvl >= 3 && (r == 4) && (c & 1)) hp = 0;   // gaps in bottom row
      bbBrick[r][c] = hp;
    }
}

static void bbInit(void) {
  bbPhase = GP_READY; bbPX = 67; bbLives = 3; bbScore = 0; bbLevel = 1;
  bbStuck = true; bbVX = bbVY = 0; bbMag = 20;
  bbBX = 80 * 8; bbBY = 100 * 8;
  bbBuildLevel(1);
  partsClear();
}

static void bbLaunch(void) {
  bbStuck = false;
  bbVY = (int32_t)-bbMag;
  bbVX = (int32_t)(bbMag / 2);
  if (rnd(100) < 50) bbVX = -bbVX;
}

static void bbBounceOffPaddle(void) {
  int16_t ballPx = (int16_t)(bbBX >> 3);
  int16_t rel = (int16_t)(ballPx - (bbPX + 13));   // -13..13 from centre
  int16_t vx = (int16_t)((rel * bbMag) / 14);
  if (vx > bbMag) vx = bbMag;
  if (vx < -bbMag) vx = -bbMag;
  if (vx >= -4 && vx <= 4) vx = (rel >= 0) ? 6 : -6;   // avoid dead-centre stalls
  bbVX = vx;
  bbVY = -((int32_t)bbMag - (abs(vx) / 4));
  if (bbVY > -14) bbVY = -14;
}

//  Brick AABB test; returns true on contact (and resolves the axis given).
static bool bbBrickHit(int16_t px, int16_t py, int8_t axis, int8_t dir) {
  for (uint8_t r = 0; r < BB_ROWS; r++) {
    for (uint8_t c = 0; c < BB_COLS; c++) {
      if (!bbBrick[r][c]) continue;
      int16_t bx = (int16_t)(BB_BX + c * (BB_BW + 1));
      int16_t by = (int16_t)(BB_BY + r * (BB_BH + 1));
      if (px + 5 > bx && px < bx + BB_BW && py + 5 > by && py < by + BB_BH) {
        if (bbBrick[r][c] > 1) {
          bbBrick[r][c]--;
        } else {
          bbBrick[r][c] = 0;
          bbScore = (uint16_t)(bbScore + (uint16_t)((BB_ROWS - r) * 10));
          partsSpawn(PT_SPARK, (int16_t)(bx + 7), (int16_t)(by + 4), 0, 0, 10);
        }
        bbFlashR = (int16_t)r; bbFlashC = (int16_t)c; bbHitFlash = 4;
        if (axis == 0) bbVX = -bbVX; else bbVY = -bbVY;
        (void)dir;
        return true;
      }
    }
  }
  return false;
}

static void bbUpdate(void) {
  if (bbPhase == GP_READY) {
    if (J.shortPress) { bbPhase = GP_PLAY; markActivity(); }
    return;
  }
  if (bbPhase == GP_CLEAR) {
    partsUpdate();
    if (J.shortPress) {
      bbLevel++;
      if (bbLevel > 3) { bbPhase = GP_WIN; confettiBurst(80, 60); }
      else {
        bbBuildLevel(bbLevel);
        bbMag = (int8_t)(20 + bbLevel * 4);
        bbStuck = true; bbVX = bbVY = 0;
        bbBX = (int32_t)((bbPX + 13) * 8); bbBY = 100 * 8;
        bbPhase = GP_PLAY;
      }
      markActivity();
    }
    return;
  }
  if (bbPhase == GP_WIN) {
    partsUpdate();
    if (J.shortPress) { bbInit(); markActivity(); }
    return;
  }
  if (bbPhase == GP_OVER) {
    if (J.shortPress) { bbInit(); markActivity(); }
    return;
  }

  // ---- GP_PLAY ----
  markActivity();

  // paddle (digital steering = precise at this size)
  if (J.dirX < 0) bbPX = (int16_t)(bbPX - 4);
  if (J.dirX > 0) bbPX = (int16_t)(bbPX + 4);
  bbPX = (int16_t)clampi(bbPX, 1, SCREEN_W - 27);

  if (bbStuck) {
    bbBX = (int32_t)((bbPX + 13) * 8);
    bbBY = 100 * 8;
    if (J.press) bbLaunch();
  } else {
    // ball position is kept in 1/8 px units; velocity is 1/8 px per frame
    int32_t mvX = bbVX, mvY = bbVY;

    bbBX += mvX;
    int16_t bxp = (int16_t)(bbBX >> 3);
    int16_t byp = (int16_t)(bbBY >> 3);
    if (bbBX < 1 * 8)       { bbBX = 1 * 8; bbVX = -bbVX; }
    if (bbBX > (SCREEN_W - 6) * 8) { bbBX = (SCREEN_W - 6) * 8; bbVX = -bbVX; }
    if (bbBrickHit((int16_t)(bbBX >> 3), byp, 0, 0)) bbBX -= mvX;   // undo x move

    bbBY += mvY;
    bxp = (int16_t)(bbBX >> 3);
    byp = (int16_t)(bbBY >> 3);
    if (bbBY < 13 * 8) { bbBY = 13 * 8; bbVY = -bbVY; }            // bounce off HUD line
    if (bbBrickHit(bxp, byp, 1, 0)) bbBY -= mvY;                    // undo y move

    // paddle deflection
    bxp = (int16_t)(bbBX >> 3);
    byp = (int16_t)(bbBY >> 3);
    if (bbVY > 0 && byp + 5 >= 116 && byp <= 121 &&
        bxp + 5 > bbPX && bxp < bbPX + 26) {
      bbBY = (116 - 5) * 8;              // rest just above the paddle
      bbBounceOffPaddle();
    }

    // bottom = life lost
    if (bbBY > 132 * 8) {
      bbLives--;
      if (bbLives == 0) {
        bbPhase = GP_OVER;
        updateBest(G_BRICK, bbScore);
      } else {
        bbStuck = true; bbVX = bbVY = 0;
        bbBX = (int32_t)((bbPX + 13) * 8); bbBY = 100 * 8;
      }
    }
  }

  // level cleared?
  bool any = false;
  for (uint8_t r = 0; r < BB_ROWS; r++)
    for (uint8_t c = 0; c < BB_COLS; c++)
      if (bbBrick[r][c]) any = true;
  if (!any) {
    bbPhase = GP_CLEAR;
    confettiBurst(80, 50);
    updateBest(G_BRICK, bbScore);
  }

  if (bbHitFlash) bbHitFlash--;
  partsUpdate();
}

static void bbDraw(void) {
  fb.fillScreen(C_BG);
  // subtle backdrop stripes
  for (int16_t y = 14; y < SCREEN_H; y += 8) fb.drawFastHLine(0, y, SCREEN_W, RGB(13, 13, 26));

  static const uint16_t rowCol[BB_ROWS] = { C_RED, C_ACCENT, C_GOLD, C_GREEN, C_CYAN };
  for (uint8_t r = 0; r < BB_ROWS; r++) {
    for (uint8_t c = 0; c < BB_COLS; c++) {
      if (!bbBrick[r][c]) continue;
      int16_t bx = (int16_t)(BB_BX + c * (BB_BW + 1));
      int16_t by = (int16_t)(BB_BY + r * (BB_BH + 1));
      uint16_t col = rowCol[r];
      if (bbBrick[r][c] == 1 && bbLevel >= 2 && r < 2) {
        // damaged look
        col = (uint16_t)((col & 0xF7DE) >> 1);      // dimmed
      }
      if (bbHitFlash && bbFlashR == (int16_t)r && bbFlashC == (int16_t)c) col = 0xFFFF;
      fb.fillRect(bx, by, BB_BW, BB_BH, col);
      fb.fillRect(bx, by, BB_BW, 2, RGB(255, 255, 255));
      fb.fillRect(bx, (int16_t)(by + BB_BH - 2), BB_BW, 2, RGB(40, 40, 60));
      // damage crack
      if (bbBrick[r][c] == 1 && bbLevel >= 2 && r < 2) {
        fb.drawPixel((int16_t)(bx + 4), (int16_t)(by + 3), RGB(40, 40, 60));
        fb.drawPixel((int16_t)(bx + 5), (int16_t)(by + 4), RGB(40, 40, 60));
        fb.drawPixel((int16_t)(bx + 10), (int16_t)(by + 5), RGB(40, 40, 60));
      }
    }
  }

  // paddle
  fb.fillRoundRect(bbPX, 116, 26, 5, 2, C_CYAN);
  fb.fillRoundRect((int16_t)(bbPX + 2), 116, 22, 2, 1, RGB(170, 240, 255));

  // ball (+ small motion trail)
  int16_t bxp = (int16_t)(bbBX >> 3), byp = (int16_t)(bbBY >> 3);
  if (!bbStuck) {
    fb.fillRect((int16_t)(bxp - (bbVX > 0 ? 3 : -3)), (int16_t)(byp - (bbVY > 0 ? 3 : -3)), 3, 3, RGB(90, 90, 130));
  }
  fb.fillCircle((int16_t)(bxp + 2), (int16_t)(byp + 2), 3, 0xFFFF);
  fb.drawPixel((int16_t)(bxp + 1), (int16_t)(byp + 1), RGB(200, 200, 220));
  partsDraw();

  hudDraw("BRICK BLAST", bbScore);
  char lv[8];
  snprintf(lv, sizeof(lv), "L%u", (unsigned)bbLevel);
  textAt(66, 3, lv, C_CYAN, 1);
  for (uint8_t i = 0; i < bbLives; i++) fb.fillCircle((int16_t)(124 + i * 9), 6, 3, C_PINK);

  if (bbPhase == GP_READY) {
    dimScreen(1);
    panel(18, 36, 124, 56, C_PANEL, C_EDGE);
    textCenter(42, "BRICK BLAST", C_ACCENT, 2);
    textCenter(62, "L/R=MOVE PADDLE", C_TEXT, 1);
    if ((millis() / 400) & 1) textCenter(70, "BTN=LAUNCH BALL", C_CYAN, 1);
    textCenter(82, "CLEAR 3 LEVELS!", C_DIM, 1);
  } else if (bbStuck && bbPhase == GP_PLAY) {
    if ((millis() / 400) & 1) textCenter(96, "BTN=LAUNCH", C_GOLD, 1);
  } else if (bbPhase == GP_CLEAR) {
    dimScreen(2);
    panel(24, 44, 112, 40, C_PANEL, C_GREEN);
    textCenter(50, "STAGE CLEAR!", C_GREEN, 2);
    if ((millis() / 400) & 1) textCenter(70, "PRESS=NEXT", C_CYAN, 1);
  } else if (bbPhase == GP_WIN) {
    dimScreen(2);
    panel(16, 36, 128, 56, C_PANEL, C_GOLD);
    textCenter(44, "BRICK MASTER!", C_GOLD, 2);
    textAt(38, 64, "SCORE", C_DIM, 1);
    numRight(124, 64, bbScore, 0xFFFF, 2);
    if ((millis() / 400) & 1) textCenter(84, "PRESS=PLAY AGAIN", C_CYAN, 1);
  } else if (bbPhase == GP_OVER) {
    overOverlay("GAME OVER", bbScore, bestScore[G_BRICK], C_RED);
  }
}
// ============================================================================
//  PART 8 - GAME 9 "CRYPT DASH" (top-down dungeon) + GAME 10 "2048"
// ============================================================================

// ===========================================================================
//  GAME 9 - CRYPT DASH   (compact top-down dungeon escape)
//    * smooth tile-based movement, walls, key + locked door, gems
//    * patrolling / chasing monsters, spikes, exit, 3 levels
//  Legend: '#' wall   '.' floor   'K' key   'D' door   'E' exit
//          'G' gem    'S' spikes  'p' start 'm' monster
// ===========================================================================
#define DC_W 20
#define DC_H 14
#define DC_MON 3

struct DcLv { const char *rows[DC_H]; };
const DcLv dcLv[3] = {
  { { "####################",
      "#p..........#......#",
      "#....#####..#......#",
      "#....#......#..G...#",
      "#....#..G...#......#",
      "#...........#......#",
      "#...........D......#",
      "#...####....#......#",
      "#.....K.....#......#",
      "#...........#..m...#",
      "#...#####...#......#",
      "#...G.......#..E...#",
      "#....m......#......#",
      "####################" } },
  { { "####################",
      "#p....G.#....G.....#",
      "#.......#..####....#",
      "#.......#..........#",
      "#..K....#.m........#",
      "#.......#..........#",
      "#..####.#.#####....#",
      "#.......D..........#",
      "#.#####.#.#####....#",
      "#...m...#..........#",
      "#.......#....S.....#",
      "#.......#.........E#",
      "#.......#.G........#",
      "####################" } },
  { { "####################",
      "#p........#........#",
      "#.####....#..G.....#",
      "#.....#...#........#",
      "#.K...#...#####....#",
      "#.....#...#....S...#",
      "#.....#..mD........#",
      "#.........#.#####..#",
      "#.######..#........#",
      "#...G.....#.....m..#",
      "#.........#####....#",
      "#..S......#....E...#",
      "#.........#........#",
      "####################" } }
};

char dcMap[DC_H][DC_W];
uint8_t dcPhase = GP_READY;
uint8_t dcLevel = 0, dcLives = 3;
uint16_t dcScore = 0;
int32_t dcXQ = 16 * 8, dcYQ = 20 * 8;
int8_t  dcDirX = 0, dcDirY = 0;
bool    dcHasKey = false;
uint8_t dcMsgT = 0;                  // "NEED KEY" message timer
uint8_t dcDeadT = 0;
struct DcMon { int32_t x, y; int8_t dx, dy; uint8_t think; bool alive; };
DcMon dcMon[DC_MON];
uint8_t dcMonN = 0;
int16_t dcExitX = 0, dcExitY = 0;

static char dcTileAtPx(int16_t px, int16_t py) {
  int16_t tx = (int16_t)(px / 8), ty = (int16_t)((py - 12) / 8);
  if (tx < 0 || tx >= DC_W || ty < 0 || ty >= DC_H) return '#';
  return dcMap[ty][tx];
}
static bool dcSolidPx(int16_t px, int16_t py) {
  char c = dcTileAtPx(px, py);
  return (c == '#' || c == 'D');
}

//  Player box: 6x6 at (x, y)
static bool dcCanStand(int16_t x, int16_t y) {
  if (x < 1 || y < 13 || x + 6 > SCREEN_W - 1 || y + 6 > 12 + DC_H * 8 - 1) return false;
  return !dcSolidPx(x, y) && !dcSolidPx((int16_t)(x + 5), y) &&
         !dcSolidPx(x, (int16_t)(y + 5)) && !dcSolidPx((int16_t)(x + 5), (int16_t)(y + 5));
}

//  Generic 6x6 wall test at screen pixel coordinates (used by monsters)
static bool dcBoxSolid(int16_t x, int16_t y) {
  return dcSolidPx(x, y) || dcSolidPx((int16_t)(x + 5), y) ||
         dcSolidPx(x, (int16_t)(y + 5)) || dcSolidPx((int16_t)(x + 5), (int16_t)(y + 5));
}

static void dcLoadLevel(uint8_t lvl) {
  for (uint8_t y = 0; y < DC_H; y++)
    for (uint8_t x = 0; x < DC_W; x++) {
      char c = dcLv[lvl].rows[y][x];
      dcMap[y][x] = (c == 0) ? '.' : c;
    }
  dcMonN = 0; dcHasKey = false; dcMsgT = 0; dcDeadT = 0;
  for (uint8_t y = 0; y < DC_H; y++) {
    for (uint8_t x = 0; x < DC_W; x++) {
      char c = dcMap[y][x];
      int16_t sx = (int16_t)(x * 8), sy = (int16_t)(12 + y * 8);
      if (c == 'p') {
        dcXQ = (int32_t)(sx * 8); dcYQ = (int32_t)(sy * 8);
        dcMap[y][x] = '.';
      } else if (c == 'E') {
        dcExitX = sx; dcExitY = sy;
      } else if (c == 'm' && dcMonN < DC_MON) {
        dcMon[dcMonN].x = (int32_t)(sx * 8);
        dcMon[dcMonN].y = (int32_t)(sy * 8);
        dcMon[dcMonN].dx = (int8_t)((rnd(100) < 50) ? -8 : 8);
        dcMon[dcMonN].dy = 0;
        dcMon[dcMonN].think = (uint8_t)(30 + rnd(60));
        dcMon[dcMonN].alive = true;
        dcMap[y][x] = '.';
        dcMonN++;
      }
    }
  }
  dcPhase = GP_PLAY;
}

static void dcInit(void) {
  dcLevel = 0; dcLives = 3; dcScore = 0;
  partsClear();
  dcLoadLevel(0);
  dcPhase = GP_READY;
}

static void dcKill(void) {
  if (dcPhase != GP_PLAY) return;
  dcPhase = GP_DEAD; dcDeadT = 0;
  shakeAdd(3);
  for (uint8_t i = 0; i < 4; i++)
    partsSpawn(PT_SMOKE, (int16_t)(dcXQ >> 3), (int16_t)(dcYQ >> 3), 0, 0, 18);
}

static void dcUpdate(void) {
  if (dcPhase == GP_READY) {
    if (J.shortPress) { dcLoadLevel(dcLevel); dcPhase = GP_PLAY; markActivity(); }
    return;
  }
  if (dcPhase == GP_OVER) {
    if (J.shortPress) { dcInit(); markActivity(); }
    return;
  }
  if (dcPhase == GP_WIN) {
    partsUpdate();
    if (J.shortPress) { dcInit(); markActivity(); }
    return;
  }
  if (dcPhase == GP_CLEAR) {
    partsUpdate();
    if (J.shortPress) {
      dcLevel++;
      if (dcLevel >= 3) { dcPhase = GP_WIN; confettiBurst(80, 60); }
      else { dcLoadLevel(dcLevel); dcPhase = GP_PLAY; }
      markActivity();
    }
    return;
  }
  if (dcPhase == GP_DEAD) {
    dcDeadT++;
    partsUpdate();
    if (dcDeadT > 30) {
      if (dcLives > 1) { dcLives--; dcLoadLevel(dcLevel); dcPhase = GP_PLAY; }
      else { dcLives = 0; dcPhase = GP_OVER; updateBest(G_CRYPT, dcScore); }
    }
    return;
  }

  // ---- GP_PLAY ----
  markActivity();
  dcDirX = J.dirX; dcDirY = J.dirY;

  // smooth movement (12/8 px per frame = 1.5 px/frame), axis independent
  int32_t step = 12;
  int32_t nqx = dcXQ + (int32_t)dcDirX * step;
  int32_t nqy = dcYQ + (int32_t)dcDirY * step;
  int16_t cx = (int16_t)(dcXQ >> 3), cy = (int16_t)(dcYQ >> 3);
  if (dcDirX && dcCanStand((int16_t)(nqx >> 3), cy)) dcXQ = nqx;
  if (dcDirY && dcCanStand(cx, (int16_t)(nqy >> 3))) dcYQ = nqy;

  int16_t px = (int16_t)(dcXQ >> 3), py = (int16_t)(dcYQ >> 3);
  int16_t tx = (int16_t)((px + 3) / 8), ty = (int16_t)((py + 3 - 12) / 8);

  // pickups
  if (tx >= 0 && tx < DC_W && ty >= 0 && ty < DC_H) {
    char c = dcMap[ty][tx];
    if (c == 'K') {
      dcHasKey = true; dcMap[ty][tx] = '.';
      partsSpawn(PT_STAR, (int16_t)((tx * 8) + 4), (int16_t)(12 + ty * 8 + 4), 0, -1, 16);
      dcMsgT = 0;
    } else if (c == 'G') {
      dcMap[ty][tx] = '.';
      dcScore = (uint16_t)(dcScore + 50);
      partsSpawn(PT_COIN, (int16_t)((tx * 8) + 4), (int16_t)(12 + ty * 8 + 4), 0, -1, 16);
    } else if (c == 'S') {
      dcKill(); return;
    } else if (c == 'E') {
      dcScore = (uint16_t)(dcScore + 150);
      dcPhase = GP_CLEAR;
      confettiBurst((int16_t)(tx * 8 + 4), (int16_t)(12 + ty * 8 + 4));
      return;
    }
  }

  // interact: open an adjacent door with the key
  if (J.press) {
    bool doorNear = false, opened = false;
    for (int8_t dy = -1; dy <= 1 && !opened; dy++)
      for (int8_t dx = -1; dx <= 1 && !opened; dx++) {
        int16_t nx = (int16_t)(tx + dx), ny = (int16_t)(ty + dy);
        if (nx < 0 || nx >= DC_W || ny < 0 || ny >= DC_H) continue;
        if (dcMap[ny][nx] == 'D') {
          doorNear = true;
          if (dcHasKey) {
            dcMap[ny][nx] = '.';
            dcHasKey = false;
            dcScore = (uint16_t)(dcScore + 25);
            opened = true;
            shakeAdd(2);
            for (uint8_t i = 0; i < 5; i++)
              partsSpawn(PT_SPARK, (int16_t)(nx * 8 + 4), (int16_t)(12 + ny * 8 + 4), 0, 0, 14);
          }
        }
      }
    if (doorNear && !opened) dcMsgT = 70;   // no key (or nothing happened)
  }
  if (dcMsgT) dcMsgT--;

  // monsters
  for (uint8_t i = 0; i < dcMonN; i++) {
    DcMon *m = &dcMon[i];
    if (!m->alive) continue;
    int32_t mdx = (int32_t)px - m->x, mdy = (int32_t)py - m->y;
    int32_t adx = (mdx < 0) ? -mdx : mdx, ady = (mdy < 0) ? -mdy : mdy;
    bool chase = (adx < 46 * 8 && ady < 46 * 8);
    int8_t spx = 0, spy = 0;
    if (chase) {
      spx = (int8_t)((mdx > 0) ? 10 : -10);
      spy = (int8_t)((mdy > 0) ? 10 : -10);
      if (adx > ady) spy = (int8_t)(spy / 3); else spx = (int8_t)(spx / 3);
    } else {
      if (--m->think == 0) {
        m->think = (uint8_t)(30 + rnd(60));
        if (rnd(100) < 50) { m->dx = (int8_t)((rnd(100) < 50) ? -8 : 8); m->dy = 0; }
        else               { m->dy = (int8_t)((rnd(100) < 50) ? -8 : 8); m->dx = 0; }
      }
      spx = m->dx; spy = m->dy;
    }
    // try to move, sliding along walls (both axes independent)
    int16_t monX = (int16_t)(m->x >> 3), monY = (int16_t)(m->y >> 3);
    int32_t nx = m->x + spx;
    if (!dcBoxSolid((int16_t)(nx >> 3), monY)) m->x = nx;
    else if (!chase) { m->dx = (int8_t)-m->dx; m->think = 1; }
    monX = (int16_t)(m->x >> 3);
    int32_t ny = m->y + spy;
    if (!dcBoxSolid(monX, (int16_t)(ny >> 3))) m->y = ny;
    else if (!chase) { m->dy = (int8_t)-m->dy; m->think = 1; }
    monY = (int16_t)(m->y >> 3);

    // monster body box (6x6)
    if (monX + 6 > px && monX < px + 6 && monY + 6 > py && monY < py + 6) {
      dcKill(); return;
    }
  }

  partsUpdate();
}

static void dcDraw(void) {
  fb.fillScreen(RGB(14, 12, 24));

  for (uint8_t y = 0; y < DC_H; y++) {
    for (uint8_t x = 0; x < DC_W; x++) {
      char c = dcMap[y][x];
      int16_t sx = (int16_t)(x * 8), sy = (int16_t)(12 + y * 8);
      if (c == '#') {
        fb.fillRect(sx, sy, 8, 8, RGB(52, 46, 78));
        fb.drawRect(sx, sy, 8, 8, RGB(70, 62, 100));
        fb.drawPixel((int16_t)(sx + 2), (int16_t)(sy + 3), RGB(64, 56, 92));
        fb.drawPixel((int16_t)(sx + 5), (int16_t)(sy + 6), RGB(64, 56, 92));
      } else {
        fb.fillRect(sx, sy, 8, 8, RGB(24, 20, 40));
        if (((x + y) & 1) == 0) fb.drawPixel((int16_t)(sx + 7), (int16_t)(sy + 7), RGB(30, 26, 48));
        if (c == 'S') {
          fb.fillTriangle((int16_t)(sx + 1), (int16_t)(sy + 7), (int16_t)(sx + 3), (int16_t)(sy + 1),
                          (int16_t)(sx + 5), (int16_t)(sy + 7), RGB(190, 195, 215));
          fb.fillTriangle((int16_t)(sx + 4), (int16_t)(sy + 7), (int16_t)(sx + 6), (int16_t)(sy + 2),
                          (int16_t)(sx + 8), (int16_t)(sy + 7), RGB(150, 155, 180));
        } else if (c == 'G') {
          uint8_t ph = (uint8_t)(((millis() / 150)) & 1);
          fb.fillEllipse((int16_t)(sx + 4), (int16_t)(sy + 4), ph ? 3 : 2, 3, C_PINK);
          fb.drawPixel((int16_t)(sx + 3), (int16_t)(sy + 3), 0xFFFF);
        } else if (c == 'K') {
          fb.fillCircle((int16_t)(sx + 3), (int16_t)(sy + 3), 2, C_GOLD);
          fb.fillRect((int16_t)(sx + 4), (int16_t)(sy + 4), 3, 2, C_GOLD);
          fb.fillRect((int16_t)(sx + 6), (int16_t)(sy + 5), 1, 2, C_GOLD);
        } else if (c == 'D') {
          fb.fillRect(sx, sy, 8, 8, RGB(140, 96, 40));
          fb.drawRect(sx, sy, 8, 8, RGB(90, 60, 24));
          fb.fillCircle((int16_t)(sx + 6), (int16_t)(sy + 4), 1, C_GOLD);
        } else if (c == 'E') {
          uint8_t ph = (uint8_t)((millis() / 250) & 1);
          fb.fillRect(sx, sy, 8, 8, ph ? RGB(60, 220, 160) : RGB(30, 160, 120));
          fb.fillRect((int16_t)(sx + 2), (int16_t)(sy + 2), 4, 4, RGB(10, 60, 50));
        }
      }
    }
  }

  // monsters
  for (uint8_t i = 0; i < dcMonN; i++) {
    DcMon *m = &dcMon[i];
    if (!m->alive) continue;
    int16_t x = (int16_t)(m->x >> 3), y = (int16_t)(m->y >> 3);
    uint8_t ph = (uint8_t)((millis() / 200) & 1);
    fb.fillEllipse((int16_t)(x + 3), (int16_t)(y + 4 - ph), 4, 4, RGB(170, 60, 200));
    fb.drawEllipse((int16_t)(x + 3), (int16_t)(y + 4 - ph), 4, 4, RGB(90, 30, 120));
    fb.fillCircle((int16_t)(x + 2), (int16_t)(y + 3 - ph), 1, 0xFFFF);
    fb.fillCircle((int16_t)(x + 5), (int16_t)(y + 3 - ph), 1, 0xFFFF);
    fb.fillRect((int16_t)(x + 1), (int16_t)(y + 7), 2, 1, RGB(90, 30, 120));
    fb.fillRect((int16_t)(x + 5), (int16_t)(y + 7), 2, 1, RGB(90, 30, 120));
  }

  // player (blink while dying)
  if (!(dcPhase == GP_DEAD && (dcDeadT & 2))) {
    int16_t x = (int16_t)(dcXQ >> 3), y = (int16_t)(dcYQ >> 3);
    fb.fillRoundRect(x, y, 6, 6, 2, RGB(120, 230, 150));
    fb.drawRoundRect(x, y, 6, 6, 2, RGB(40, 130, 80));
    fb.drawPixel((int16_t)(x + (dcDirX >= 0 ? 4 : 1)), (int16_t)(y + 2), P_EYE);
    if (dcHasKey) {                       // key carried above the head
      fb.fillCircle((int16_t)(x + 3), (int16_t)(y - 4), 2, C_GOLD);
      fb.fillRect((int16_t)(x + 3), (int16_t)(y - 3), 3, 1, C_GOLD);
    }
  }
  partsDraw();

  hudDraw("CRYPT DASH", dcScore);
  for (uint8_t i = 0; i < dcLives; i++) drawHeartS((int16_t)(118 + i * 9), 6, C_PINK);
  char lv[8];
  snprintf(lv, sizeof(lv), "R%u", (unsigned)(dcLevel + 1));
  textAt(62, 3, lv, C_CYAN, 1);
  if (dcHasKey) textAt(84, 3, "KEY", C_GOLD, 1);

  if (dcMsgT) {
    if ((dcMsgT / 8) & 1) textCenter(60, "NEED THE KEY!", C_RED, 1);
  }

  if (dcPhase == GP_READY) {
    dimScreen(1);
    panel(18, 36, 124, 56, C_PANEL, C_EDGE);
    textCenter(42, "CRYPT DASH", C_ACCENT, 2);
    textCenter(62, "JOYSTICK=MOVE", C_TEXT, 1);
    textCenter(70, "BTN=OPEN DOOR W/ KEY", C_TEXT, 1);
    if ((millis() / 400) & 1) textCenter(82, "PRESS TO ENTER", C_CYAN, 1);
  } else if (dcPhase == GP_CLEAR) {
    dimScreen(2);
    panel(24, 44, 112, 40, C_PANEL, C_GREEN);
    textCenter(50, "ROOM CLEAR!", C_GREEN, 2);
    if ((millis() / 400) & 1) textCenter(70, "PRESS=NEXT ROOM", C_CYAN, 1);
  } else if (dcPhase == GP_WIN) {
    dimScreen(2);
    panel(16, 36, 128, 56, C_PANEL, C_GOLD);
    textCenter(44, "YOU ESCAPED!", C_GOLD, 2);
    textAt(38, 64, "SCORE", C_DIM, 1);
    numRight(124, 64, dcScore, 0xFFFF, 2);
    if ((millis() / 400) & 1) textCenter(84, "PRESS=PLAY AGAIN", C_CYAN, 1);
  } else if (dcPhase == GP_OVER) {
    overOverlay("CAUGHT!", dcScore, bestScore[G_CRYPT], C_RED);
  }
}

// ===========================================================================
//  GAME 10 - 2048   (compact number puzzle)
//    * 4x4 board, joystick swipes (edge-triggered so one flick = one move)
//    * score, session best, win at 2048, game-over detection
//    * BTN during play = restart (asks for a second tap to confirm);
//      HOLD (long press) = pause overlay with EXIT TO MENU
// ===========================================================================
uint16_t g2Board[4][4];
uint16_t g2Score = 0, g2Best = 0;
uint8_t g2Phase = GP_READY;
bool    g2Won = false;
uint8_t g2FlashT = 0;              // brief border pulse after a merge
uint8_t g2ConfirmT = 0;          // restart confirmation window

static int16_t g2CellX(uint8_t c) { return (int16_t)(27 + c * 27); }
static int16_t g2CellY(uint8_t r) { return (int16_t)(16 + r * 27); }

static void g2Spawn(void) {
  uint8_t empt[16], n = 0;
  for (uint8_t r = 0; r < 4; r++)
    for (uint8_t c = 0; c < 4; c++)
      if (!g2Board[r][c]) empt[n++] = (uint8_t)(r * 4 + c);
  if (!n) return;
  uint8_t pick = empt[rnd(n)];
  g2Board[pick / 4][pick % 4] = (rnd(100) < 90) ? 2 : 4;
}

static void g2Init(void) {
  memset(g2Board, 0, sizeof(g2Board));
  g2Score = 0; g2Best = bestScore[G_2048]; g2Won = false;
  g2FlashT = 0; g2ConfirmT = 0;
  g2Spawn(); g2Spawn();
  g2Phase = GP_READY;
  partsClear();
}

//  Slide one row left (values in a temp array); returns points scored.
static uint16_t g2SlideRow(uint16_t *row) {
  uint16_t tmp[4], out[4];
  uint8_t n = 0;
  for (uint8_t i = 0; i < 4; i++) if (row[i]) tmp[n++] = row[i];
  uint16_t pts = 0;
  uint8_t o = 0;
  for (uint8_t i = 0; i < n; i++) {
    if (i + 1 < n && tmp[i] == tmp[i + 1]) {
      out[o++] = (uint16_t)(tmp[i] * 2);
      pts = (uint16_t)(pts + tmp[i] * 2);
      i++;
    } else out[o++] = tmp[i];
  }
  while (o < 4) out[o++] = 0;
  for (uint8_t i = 0; i < 4; i++) row[i] = out[i];
  return pts;
}

static bool g2Move(int8_t dir) {   // 0=left 1=right 2=up 3=down
  uint16_t before[4][4];
  memcpy(before, g2Board, sizeof(g2Board));
  uint16_t pts = 0;
  uint16_t line[4];
  for (uint8_t i = 0; i < 4; i++) {
    for (uint8_t k = 0; k < 4; k++) {
      if (dir == 0) line[k] = g2Board[i][k];
      else if (dir == 1) line[k] = g2Board[i][3 - k];
      else if (dir == 2) line[k] = g2Board[k][i];
      else line[k] = g2Board[3 - k][i];
    }
    pts = (uint16_t)(pts + g2SlideRow(line));
    for (uint8_t k = 0; k < 4; k++) {
      uint16_t v = line[k];
      if (dir == 0) g2Board[i][k] = v;
      else if (dir == 1) g2Board[i][3 - k] = v;
      else if (dir == 2) g2Board[k][i] = v;
      else g2Board[3 - k][i] = v;
    }
  }
  bool moved = (memcmp(before, g2Board, sizeof(g2Board)) != 0);
  if (moved) {
    g2Score = (uint16_t)(g2Score + pts);
    if (g2Score > g2Best) g2Best = g2Score;
    g2Spawn();
    if (pts) { g2FlashT = 5; }
  }
  return moved;
}

static bool g2HasMoves(void) {
  for (uint8_t r = 0; r < 4; r++)
    for (uint8_t c = 0; c < 4; c++) {
      if (!g2Board[r][c]) return true;
      if (c < 3 && g2Board[r][c] == g2Board[r][c + 1]) return true;
      if (r < 3 && g2Board[r][c] == g2Board[r + 1][c]) return true;
    }
  return false;
}

static uint16_t g2TileColor(uint16_t v) {
  switch (v) {
    case 2:    return RGB(55, 55, 75);
    case 4:    return RGB(70, 70, 95);
    case 8:    return RGB(60, 140, 170);
    case 16:   return RGB(60, 180, 150);
    case 32:   return RGB(110, 190, 80);
    case 64:   return RGB(230, 180, 60);
    case 128:  return RGB(240, 140, 50);
    case 256:  return RGB(240, 90, 60);
    case 512:  return RGB(220, 70, 120);
    case 1024: return RGB(170, 90, 230);
    case 2048: return RGB(255, 215, 70);
    default:   return (v > 2048) ? RGB(120, 220, 255) : RGB(45, 45, 62);
  }
}

static void g2Update(void) {
  if (g2Phase == GP_READY) {
    if (J.shortPress) { g2Phase = GP_PLAY; markActivity(); }
    return;
  }
  if (g2Phase == GP_OVER) {
    if (J.shortPress) { g2Init(); g2Phase = GP_PLAY; markActivity(); }
    return;
  }
  if (g2Phase == GP_WIN) {
    if (J.shortPress) { g2Phase = GP_PLAY; g2Won = true; markActivity(); }
    if (J.edgeX || J.edgeY) { g2Phase = GP_PLAY; g2Won = true; markActivity(); }
    return;
  }

  // ---- GP_PLAY ----
  markActivity();

  // restart with confirmation (two taps inside 1.5 s)
  if (J.shortPress) {
    if (g2ConfirmT == 0) { g2ConfirmT = 45; }
    else { g2Init(); g2Phase = GP_PLAY; return; }
  }
  if (g2ConfirmT) g2ConfirmT--;

  int8_t dir = -1;
  if (J.edgeX < 0) dir = 0;
  else if (J.edgeX > 0) dir = 1;
  else if (J.edgeY < 0) dir = 2;
  else if (J.edgeY > 0) dir = 3;

  if (dir >= 0) {
    g2Move(dir);
    if (!g2HasMoves()) {
      g2Phase = GP_OVER;
      if (g2Score > bestScore[G_2048]) bestScore[G_2048] = g2Score;
    } else if (!g2Won) {
      for (uint8_t r = 0; r < 4; r++)
        for (uint8_t c = 0; c < 4; c++)
          if (g2Board[r][c] >= 2048) { g2Won = true; g2Phase = GP_WIN; confettiBurst(80, 60); }
    }
  }
  if (g2FlashT) g2FlashT--;
}

static void g2Draw(void) {
  fb.fillScreen(C_BG);
  textCenter(3, "2048", C_ACCENT, 1);

  fb.fillRoundRect(24, 13, 112, 112, 4, RGB(30, 30, 48));
  fb.drawRoundRect(24, 13, 112, 112, 4, g2FlashT ? C_GOLD : C_EDGE);

  for (uint8_t r = 0; r < 4; r++) {
    for (uint8_t c = 0; c < 4; c++) {
      int16_t x = g2CellX(c), y = g2CellY(r);
      uint16_t v = g2Board[r][c];
      if (!v) {
        fb.fillRoundRect(x, y, 25, 25, 3, RGB(22, 22, 38));
        continue;
      }
      uint16_t col = g2TileColor(v);
      fb.fillRoundRect(x, y, 25, 25, 3, col);
      fb.drawRoundRect(x, y, 25, 25, 3, RGB(50, 50, 70));
      // number, auto-sized
      char b[8];
      snprintf(b, sizeof(b), "%u", (unsigned)v);
      uint8_t len = (uint8_t)strlen(b);
      uint16_t fg = (v <= 4) ? C_TEXT : RGB(30, 20, 10);
      if (len <= 2) {
        int16_t w = (int16_t)(len * 12);
        textAt((int16_t)(x + (25 - w) / 2), (int16_t)(y + 6), b, fg, 2);
      } else {
        int16_t w = (int16_t)(len * 6);
        textAt((int16_t)(x + (25 - w) / 2), (int16_t)(y + 9), b, fg, 1);
      }
    }
  }

  hudDraw("2048", g2Score);
  fb.fillRect(0, 11, SCREEN_W, 2, C_BG);   // tidy line under the HUD

  if (g2ConfirmT) {
    if ((g2ConfirmT / 6) & 1) textCenter(60, "TAP AGAIN TO RESTART", C_RED, 1);
  }

  if (g2Phase == GP_READY) {
    dimScreen(1);
    panel(14, 34, 132, 62, C_PANEL, C_EDGE);
    textCenter(40, "2048", C_ACCENT, 2);
    textCenter(60, "FLICK JOYSTICK TO SLIDE", C_TEXT, 1);
    textCenter(68, "BTN=TAP TWICE=RESTART", C_TEXT, 1);
    textCenter(76, "HOLD=MENU", C_DIM, 1);
    if ((millis() / 400) & 1) textCenter(88, "PRESS TO PLAY", C_CYAN, 1);
  } else if (g2Phase == GP_WIN) {
    dimScreen(2);
    panel(20, 38, 120, 52, C_PANEL, C_GOLD);
    textCenter(44, "2048 REACHED!", C_GOLD, 2);
    textCenter(64, "PRESS=KEEP GOING", C_TEXT, 1);
    textCenter(74, "HOLD=BACK TO MENU", C_DIM, 1);
  } else if (g2Phase == GP_OVER) {
    overOverlay("NO MOVES!", g2Score, g2Best, C_RED);
  }
}
// ============================================================================
//  PART 9 - TOP-LEVEL STATE MACHINE, GAME DISPATCH, PAUSE, PERSISTENCE, MAIN
// ============================================================================

// ---------------------------------------------------------------------------
//  24. GLOBAL STATE
// ---------------------------------------------------------------------------
uint8_t  sysState    = ST_BOOT;   // ST_BOOT / ST_PET / ST_MENU / ST_GAME
uint8_t  activeGame  = 0;         // GameId of the running game
bool     gamePaused  = false;     // long-press pause overlay is up
uint8_t  pauseSel    = 0;         // 0 = RESUME, 1 = EXIT TO MENU

// ---------------------------------------------------------------------------
//  25. BEST-SCORE PERSISTENCE (ESP32 NVS via Preferences)
//     Writes are rare and rate limited: only entries that actually changed
//     are stored, at most once every 2 s, and always when a game is left.
// ---------------------------------------------------------------------------
static uint16_t bestCache[GAME_COUNT];   // last values written to NVS
static uint32_t lastBestSave = 0;

static void bestsLoad(void) {
  prefs.begin("miniarcade", true);       // read-only namespace
  for (uint8_t i = 0; i < GAME_COUNT; i++) {
    char key[4];
    snprintf(key, sizeof(key), "b%u", (unsigned)i);
    bestScore[i] = prefs.getUShort(key, 0);
  }
  prefs.end();
  memcpy(bestCache, bestScore, sizeof(bestCache));
}

static void bestsFlush(bool force) {
  uint32_t now = millis();
  if (!force && (now - lastBestSave) < 2000UL) return;
  bool dirty = false;
  for (uint8_t i = 0; i < GAME_COUNT; i++) {
    if (bestScore[i] != bestCache[i]) { dirty = true; break; }
  }
  if (!dirty) return;
  lastBestSave = now;
  prefs.begin("miniarcade", false);      // read/write namespace
  for (uint8_t i = 0; i < GAME_COUNT; i++) {
    if (bestScore[i] == bestCache[i]) continue;
    char key[4];
    snprintf(key, sizeof(key), "b%u", (unsigned)i);
    prefs.putUShort(key, bestScore[i]);
    bestCache[i] = bestScore[i];
  }
  prefs.end();
}

// ---------------------------------------------------------------------------
//  26. STATE TRANSITIONS
// ---------------------------------------------------------------------------
void enterMenu(void) {
  menuArmed = false;                     // ignore the press that got us here
  sysState = ST_MENU;
  wipeT = millis();
  markActivity();
}

void enterPet(bool startSleepy) {
  menuArmed = false;
  sysState = ST_PET;
  petInit(startSleepy);
  petWakeDone = false;
  wipeT = millis();
  markActivity();
}

//  Per-game start-up: reset that game's own state only.
static void gameInit(uint8_t id) {
  switch (id) {
    case G_SKY:   fhInit();                    break;
    case G_NUT:   nsLevel = 1; nsSetupLevel(1); break;
    case G_QUEST: ptInit();                    break;
    case G_RACE:  trInit();                    break;
    case G_BRAWL: fiInit();                    break;
    case G_SPACE: ssInit();                    break;
    case G_FLIP:  fpInit();                    break;
    case G_BRICK: bbInit();                    break;
    case G_CRYPT: dcInit();                    break;
    case G_2048:  g2Init();                    break;
    default:      fhInit();                    break;
  }
}

void gameLaunch(uint8_t id) {
  if (id >= GAME_COUNT) id = G_SKY;
  bestsFlush(true);                         // never lose a record on the way out
  activeGame = id;
  gameInit(id);
  partsClear();
  gamePaused = false;
  pauseSel = 0;
  sysState = ST_GAME;
  wipeT = millis();
  menuArmed = false;
  markActivity();
}

// ---------------------------------------------------------------------------
//  27. PAUSE OVERLAY  (long press in any game)
// ---------------------------------------------------------------------------
static void pauseDraw(void) {
  dimScreen(2);
  panel(34, 40, 92, 52, C_PANEL, C_CYAN);
  textCenter(46, "PAUSED", C_CYAN, 2);
  for (uint8_t i = 0; i < 2; i++) {
    int16_t y = (int16_t)(64 + i * 13);
    if (pauseSel == i) fb.fillRoundRect(40, y - 2, 80, 12, 2, C_PANEL2);
    textCenterX(80, y, (i == 0) ? "RESUME" : "EXIT TO MENU",
                (pauseSel == i) ? 0xFFFF : C_DIM, 1);
  }
}

static void pauseUpdate(void) {
  if (J.edgeY) pauseSel ^= 1;
  if (J.longPress) {                       // long press again = resume
    gamePaused = false;
    markActivity();
    return;
  }
  if (J.shortPress) {
    markActivity();
    if (pauseSel == 0) { gamePaused = false; return; }
    bestsFlush(true);
    enterMenu();
  }
}

// ---------------------------------------------------------------------------
//  28. ONE FRAME OF THE ACTIVE GAME
// ---------------------------------------------------------------------------
void gameFrame(void) {
  if (gamePaused) { pauseUpdate(); return; }
  if (J.longPress) { gamePaused = true; pauseSel = 0; return; }

  switch (activeGame) {
    case G_SKY:   fhUpdate(); fhDraw(); break;
    case G_NUT:   nsUpdate(); nsDraw(); break;
    case G_QUEST: ptUpdate(); ptDraw(); break;
    case G_RACE:  trUpdate(); trDraw(); break;
    case G_BRAWL: fiUpdate(); fiDraw(); break;
    case G_SPACE: ssUpdate(); ssDraw(); break;
    case G_FLIP:  fpUpdate(); fpDraw(); break;
    case G_BRICK: bbUpdate(); bbDraw(); break;
    case G_CRYPT: dcUpdate(); dcDraw(); break;
    case G_2048:  g2Update(); g2Draw(); break;
    default:      break;
  }
  if (gamePaused) { pauseDraw(); return; }  // (defensive: nothing pauses here yet)
  bestsFlush(false);
}

// ---------------------------------------------------------------------------
//  29. ONE FRAME OF THE IDLE PET
// ---------------------------------------------------------------------------
static void petFrame(void) {
  if (inputMeaningful()) markActivity();

  // joystick flicks make Pip look around / react
  if (J.edgeX || J.edgeY) petReact(J.edgeX, J.edgeY);

  // a press wakes Pip up; the wake animation hands over to the launcher
  if ((J.shortPress || J.longPress) && petAnim != PET_WAKE) petWakeStart();

  petUpdate();
  petDraw();

  if (petWakeDone) { petWakeDone = false; enterMenu(); }
}

// ---------------------------------------------------------------------------
//  30. SCREEN SHAKE  (whole-frame jitter, decays to zero)
// ---------------------------------------------------------------------------
static void applyShake(void) {
  if (!shakeX && !shakeY) return;
  static uint16_t line[SCREEN_W];

  if (shakeY) {
    for (int16_t y = 0; y < SCREEN_H; y++) {
      int16_t sy = (int16_t)(y - shakeY);
      uint16_t *dst = &fb.px[(int32_t)y * SCREEN_W];
      if (sy < 0 || sy >= SCREEN_H) {
        for (int16_t x = 0; x < SCREEN_W; x++) dst[x] = C_BLACK;
      } else if (sy != y) {
        memcpy(dst, &fb.px[(int32_t)sy * SCREEN_W], SCREEN_W * 2);
      }
    }
  }
  if (shakeX) {
    for (int16_t y = 0; y < SCREEN_H; y++) {
      uint16_t *row = &fb.px[(int32_t)y * SCREEN_W];
      memcpy(line, row, SCREEN_W * 2);
      if (shakeX > 0) {
        for (int16_t x = SCREEN_W - 1; x >= 0; x--)
          row[x] = (x >= shakeX) ? line[x - shakeX] : C_BLACK;
      } else {
        int16_t n = (int16_t)(-shakeX);
        for (int16_t x = 0; x < SCREEN_W; x++)
          row[x] = (x + n < SCREEN_W) ? line[x + n] : C_BLACK;
      }
    }
  }
  // decay: the shake is a one-shot effect, never permanent
  if (shakeX > 0) shakeX--; else if (shakeX < 0) shakeX++;
  if (shakeY > 0) shakeY--; else if (shakeY < 0) shakeY++;
}

// ---------------------------------------------------------------------------
//  31. FRAME SCHEDULER + MAIN LOOP
// ---------------------------------------------------------------------------
uint32_t frameNext = 0;               // time of the next 33 ms tick

void setup(void) {
  Serial.begin(115200);               // diagnostics only (button edges, polarity)
  pinMode(PIN_JOY_SW, INPUT_PULLUP);
  analogReadResolution(12);
  inputCalibrateStart();              // refined during the boot animation

  tft.initR(TFT_TAB_INIT);
  tft.setRotation(TFT_ROTATION);
  tft.setSPISpeed(TFT_SPI_HZ);
  tft.fillScreen(C_BLACK);

  bestsLoad();

  bootT = millis();
  frameNext = millis();
  sysState = ST_BOOT;
}

void loop(void) {
  inputPoll();                        // every iteration -> responsive button
  uint32_t now = millis();
  if ((int32_t)(now - frameNext) < 0) return;   // not time for a frame yet
  frameNext = now + FRAME_MS;

  switch (sysState) {
    case ST_BOOT:
      bootUpdateAndDraw();            // hands over to enterPet(false)
      break;
    case ST_PET:
      petFrame();
      break;
    case ST_MENU:
      menuUpdate();                   // may launch a game or fall back to Pip
      if (sysState == ST_MENU) menuDraw();
      break;
    case ST_GAME:
      gameFrame();                    // may return to the launcher (pause)
      break;
    default:
      enterPet(false);
      break;
  }

  drawWipe();                         // transition bars on top of everything
  applyShake();
  present();
}
