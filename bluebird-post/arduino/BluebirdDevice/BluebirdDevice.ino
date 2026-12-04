/*
  Bluebird Post — the pen device (post office version)
  Board: 3.5" ESP32 display, 480x320, ST7796 screen, resistive touch (sold as ESP32-3248S035R)

  The flow, all on this device:
    1. WHO ARE YOU?   tap your name, or I'M NEW to type it on the keyboard
    2. YOUR MAILBOX   postcards addressed to you; tap one and it draws itself stroke by stroke
    3. WRITE TO...    pick who it's for: EVERYONE (opens on the big screen) or one person
    4. MAKE IT        the back first: write your message; then FLIP and design the front
                      (pen, fill, eraser, stamps, 4 sizes, 8 ink pots); then SEND
  Postcards to a person are kept on this device until they sign in and look at them.
  Every postcard also goes to the Mac (USB cable and wirelessly) so the big screen can show it.
  Postcards drawn on the Mac arrive here too and land in the right person's mailbox.

  Setup in the Arduino IDE
    1. Boards Manager: "esp32" by Espressif. Board: "ESP32 Dev Module".
       Tools > Partition Scheme: "Default 4MB with spiffs" (the mailbox is stored there).
    2. Library Manager: "LovyanGFX" by lovyan03.
    3. Upload. The first time, tap the four arrows to calibrate the touch.
       To calibrate again, hold your finger on the screen while pressing reset.
       Holding the screen during reset also offers to ERASE every name and letter.

  If something looks wrong
    Colors inverted: INVERT_COLORS true     Red/blue swapped: SWAP_RED_BLUE true
*/

#include <LovyanGFX.hpp>
#include "silkfont.h"   // Silkscreen, the Mac page's pixel font, for the board's words
#include "bluelogo.h"   // the Bluebird Post logo and the tiny envelopes, for the start-up title screen
#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <esp_arduino_version.h>
#include <esp_system.h>
#include <Preferences.h>
#include <LittleFS.h>
#include <vector>
#include <string>
#include <algorithm>

// ---------- settings ----------
#define INVERT_COLORS false
#define SWAP_RED_BLUE false
#define SERIAL_BAUD   921600      // must match the Mac page
#define RADIO_CHANNEL 1           // must match the receiver
#define MAX_LETTERS   60          // oldest letters are removed past this
#define SKY_CANVAS    true        // home sky drawn off screen first (smooth); set false if the home screen ever looks scrambled
// pen feel (resistive touch)
#define PEN_SETTLE    2           // readings skipped when the pen lands (the first ones are often off)
#define PEN_SMOOTH    0.45f       // 0.2 = very smooth but laggy, 1.0 = raw
#define PEN_JUMP      70          // a reading this many pixels from the last is ignored as a glitch
#define PEN_LIFT_MS   70          // how long the pen must be up before a stroke ends

// ---------- screen and touch wiring for the 3.5" board ----------
class LGFX : public lgfx::LGFX_Device {
  lgfx::Panel_ST7796 _panel; lgfx::Bus_SPI _bus; lgfx::Light_PWM _light; lgfx::Touch_XPT2046 _touch;
public:
  LGFX() {
    { auto c = _bus.config(); c.spi_host = SPI2_HOST; c.spi_mode = 0; c.freq_write = 27000000; c.freq_read = 16000000;
      c.spi_3wire = false; c.use_lock = true; c.dma_channel = SPI_DMA_CH_AUTO;
      c.pin_sclk = 14; c.pin_mosi = 13; c.pin_miso = 12; c.pin_dc = 2; _bus.config(c); _panel.setBus(&_bus); }
    { auto c = _panel.config(); c.pin_cs = 15; c.pin_rst = -1; c.pin_busy = -1; c.panel_width = 320; c.panel_height = 480;
      c.offset_x = 0; c.offset_y = 0; c.offset_rotation = 0; c.readable = true; c.invert = INVERT_COLORS; c.rgb_order = SWAP_RED_BLUE;
      c.dlen_16bit = false; c.bus_shared = true; _panel.config(c); }
    { auto c = _light.config(); c.pin_bl = 27; c.invert = false; c.freq = 44100; c.pwm_channel = 7; _light.config(c); _panel.setLight(&_light); }
    { auto c = _touch.config(); c.x_min = 300; c.x_max = 3900; c.y_min = 200; c.y_max = 3700; c.pin_int = 36; c.bus_shared = true;
      c.offset_rotation = 0; c.spi_host = SPI2_HOST; c.freq = 1000000; c.pin_sclk = 14; c.pin_mosi = 13; c.pin_miso = 12; c.pin_cs = 33;
      _touch.config(c); _panel.setTouch(&_touch); }
    setPanel(&_panel);
  }
};
LGFX tft;
lgfx::LGFX_Sprite canvas(&tft);   // a piece of the screen, built off screen
lgfx::LGFX_Sprite tcan(&tft);     // a strip of the screen, built off screen, for the screen-to-screen moves
bool birdSprOk = false; lgfx::LGFX_Sprite birdSpr[4];      // wings up, wings down, and both mirrored (for the home sky)
Preferences prefs;

// ---------- colors ----------
uint16_t SKY, DEEP, INK, PAPER, LINEC, SCREEN, BEAK, WING;
uint16_t BAND[5], STREAK;   // the home sky, darker at the top

// ---------- layout ----------
const int PX = 52, PY = 8, PW = 376, PH = 262;   // the postcard on the drawing screen
const int TAB_H = 20, TOPY = TAB_H + 2;          // nothing is painted under the name tab row
const int STRIP_Y = 276;                          // the color button and sizes, or the stamps, under the card
struct Box { int x, y, w, h; bool hit(int px, int py) const { return px >= x && px < x + w && py >= y && py < y + h; } };
struct Rc { int x, y, w, h; };   // a plain rectangle (for animation frames)
// the menu screens' drifting clouds (see menuSkyTick)
uint16_t menuBand[5]; bool menuBandOk = false;
std::vector<Rc> menuKeep;   // the parts of the screen the clouds must not paint over
struct MenuCloud { int x0, y, s; };   // start x, y, size in tenths
const MenuCloud MENU_CLOUDS[5] = {{30, 80, 10}, {420, 150, 12}, {230, 284, 9}, {120, 230, 11}, {330, 200, 8}};   // kept below the heading and subtitle
typedef void (*StripPaint)(int x, int w);   // draws a new screen, but only the strip from x, w wide (for the page turn)
// Big buttons, because a resistive screen is hard to aim on. The front has four tools; the back (the message) just pen and eraser.
const Box bPen{4, 6, 44, 70}, bFill{4, 84, 44, 70}, bErase{4, 162, 44, 70}, bStamp{4, 240, 44, 70};
const Box bPenB{4, 6, 44, 148}, bEraseB{4, 162, 44, 148};
const Box bSend{434, 6, 42, 84}, bFlip{434, 98, 42, 60}, bUndo{434, 166, 42, 56}, bHome{434, 230, 42, 38}, bClear{434, 276, 42, 38};
const Box bColor{PX, STRIP_Y, 168, 40};   // opens the color palette

// ---------- the letter being written ----------
enum Tool : uint8_t { PEN, FILL, ERASE, STAMP };
const char TOOLCH[] = {'p', 'f', 'e', 's'};
const uint8_t PEN_SIZES[] = {2, 4, 7, 12}, ERASE_SIZES[] = {6, 10, 16, 24};
struct Pt { int16_t x, y; uint32_t t; };
struct Stroke { uint8_t tool, size; uint16_t start, count; uint8_t color, side; };   // side 0 = the front (the picture), 1 = the back (the message)   // a stamp keeps its shape number in size
std::vector<Pt> pts; std::vector<Stroke> strokes;
const size_t MAX_PTS = 4000;
Tool tool = PEN; uint8_t sizeIdx = 0, inkIdx = 8, stampIdx = 0;   // the pen starts on black
uint8_t sideSize[2] = {0, 0};   // each side keeps its own brush size; both start on the thinnest
bool paletteOpen = false;      // the color palette covers the card while it's open
// The home screen is a sky: the bird flies loops and rolls while it waits for a postcard to be made.
// Each frame only the parts that changed are rebuilt off screen (in `canvas`) and pushed in one go, so nothing flickers.
struct HomeItem { Box b; std::string label; uint8_t style; bool isNew; };   // style 0 white, 1 yellow
std::vector<HomeItem> homeItems;
std::string homeHead, homeSub;
// ---------- the screen-to-screen moves (like a handheld's menus: the boxes slide away and the next screen's slide in) ----------
// A screen can be laid out "dry" (nothing drawn): every box, card and line of words it would draw is recorded as a
// Piece instead, so the move knows exactly where everything goes, and draws it the same way.
enum : uint8_t { PK_TEXT, PK_FRAME, PK_BTN, PK_ENV, PK_HOME, PK_LOGO, PK_TENV, PK_BAR };
struct Piece { uint8_t kind; Box b; std::string s; uint16_t col, col2; const lgfx::IFont* font; uint8_t datum; int maxW, ax, ay, sh; bool primary, recent, isNew, head; uint8_t style; };
struct Anim { Piece p; Box from, to; float t0, dur, tShow, tHide; uint8_t ease; bool press; };   // one piece's move
bool dry = false; bool recMute = false; std::vector<Piece> rec;
const int STRIP_W = 480, STRIP_H = 16; bool tcanOk = false;   // the strip buffer: one fixed size, made once and kept (sizes that change every frame would chop the memory up until a big letter no longer fits)
Box tapBox{0, 0, 0, 0}; bool tapValid = false;   // the button just tapped (it can become the next screen's heading)
struct SkyCloud { float x0; int y; float s; float v; int drawnX; };
SkyCloud skyClouds[4] = {{0, 100, 1.6f, 9, -999}, {200, 210, 2.2f, 14, -999}, {380, 280, 1.4f, 11, -999}, {90, 150, 1.2f, 7, -999}};
struct Spark { int16_t x, y; uint32_t t; };
Spark sparks[10]; int sparkN = 0;
Rc birdPrev{0, 0, 0, 0}, sparkPrev{0, 0, 0, 0};
int streakDrawn[9];
uint32_t skyT0 = 0, skyLast = 0;
bool skyMade = false, canvasOk = false;
// where the bird is right now (worked out once per frame)
struct BirdNow { float x, y, rot, sq; bool right, bubble, trick, up; float ex, ey; bool env; float cx, cy; bool cloud; int zzz; };   // env: a little envelope at (ex, ey); cloud: a nap cloud at (cx, cy); zzz: how many z's
BirdNow bn{95, 190, 0, 1, true, false, false, true, 0, 0, false, 0, 0, false, 0};
bool onBack = true;   // which side of the postcard is showing
uint32_t t0 = 0; bool drawing = false, wasTouch = false;

// ---------- people and mail ----------
// The star (★, drawn by "*" in the board font) marks only the person signed in right now ("Hi, Name*"); other names have none.
enum Screen : uint8_t { WHO, TYPE, HOME, WRITE, TOPICK, READ, FOLD, TITLE };
Screen screen = WHO;
std::vector<std::string> names;     // everyone who has signed in or been written to
std::string me;                     // who is using the device right now
std::string presetTo;               // set when writing back
std::string typed;                  // the name being typed
int page = 0;
struct MailInfo { int num; std::string from, to; bool read; };
struct Letter { std::string from, to; std::vector<Pt> pts; std::vector<Stroke> strokes; };
std::vector<MailInfo> mail;

// ---------- pixel art ----------
const char* ICON_PEN[8]   = {"......##", ".....###", "....###.", "...###..", "..###...", ".###....", "##......", "#......."};
const char* ICON_FILL[8]  = {"..##....", ".#..#...", "#....#..", "#.....#.", ".#.....#", "..#...##", "...#.###", "....#.##"};
const char* ICON_STAMP[8] = {".######.", "#......#", "#.#..#.#", "#..##..#", "#..##..#", "#.#..#.#", "#......#", ".######."};
// stamps: heart, star, flower, bird; each pixel is 4x4 on the card, in the stamp's own ink
const char* STAMPS[4][8] = {
  {".##.##..", "#######.", "#######.", ".#####..", "..###...", "...#....", "........", "........"},
  {"...#....", "...#....", "#######.", ".#####..", "..###...", ".##.##..", ".#...#..", "........"},
  {".#.#.#..", ".#####..", ".#####..", "..###...", "...#....", ".#.#.#..", "..###...", "...#...."},
  {"........", ".##.....", "####..##", ".#######", "..#####.", "...##...", "........", "........"}};
const uint8_t STAMP_COLOR[4] = {4, 3, 7, 2};
const char* ICON_FLIP[8] = {"..#.....", ".######.", "..#.....", "........", "........", ".....#..", ".######.", ".....#.."};
// an ink pot: '#' outline, 'o' ink
const char* POT[10] = {"..####..", "...##...", "...##...", ".######.", "#oooooo#", "#oooooo#", "#oooooo#", "#oooooo#", "#oooooo#", "########"};
const char* ICON_ERASE[8] = {"....###.", "...#####", "..#####.", ".#####..", "#.###...", "#..#....", ".##.....", "........"};
const char* ICON_UNDO[8]  = {"..#.....", ".##.....", "#######.", ".##....#", "..#....#", ".......#", "..#####.", "........"};
const char* ICON_SEND[8]  = {"...##...", "..####..", ".######.", "########", "...##...", "...##...", "...##...", "........"};
const char* ICON_CLEAR[8] = {".######.", "########", ".#....#.", ".#.#.##.", ".#.#.##.", ".#.#.##.", ".#....#.", ".######."};
const char* ICON_HOME[8]  = {"...##...", "..####..", ".######.", "########", ".##..##.", ".##..##.", ".##..##.", ".######."};
uint16_t birdUp[42][48], birdDown[42][48], env[12][14];
const uint16_t CLEAR_PX = 0x0001;

void drawIcon(const char* rows[8], int x, int y, int s, uint16_t col) {
  for (int r = 0; r < 8; r++) for (int c = 0; c < 8; c++) if (rows[r][c] == '#') tft.fillRect(x + c * s, y + r * s, s, s, col);
}
template <int H, int W> void drawSprite(uint16_t (&g)[H][W], int x, int y, int s) {
  for (int r = 0; r < H; r++) for (int c = 0; c < W; c++) if (g[r][c] != CLEAR_PX) tft.fillRect(x + c * s, y + r * s, s, s, g[r][c]);
}
template <int H, int W> void outline(uint16_t (&g)[H][W]) {
  static uint16_t o[16][20];
  for (int r = 0; r < H; r++) for (int c = 0; c < W; c++) o[r][c] = g[r][c];
  const int d[4][2] = {{1, 0}, {-1, 0}, {0, 1}, {0, -1}};
  for (int r = 0; r < H; r++) for (int c = 0; c < W; c++) {
    if (g[r][c] != CLEAR_PX) continue;
    for (int k = 0; k < 4; k++) { int rr = r + d[k][1], cc = c + d[k][0];
      if (rr >= 0 && rr < H && cc >= 0 && cc < W && g[rr][cc] != CLEAR_PX && g[rr][cc] != DEEP) { o[r][c] = DEEP; break; } }
  }
  for (int r = 0; r < H; r++) for (int c = 0; c < W; c++) g[r][c] = o[r][c];
}
bool inPoly(float px, float py, const float (*p)[2], int n) {
  bool in = false;
  for (int i = 0, j = n - 1; i < n; j = i++) if ((p[i][1] > py) != (p[j][1] > py) && px < (p[j][0] - p[i][0]) * (py - p[i][1]) / (p[j][1] - p[i][1]) + p[i][0]) in = !in;
  return in;
}
float sqf(float v) { return v * v; }
// the bird (new design): 48 x 42 pixels, wings up and wings down, drawn at half the old pixel size so it
// takes the same room on screen. o outline, d dark blue, w wing blue, s light chest, y beak, . see-through
const char* BIRD_UP[42] = {
  "...........ooo..................................",
  "...........owdoo................................",
  "...........owwdo................................",
  ".........oodwwwdo...............................",
  ".........owwdwwwdo..............................",
  ".........owwwdwwwdo.............................",
  ".......oowdwwwdwwwdo............................",
  ".......owwwdwwwdwwwo............................",
  "........owwwdwwwdwwwo...........................",
  ".........owwwdwwwdwwwo..........................",
  ".......oowdwwwdwwwdwwwo.........................",
  ".......owwwdwwwdwwwdwwo.........oo..........ooo.",
  "........owwwdwwwdwwwdwo.......ooddo......oooddo.",
  "........odwwwdwwwdwwwdwo.....odddddoo..yodddoo..",
  ".......owwdwwwdwwwdwwwdo.....ossssdddooyyddo....",
  ".......oowwdwwwdwwwdwwwo.....osssssssddddddo....",
  ".........owwdwwwdwwwdwwwo...odsssssdddddddoo....",
  "..........owwdwwwdwwwdwwo...ossssddddddddo......",
  "..........owwwdwwwdwwwdwwooodssssdddddddo.......",
  "..........odwwwdwwwdwwwddsssssssddddddddo.......",
  "..........ooowwwdwwwdwwddsssssssdddddoooo.......",
  ".............owwwdwwwddddsssssssddddo...........",
  ".............odwwwdddddddsssssssssddo...........",
  ".............owddddddddddssssssdoooo............",
  ".............owddddddddddddddooo................",
  "..............oooodddddddddoo...................",
  "..................odddddddo.....................",
  "..................odddddoo......................",
  ".................odddddo........................",
  "................oddddddo........................",
  "...............oddddddddo.......................",
  "..............odddddddddo.......................",
  "..............odddddddddo.......................",
  ".............oddddddddddo.......................",
  "............odddddddddddo.......................",
  "............odddddddddddo.......................",
  "...........oddddddddddddo.......................",
  "...........odddddddddddo........................",
  "...........odwwdwwdwwdoo........................",
  "...........ooowdwwdwwo..........................",
  "..............odwodwo...........................",
  "...............oo.oo............................"};
const char* BIRD_DOWN[42] = {
  "................................................",
  "................................................",
  "................................................",
  "................................................",
  "................................................",
  "................................................",
  "................................................",
  "................................................",
  "................................................",
  "................................................",
  "................................................",
  "................................oo..............",
  "..............................ooddo.............",
  ".............................odddddoo..y........",
  ".............................ossssdddooyy.......",
  ".............................ossssdoo...........",
  "............................odssdoo.............",
  "............................ossso...............",
  "..........................oodssdo...............",
  "........................oodsssso................",
  ".......................odsssssso................",
  ".....................ooddsssssso................",
  "..................oooddddssssssdoo..............",
  "...............ooodddddddssssssssdooo...........",
  "............oooddddddddddddddddddddddo..........",
  ".........ooowdwdddddddddddddddddddddddoo........",
  ".......oowdwwwdwwwddddddddowddddddddddddo.......",
  "......odwwwdwwwdwwddddddoo.ooodddddddddddo......",
  "....oowwdwwwdwwwdddddddo......odddddddddddo.....",
  "...owdwwwdwwwdwwdddddddo.......odddddddddddo....",
  "...owwdwwwdwwwddddddddddo......oooodddddddddo...",
  "....ooodwwwowwddddddddddo..........oddooddooo...",
  ".......oooo.owddddddddddo...........oo..oo......",
  ".............oddddddddddo.......................",
  "............odddddddddddo.......................",
  "............odddddddddddo.......................",
  "...........oddddddddddddo.......................",
  "...........odddddddddddo........................",
  "...........odwwdwwdwwdoo........................",
  "...........ooowdwwdwwo..........................",
  "..............odwodwo...........................",
  "...............oo.oo............................"};
uint16_t birdColor(char c) { return c == 'o' ? INK : c == 'd' ? DEEP : c == 'w' ? WING : c == 's' ? SKY : c == 'y' ? BEAK : CLEAR_PX; }
void makeBird(uint16_t (&g)[42][48], bool up) {
  const char** rows = up ? BIRD_UP : BIRD_DOWN;
  for (int y = 0; y < 42; y++) for (int x = 0; x < 48; x++) g[y][x] = birdColor(rows[y][x]);
}
void makeEnvelope() {
  for (int y = 0; y < 12; y++) for (int x = 0; x < 14; x++) env[y][x] = CLEAR_PX;
  for (int y = 3; y < 11; y++) for (int x = 1; x < 13; x++) env[y][x] = PAPER;
  for (int x = 1; x < 13; x++) { int y = 3 + (int)roundf(std::min(x - 1, 12 - x) * .55f); env[y][x] = DEEP; }
  env[7][6] = env[7][7] = env[8][6] = env[8][7] = SKY;
  outline(env);
}

// ---------- common drawing ----------
// The pixel look: anything asked for in Font2 is drawn in Silkscreen at 2x, Font4 at 3x (whole-pixel sizes, so it stays
// crisp; a size smaller if it would not fit in maxW). Font0, the tiny labels, is already pixel and stays as it is.
void useFontOn(lgfx::LovyanGFX& g, const lgfx::IFont* f, const char* s, int maxW) {
  int k = f == &fonts::Font4 ? 3 : f == &fonts::Font2 ? 2 : 0;
  if (!k) { g.setFont(f); g.setTextSize(1); return; }
  g.setFont(&SilkFont); g.setTextSize(k);
  while (s && k > 1 && g.textWidth(s) > maxW) { k--; g.setTextSize(k); }
}
void textFitOn(lgfx::LovyanGFX& g, const char* s, int x, int y, uint16_t col, const lgfx::IFont* font, textdatum_t datum, int maxW) {
  useFontOn(g, font, s, maxW); g.setTextColor(col); g.setTextDatum(datum); g.drawString(s, x, y);
}
Box textBounds(const char* s, int x, int y, const lgfx::IFont* font, textdatum_t datum, int maxW) {
  useFontOn(tft, font, s, maxW); int w = tft.textWidth(s), h = tft.fontHeight(); int d = (int)datum;
  int bx = (d & 3) == 1 ? x - w / 2 : (d & 3) == 2 ? x - w : x, by = (d & 12) == 4 ? y - h / 2 : (d & 12) == 8 ? y - h : y;
  return Box{bx - 1, by - 1, w + 2, h + 2};
}
void recText(const char* s, int x, int y, uint16_t col, const lgfx::IFont* font, textdatum_t datum, int maxW, int sh, uint16_t col2, bool head) {
  Piece p{}; p.kind = PK_TEXT; p.s = s; p.col = col; p.col2 = col2; p.font = font; p.datum = (uint8_t)datum; p.maxW = maxW; p.sh = sh; p.head = head;
  Box b = textBounds(s, x, y, font, datum, maxW); b.w += sh; b.h += sh; p.b = b; p.ax = x - b.x; p.ay = y - b.y; rec.push_back(p);
}
void textFit(const char* s, int x, int y, uint16_t col, const lgfx::IFont* font, textdatum_t datum, int maxW) {
  if (dry) { if (!recMute) recText(s, x, y, col, font, datum, maxW, 0, 0, false); return; }
  textFitOn(tft, s, x, y, col, font, datum, maxW);
}
void text(const char* s, int x, int y, uint16_t col, const lgfx::IFont* font, textdatum_t datum) { textFit(s, x, y, col, font, datum, 470); }
// a thick dark outline and a solid shadow, like the cards on the Mac's wire
void pixFrameOn(lgfx::LovyanGFX& g, int x, int y, int w, int h, uint16_t fill) {
  g.fillRect(x + 4, y + 4, w, h, INK); g.fillRect(x, y, w, h, fill);
  for (int i = 0; i < 3; i++) g.drawRect(x + i, y + i, w - 2 * i, h - 2 * i, INK);
}
void pixFrame(int x, int y, int w, int h, uint16_t fill) {
  if (dry) { if (!recMute) { Piece p{}; p.kind = PK_FRAME; p.b = Box{x, y, w + 4, h + 4}; p.col = fill; rec.push_back(p); } return; }
  pixFrameOn(tft, x, y, w, h, fill);
}
void buttonOn(lgfx::LovyanGFX& g, const Box& b, const char* label, bool primary) {
  pixFrameOn(g, b.x, b.y, b.w, b.h, primary ? SKY : PAPER);
  textFitOn(g, label, b.x + b.w / 2, b.y + b.h / 2, primary ? PAPER : INK, &fonts::Font2, textdatum_t::middle_center, b.w - 12);
}
void button(const Box& b, const char* label, bool primary) {
  if (dry) { Piece p{}; p.kind = PK_BTN; p.b = Box{b.x, b.y, b.w + 4, b.h + 4}; p.s = label; p.primary = primary; rec.push_back(p); return; }
  buttonOn(tft, b, label, primary);
}
void plainSky();
// the menu screens sit in the same sky as home: white pixel heading with a hard shadow
void heading(const char* s) { plainSky(); menuKeep.push_back(Rc{0, 0, 480, 38});
  if (dry) { recText(s, 240, 10, PAPER, &fonts::Font4, textdatum_t::top_center, 470, 3, DEEP, true); return; }
  text(s, 243, 13, DEEP, &fonts::Font4, textdatum_t::top_center); text(s, 240, 10, PAPER, &fonts::Font4, textdatum_t::top_center); }
void toast(const char* msg) {
  useFontOn(tft, &fonts::Font2, msg, 440);
  int w = tft.textWidth(msg) + 32;
  tft.fillRect(240 - w / 2, 142, w, 36, DEEP);
  text(msg, 240, 160, PAPER, &fonts::Font2, textdatum_t::middle_center);
}

// ---------- the drawing screen ----------
// ink: index 0 is the paper itself (painting with it erases), then navy, sky, yellow, red, green, brown, pink
uint16_t PAL[9];   // 0 paper, 1 navy (old postcards only), 2 sky, 3 yellow, 4 red, 5 green, 6 brown, 7 pink, 8 black
const uint8_t POT_ORDER[8] = {8, 2, 3, 4, 5, 6, 7, 0};   // black took navy's pot (Dec 3)   // the ink pots, left to right
Box sizeBox(int i)  { return Box{PX + 178 + i * 50, STRIP_Y, 46, 40}; }
Box stampBox(int i) { return Box{PX + i * 94, STRIP_Y, 88, 40}; }
Box palBox(int i)   { return Box{PX + 8 + (i % 4) * 92, PY + 52 + (i / 4) * 108, 86, 100}; }   // the palette's swatches, over the card
void toolButton(const Box& b, const char* icon[8], bool pressed, const char* label) {
  tft.fillRect(b.x, b.y, b.w, b.h, pressed ? SKY : PAPER);
  tft.drawRect(b.x, b.y, b.w, b.h, DEEP); tft.drawRect(b.x + 1, b.y + 1, b.w - 2, b.h - 2, DEEP);
  const bool named = label && b.h >= 52;
  const int iy = named ? b.y + (b.h - 36) / 2 : b.y + (b.h - 24) / 2;
  drawIcon(icon, b.x + (b.w - 24) / 2, iy, 3, pressed ? PAPER : DEEP);
  if (named) text(label, b.x + b.w / 2, iy + 33, pressed ? PAPER : INK, &fonts::Font0, textdatum_t::middle_center);
}
void frameBox(const Box& b) { tft.fillRect(b.x, b.y, b.w, b.h, PAPER); tft.drawRect(b.x, b.y, b.w, b.h, DEEP); tft.drawRect(b.x + 1, b.y + 1, b.w - 2, b.h - 2, DEEP); }
void drawPot(int x, int y, uint16_t ink) {
  for (int r = 0; r < 10; r++) for (int c = 0; c < 8; c++) { char ch = POT[r][c]; if (ch != '.') tft.fillRect(x + c * 3, y + r * 3, 3, 3, ch == '#' ? DEEP : ink); }
}
void drawStrip() {
  tft.fillRect(PX - 2, STRIP_Y - 3, PW + 4, 320 - STRIP_Y + 3, SCREEN);
  if (tool == STAMP) {   // four big stamp buttons
    for (int i = 0; i < 4; i++) {
      Box b = stampBox(i);
      if (i == stampIdx) frameBox(b); else tft.drawRect(b.x, b.y, b.w, b.h, LINEC);
      drawIcon(STAMPS[i], b.x + (b.w - 24) / 2, b.y + 9, 3, PAL[STAMP_COLOR[i]]);
    }
    return;
  }
  // COLOR: shows the ink you're using; tap it for the palette
  frameBox(bColor);
  tft.fillRect(bColor.x + 7, bColor.y + 7, 44, 26, PAL[inkIdx]); tft.drawRect(bColor.x + 7, bColor.y + 7, 44, 26, DEEP);
  text("COLOR", bColor.x + 62, bColor.y + 21, INK, &fonts::Font2, textdatum_t::middle_left);
  for (int i = 0; i < 4; i++) {
    Box b = sizeBox(i); bool on = i == sizeIdx;
    tft.fillRect(b.x, b.y, b.w, b.h, on ? SKY : PAPER); tft.drawRect(b.x, b.y, b.w, b.h, DEEP); tft.drawRect(b.x + 1, b.y + 1, b.w - 2, b.h - 2, DEEP);
    int d = std::min(16, (int)PEN_SIZES[i] + 2); tft.fillRect(b.x + (b.w - d) / 2, b.y + (b.h - d) / 2, d, d, on ? PAPER : INK);
  }
}
// the palette: eight big swatches over the card; tap one to use it, or anywhere else to close
void drawPalette() {
  tft.fillRect(PX, PY, PW, PH, SCREEN);
  text("PICK A COLOR", PX + PW / 2, PY + 26, DEEP, &fonts::Font4, textdatum_t::middle_center);
  for (int i = 0; i < 8; i++) {
    Box b = palBox(i); uint8_t c = POT_ORDER[i];
    if (c == inkIdx) tft.fillRect(b.x - 4, b.y - 4, b.w + 8, b.h + 8, DEEP);
    tft.fillRect(b.x, b.y, b.w, b.h, PAL[c]); tft.drawRect(b.x, b.y, b.w, b.h, DEEP); tft.drawRect(b.x + 1, b.y + 1, b.w - 2, b.h - 2, DEEP);
    if (c == 0) text("WHITE", b.x + b.w / 2, b.y + b.h / 2, INK, &fonts::Font2, textdatum_t::middle_center);
  }
}
bool sideHasInk(uint8_t sd) { for (auto& s : strokes) if (s.side == sd && s.tool != ERASE) return true; return false; }
bool hasInk() { return sideHasInk(0) && sideHasInk(1); }   // a postcard needs both sides: a picture and a message
// A postcard has two sides, and first-time users don't know to turn it over. Three cues:
// the steps in the name tab (1 MESSAGE · 2 PICTURE), a yellow FLIP that wiggles when this side is done and the
// other is still blank, and SEND saying FLIP FIRST until both sides have something on them.
bool needFlip() { return sideHasInk(curSide()) && !sideHasInk(1 - curSide()); }
int flipDx = 0;   // the FLIP button's wiggle offset
void drawSend() {
  bool on = hasInk(), half = !on && (sideHasInk(0) || sideHasInk(1));
  // ready: solid blue. Not yet: white with a blue outline and mid-blue words, clearly off but still readable
  tft.fillRect(bSend.x, bSend.y, bSend.w, bSend.h, on ? SKY : PAPER);
  tft.drawRect(bSend.x, bSend.y, bSend.w, bSend.h, DEEP); tft.drawRect(bSend.x + 1, bSend.y + 1, bSend.w - 2, bSend.h - 2, DEEP);
  drawIcon(ICON_SEND, bSend.x + (bSend.w - 24) / 2, bSend.y + (half ? 14 : 20), 3, on ? PAPER : SKY);
  if (half) { text("FLIP", bSend.x + bSend.w / 2, bSend.y + 52, INK, &fonts::Font0, textdatum_t::middle_center);
              text("FIRST", bSend.x + bSend.w / 2, bSend.y + 64, INK, &fonts::Font0, textdatum_t::middle_center); }
  else text("SEND", bSend.x + bSend.w / 2, bSend.y + 60, on ? PAPER : SKY, &fonts::Font0, textdatum_t::middle_center);
  if (screen == WRITE) drawFlip();
}
void drawFlip() {
  const bool nf = screen == WRITE && needFlip(); const int x = bFlip.x + flipDx;
  tft.fillRect(bFlip.x - 3, bFlip.y, bFlip.w + 6, bFlip.h + 3, SCREEN);
  tft.fillRect(x, bFlip.y, bFlip.w, bFlip.h, nf ? BEAK : PAPER);
  tft.drawRect(x, bFlip.y, bFlip.w, bFlip.h, DEEP); tft.drawRect(x + 1, bFlip.y + 1, bFlip.w - 2, bFlip.h - 2, DEEP);
  drawIcon(ICON_FLIP, x + (bFlip.w - 24) / 2, bFlip.y + 10, 3, DEEP);
  text(onBack ? "FRONT" : "BACK", x + bFlip.w / 2, bFlip.y + 46, INK, &fonts::Font0, textdatum_t::middle_center);
}
// 1 MESSAGE · 2 PICTURE at the right of the name tab row, the side you're on filled in
void drawSteps() {
  const char* L[2] = {"1 MESSAGE", "2 PICTURE"}; const int w = 62, h = 14, y = PY + 3;
  for (int i = 0; i < 2; i++) {
    int x = PX + PW - 4 - (2 - i) * w - (1 - i) * 4; bool cur = (i == 0) == onBack;
    tft.fillRect(x, y, w, h, cur ? SKY : PAPER); tft.drawRect(x, y, w, h, cur ? DEEP : LINEC);
    text(L[i], x + w / 2, y + h / 2 + 1, cur ? PAPER : SKY, &fonts::Font0, textdatum_t::middle_center);
  }
}
void drawTools() {
  tft.fillRect(0, 0, PX - 3, 320, SCREEN);   // the left column is different on each side
  if (onBack) { toolButton(bPenB, ICON_PEN, tool == PEN, "PEN"); toolButton(bEraseB, ICON_ERASE, tool == ERASE, "ERASE"); }
  else {
    toolButton(bPen, ICON_PEN, tool == PEN, "PEN"); toolButton(bFill, ICON_FILL, tool == FILL, "FILL");
    toolButton(bErase, ICON_ERASE, tool == ERASE, "ERASE"); toolButton(bStamp, ICON_STAMP, tool == STAMP, "STAMP");
  }
  toolButton(bUndo, ICON_UNDO, false, "UNDO"); toolButton(bHome, ICON_HOME, false, nullptr); toolButton(bClear, ICON_CLEAR, false, nullptr);
  drawSend(); drawFlip(); drawStrip();
}
void drawTabFor(const char* label) {
  useFontOn(tft, &fonts::Font2, label, 300);
  int w = std::max(110, (int)tft.textWidth(label) + 20);
  tft.fillRect(PX, PY, w, TAB_H, SKY);
  tft.drawFastVLine(PX + w, PY, TAB_H + 1, DEEP); tft.drawFastVLine(PX + w + 1, PY, TAB_H + 2, DEEP);
  tft.drawFastHLine(PX, PY + TAB_H, w + 2, DEEP); tft.drawFastHLine(PX, PY + TAB_H + 1, w + 2, DEEP);
  text(label, PX + 8, PY + TAB_H / 2 + 1, PAPER, &fonts::Font2, textdatum_t::middle_left);
  if (screen == WRITE) drawSteps();
}
void drawTab() { char l[28]; if (presetTo == "*") snprintf(l, sizeof l, "To everyone"); else snprintf(l, sizeof l, "To %s", presetTo.c_str()); drawTabFor(l); }

// The card is kept in memory too, 4 bits per pixel (about 49 KB), so the fill bucket knows what's where.
std::vector<uint8_t> cbuf(PW * PH / 2);
inline uint8_t cget(int x, int y) { int i = y * PW + x; uint8_t b = cbuf[i >> 1]; return (i & 1) ? (b >> 4) : (b & 15); }
inline void cset(int x, int y, uint8_t c) { int i = y * PW + x; uint8_t& b = cbuf[i >> 1]; b = (i & 1) ? (uint8_t)((b & 0x0F) | (c << 4)) : (uint8_t)((b & 0xF0) | c); }
void blankCard() {
  std::fill(cbuf.begin(), cbuf.end(), 0);
  tft.fillRect(PX, PY, PW, PH, PAPER);
  tft.drawRect(PX - 2, PY - 2, PW + 4, PH + 4, DEEP); tft.drawRect(PX - 1, PY - 1, PW + 2, PH + 2, DEEP);
}
// the back of a postcard: lines for the message, a divider, address lines and a dashed stamp box
std::string addrTo;   // who the card on screen is addressed to (written on its address lines)
// withName: false when only a small erased spot is being patched and it doesn't touch the name (drawing
// text is slow, and erasing calls this for every dot, so drawing it each time froze the board on FLIP)
void drawBackDecor(bool withName) {
  for (int y = 76; y <= 244; y += 42) tft.fillRect(PX + 12, PY + y, 212, 2, LINEC);   // five wide lines: write big
  if (withName && !addrTo.empty()) {   // addressed like a real postcard, so it's clear who gets it
    std::string n = addrTo == "*" ? std::string("Everyone") : addrTo;
    text("TO", PX + 250, PY + 136, SKY, &fonts::Font2, textdatum_t::middle_left);
    // the name as big as fits the address lines (up to 1.6x the big font)
    tft.setFont(&SilkFont); tft.setTextSize(1); int sc = std::max(1, std::min(4, 92 / std::max(1, (int)tft.textWidth(n.c_str()))));   // whole pixels: as big as fits
    tft.setTextSize(sc); tft.setTextColor(INK); tft.setTextDatum(textdatum_t::middle_left);
    tft.drawString(n.c_str(), PX + 270, PY + 128); tft.setTextSize(1);
  }
  tft.fillRect(PX + 236, PY + 34, 2, 216, LINEC);
  for (int y = 150; y <= 214; y += 32) tft.fillRect(PX + 250, PY + y, 114, 2, LINEC);
  for (int x = 300; x < 360; x += 6) { tft.fillRect(PX + x, PY + 32, 3, 2, LINEC); tft.fillRect(PX + x, PY + 95, 3, 2, LINEC); }
  for (int y = 32; y < 96; y += 6) { tft.fillRect(PX + 300, PY + y, 2, 3, LINEC); tft.fillRect(PX + 359, PY + y, 2, 3, LINEC); }
}
void paintRect(int x0, int y0, int x1, int y1, uint8_t c) {
  x0 = std::max(x0, 0); y0 = std::max(y0, TOPY); x1 = std::min(x1, PW - 1); y1 = std::min(y1, PH - 1);
  if (x0 > x1 || y0 > y1) return;
  for (int y = y0; y <= y1; y++) for (int x = x0; x <= x1; x++) cset(x, y, c);
  tft.fillRect(PX + x0, PY + y0, x1 - x0 + 1, y1 - y0 + 1, PAL[c]);
  if (onBack && c == 0) {   // erasing keeps the printed lines (and the name, only if the eraser touched it)
    const bool name = x1 >= 246 && x0 <= 370 && y1 >= 100 && y0 <= 162;
    tft.setClipRect(PX + x0, PY + y0, x1 - x0 + 1, y1 - y0 + 1); drawBackDecor(name); tft.clearClipRect();
  }
}
void inkDot(int x, int y, int s, uint8_t c) { int h = s / 2; paintRect(x - h, y - h, x - h + s - 1, y - h + s - 1, c); }
void inkLine(const Pt& a, const Pt& b, int s, uint8_t c) {
  int dx = b.x - a.x, dy = b.y - a.y, n = std::max(1, std::max(abs(dx), abs(dy)));
  for (int i = 1; i <= n; i++) inkDot(a.x + dx * i / n, a.y + dy * i / n, s, c);
}
void stampShape(int x, int y, int k, uint8_t c) {
  for (int r = 0; r < 8; r++) for (int q = 0; q < 8; q++) if (STAMPS[k][r][q] == '#') { int px = x - 16 + q * 4, py = y - 16 + r * 4; paintRect(px, py, px + 3, py + 3, c); }
}
// Fill: everything touching (x, y) with the same ink, inside the outline you drew.
// Small gaps in an outline (up to about 2 * GAP_R pixels, e.g. where the pen skipped) still count as closed:
// the outline is thickened by GAP_R to find the inside, then the fill grows back out to the real lines.
// Tapping right next to a line does a plain fill. When animated it sweeps down the card.
// The Mac page does exactly the same, so fills replay in the same shape there.
const int GAP_R = 3, BITS = (PW * PH + 7) / 8;
inline bool bget(const std::vector<uint8_t>& v, int i) { return (v[i >> 3] >> (i & 7)) & 1; }
inline void bset(std::vector<uint8_t>& v, int i) { v[i >> 3] |= (uint8_t)(1 << (i & 7)); }
void floodFill(int x, int y, uint8_t c, bool animate) {
  if (x < 0 || x >= PW || y < TOPY || y >= PH) return;
  const uint8_t target = cget(x, y); if (target == c) return;
  // a fill needs three work maps (about 37 KB). If the memory isn't there, skip it rather than crash the board
  if (ESP.getMaxAllocHeap() < (uint32_t)BITS + 2048 || ESP.getFreeHeap() < (uint32_t)BITS * 3 + 20000) {
    Serial.printf("LOG fill skipped: heap free %u, largest block %u\n", (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMaxAllocHeap()); return; }
  std::vector<uint8_t> thick(BITS, 0), region(BITS, 0), prev(BITS, 0);
  // the outline thickened by GAP_R in every direction (prev holds the sideways pass first)
  for (int yy = TOPY; yy < PH; yy++) for (int xx = 0; xx < PW; xx++)
    for (int d = -GAP_R; d <= GAP_R; d++) { int q = xx + d; if (q >= 0 && q < PW && cget(q, yy) != target) { bset(prev, yy * PW + xx); break; } }
  for (int yy = TOPY; yy < PH; yy++) for (int xx = 0; xx < PW; xx++)
    for (int d = -GAP_R; d <= GAP_R; d++) { int q = yy + d; if (q >= TOPY && q < PH && bget(prev, q * PW + xx)) { bset(thick, yy * PW + xx); break; } }
  const bool loose = bget(thick, y * PW + x);
  auto open = [&](int px, int py) { int i = py * PW + px; return !bget(region, i) && (loose ? cget(px, py) == target : !bget(thick, i)); };
  // flood the inside, a row at a time
  std::vector<uint32_t> stack; stack.reserve(512); stack.push_back((uint32_t)y << 16 | (uint32_t)x);
  while (!stack.empty()) {
    uint32_t v = stack.back(); stack.pop_back(); int sx = v & 0xFFFF, sy = v >> 16;
    if (!open(sx, sy)) continue;
    int l = sx, r = sx;
    while (l > 0 && open(l - 1, sy)) l--;
    while (r < PW - 1 && open(r + 1, sy)) r++;
    for (int i = l; i <= r; i++) bset(region, sy * PW + i);
    for (int ny = sy - 1; ny <= sy + 1; ny += 2) {
      if (ny < TOPY || ny >= PH) continue;
      for (int i = l; i <= r; i++) if (open(i, ny) && (i == l || !open(i - 1, ny))) stack.push_back((uint32_t)ny << 16 | (uint32_t)i);
    }
  }
  // grow back out to the real lines, only through this ink (2 * GAP_R steps reaches into corners)
  if (!loose) for (int step = 0; step < 2 * GAP_R; step++) {
    prev = region;
    for (int yy = TOPY; yy < PH; yy++) for (int xx = 0; xx < PW; xx++) {
      int i = yy * PW + xx; if (bget(prev, i) || cget(xx, yy) != target) continue;
      if ((xx > 0 && bget(prev, i - 1)) || (xx < PW - 1 && bget(prev, i + 1)) || (yy > TOPY && bget(prev, i - PW)) || (yy < PH - 1 && bget(prev, i + PW))) bset(region, i);
    }
  }
  // paint it, row by row
  tft.startWrite();
  for (int yy = TOPY; yy < PH; yy++) {
    int xx = 0;
    while (xx < PW) {
      if (!bget(region, yy * PW + xx)) { xx++; continue; }
      int s0 = xx; while (xx < PW && bget(region, yy * PW + xx)) { cset(xx, yy, c); xx++; }
      tft.drawFastHLine(PX + s0, PY + yy, xx - s0, PAL[c]);
    }
    if (animate && yy % 6 == 0) { tft.endWrite(); delay(2); tft.startWrite(); }
  }
  tft.endWrite();
}
uint8_t inkOf(const Stroke& s) { return s.tool == ERASE ? 0 : s.color; }
void applyStroke(const std::vector<Pt>& P, const Stroke& s, bool animate) {
  const Pt& a = P[s.start];
  if (s.tool == FILL) { if (!onBack) floodFill(a.x, a.y, s.color, animate); return; }
  if (s.tool == STAMP) { stampShape(a.x, a.y, s.size % 4, s.color); return; }
  inkDot(a.x, a.y, s.size, inkOf(s));
  for (int i = 1; i < s.count; i++) inkLine(P[s.start + i - 1], P[s.start + i], s.size, inkOf(s));
}
uint8_t curSide() { return onBack ? 1 : 0; }
bool sideEmpty() { for (auto& s : strokes) if (s.side == curSide()) return false; return true; }
void redrawInk() { for (auto& s : strokes) if (s.side == curSide()) applyStroke(pts, s, false); }
void blankSideTab(const char* label) { blankCard(); if (onBack) drawBackDecor(true); drawTabFor(label); }
void sideLabel(char* l, size_t n) { if (presetTo == "*") snprintf(l, n, "To everyone"); else snprintf(l, n, "To %s", presetTo.c_str()); }
void blankSide() { char l[28]; sideLabel(l, sizeof l); blankSideTab(l); }
void drawPrompt() {   // on a blank side: what to do there
  char who[24]; if (presetTo == "*") snprintf(who, sizeof who, "everyone"); else snprintf(who, sizeof who, "%s", presetTo.c_str());
  if (onBack) {
    // in the message half only (the address side has the name), so the two don't crowd each other
    textFit("Write to", PX + 118, PY + 100, SKY, &fonts::Font4, textdatum_t::middle_center, 220);
    textFit(who, PX + 118, PY + 132, SKY, &fonts::Font4, textdatum_t::middle_center, 220);
    textFit("a few words,", PX + 118, PY + 172, SKY, &fonts::Font2, textdatum_t::middle_center, 220);
    textFit("then FLIP", PX + 118, PY + 192, SKY, &fonts::Font2, textdatum_t::middle_center, 220);
  } else {
    text("Now the front!", PX + PW / 2, PY + 120, SKY, &fonts::Font4, textdatum_t::middle_center);
    text("draw, color, fill, stamp", PX + PW / 2, PY + 156, SKY, &fonts::Font2, textdatum_t::middle_center);
  }
}
void drawPrompt();
// puts the card back after the palette, from the color map (no need to replay the strokes)
void restoreCard() {
  tft.fillRect(PX, PY, PW, PH, PAPER); if (onBack) drawBackDecor(true);
  tft.startWrite();
  for (int y = TOPY; y < PH; y++) {
    int x = 0;
    while (x < PW) { uint8_t c = cget(x, y); if (!c) { x++; continue; } int s0 = x; while (x < PW && cget(x, y) == c) x++; tft.drawFastHLine(PX + s0, PY + y, x - s0, PAL[c]); }
  }
  tft.endWrite();
  char l[28]; sideLabel(l, sizeof l); drawTabFor(l);
  if (sideEmpty()) drawPrompt();
}
void paintWriteStrip(int x, int w);
void drawWriting() {
  paletteOpen = false;
  tft.fillScreen(SCREEN); drawTools(); blankSide();
  if (sideEmpty()) drawPrompt(); else redrawInk();
}
void paintWriteStrip(int x, int w) { tft.setClipRect(x, 0, w, 320); drawWriting(); tft.clearClipRect(); }
// the card turns over: it narrows to a sliver and opens up again
void flipAnim() {
  for (int k = 1; k <= 5; k++) { int w = std::max(2, PW * (5 - k) / 5); tft.fillRect(PX - 2, PY - 2, PW + 4, PH + 4, SCREEN); tft.fillRect(PX + (PW - w) / 2, PY, w, PH, PAPER); delay(16); }
  for (int k = 1; k <= 5; k++) { int w = PW * k / 5; tft.fillRect(PX + (PW - w) / 2, PY, w, PH, PAPER); delay(16); }
}
// SEND with one side still empty: say what's missing, and turn the card to it
void needBothSides() {
  bool here = sideHasInk(curSide());
  toast(here ? (onBack ? "NOW FLIP: DRAW THE FRONT" : "NOW FLIP: WRITE THE BACK") : (onBack ? "WRITE YOUR MESSAGE HERE" : "DRAW THE FRONT HERE"));
  delay(1300);
  if (here) flipCard(); else { blankSide(); if (sideEmpty()) drawPrompt(); else redrawInk(); }
}
void liveFlip();
void flipCard() {
  Serial.printf("LOG flip: %u points, heap free %u, largest block %u\n", (unsigned)pts.size(), (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMaxAllocHeap());
  paletteOpen = false; sideSize[curSide()] = sizeIdx;
  flipAnim(); onBack = !onBack; liveFlip();
  sizeIdx = sideSize[curSide()];
  if (onBack && (tool == FILL || tool == STAMP)) tool = PEN;   // the message side is pen and eraser
  drawTools(); blankSide(); if (sideEmpty()) drawPrompt(); else redrawInk();
}

// ---------- postcards as text: {"from":"A","to":"B","s":[["p",4,[x,y,t,...],1,1],["f",0,[x,y,t],3,0],["s",2,[x,y,t],7,0],...]} ----------
// each stroke: tool (p pen, e eraser, f fill, s stamp), size (the stamp's shape for s), points, ink (0 paper .. 7 pink),
// side (0 front, 1 back). Old letters had no ink (they go on the back); the first postcards had no side (the front).
std::string letterJson(const std::string& from, const std::string& to) {
  // count first, then build: one allocation of exactly the right size (a big card is tens of KB, and
  // asking for much more than needed could fail on a busy heap and reset the board)
  size_t len = 40 + from.size() + to.size();
  for (size_t i = 0; i < strokes.size(); i++) {
    auto& s = strokes[i]; char tmp[40];
    len += snprintf(tmp, sizeof tmp, "%s[\"%c\",%d,[", i ? "," : "", TOOLCH[s.tool], s.size);
    for (int k = 0; k < s.count; k++) { auto& p = pts[s.start + k]; len += snprintf(tmp, sizeof tmp, "%s%d,%d,%lu", k ? "," : "", p.x, p.y, (unsigned long)p.t); }
    len += snprintf(tmp, sizeof tmp, "],%d,%d]", s.color, s.side);
  }
  std::string j; j.reserve(len);
  j += "{\"from\":\""; j += from; j += "\",\"to\":\""; j += to; j += "\",\"s\":[";
  for (size_t i = 0; i < strokes.size(); i++) {
    auto& s = strokes[i]; char tmp[40];
    snprintf(tmp, sizeof tmp, "%s[\"%c\",%d,[", i ? "," : "", TOOLCH[s.tool], s.size); j += tmp;
    for (int k = 0; k < s.count; k++) { auto& p = pts[s.start + k]; snprintf(tmp, sizeof tmp, "%s%d,%d,%lu", k ? "," : "", p.x, p.y, (unsigned long)p.t); j += tmp; }
    snprintf(tmp, sizeof tmp, "],%d,%d]", s.color, s.side); j += tmp;
  }
  j += "]}";
  return j;
}
std::string field(const std::string& j, const char* key) {   // reads "key":"value"
  std::string k = std::string("\"") + key + "\":\"";
  size_t a = j.find(k); if (a == std::string::npos) return "";
  a += k.size(); size_t b = j.find('"', a); if (b == std::string::npos) return "";
  return j.substr(a, std::min((size_t)12, b - a));
}
bool parseLetter(const std::string& j, Letter& L) {
  L.pts.clear(); L.strokes.clear(); L.from = field(j, "from"); L.to = field(j, "to");
  if (L.from.empty()) L.from = "Friend";
  size_t i = j.find("\"s\":["); if (i == std::string::npos) return false; i += 5;
  while (i < j.size()) {
    size_t q = j.find("[\"", i); if (q == std::string::npos) break;
    char tc = j[q + 2];
    size_t c1 = j.find(',', q); if (c1 == std::string::npos) break;
    int size = atoi(j.c_str() + c1 + 1);
    size_t lb = j.find('[', c1); if (lb == std::string::npos) break;
    size_t rb = j.find(']', lb); if (rb == std::string::npos) break;
    Tool tl = tc == 'e' ? ERASE : tc == 'f' ? FILL : tc == 's' ? STAMP : PEN;   // 't' (old thick pen) is a pen
    int color = tl == ERASE ? 0 : 1;                                             // old letters had no ink: navy
    size_t after = rb + 1; while (after < j.size() && j[after] == ' ') after++;
    int side = 1;                                                                // old letters: the back
    if (after < j.size() && j[after] == ',') {
      color = atoi(j.c_str() + after + 1); side = 0;                             // the first postcards: the front
      size_t k2 = after + 1; while (k2 < j.size() && (isdigit((unsigned char)j[k2]) || j[k2] == '-' || j[k2] == ' ')) k2++;
      if (k2 < j.size() && j[k2] == ',') side = atoi(j.c_str() + k2 + 1) ? 1 : 0;
    }
    Stroke st{(uint8_t)tl, (uint8_t)(tl == STAMP ? std::max(0, std::min(size, 3)) : std::max(1, std::min(size, 30))), (uint16_t)L.pts.size(), 0, (uint8_t)std::max(0, std::min(color, 8)), (uint8_t)side};
    const char* p = j.c_str() + lb + 1; const char* end = j.c_str() + rb; long v[3]; int k = 0;
    while (p < end) { char* e; long n = strtol(p, &e, 10); if (e == p) { p++; continue; } v[k++] = n; p = e;
      if (k == 3) { if (L.pts.size() < MAX_PTS) { L.pts.push_back({(int16_t)v[0], (int16_t)v[1], (uint32_t)v[2]}); st.count++; } k = 0; } }
    if (st.count) L.strokes.push_back(st);
    i = rb + 1;
  }
  return !L.strokes.empty();
}

// ---------- the mailbox, kept in the board's flash ----------
bool same(const std::string& a, const std::string& b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); i++) if (tolower(a[i]) != tolower(b[i])) return false;
  return true;
}
void saveNames() { File f = LittleFS.open("/names.txt", "w"); if (!f) return; for (auto& n : names) { f.print(n.c_str()); f.print('\n'); } f.close(); }
void addName(const std::string& n) {
  if (n.empty() || n == "*" || n == "Bluebird") return;
  for (auto& x : names) if (same(x, n)) return;
  names.push_back(n); saveNames();
}
void loadNames() {
  names.clear(); File f = LittleFS.open("/names.txt", "r"); if (!f) return;
  std::string cur; while (f.available()) { char c = f.read(); if (c == '\n') { if (!cur.empty()) names.push_back(cur); cur.clear(); } else if (cur.size() < 12) cur += c; }
  if (!cur.empty()) names.push_back(cur);
  f.close();
}
std::string mailPath(int num, bool read) { char p[32]; snprintf(p, sizeof p, "/mail/%d.%c", num, read ? 'r' : 'u'); return p; }
void loadMail() {
  mail.clear(); File dir = LittleFS.open("/mail"); if (!dir) return;
  File e = dir.openNextFile();
  while (e) {
    std::string nm = e.name(); size_t slash = nm.rfind('/'); if (slash != std::string::npos) nm = nm.substr(slash + 1);
    size_t dot = nm.find('.');
    if (dot != std::string::npos) {
      char head[160]; int n = e.read((uint8_t*)head, sizeof head - 1); head[std::max(0, n)] = 0; std::string h(head);
      mail.push_back({atoi(nm.c_str()), field(h, "from"), field(h, "to"), nm[dot + 1] == 'r'});
    }
    e.close(); e = dir.openNextFile();
  }
  std::sort(mail.begin(), mail.end(), [](const MailInfo& a, const MailInfo& b) { return a.num > b.num; });   // newest first
}
void storeLetter(const std::string& json) {
  std::string from = field(json, "from"), to = field(json, "to");
  addName(from); addName(to);
  if (to.empty() || to == "*") return;            // letters to everyone only go to the big screen
  int num = mail.empty() ? 1 : mail.front().num + 1;
  File f = LittleFS.open(mailPath(num, false).c_str(), "w"); if (!f) return;
  f.write((const uint8_t*)json.data(), json.size()); f.close();
  mail.insert(mail.begin(), MailInfo{num, from, to, false});
  while ((int)mail.size() > MAX_LETTERS) { MailInfo old = mail.back(); LittleFS.remove(mailPath(old.num, old.read).c_str()); mail.pop_back(); }
}
std::vector<MailInfo> mailFor(const std::string& who) { std::vector<MailInfo> v; for (auto& m : mail) if (same(m.to, who)) v.push_back(m); return v; }

// ---------- radio (ESP-NOW) ----------
const uint8_t BCAST[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
const int CHUNK = 238;
volatile int ackSeq = -1; volatile uint16_t ackId = 0;
std::vector<char> rxBuf; std::vector<bool> rxGot;
uint16_t rxId = 0, rxTotal = 0, rxCount = 0, rxDone = 0;
volatile bool rxReady = false, rxAckPending = false; volatile uint16_t rxAckId = 0, rxAckSeq = 0;
#if ESP_ARDUINO_VERSION_MAJOR >= 3
void onRecv(const esp_now_recv_info_t* info, const uint8_t* d, int len) {
#else
void onRecv(const uint8_t* mac, const uint8_t* d, int len) {
#endif
  if (len >= 7 && d[0] == 'B' && d[1] == 'P' && d[2] == 'A') { ackId = d[3] | (d[4] << 8); ackSeq = d[5] | (d[6] << 8); return; }
  if (len < 10 || d[0] != 'B' || d[1] != 'P' || d[2] != 'D' || rxReady) return;
  uint16_t id = d[3] | (d[4] << 8), seq = d[5] | (d[6] << 8), total = d[7] | (d[8] << 8); int n = d[9];
  if (n > len - 10 || total == 0 || seq >= total) return;
  if (id == rxDone) { rxAckId = id; rxAckSeq = seq; rxAckPending = true; return; }
  if (id != rxId || total != rxTotal) { rxId = id; rxTotal = total; rxCount = 0; rxBuf.assign((size_t)total * CHUNK, 0); rxGot.assign(total, false); }
  if (!rxGot[seq]) { memcpy(rxBuf.data() + (size_t)seq * CHUNK, d + 10, n); rxGot[seq] = true; rxCount++;
    if (seq == total - 1) rxBuf.resize((size_t)(total - 1) * CHUNK + n); }
  rxAckId = id; rxAckSeq = seq; rxAckPending = true;
  if (rxCount == total) rxReady = true;
}
bool radioOK = false;
void radioBegin() {
  WiFi.mode(WIFI_STA); WiFi.disconnect();
  esp_wifi_set_channel(RADIO_CHANNEL, WIFI_SECOND_CHAN_NONE);
  if (esp_now_init() != ESP_OK) return;
  esp_now_register_recv_cb(onRecv);
  esp_now_peer_info_t p = {}; memcpy(p.peer_addr, BCAST, 6); p.channel = RADIO_CHANNEL; p.encrypt = false;
  radioOK = esp_now_add_peer(&p) == ESP_OK;
}
bool radioSend(const std::string& msg) {
  if (!radioOK) return false;
  static uint16_t letterId = 0; letterId++;
  uint16_t total = (msg.size() + CHUNK - 1) / CHUNK; uint8_t buf[250];
  for (uint16_t seq = 0; seq < total; seq++) {
    int n = std::min((int)CHUNK, (int)(msg.size() - (size_t)seq * CHUNK));
    buf[0] = 'B'; buf[1] = 'P'; buf[2] = 'D';
    buf[3] = letterId & 255; buf[4] = letterId >> 8; buf[5] = seq & 255; buf[6] = seq >> 8; buf[7] = total & 255; buf[8] = total >> 8;
    buf[9] = n; memcpy(buf + 10, msg.data() + (size_t)seq * CHUNK, n);
    bool ok = false;
    for (int attempt = 0; attempt < 6 && !ok; attempt++) {
      ackSeq = -1; esp_now_send(BCAST, buf, 10 + n);
      uint32_t w = millis(); while (millis() - w < 60) { if (ackSeq == seq && ackId == letterId) { ok = true; break; } delay(1); }
    }
    if (!ok) return false;
  }
  return true;
}
// to the Mac: over the cable and wirelessly
bool toMac(const std::string& json) { Serial.print("LETTER "); Serial.println(json.c_str()); return radioSend(json); }

// ---------- live hints: while a postcard is being made, the Mac sees THAT it is happening (where the pen is,
// which ink, which side), never the drawing itself. One short line each: LIVE {"e":"start"|"pen"|"tap"|"flip"|"end",...}
uint32_t lastLive = 0, lastLiveStart = 0;
void liveSend(const char* json) {
  Serial.print("LIVE "); Serial.println(json);
  if (!radioOK) return;
  uint8_t b[250]; int n = std::min((int)strlen(json), 240);
  b[0] = 'B'; b[1] = 'P'; b[2] = 'L'; memcpy(b + 3, json, n);
  esp_now_send(BCAST, b, 3 + n);   // fire and forget: a lost hint doesn't matter
}
void liveStart() {
  lastLiveStart = millis();
  char m[96]; snprintf(m, sizeof m, "{\"e\":\"start\",\"from\":\"%s\",\"to\":\"%s\",\"s\":%d}", me.c_str(), presetTo.c_str(), onBack ? 1 : 0);
  liveSend(m);
}
void liveFlip() { if (screen != WRITE) return; char m[32]; snprintf(m, sizeof m, "{\"e\":\"flip\",\"s\":%d}", onBack ? 1 : 0); liveSend(m); }
void liveFold(int k) { char m[32]; snprintf(m, sizeof m, "{\"e\":\"fold\",\"k\":%d}", k); liveSend(m); }   // 0 flat, 1 bottom third up, 2 top third down, 3 envelope
void liveEnd() { liveSend("{\"e\":\"end\"}"); }
// x, y on the card; a tap is a fill or a stamp
void livePen(int x, int y, bool tap) {
  if (!tap && millis() - lastLive < 70) return;
  lastLive = millis();
  uint8_t c = tool == ERASE ? 0 : tool == STAMP ? STAMP_COLOR[stampIdx] : inkIdx;
  char m[96]; snprintf(m, sizeof m, "{\"e\":\"%s\",\"x\":%d,\"y\":%d,\"c\":%d,\"s\":%d}", tap ? "tap" : "pen", x, y, c, onBack ? 1 : 0);
  liveSend(m);
}

// ---------- changing screens ----------
// Into and out of the postcard, a page turns over from right to left: the new screen is drawn strip by strip
// just behind the turning page, so you never see it being built. Other screens simply switch.
void drawBirdF(bool up, int x, int y, float sx, float sy);
float easeInOut(float k);
void pageTurn(StripPaint paint) {
  const int FLAP = 40, CREASE = 3; const uint32_t DUR = 560;
  uint32_t start = millis(); int prev = 480;
  for (;;) {
    float k = std::min(1.0f, (millis() - start) / (float)DUR);
    int edge = (int)lroundf(480 * (1 - easeInOut(k)));
    tft.startWrite();
    int x1 = std::min(480, prev + CREASE);
    if (x1 > edge) paint(edge, x1 - edge);                     // the new screen, up to where the crease was
    if (edge > 0) {
      // the back of the turning page: a paper flap, wider at the bottom where the corner lifts first
      for (int y = 0; y < 320; y++) {
        int fw = FLAP * (60 + 40 * y / 320) / 100, fx = std::max(0, edge - fw);
        tft.drawFastHLine(fx, y, edge - fx, PAPER);
        if (edge - fw >= 0) tft.drawFastHLine(fx, y, 2, DEEP);  // the page's edge
        if (edge - 8 >= fx) tft.drawFastHLine(edge - 8, y, 5, LINEC);   // curl shading near the fold
      }
      tft.fillRect(edge, 0, std::min(CREASE, 480 - edge), 320, INK);   // the crease
    }
    tft.endWrite();
    prev = edge;
    if (k >= 1) break;
    delay(4);
  }
}

// ---------- screens ----------
std::vector<std::pair<Box, int>> btns;   // the buttons on the current screen and what each one does
void addBtn(const Box& b, const char* label, bool primary, int id) { button(b, label, primary); btns.push_back(std::make_pair(b, id)); }
enum : int { B_NEW = 1000, B_MORE, B_BACK, B_WRITE, B_NOTYOU, B_EVERYONE, B_SPACE, B_DEL, B_OK, B_WRITEBACK, B_DONE, B_FLIP, B_KEY = 2000, B_NAME = 3000, B_LETTER = 4000 };

void drawWho() {
  screen = WHO; btns.clear(); heading("Who are you?");
  menuKeep.push_back(Rc{0, 38, 480, 24}); text("Tap your name, or add yourself.", 240, 44, PAPER, &fonts::Font2, textdatum_t::top_center);
  const int per = 9; int pages = std::max(1, (int)((names.size() + per - 1) / per)); page %= pages;
  for (int i = 0; i < per; i++) {
    int k = page * per + i; if (k >= (int)names.size()) break;
    char l[20]; snprintf(l, sizeof l, "%s", names[k].c_str());
    addBtn({20 + (i % 3) * 150, 66 + (i / 3) * 56, 136, 44}, l, false, B_NAME + k);
  }
  if (pages > 1) addBtn({20, 266, 136, 42}, "MORE NAMES", false, B_MORE);
  addBtn({320, 266, 140, 42}, "I'M NEW +", true, B_NEW);
}
void showWho() { drawWho(); }
void drawTyped() {
  menuKeep.push_back(Rc{89, 41, 306, 46}); pixFrame(90, 42, 300, 40, PAPER);
  std::string s = typed + "_"; text(s.c_str(), 240, 63, INK, &fonts::Font4, textdatum_t::middle_center);
}
void drawType() {
  screen = TYPE; btns.clear(); heading("Type your name"); drawTyped();
  const char* rows[3] = {"QWERTYUIOP", "ASDFGHJKL", "ZXCVBNM"};
  for (int r = 0; r < 3; r++) {
    int n = strlen(rows[r]), x0 = (480 - (n * 46 - 4)) / 2;
    for (int i = 0; i < n; i++) { char l[2] = {rows[r][i], 0}; addBtn({x0 + i * 46, 96 + r * 48, 42, 42}, l, false, B_KEY + rows[r][i]); }
  }
  addBtn({12, 250, 96, 44}, "BACK", false, B_BACK); addBtn({116, 250, 170, 44}, "SPACE", false, B_SPACE);
  addBtn({294, 250, 84, 44}, "DEL", false, B_DEL); addBtn({386, 250, 82, 44}, "OK", true, B_OK);
}
void showType() { drawType(); }
void paintHomeStrip(int x, int w);
void showHome() {
  const bool turn = screen == WRITE || screen == READ;   // coming out of a postcard: turn the page
  screen = HOME; btns.clear(); homeItems.clear();
  char h[40]; snprintf(h, sizeof h, "Hi, %s*", me.c_str()); homeHead = h;
  std::vector<MailInfo> mine = mailFor(me);
  char sub[48]; if (mine.empty()) snprintf(sub, sizeof sub, "No postcards yet. Make someone one!");
  else snprintf(sub, sizeof sub, "You have %d postcard%s.", (int)mine.size(), mine.size() > 1 ? "s" : "");
  homeSub = sub;
  auto add = [](Box b, const std::string& l, uint8_t style, int id, bool isNew) { homeItems.push_back(HomeItem{b, l, style, isNew}); btns.push_back(std::make_pair(b, id)); };
  if (mine.empty()) {
    add({150, 166, 180, 64}, "WRITE TO...", 1, B_WRITE, false);
    add({170, 244, 140, 40}, "NOT YOU?", 0, B_NOTYOU, false);
  } else {
    const int per = 3; int pages = std::max(1, (int)((mine.size() + per - 1) / per)); page %= pages;
    for (int i = 0; i < per; i++) {
      int k = page * per + i; if (k >= (int)mine.size()) break;
      add({90, 70 + i * 44, 300, 38}, "From " + mine[k].from, 0, B_LETTER + mine[k].num, !mine[k].read);
    }
    add({90, 206, 180, 50}, "WRITE TO...", 1, B_WRITE, false);
    add({280, 206, 110, 50}, "NOT YOU?", 0, B_NOTYOU, false);
    if (pages > 1) add({170, 266, 140, 36}, "MORE", 0, B_MORE, false);
  }
  skyStart();
  if (dry) {   // laid out only: the move records the greeting and the items
    recText(homeHead.c_str(), 240, 10, PAPER, &fonts::Font4, textdatum_t::top_center, 470, 3, DEEP, true);
    recText(homeSub.c_str(), 240, 44, PAPER, &fonts::Font2, textdatum_t::top_center, 470, 2, DEEP, false);
    for (auto& it : homeItems) { Piece p{}; p.kind = PK_HOME; p.b = Box{it.b.x, it.b.y, it.b.w + 4, it.b.h + 4}; p.s = it.label; p.style = it.style; p.isNew = it.isNew; rec.push_back(p); }
    return;
  }
  if (turn) pageTurn(paintHomeStrip); else skyCompose(Rc{0, 0, 480, 320}, 0);
  skyT0 = millis();   // the sky starts moving once it's all there
}
// "Who is it for?" in one of two looks (choose with PICK_STYLE):
//   0 = a street of mailboxes, a name on each; tap one and its yellow flag goes up
//   1 = a stack of addressed envelopes; the people you wrote to last have a yellow stamp
const int PICK_STYLE = 1;
// a classic mailbox from the side: domed top, door at the front (left) with a yellow handle, on a post
const char* MAILBOX[19] = {
  "....oooooooooooooo....", "..oowwwwwwwwwwwwwwoo..", ".owwbbbbbbbbbbbbbbbbo.", ".owbbbbbbbbbbbbbbbbbo.",
  "obbobbbbbbbbbbbbbbbbbo", "obbobbbbbbbbbbbbbbbbbo", "oybobbbbbbbbbbbbbbbbbo", "obbobbbbbbbbbbbbbbbbbo",
  "obbobbbbbbbbbbbbbbbbbo", "obbobbbbbbbbbbbbbbbbbo", "obbodddddddddddddddddo", "oooooooooooooooooooooo",
  "........oddo..........", "........oddo..........", "........oddo..........", "........oddo..........",
  "........oddo..........", "........oddo..........", "......oooooooo........"};
// flag: 0 down (along the side), 1 halfway, 2 up. The box sits 3 pixels down so the raised flag fits above it.
void drawMailbox(int x, int y, int S, int flag) {
  tft.fillRect(x, y, 22 * S, 22 * S, SCREEN);
  const int oy = y + 3 * S;
  for (int r = 0; r < 19; r++) for (int c = 0; c < 22; c++) {
    char ch = MAILBOX[r][c]; if (ch == '.') continue;
    tft.fillRect(x + c * S, oy + r * S, S, S, ch == 'o' ? INK : ch == 'b' ? SKY : ch == 'd' ? DEEP : ch == 'y' ? BEAK : PAPER);
  }
  auto px = [&](int c, int r, uint16_t col) { tft.fillRect(x + c * S, oy + r * S, S, S, col); };
  if (flag == 0) { for (int c = 13; c <= 18; c++) px(c, 6, INK); for (int c = 18; c <= 20; c++) for (int r = 5; r <= 7; r++) px(c, r, BEAK); }
  else if (flag == 1) { for (int i = 0; i <= 5; i++) px(15 + i, 6 - i, INK); for (int c = 19; c <= 21; c++) for (int r = -1; r <= 1; r++) px(c, r, BEAK); }
  else { for (int r = -3; r <= 6; r++) px(15, r, INK); for (int c = 16; c <= 19; c++) for (int r = -3; r <= -1; r++) px(c, r, BEAK); }
}
// a tiny cork board with a pinned card, for EVERYONE (it goes up on the Mac's cork board)
void drawCork(int x, int y) {
  tft.fillRect(x, y, 34, 24, INK); tft.fillRect(x + 2, y + 2, 30, 20, PAL[6]);
  tft.fillRect(x + 9, y + 6, 16, 12, PAPER); tft.drawRect(x + 9, y + 6, 16, 12, DEEP); tft.fillRect(x + 16, y + 4, 3, 3, BEAK);
}
// a pixel line of 2x2 dots (for the envelope's flap)
void dotLineOn(lgfx::LovyanGFX& g, int x0, int y0, int x1, int y1, uint16_t col) {
  int n = std::max(abs(x1 - x0), abs(y1 - y0)) / 2; if (n < 1) n = 1;
  for (int i = 0; i <= n; i++) g.fillRect(x0 + (x1 - x0) * i / n, y0 + (y1 - y0) * i / n, 2, 2, col);
}
void dotLine(int x0, int y0, int x1, int y1, uint16_t col) { dotLineOn(tft, x0, y0, x1, y1, col); }
void drawEnvelopeCardOn(lgfx::LovyanGFX& g, const Box& b, const char* name, bool recent, bool lit) {
  pixFrameOn(g, b.x, b.y, b.w, b.h, lit ? SKY : PAPER);   // thick outline and solid shadow, like the buttons
  const bool slim = b.h < 50; const int fold = slim ? 10 : std::min(b.h / 2, 28);
  dotLineOn(g, b.x + 3, b.y + 3, b.x + b.w / 2, b.y + fold, lit ? PAPER : LINEC); dotLineOn(g, b.x + b.w / 2, b.y + fold, b.x + b.w - 5, b.y + 3, lit ? PAPER : LINEC);
  const int sx = b.x + b.w - 24, sy = b.y + 7;   // the stamp
  if (recent) { g.fillRect(sx, sy, 16, 18, BEAK); g.drawRect(sx, sy, 16, 18, INK); g.fillRect(sx + 5, sy + 6, 6, 6, PAPER); }
  else for (int i = 0; i < 16; i += 4) { g.fillRect(sx + i, sy, 2, 1, LINEC); g.fillRect(sx + i, sy + 17, 2, 1, LINEC); g.fillRect(sx, sy + i, 1, 2, LINEC); g.fillRect(sx + 15, sy + i, 1, 2, LINEC); }
  textFitOn(g, name, b.x + b.w / 2, b.y + b.h - (slim ? 11 : 17), lit ? PAPER : INK, strlen(name) <= 8 ? &fonts::Font4 : &fonts::Font2, textdatum_t::middle_center, 470);
}
void drawEnvelopeCard(const Box& b, const char* name, bool recent, bool lit) {
  if (dry) { Piece p{}; p.kind = PK_ENV; p.b = Box{b.x, b.y, b.w + 4, b.h + 4}; p.s = name; p.recent = recent; rec.push_back(p); return; }
  drawEnvelopeCardOn(tft, b, name, recent, lit);
}
Box pickBox(int i) {
  return PICK_STYLE == 0 ? Box{20 + (i % 3) * 150, 88 + (i / 3) * 90, 140, 86}
                         : Box{20 + (i % 3) * 150, 94 + (i / 3) * 84, 140, 72};
}
void drawPickTile(const Box& b, const std::string& n, bool recent, bool on) {
  char l[20]; snprintf(l, sizeof l, "%s", n.c_str());
  if (PICK_STYLE == 0) {
    tft.fillRect(b.x, b.y, b.w, b.h, SCREEN);
    drawMailbox(b.x + b.w / 2 - 33, b.y, 3, on ? 2 : 0);
    text(l, b.x + b.w / 2, b.y + b.h - 6, INK, n.size() <= 8 ? &fonts::Font4 : &fonts::Font2, textdatum_t::middle_center);
  } else drawEnvelopeCard(b, l, recent, on);
}
std::vector<int> pickRecent;   // the name indexes with a recent postcard from you
void drawPick() {
  screen = TOPICK; btns.clear(); heading("Who is it for?");
  // EVERYONE: the big screen (the Mac's cork board)
  const Box ev{20, 42, 440, 38};
  if (PICK_STYLE == 0) {
    tft.fillRect(ev.x + 3, ev.y + 3, ev.w, ev.h, DEEP); tft.fillRect(ev.x, ev.y, ev.w, ev.h, SKY);
    tft.drawRect(ev.x, ev.y, ev.w, ev.h, DEEP); tft.drawRect(ev.x + 1, ev.y + 1, ev.w - 2, ev.h - 2, DEEP);
    drawCork(ev.x + 10, ev.y + 7);
    text("EVERYONE", ev.x + 56, ev.y + ev.h / 2 + 1, PAPER, &fonts::Font4, textdatum_t::middle_left);
    text("pinned up on the big screen", ev.x + ev.w - 12, ev.y + ev.h / 2 + 1, PAPER, &fonts::Font2, textdatum_t::middle_right);
  } else drawEnvelopeCard(ev, "Everyone  (the big screen)", true, false);
  btns.push_back(std::make_pair(ev, (int)B_EVERYONE));
  std::vector<int> others; for (int i = 0; i < (int)names.size(); i++) if (!same(names[i], me)) others.push_back(i);
  // the people you've written to most recently come first
  auto lastTo = [](const std::string& n) { int r = -1; for (auto& m : mail) if (same(m.from, me) && same(m.to, n)) r = std::max(r, m.num); return r; };
  std::stable_sort(others.begin(), others.end(), [&](int a, int b) { return lastTo(names[a]) > lastTo(names[b]); });
  const int per = 6; int pages = std::max(1, (int)((others.size() + per - 1) / per)); page %= pages;
  if (others.empty()) menuKeep.push_back(Rc{60, 148, 360, 24}); if (others.empty()) text("Nobody else has signed in yet.", 240, 160, PAPER, &fonts::Font2, textdatum_t::middle_center);
  pickRecent.clear();
  for (int i = 0; i < per; i++) {
    int k = page * per + i; if (k >= (int)others.size()) break;
    const std::string& n = names[others[k]]; bool recent = lastTo(n) >= 0;
    if (recent) pickRecent.push_back(others[k]);
    Box b = pickBox(i); drawPickTile(b, n, recent, false); btns.push_back(std::make_pair(b, B_NAME + others[k]));
  }
  addBtn({20, 276, 180, 36}, "BACK", false, B_BACK);
  if (pages > 1) addBtn({320, 276, 140, 36}, "MORE NAMES", false, B_MORE);
}
// tapping a name: its mailbox flag goes up (or its envelope lights up) before the postcard opens
void pickTap(int id) {
  for (auto& bi : btns) if (bi.second == id) {
    const std::string& n = names[id - B_NAME];
    bool recent = std::find(pickRecent.begin(), pickRecent.end(), id - B_NAME) != pickRecent.end();
    if (PICK_STYLE == 0) {   // the flag swings up in two steps
      const Box& b = bi.first; const int x = b.x + b.w / 2 - 33, y = b.y;
      drawMailbox(x, y, 3, 1); delay(90); drawMailbox(x, y, 3, 2); delay(280);
    } else { drawPickTile(bi.first, n, recent, true); delay(220); }
    return;
  }
}
void showPick() { drawPick(); }
void startWriting(const std::string& to) {
  skyFree();   // the home sky's pictures (about 50 KB) aren't needed while writing: fills need that memory
  presetTo = to; addrTo = to; pts.clear(); strokes.clear(); t0 = 0; tool = PEN; onBack = true; sideSize[0] = 0; sideSize[1] = 0; sizeIdx = sideSize[1]; screen = WRITE; btns.clear(); pageTurn(paintWriteStrip); liveStart();
}
void toHomeMoving();
void signIn(const std::string& n) {
  me = n; addName(n); page = 0;
  std::string hello = "{\"hello\":\"" + n + "\"}"; toMac(hello);   // the Mac adds a mailbox for them
  if (screen == WHO || screen == TYPE) toHomeMoving(); else showHome();
}

// ---------- sending ----------
// ---------- motion ----------
// Small, bird-sized animations only: the screen can't redraw all of itself smoothly, and nothing moves
// while someone is drawing. Each frame erases where the bird was and draws it where it is.
bool wingsUp() { return (millis() / 90) % 2 == 0; }   // the wings swap every 90 ms, like on the Mac
float easeOut3(float k) { return 1 - (1 - k) * (1 - k) * (1 - k); }
float easeInOut(float k) { return k < .5f ? 2 * k * k : 1 - (-2 * k + 2) * (-2 * k + 2) / 2; }
// the bird at any size (sx, sy = screen pixels per bird pixel), top-left at x, y
void drawBirdF(bool up, int x, int y, float sx, float sy) {
  uint16_t (&g)[42][48] = up ? birdUp : birdDown;
  sx /= 2; sy /= 2;   // sx, sy are per old (24 x 21) bird pixel; the new bird has twice as many
  for (int r = 0; r < 42; r++) {
    int y0 = y + (int)lroundf(r * sy), y1 = y + (int)lroundf((r + 1) * sy); if (y1 <= y0) continue;
    for (int c = 0; c < 48; c++) {
      if (g[r][c] == CLEAR_PX) continue;
      int x0 = x + (int)lroundf(c * sx), x1 = x + (int)lroundf((c + 1) * sx);
      if (x1 > x0) tft.fillRect(x0, y0, x1 - x0, y1 - y0, g[r][c]);
    }
  }
}
// waits for the next frame (about 60 a second); a tap skips when skippable
bool touched() { int tx, ty; return tft.getTouch(&tx, &ty); }
bool frameWait(uint32_t& next, bool skippable) {
  while ((int32_t)(millis() - next) < 0) delay(1);
  next += 16;
  if (skippable && touched()) return false;
  return true;
}
Rc unite(const Rc& a, const Rc& b) { int x0 = std::min(a.x, b.x), y0 = std::min(a.y, b.y), x1 = std::max(a.x + a.w, b.x + b.w), y1 = std::max(a.y + a.h, b.y + b.h); return Rc{x0, y0, x1 - x0, y1 - y0}; }

// ----- 1. the start-up: the bird swoops in and lands next to the wordmark (about 2.5 s, tap to skip) -----
const int LOGO_BX = 68, LOGO_BY = 128, LOGO_S = 3;   // where the bird lands, and its size (72 x 63)
const int WORD_X = 156, WORD_Y = 124;                 // "BLUEBIRD / POST", blocky 8 x 8 letters at 4x
void drawWordmark(int letters) {
  const char* l1 = "BLUEBIRD"; const char* l2 = "POST";
  char a[9] = {0}, b[5] = {0};
  for (int i = 0; i < 8 && i < letters; i++) a[i] = l1[i];
  for (int i = 0; i < 4 && i < letters - 8; i++) b[i] = l2[i];
  tft.setFont(&fonts::Font8x8C64); tft.setTextSize(4); tft.setTextDatum(textdatum_t::top_left);
  tft.setTextColor(LINEC); tft.drawString(a, WORD_X + 3, WORD_Y + 3); tft.drawString(b, WORD_X + 3, WORD_Y + 43);
  tft.setTextColor(SKY);   tft.drawString(a, WORD_X, WORD_Y);         tft.drawString(b, WORD_X, WORD_Y + 40);
  tft.setTextSize(1);
}
// puts back whatever the start-up shows inside one rectangle
void bootRestore(const Rc& r, int letters, bool landed) {
  tft.setClipRect(r.x, r.y, r.w, r.h);
  tft.fillRect(r.x, r.y, r.w, r.h, PAPER);
  drawWordmark(letters);
  if (landed) drawBirdF(true, LOGO_BX, LOGO_BY, LOGO_S, LOGO_S);
  tft.clearClipRect();
}
void bootAnimation() {
  tft.fillScreen(PAPER);
  uint32_t t0 = millis(), next = t0; bool go = true; int shown = 0;
  Rc prev{0, 0, 0, 0};
  // the wordmark types itself out while a speck appears at the top right
  // then the speck grows into the bird and swoops down in an arc to its spot (0.5 s to 1.7 s)
  while (go) {
    uint32_t t = millis() - t0; if (t >= 1700) break;
    int letters = std::min(12, (int)(t / 40));
    tft.startWrite();
    if (letters != shown) { drawWordmark(letters); shown = letters; }
    if (t >= 500) {
      float e = easeOut3((t - 500) / 1200.0f), sc = (.06f + .94f * e) * LOGO_S;
      float sx = 480 * .88f, sy = 320 * .14f;
      int px = (int)(sx + (LOGO_BX - sx) * e), py = (int)(sy + (LOGO_BY - sy) * e - sinf(e * PI) * 320 * .12f);
      int w = (int)(24 * sc) + 2, h = (int)(21 * sc) + 2;
      Rc now{px - (w - 24 * LOGO_S) / 2, py - (h - 21 * LOGO_S) / 2, w, h};   // it grows around its middle
      if (prev.w) bootRestore(prev, shown, false);
      drawBirdF(wingsUp(), now.x, now.y, sc, sc);
      prev = now;
    }
    tft.endWrite();
    go = frameWait(next, true);
  }
  if (!go) { while (touched()) delay(10); tft.fillScreen(PAPER); drawWordmark(12); drawBirdF(true, LOGO_BX, LOGO_BY, LOGO_S, LOGO_S); delay(250); return; }
  // landed: a little squash from its feet, then ten pixel sparkles burst out and fade
  if (prev.w) bootRestore(prev, 12, false);
  drawWordmark(12);
  const int BW = 24 * LOGO_S, BH = 21 * LOGO_S;
  drawBirdF(true, LOGO_BX, LOGO_BY + BH * 14 / 100, LOGO_S, LOGO_S * .86f); delay(80);
  bootRestore(Rc{LOGO_BX, LOGO_BY, BW, BH}, 12, true);
  const float ang[10] = {0.12f, 0.77f, 1.41f, 1.98f, 2.63f, 3.27f, 3.84f, 4.52f, 5.09f, 5.71f};
  const float spd[10] = {0.83f, 0.61f, 0.95f, 0.72f, 1.07f, 0.55f, 0.88f, 0.66f, 1.02f, 0.78f};
  const int cx = LOGO_BX + BW / 2, cy = LOGO_BY + BH / 2, P = 3;
  Rc old[10]; for (int i = 0; i < 10; i++) old[i] = Rc{0, 0, 0, 0};
  next = millis(); uint32_t s0 = millis();
  while (go) {
    float sk = (millis() - s0) / 450.0f; if (sk > 1) break;
    tft.startWrite();
    for (int i = 0; i < 10; i++) if (old[i].w) bootRestore(old[i], 12, true);
    for (int i = 0; i < 10; i++) {
      float d = (14 + 26 * sk * spd[i]) * BW / 20.0f;
      int x = cx + (int)(cosf(ang[i]) * d), y = cy + (int)(sinf(ang[i]) * d);
      uint16_t col = sk < .7f ? (i % 3 ? SKY : BEAK) : LINEC;   // they pale before they vanish
      tft.fillRect(x - P / 2, y - P / 2, P, P, col);
      if (i % 2 == 0) { tft.fillRect(x - P * 3 / 2, y - P / 2, P, P, col); tft.fillRect(x + P / 2, y - P / 2, P, P, col); tft.fillRect(x - P / 2, y - P * 3 / 2, P, P, col); tft.fillRect(x - P / 2, y + P / 2, P, P, col); }
      old[i] = Rc{x - P * 3 / 2, y - P * 3 / 2, P * 3, P * 3};
    }
    tft.endWrite();
    go = frameWait(next, true);
  }
  for (int i = 0; i < 10; i++) if (old[i].w) bootRestore(old[i], 12, true);
  if (go) { uint32_t w = millis(); while (millis() - w < 600) { if (touched()) break; delay(10); } }
  while (touched()) delay(10);
}

// ----- 2. the home sky: the bird flies about while it waits for a postcard -----
// A 12-second routine: cruise (with a thought bubble of an empty postcard), loop-de-loop, swoop over the buttons,
// barrel roll, turn, climb and dive back. Clouds drift and wind streaks blow past. Words and buttons stay in front.
const float SKY_LOOP = 12.0f; const int BIRD_S = 5;
float lerpf(float a, float b, float u) { return a + (b - a) * u; }
float smooth(float u) { return u * u * (3 - 2 * u); }
// The routines (Dec 3): the old 12 s show first, then the others one after another in a shuffled order (a new
// order each round). Each starts and ends where the bird waits (95, 190, facing right), so they follow on smoothly.
// The delivery run only plays when there's an unread postcard. FORCE_ROUTINE >= 0 plays just that one (for testing).
enum { RT_CLASSIC, RT_BACKWARDS, RT_DIVE, RT_PERCH, RT_DELIVER, RT_HOVER, RT_NAP, RT_CHASE, RT_LOOPS, RT_N };
const float RT_DUR[RT_N] = {12.0f, 5.5f, 5.0f, 6.5f, 6.5f, 5.0f, 7.5f, 6.5f, 5.5f};
int FORCE_ROUTINE = -1;
const float HX = 95, HY = 190;   // where the bird waits
bool homeHasNew() { for (auto& m : mailFor(me)) if (!m.read) return true; return false; }
int routineFor(int k) {   // the k-th routine since the home screen came up
  if (FORCE_ROUTINE >= 0) return FORCE_ROUTINE;
  if (k == 0) return RT_CLASSIC;
  int round = (k - 1) / 8, i = (k - 1) % 8, order[8] = {RT_BACKWARDS, RT_DIVE, RT_PERCH, RT_DELIVER, RT_HOVER, RT_NAP, RT_CHASE, RT_LOOPS};
  uint32_t h = 2166136261u ^ (uint32_t)round * 16777619u;
  for (int j = 7; j > 0; j--) { h = h * 1664525u + 1013904223u; int r = (h >> 8) % (j + 1); std::swap(order[j], order[r]); }
  if (round == 0 && order[0] == RT_BACKWARDS) std::swap(order[0], order[1]);   // something new straight after the show
  if (round == 0 && order[0] == RT_CLASSIC) std::swap(order[0], order[1]);
  return order[i];
}
// moves along a straight line from a to b, facing the way it goes, nose tilted with the climb
void flyTo(float ax, float ay, float bx2, float by2, float u, float arc) {
  float v = smooth(std::max(0.0f, std::min(1.0f, u)));
  bn.x = lerpf(ax, bx2, v); bn.y = lerpf(ay, by2, v) - sinf(v * PI) * arc;
  bn.right = bx2 >= ax;
  float dy = (by2 - ay) - arc * PI * cosf(v * PI), dx = fabsf(bx2 - ax) + 1;
  bn.rot = std::max(-35.0f, std::min(35.0f, (float)(-atan2f(dy, dx) * 180 / PI * .6f)));
}
void routineAt(int r, float t) {
  const float bob = sinf(t * 4) * 4;
  bn = BirdNow{HX, HY + bob, 0, 1, true, false, false, true, 0, 0, false, 0, 0, false, 0};
  float flapP = .16f;
  switch (r) {
  case RT_CLASSIC:   // the original show: cruise with a thought bubble, loop, swoop, barrel roll, turn, climb and dive back
    bn.bubble = t > .5f && t < 2.5f;
    if (t < 2.5f) {}
    else if (t < 4.0f) { float a = smooth((t - 2.5f) / 1.5f) * 2 * PI;
      bn.x = 95 + 52 * sinf(a); bn.y = 190 - 52 + 52 * cosf(a); bn.rot = a * 180 / PI; bn.trick = true; }
    else if (t < 6.0f) { float u = smooth((t - 4) / 2);
      bn.x = lerpf(95, 385, u); bn.y = 190 - sinf(u * PI) * 70; bn.rot = atan2f(cosf(u * PI) * 70 * PI, 290) * 180 / PI * .8f; }
    else if (t < 7.2f) { bn.x = 385; bn.sq = cosf((t - 6) / 1.2f * 2 * PI); bn.trick = true; }
    else if (t < 8.0f) { bn.x = 385; bn.right = t < 7.6f; }
    else if (t < 10.0f) { float u = (t - 8) / 2; bn.right = false;
      if (u < .35f) { float v = smooth(u / .35f); bn.x = lerpf(385, 400, v); bn.y = lerpf(190, 110, v); bn.rot = 20 * v; }
      else { float v = smooth((u - .35f) / .65f); bn.x = lerpf(400, 95, v); bn.y = 110 + sinf(v * PI) * 120 + 80 * v; bn.rot = -40 * cosf(v * PI); bn.trick = true; } }
    else { bn.sq = t < 10.2f ? -1 : 1; }
    break;
  case RT_BACKWARDS:   // flies out to the right, then all the way back flying backwards, flapping hard
    if (t < 1.6f) flyTo(HX, HY, 385, 165, t / 1.6f, 30);
    else if (t < 4.6f) { float u = (t - 1.6f) / 3.0f, v = smooth(u);
      bn.x = lerpf(385, HX, v); bn.y = lerpf(165, HY, v) + sinf(u * PI * 4) * 6; bn.right = true; bn.rot = 12 + sinf(u * PI * 6) * 5; flapP = .07f;
      if (u > .1f && u < .9f) bn.trick = true; }
    else { float u = (t - 4.6f) / .9f; bn.rot = 12 * (1 - u); bn.sq = u < .5f ? 1 - u * 1.4f : .3f + (u - .5f) * 1.4f; }   // a little shake
    break;
  case RT_DIVE:   // climbs to the top, hangs there a moment, dives steeply past the buttons and pulls up
    if (t < 1.3f) flyTo(HX, HY, 300, 45, t / 1.3f, 0), bn.rot = 30 * sinf(t / 1.3f * PI);
    else if (t < 1.7f) { bn.x = 300; bn.y = 45 + sinf((t - 1.3f) * 20) * 2; bn.rot = -10; flapP = .08f; }
    else if (t < 2.6f) { float u = (t - 1.7f) / .9f, v = u * u; bn.x = lerpf(300, 340, v); bn.y = lerpf(45, 275, v); bn.rot = -70; bn.up = true; bn.trick = true; flapP = 99; }
    else if (t < 3.4f) { float u = (t - 2.6f) / .8f, a = u * PI * .9f; bn.right = false; bn.x = 340 - sinf(a) * 70; bn.y = 275 - (1 - cosf(a)) * 70; bn.rot = -70 + u * 110; bn.trick = true; }
    else flyTo(340 - sinf(PI * .9f) * 70, 275 - (1 - cosf(PI * .9f)) * 70, HX, HY, (t - 3.4f) / 1.6f, 25), bn.right = t > 4.8f ? true : false;
    break;
  case RT_PERCH: {   // lands on top of WRITE TO..., pecks at it, looks round, flies back
    Box w{150, 166, 180, 64}; for (auto& it : homeItems) if (it.style == 1) w = it.b;
    const float px = w.x + w.w * .55f, py = w.y - 54;   // feet on the button's top edge
    if (t < 1.4f) flyTo(HX, HY, px, py, t / 1.4f, 50);
    else if (t < 5.2f) { float u = t - 1.4f; bn.x = px; bn.y = py; bn.up = true; flapP = 99; bn.right = true;
      float pk = fmodf(u, 1.3f);
      if (u < 2.6f && pk > .3f && pk < .75f) bn.rot = (((int)((pk - .3f) / .15f)) % 2 == 0) ? -30 : -5;   // three quick pecks
      if (u >= 2.6f && u < 3.2f) bn.right = false;   // looks the other way
      if (u >= 3.2f && u < 3.4f) bn.y = py - 6; }    // a hop
    else flyTo(px, py, HX, HY, (t - 5.2f) / 1.3f, 40);
    break; }
  case RT_DELIVER: {   // off to the left, back in under your postcard with an envelope, tosses it into the card from the right, back home
    Box c{90, 70, 300, 38}; for (auto& it : homeItems) if (it.style == 0 && it.label.rfind("From", 0) == 0) { c = it.b; break; }
    const float hx = std::min(445.0f, c.x + c.w + 55.0f), hy = c.y + 58, tx = c.x + c.w - 40.0f, ty = c.y + c.h / 2.0f;
    if (t < 1.0f) flyTo(HX, HY, -90, 160, t, 30);
    else if (t < 2.9f) { flyTo(-90, 150, hx, hy, (t - 1.0f) / 1.9f, -25); bn.env = true; bn.ex = bn.x + 4; bn.ey = bn.y + 50; }
    else if (t < 4.0f) { float u = (t - 2.9f) / 1.1f; bn.x = hx; bn.y = hy + sinf(u * PI * 4) * 3; bn.right = false; flapP = .07f;
      if (u < .25f) { bn.env = true; bn.ex = hx - 4; bn.ey = hy + 50; }
      else if (u < .75f) { float v = (u - .25f) / .5f; bn.env = true; bn.ex = lerpf(hx - 4, tx, v); bn.ey = lerpf(hy + 50, ty, v) - sinf(v * PI) * 40; }   // tossed into the card
      if (u > .7f && u < .95f) { bn.trick = true; }   // a sparkle as it lands
      bn.rot = u > .25f && u < .45f ? 15 : 0; }
    else { flyTo(hx, hy, HX, HY, (t - 4.0f) / 2.2f, 35); if (t > 6.2f) bn.right = true; }
    break; }
  case RT_HOVER:   // flies out, hovers flapping fast, looks left and right, comes back
    if (t < 1.2f) flyTo(HX, HY, 330, 160, t / 1.2f, 30);
    else if (t < 3.8f) { float u = t - 1.2f; bn.x = 330; bn.y = 160 + sinf(u * 6) * 3; flapP = .06f; bn.rot = 8;
      bn.right = !(u > .8f && u < 1.4f) && !(u > 1.9f && u < 2.2f); }
    else flyTo(330, 160, HX, HY, (t - 3.8f) / 1.2f, 30);
    break;
  case RT_NAP: {   // a cloud drifts in, it lands on it and dozes (z z z), wakes with a start and flies back
    const float nx = 415, ny = 128;   // up and to the right, clear of the buttons
    bn.cloud = true; bn.cy = ny + 52;
    bn.cx = t < 1.4f ? lerpf(560, nx, smooth(t / 1.4f)) : t < 5.6f ? nx : nx + (t - 5.6f) * 110;
    if (t < 1.4f) flyTo(HX, HY, nx, ny, t / 1.4f, 40);
    else if (t < 5.6f) { float u = t - 1.4f; bn.x = nx; bn.y = ny + (u < 3.6f ? sinf(u * 2) * 1.5f : 0); bn.up = true; flapP = 99; bn.right = false;
      bn.rot = u > .4f && u < 3.6f ? -10 : 0;   // nodding off
      if (u > .6f && u < 3.6f) bn.zzz = 1 + ((int)((u - .6f) / .5f)) % 3;
      if (u >= 3.6f && u < 3.9f) bn.y = ny - 10, bn.trick = true; }   // wakes with a start
    else flyTo(nx, ny, HX, HY, (t - 5.6f) / 1.9f, 40);
    break; }
  case RT_CHASE: {   // a little envelope blows across; it turns, chases it, catches it and carries it off; back from the left
    const float ex = lerpf(-30, 420, std::min(1.0f, t / 3.6f)), ey = 120 + sinf(t * 3.2f) * 26;
    if (t < 3.6f) { bn.env = true; bn.ex = ex; bn.ey = ey; }
    if (t < .9f) { bn.sq = t < .5f ? 1 : -1; if (t > .5f) bn.sq = 1; }   // looks back at it
    else if (t < 3.6f) { float u = (t - .9f) / 2.7f, v = smooth(u); bn.x = lerpf(HX, ex - 6, v); bn.y = lerpf(HY, ey - 50, v); bn.right = true; flapP = .07f;
      bn.rot = std::max(-30.0f, std::min(30.0f, -(bn.y - HY) * .1f)); }
    else if (t < 4.6f) { flyTo(414, 70, 580, 40, (t - 3.6f) / 1.0f, 0); bn.env = true; bn.ex = bn.x + 4; bn.ey = bn.y + 50; }   // got it
    else flyTo(-90, HY - 20, HX, HY, (t - 4.6f) / 1.9f, 10);
    break; }
  case RT_LOOPS:   // out to the middle, two loop-the-loops, back
    if (t < 1.0f) flyTo(HX, HY, 230, 175, t, 20);
    else if (t < 4.0f) { float a = smooth((t - 1.0f) / 3.0f) * 4 * PI; bn.x = 230 + 58 * sinf(a) + (t - 1.0f) * 4; bn.y = 175 - 58 + 58 * cosf(a); bn.rot = a * 180 / PI; bn.trick = true; flapP = .09f; }
    else flyTo(242, 175, HX, HY, (t - 4.0f) / 1.5f, 25);
    break;
  }
  if (flapP < 50) bn.up = ((int)(t / (bn.trick ? std::min(flapP, .09f) : flapP))) % 2 == 0;
}
int rtK = 0; float rtT0 = 0;   // which routine is playing (its number since the home screen came up) and when it started
void birdAt(float t) {
  if (t < rtT0) { rtK = 0; rtT0 = 0; }
  for (int guard = 0; guard < 64; guard++) {
    int r = routineFor(rtK);
    if (r == RT_DELIVER && !homeHasNew()) r = RT_HOVER;   // nothing to deliver: it hovers instead
    if (t - rtT0 < RT_DUR[r]) { routineAt(r, t - rtT0); return; }
    rtT0 += RT_DUR[r]; rtK++;
  }
  routineAt(RT_CLASSIC, 0);
}
// the screen angle (clockwise) for the bird sprite: a left-facing bird is the mirrored sprite, so it tilts the other way
float birdAngle() { return bn.right ? -bn.rot : bn.rot; }
Rc birdRect() {
  float zx = BIRD_S * std::max(.2f, fabsf(bn.sq)), w = 24 * zx, h = 21 * BIRD_S, a = birdAngle() * PI / 180;
  float hw = (fabsf(w * cosf(a)) + fabsf(h * sinf(a))) / 2 + BIRD_S + 2, hh = (fabsf(w * sinf(a)) + fabsf(h * cosf(a))) / 2 + BIRD_S + 2;   // a little extra: rotated pixels can land just outside
  Rc r{(int)(bn.x - hw), (int)(bn.y - hh), (int)(2 * hw) + 1, (int)(2 * hh) + 1};
  if (bn.bubble) { int ax = (int)bn.x + 44, ay = (int)bn.y - 28; r = unite(r, Rc{ax - 4, ay - 52, 94, 56}); }
  if (bn.env) r = unite(r, Rc{(int)bn.ex - 12, (int)bn.ey - 9, 26, 19});
  if (bn.cloud) r = unite(r, Rc{(int)bn.cx - 62, (int)bn.cy - 34, 128, 58});
  if (bn.zzz) r = unite(r, Rc{(int)bn.x - 100, (int)bn.y - 92, 184, 50});
  return r;
}
Rc sparkRect(uint32_t now) {
  Rc r{0, 0, 0, 0};
  for (int i = 0; i < sparkN; i++) if (now - sparks[i].t < 450) r = r.w ? unite(r, Rc{sparks[i].x - 2, sparks[i].y - 2, 5, 5}) : Rc{sparks[i].x - 2, sparks[i].y - 2, 5, 5};
  return r;
}
bool meets(const Rc& r, int x, int y, int w, int h) { return r.x < x + w && x < r.x + r.w && r.y < y + h && y < r.y + r.h; }
Rc cloudRect(const SkyCloud& c, int x) { return Rc{x - (int)(9 * c.s) - 1, c.y - (int)(12 * c.s) - 1, (int)(36 * c.s) + 3, (int)(23 * c.s) + 4}; }
int cloudX(const SkyCloud& c, float t) { float x = fmodf(c.x0 - t * c.v, 620); if (x < 0) x += 620; return (int)x - 70; }
int streakX(int k, float t) { float x = fmodf(k * 137 - t * 220, 640); if (x < 0) x += 640; return (int)x - 80; }
void textOn(lgfx::LovyanGFX& g, const char* s, int x, int y, uint16_t col, const lgfx::IFont* font, textdatum_t datum) {
  useFontOn(g, font, s, 470); g.setTextColor(col); g.setTextDatum(datum); g.drawString(s, x, y);
}
// the home sky's bands and a few clouds, still (for the menu screens; no memory needed)
// The menu screens' sky: the home sky's bands with clouds that drift slowly behind everything. Each step (about
// 8 times a second, so it moves in little hops like a handheld) repaints only around each cloud, and never inside
// the buttons or the words (menuKeep), so the clouds pass behind them without anything being redrawn.
int menuCloudX(const MenuCloud& c, uint32_t ms) { long x = ((long)c.x0 - (long)(ms / 120) * 1) % 620; if (x < 0) x += 620; return (int)x - 70; }   // 1 px per step, right to left
Rc menuCloudRect(const MenuCloud& c, int x) { return Rc{x - c.s * 7 / 10 - 1, c.y - c.s * 12 / 10 - 1, c.s * 36 / 10 + 3, c.s * 23 / 10 + 4}; }
// bands and clouds, clipped to r (screen coordinates), drawn into g with the screen's (ox, oy) at g's (0, 0)
void paintMenuSkyOn(lgfx::LovyanGFX& g, const Rc& r, uint32_t ms, int ox, int oy) {
  if (!menuBandOk){ const char* hex[5] = {"2F86EB", "3A8DEC", "4896EE", "57A0F0", "69ABF2"};
    for (int i = 0; i < 5; i++){ long v = strtol(hex[i], nullptr, 16); menuBand[i] = tft.color565((v >> 16) & 255, (v >> 8) & 255, v & 255); } menuBandOk = true; }
  g.setClipRect(r.x - ox, r.y - oy, r.w, r.h);
  for (int i = 0; i < 5; i++) if (i * 64 < r.y + r.h && i * 64 + 64 > r.y) g.fillRect(r.x - ox, std::max(r.y, i * 64) - oy, r.w, std::min(r.y + r.h, i * 64 + 64) - std::max(r.y, i * 64), menuBand[i]);
  const int bl[4][3] = {{0, 0, 7}, {8, -3, 9}, {17, 0, 7}, {9, 2, 7}};
  for (auto& c : MENU_CLOUDS) { int x = menuCloudX(c, ms); Rc cr = menuCloudRect(c, x);
    if (cr.x >= r.x + r.w || cr.x + cr.w <= r.x || cr.y >= r.y + r.h || cr.y + cr.h <= r.y) continue;
    for (int pass = 0; pass < 2; pass++) for (auto& b : bl)
      g.fillCircle(x + b[0] * c.s / 10 - ox, c.y + b[1] * c.s / 10 + (pass ? 0 : 2) - oy, b[2] * c.s / 10, pass ? PAPER : LINEC); }
  g.clearClipRect();
}
void paintMenuSky(const Rc& r, uint32_t ms) { paintMenuSkyOn(tft, r, ms, 0, 0); }
uint32_t menuSkyMs = 0;
void plainSky() { menuKeep.clear(); if (dry) return; menuSkyMs = millis(); paintMenuSky(Rc{0, 0, 480, 320}, menuSkyMs); }
// r minus k, as up to 4 rectangles
int rcMinus(const Rc& r, const Rc& k, Rc* out) {
  int x0 = std::max(r.x, k.x), y0 = std::max(r.y, k.y), x1 = std::min(r.x + r.w, k.x + k.w), y1 = std::min(r.y + r.h, k.y + k.h);
  if (x0 >= x1 || y0 >= y1) { out[0] = r; return 1; }
  int n = 0;
  if (y0 > r.y) out[n++] = Rc{r.x, r.y, r.w, y0 - r.y};
  if (y1 < r.y + r.h) out[n++] = Rc{r.x, y1, r.w, r.y + r.h - y1};
  if (x0 > r.x) out[n++] = Rc{r.x, y0, x0 - r.x, y1 - y0};
  if (x1 < r.x + r.w) out[n++] = Rc{x1, y0, r.x + r.w - x1, y1 - y0};
  return n;
}
void menuSkyTick() {
  uint32_t now = millis(); if (now - menuSkyMs < 120) return;
  const uint32_t was = menuSkyMs; menuSkyMs = now;
  std::vector<Rc> keep = menuKeep; for (auto& b : btns) keep.push_back(Rc{b.first.x - 1, b.first.y - 1, b.first.w + 6, b.first.h + 6});   // buttons and their shadows
  tft.startWrite();
  for (auto& c : MENU_CLOUDS) {
    Rc a = menuCloudRect(c, menuCloudX(c, was)), b = menuCloudRect(c, menuCloudX(c, now));
    if (a.x == b.x) continue;
    int x0 = std::min(a.x, b.x), x1 = std::max(a.x + a.w, b.x + b.w);
    std::vector<Rc> parts{Rc{x0, a.y, x1 - x0, a.h}}, next;
    for (auto& k : keep) { next.clear(); for (auto& p : parts) { Rc o[4]; int n = rcMinus(p, k, o); for (int i = 0; i < n; i++) next.push_back(o[i]); } parts.swap(next); }
    for (auto& p : parts) if (p.w > 0 && p.h > 0) paintMenuSky(p, now);
  }
  tft.endWrite();
}
// ----- the start-up title screen: the Mac's title (logo 5) on the menu sky, until a tap -----
// The logo (bluelogo.h) at 2x bobs a pixel step every second, a few tiny envelopes drift up behind it, the clouds
// drift as on the menu screens and TAP TO START blinks. Each change is composed off screen in strips of the
// canvas sprite (sky, clouds, envelopes, logo, words) and pushed, so nothing flickers; only what moved is redrawn.
const int TL_X = (480 - LOGO_W * 2) / 2, TL_Y = 32;
struct TitleEnv { int16_t x0; float ph0, ph, sp; };
const TitleEnv TITLE_ENV[7] = {{110, .05f, 1.2f, 1.1f}, {360, .21f, 4.0f, .8f}, {190, .38f, 2.5f, 1.25f}, {300, .52f, .4f, .95f},
                              {80, .66f, 5.1f, .75f}, {240, .81f, 3.3f, 1.05f}, {390, .93f, 1.9f, .9f}};
const Rc TITLE_WORDS{100, 256, 280, 30};
uint32_t titleT0 = 0, titleLast = 0; uint16_t logoCol[8]; bool logoColOk = false;
float titleT(uint32_t ms) { return (float)((ms - titleT0) * 12 / 1000) / 12.0f; }   // whole 1/12 s steps, like the Mac
int titleBob(float t) { float s = sinf(PI * t); return s > .3f ? -2 : s < -.3f ? 2 : 0; }
bool titleWordsOn(uint32_t ms) { return ((ms - titleT0) / 500) % 2 == 0; }
Rc titleEnvRect(int i, float t, int* v) {
  const TitleEnv& e = TITLE_ENV[i]; float u = fmodf(t / 4 + e.ph0, 1.0f);
  int x = (int)(e.x0 + u * 120 * e.sp + sinf(u * 6 + e.ph) * 10) & ~1, y = (int)(300 - u * 330) & ~1;
  int k = ((int)(t * 8 + e.ph * 3)) % 3; if (v) *v = k;
  return Rc{x, y, TENV_W[k] * 2, TENV_H[k] * 2};
}
Rc titleLogoRect() { return Rc{TL_X, TL_Y - 2, LOGO_W * 2, LOGO_H * 2 + 4}; }
void titleCompose(const Rc& r0, uint32_t ms) {
  Rc r{std::max(0, r0.x), std::max(0, r0.y), 0, 0}; r.w = std::min(480, r0.x + r0.w) - r.x; r.h = std::min(320, r0.y + r0.h) - r.y;
  if (r.w <= 0 || r.h <= 0) return;
  if (!logoColOk) { for (int i = 0; i < LOGO_NCOL; i++) logoCol[i] = tft.color565(LOGO_RGB[i][0], LOGO_RGB[i][1], LOGO_RGB[i][2]); logoColOk = true; }
  const float t = titleT(ms); const int bob = titleBob(t); const bool words = titleWordsOn(ms);
  for (int sy = r.y; sy < r.y + r.h; sy += STRIP_H) {
    const Rc st{r.x, sy, r.w, std::min(STRIP_H, r.y + r.h - sy)};
    if (!stripReady()) { paintMenuSky(st, ms); continue; }
    lgfx::LGFX_Sprite& canvas = tcan; canvas.setClipRect(0, 0, st.w, st.h);
    paintMenuSkyOn(canvas, st, ms, st.x, st.y);
    for (int i = 0; i < 7; i++) { int k; Rc e = titleEnvRect(i, t, &k);
      if (e.x >= st.x + st.w || e.x + e.w <= st.x || e.y >= st.y + st.h || e.y + e.h <= st.y) continue;
      for (int yy = 0; yy < TENV_H[k]; yy++) for (int xx = 0; xx < TENV_W[k]; xx++) { char c = TENV[k][yy][xx]; if (c == '.') continue;
        canvas.fillRect(e.x + xx * 2 - st.x, e.y + yy * 2 - st.y, 2, 2, c == 'o' ? INK : c == 'l' ? LINEC : PAPER); } }
    const int ly = TL_Y + bob;
    int r0w = std::max(0, (st.y - ly) / 2), r1w = std::min(LOGO_H, (st.y + st.h - ly + 1) / 2 + 1);
    for (int row = r0w; row < r1w; row++) for (int k = LOGO_ROW[row]; k < LOGO_ROW[row + 1]; k++)
      canvas.fillRect(TL_X + LOGO_RUN[k][0] * 2 - st.x, ly + row * 2 - st.y, LOGO_RUN[k][1] * 2, 2, logoCol[LOGO_RUN[k][2]]);
    if (words && sy < TITLE_WORDS.y + TITLE_WORDS.h && sy + st.h > TITLE_WORDS.y) {
      textOn(canvas, "TAP TO START", 243 - st.x, 262 - st.y, DEEP, &fonts::Font2, textdatum_t::top_center);
      textOn(canvas, "TAP TO START", 240 - st.x, 259 - st.y, PAPER, &fonts::Font2, textdatum_t::top_center); }
    canvas.clearClipRect(); tft.setClipRect(st.x, st.y, st.w, st.h); canvas.pushSprite(st.x, st.y); tft.waitDMA(); tft.clearClipRect();   // only the strip's part goes to the screen
  }
}
void showTitle() {
  screen = TITLE; btns.clear(); menuKeep.clear();
  titleT0 = titleLast = millis();
  tft.startWrite(); titleCompose(Rc{0, 0, 480, 320}, titleLast); tft.endWrite();
}
void titleTick() {
  const uint32_t now = millis();
  const uint32_t a = titleLast, b = now;
  if ((b - titleT0) * 12 / 1000 == (a - titleT0) * 12 / 1000 && b / 120 == a / 120 && titleWordsOn(a) == titleWordsOn(b)) return;
  titleLast = now;
  const float ta = titleT(a), tb = titleT(b);
  tft.startWrite();
  for (auto& c : MENU_CLOUDS) { Rc p = menuCloudRect(c, menuCloudX(c, a)), q = menuCloudRect(c, menuCloudX(c, b)); if (p.x != q.x) titleCompose(unite(p, q), b); }
  for (int i = 0; i < 7; i++) { Rc p = titleEnvRect(i, ta, nullptr), q = titleEnvRect(i, tb, nullptr);
    if (p.x != q.x || p.y != q.y || p.w != q.w) { if (abs(p.y - q.y) > 60) { titleCompose(p, b); titleCompose(q, b); } else titleCompose(unite(p, q), b); } }
  if (titleBob(ta) != titleBob(tb)) titleCompose(titleLogoRect(), b);
  if (titleWordsOn(a) != titleWordsOn(b)) titleCompose(TITLE_WORDS, b);
  tft.endWrite();
}
// ---------- the start-up flock (Dec 3): the opening of the title film, drawn on the board ----------
// A flock of tiny envelopes bursts out of a small bunch at the top into a heart shape (like the film), then they fly one after another (left to right)
// into the letters of the logo, so BLUEBIRD POST is spelled in envelopes; a white flash and the real logo is there:
// the title screen carries on from that exact frame. Each frame rebuilds only the box around the flock (plus the
// clouds that moved) in strips of tcan, so nothing flickers. A tap skips it.
const int FL_MAX = 340; int FL_N = 0;   // as many envelopes as the letters need (one per 3 x 3 logo pixels), at most FL_MAX
struct FlEnv { int16_t tx, ty; float hx, hy, ph, delay; };
FlEnv flEnv[FL_MAX]; int16_t flX[FL_MAX], flY[FL_MAX];
const float FL_RISE = .7f, FL_GO = .5f, FL_HOLD = .2f, FL_FLASH = .1f;   // about 1.7 s in all
float flRnd(uint32_t& s) { s = s * 1664525u + 1013904223u; return (s >> 8) / 16777216.0f; }
void flockSetup() {
  std::vector<std::pair<int16_t, int16_t>> spots;   // logo pixels on a loose grid: where the envelopes land
  for (int row = 1; row < LOGO_H; row += 3) for (int k = LOGO_ROW[row]; k < LOGO_ROW[row + 1]; k++)
    for (int x = LOGO_RUN[k][0]; x < LOGO_RUN[k][0] + LOGO_RUN[k][1]; x++) if ((x + (row / 3) % 2) % 3 == 0 && LOGO_RGB[LOGO_RUN[k][2]][2] > 200) spots.push_back({(int16_t)x, (int16_t)row});   // the letters' light faces, not the dark outline
  FL_N = std::min((int)spots.size(), FL_MAX);
  uint32_t seed = 7;
  for (int i = 0; i < FL_N; i++) {
    FlEnv& e = flEnv[i];
    auto sp = spots.empty() ? std::make_pair((int16_t)(LOGO_W / 2), (int16_t)(LOGO_H / 2)) : spots[(size_t)i * spots.size() / FL_N];
    e.tx = TL_X + sp.first * 2 - 2; e.ty = TL_Y + sp.second * 2 - 1;
    const float a = flRnd(seed) * 2 * PI, r = sqrtf(flRnd(seed));   // a spot inside a heart
    const float sa = sinf(a);
    e.hx = 16 * sa * sa * sa * r * 5.2f; e.hy = -(13 * cosf(a) - 5 * cosf(2 * a) - 2 * cosf(3 * a) - cosf(4 * a)) * r * 5.2f;
    e.ph = flRnd(seed) * 2 * PI;
    e.delay = (float)(e.tx - TL_X) / (LOGO_W * 2) * .2f + flRnd(seed) * .1f;   // they peel off left to right
  }
}
void flockAt(int i, float t, float& x, float& y) {   // where envelope i is at time t
  const FlEnv& e = flEnv[i];
  auto inFlock = [&](float u, float& fx, float& fy) {
    float k = std::min(1.0f, u / FL_RISE), ek = 1 - (1 - k) * (1 - k) * (1 - k), s = .06f + .94f * ek;   // a burst: a small bunch at the top opens out into the heart
    fx = 240 + e.hx * s + 2.5f * sinf(u * 9 + e.ph) * ek; fy = 50 + 90 * ek + e.hy * s + 2 * cosf(u * 7 + e.ph) * ek;
  };
  const float t0 = FL_RISE + e.delay;
  if (t < t0) { inFlock(t, x, y); return; }
  float sx, sy; inFlock(t0, sx, sy);
  float k = std::min(1.0f, (t - t0) / FL_GO), ek = k < .5f ? 2 * k * k : 1 - (-2 * k + 2) * (-2 * k + 2) / 2;
  x = sx + (e.tx - sx) * ek; y = sy + (e.ty - sy) * ek - sinf(PI * k) * 24;
}
void flockPaint(lgfx::LovyanGFX& g, const Rc& st, uint32_t ms, bool flash) {
  paintMenuSkyOn(g, st, ms, st.x, st.y);
  if (flash) {   // the logo as one white shape, for a moment
    for (int row = 0; row < LOGO_H; row++) { int yy = TL_Y + row * 2; if (yy + 2 <= st.y || yy >= st.y + st.h) continue;
      for (int k = LOGO_ROW[row]; k < LOGO_ROW[row + 1]; k++) g.fillRect(TL_X + LOGO_RUN[k][0] * 2 - st.x, yy - st.y, LOGO_RUN[k][1] * 2, 2, PAPER); }
    return;
  }
  for (int i = 0; i < FL_N; i++) { const int x = flX[i] - st.x, y = flY[i] - st.y;
    if (x + 5 <= 0 || x >= st.w || y + 4 <= 0 || y >= st.h) continue;
    g.fillRect(x + 1, y + 1, 4, 3, INK); g.fillRect(x, y, 4, 3, PAPER); g.fillRect(x + 1, y + 1, 2, 1, LINEC); }   // a tiny envelope: paper, a flap, an ink shadow
}
void flockCompose(Rc r, uint32_t ms, bool flash) {
  r.w = std::min(480, r.x + r.w) - std::max(0, r.x); r.h = std::min(320, r.y + r.h) - std::max(0, r.y); r.x = std::max(0, r.x); r.y = std::max(0, r.y);
  if (r.w <= 0 || r.h <= 0) return;
  for (int sy = r.y; sy < r.y + r.h; sy += STRIP_H) {
    const Rc st{r.x, sy, r.w, std::min(STRIP_H, r.y + r.h - sy)};
    if (!stripReady()) { tft.setClipRect(st.x, st.y, st.w, st.h); flockPaint(tft, Rc{0, 0, 480, 320}, ms, flash); tft.clearClipRect(); continue; }
    tcan.setClipRect(0, 0, st.w, st.h); flockPaint(tcan, st, ms, flash); tcan.clearClipRect();
    tft.setClipRect(st.x, st.y, st.w, st.h); tcan.pushSprite(st.x, st.y); tft.waitDMA(); tft.clearClipRect();
  }
}
void bootFlock() {
  flockSetup();
  const uint32_t start = millis(); uint32_t last = start, next = start;
  Rc prev{0, 0, 0, 0};
  tft.startWrite(); flockCompose(Rc{0, 0, 480, 320}, start, false); tft.endWrite();
  float lastT = 0; for (int i = 0; i < FL_N; i++) lastT = std::max(lastT, FL_RISE + flEnv[i].delay + FL_GO);
  const float tFlash = lastT + FL_HOLD, tEnd = tFlash + FL_FLASH;
  bool flashed = false;
  for (;;) {
    if (touched()) break;   // a tap skips it
    const uint32_t now = millis(); const float t = (now - start) / 1000.0f;
    if (t >= tEnd) break;
    tft.startWrite();
    for (auto& c : MENU_CLOUDS) { Rc p = menuCloudRect(c, menuCloudX(c, last)), q = menuCloudRect(c, menuCloudX(c, now)); if (p.x != q.x) flockCompose(unite(p, q), now, false); }
    if (t >= tFlash) { if (!flashed) { flashed = true; flockCompose(unite(prev, titleLogoRect()), now, true); } }
    else {
      int x0 = 9999, y0 = 9999, x1 = -9999, y1 = -9999;
      for (int i = 0; i < FL_N; i++) { float x, y; flockAt(i, t, x, y); flX[i] = (int16_t)lroundf(x); flY[i] = (int16_t)lroundf(y);
        x0 = std::min(x0, (int)flX[i]); y0 = std::min(y0, (int)flY[i]); x1 = std::max(x1, flX[i] + 5); y1 = std::max(y1, flY[i] + 4); }
      Rc now_{x0, y0, x1 - x0, y1 - y0};
      flockCompose(prev.w > 0 ? unite(prev, now_) : now_, now, false); prev = now_;
    }
    tft.endWrite();
    last = now; next += 33; while ((int32_t)(millis() - next) < 0) delay(1);
  }
  while (touched()) delay(10);
}
void homeItemOn(lgfx::LovyanGFX& g, const std::string& label, uint8_t style, bool isNew, int x, int y, int w, int h) {
  g.fillRect(x + 4, y + 4, w, h, INK); g.fillRect(x, y, w, h, style ? BEAK : PAPER);
  for (int i = 0; i < 3; i++) g.drawRect(x + i, y + i, w - 2 * i, h - 2 * i, INK);
  textOn(g, label.c_str(), x + w / 2, y + h / 2 + 1, INK, style ? &fonts::Font4 : &fonts::Font2, textdatum_t::middle_center);
  if (isNew) { g.fillRect(x + w - 50, y + 9, 40, 20, BEAK); g.drawRect(x + w - 50, y + 9, 40, 20, INK); textOn(g, "NEW", x + w - 30, y + 20, INK, &fonts::Font0, textdatum_t::middle_center); }
}
// Paints the part of the sky scene at (ox, oy, w, h) into g, with that corner at g's (0, 0).
void paintSky(lgfx::LovyanGFX& g, int ox, int oy, int w, int h, float t) {
  const Rc R{ox, oy, w, h};
  for (int i = 0; i < 5; i++) { int y0 = i * 64; if (y0 < oy + h && y0 + 64 > oy) g.fillRect(0, y0 - oy, w, 64, BAND[i]); }
  for (int k = 0; k < 9; k++) { int x = streakX(k, t), y = 78 + k * 27, l = 26 + (k % 3) * 10;
    if (meets(R, x, y, l, 2)) g.fillRect(x - ox, y - oy, l, 2, STREAK); }
  for (auto& c : skyClouds) { int x = cloudX(c, t); if (!meets(R, cloudRect(c, x).x, cloudRect(c, x).y, cloudRect(c, x).w, cloudRect(c, x).h)) continue;
    const int bl[4][3] = {{0, 0, 7}, {8, -3, 9}, {17, 0, 7}, {9, 2, 7}};
    for (int pass = 0; pass < 2; pass++) for (auto& b : bl)
      g.fillCircle(x + (int)(b[0] * c.s) - ox, c.y + (int)(b[1] * c.s) + (pass ? 0 : 2) - oy, (int)(b[2] * c.s), pass ? PAPER : LINEC); }
  uint32_t now = skyT0 + (uint32_t)(t * 1000);
  for (int i = 0; i < sparkN; i++) { uint32_t age = now - sparks[i].t; if (age >= 450) continue;
    int r = age < 220 ? 2 : 1; if (meets(R, sparks[i].x - r, sparks[i].y - r, 2 * r + 1, 2 * r + 1)) g.fillRect(sparks[i].x - r - ox, sparks[i].y - r - oy, 2 * r + 1, 2 * r + 1, PAPER); }
  Rc br = birdRect();
  if (bn.cloud && meets(R, (int)bn.cx - 62, (int)bn.cy - 34, 128, 58)) {   // the nap cloud
    const int bl[4][3] = {{0, 0, 7}, {8, -3, 9}, {17, 0, 7}, {9, 2, 7}}; const float cs = 3.2f; const int x0 = (int)bn.cx - (int)(9 * cs), y0 = (int)bn.cy;
    for (int pass = 0; pass < 2; pass++) for (auto& b : bl)
      g.fillCircle(x0 + (int)(b[0] * cs) - ox, y0 + (int)(b[1] * cs) + (pass ? 0 : 2) - oy, (int)(b[2] * cs), pass ? PAPER : LINEC); }
  if (bn.env && meets(R, (int)bn.ex - 12, (int)bn.ey - 9, 26, 19)) {   // a little envelope (2 px pixels): paper, ink edge, the flap's V, a yellow stamp
    const int x = (int)bn.ex - 11 - ox, y = (int)bn.ey - 8 - oy;
    g.fillRect(x + 2, y + 2, 22, 16, INK); g.fillRect(x, y, 22, 16, INK); g.fillRect(x + 2, y + 2, 18, 12, PAPER);
    for (int i = 0; i < 4; i++) { g.fillRect(x + 2 + i * 2, y + 2 + i * 2, 2, 2, LINEC); g.fillRect(x + 18 - i * 2, y + 2 + i * 2, 2, 2, LINEC); }
    g.fillRect(x + 15, y + 4, 4, 4, BEAK); }
  if (meets(R, br.x, br.y, br.w, br.h)) {
    bool mirror = !bn.right; if (bn.sq < 0) mirror = !mirror;
    if (!birdSprOk) {   // no sprites: the plain bird, unrotated, a block per pixel
      uint16_t (&gr)[42][48] = bn.up ? birdUp : birdDown; const float sx = BIRD_S / 2.0f * std::max(.2f, fabsf(bn.sq)), sy = BIRD_S / 2.0f;
      const int cx = lroundf(bn.x) - ox, cy = lroundf(bn.y) - oy;
      for (int r = 0; r < 42; r++) { int y0 = cy + (int)lroundf((r - 21) * sy), y1 = cy + (int)lroundf((r - 20) * sy); if (y1 <= y0) continue;
        for (int c = 0; c < 48; c++) { uint16_t col = gr[r][mirror ? 47 - c : c]; if (col == CLEAR_PX) continue;
          int x0 = cx + (int)lroundf((c - 24) * sx), x1 = cx + (int)lroundf((c - 23) * sx); if (x1 > x0) g.fillRect(x0, y0, x1 - x0, y1 - y0, col); } }
    } else {
    lgfx::LGFX_Sprite& sp = birdSpr[(bn.up ? 0 : 1) + (mirror ? 2 : 0)];
    sp.pushRotateZoom(&g, (float)(lroundf(bn.x) - ox), (float)(lroundf(bn.y) - oy),   // whole pixels, so every piece of the screen agrees
                     birdAngle(), BIRD_S / 2.0f * std::max(.2f, fabsf(bn.sq)), BIRD_S / 2.0f, CLEAR_PX);   // the new bird has twice the pixels
    }
    for (int i = 0; i < bn.zzz; i++) {   // z z z, each a little bigger and higher
      const int k = 2 + i, zx = (int)bn.x + (bn.x > 300 ? -40 - i * 14 - 4 * k : 28 + i * 14) - ox, zy = (int)bn.y - 52 - i * 14 - oy;   // on the open side
      g.fillRect(zx, zy, 4 * k, k, PAPER); g.fillRect(zx, zy + 4 * k - k, 4 * k, k, PAPER);
      for (int j = 0; j < 3; j++) g.fillRect(zx + (3 - j) * k - k / 2, zy + k + j * k * 2 / 3, k, k, PAPER); }
    if (bn.bubble) {   // a thought bubble: an empty postcard, and dots that tick while it waits
      int ax = (int)bn.x + 44 - ox, ay = (int)bn.y - 28 - oy, bx = ax + 18, by = ay - 50;
      g.fillCircle(ax, ay, 3, PAPER); g.drawCircle(ax, ay, 3, DEEP); g.fillCircle(ax + 10, ay - 10, 5, PAPER); g.drawCircle(ax + 10, ay - 10, 5, DEEP);
      g.fillRoundRect(bx, by, 70, 44, 12, PAPER); g.drawRoundRect(bx, by, 70, 44, 12, DEEP); g.drawRoundRect(bx + 1, by + 1, 68, 42, 11, DEEP);
      g.drawRect(bx + 14, by + 11, 42, 22, DEEP); g.drawRect(bx + 15, by + 12, 40, 20, DEEP);
      g.drawFastVLine(bx + 35, by + 14, 16, LINEC); g.drawRect(bx + 45, by + 14, 8, 8, SKY);
      int dots = ((int)(t * 3)) % 4; for (int i = 0; i < 3; i++) if (i < dots) g.fillRect(bx + 40 + i * 5, by + 26, 2, 2, DEEP);
    }
  }
  if (oy < 62) {   // the greeting, white with a hard shadow
    textOn(g, homeHead.c_str(), 243 - ox, 13 - oy, DEEP, &fonts::Font4, textdatum_t::top_center);
    textOn(g, homeHead.c_str(), 240 - ox, 10 - oy, PAPER, &fonts::Font4, textdatum_t::top_center);
    textOn(g, homeSub.c_str(), 242 - ox, 46 - oy, DEEP, &fonts::Font2, textdatum_t::top_center);
    textOn(g, homeSub.c_str(), 240 - ox, 44 - oy, PAPER, &fonts::Font2, textdatum_t::top_center);
  }
  for (auto& it : homeItems) {
    const Box& b = it.b; if (!meets(R, b.x, b.y, b.w + 3, b.h + 3)) continue;
    homeItemOn(g, it.label, it.style, it.isNew, b.x - ox, b.y - oy, b.w, b.h);
  }
}
// rebuilds one rectangle of the home screen, piece by piece through the canvas
void skyCompose(Rc r, float t) {
  int x0 = std::max(0, r.x), y0 = std::max(0, r.y), x1 = std::min(480, r.x + r.w), y1 = std::min(320, r.y + r.h);
  if (x1 <= x0 || y1 <= y0) return;
  if (stripReady()) {   // built off screen in the strip buffer, a band at a time, so the bird and the clouds never flash over the words and buttons
    for (int ty = y0; ty < y1; ty += STRIP_H) { const int h = std::min(STRIP_H, y1 - ty);
      tcan.setClipRect(0, 0, x1 - x0, h); paintSky(tcan, x0, ty, x1 - x0, h, t); tcan.clearClipRect();
      tft.setClipRect(x0, ty, x1 - x0, h); tcan.pushSprite(x0, ty); tft.waitDMA(); tft.clearClipRect(); }
    return;
  }
  if (!canvasOk) { tft.setClipRect(x0, y0, x1 - x0, y1 - y0); paintSky(tft, 0, 0, 480, 320, t); tft.clearClipRect(); return; }
  const int CW = canvas.width(), CH = canvas.height();
  for (int ty = y0; ty < y1; ty += CH) for (int tx = x0; tx < x1; tx += CW) {
    int w = std::min(CW, x1 - tx), h = std::min(CH, y1 - ty);
    canvas.setClipRect(0, 0, w, h); paintSky(canvas, tx, ty, w, h, t); canvas.clearClipRect();
    tft.setClipRect(tx, ty, w, h); canvas.pushSprite(tx, ty); tft.waitDMA(); tft.clearClipRect();   // wait: the screen copies the canvas in the background, and the next piece would overwrite it mid-copy
  }
}
void makeSky() {
  if (skyMade) return; skyMade = true;
  stripReady();   // the strip buffer first: the moves need it more than the sky needs its canvas
  const char* hex[5] = {"2F86EB", "3A8DEC", "4896EE", "57A0F0", "69ABF2"};
  for (int i = 0; i < 5; i++) { long v = strtol(hex[i], nullptr, 16); BAND[i] = tft.color565((v >> 16) & 255, (v >> 8) & 255, v & 255); }
  STREAK = tft.color565(0xA9, 0xCC, 0xF5);
  birdSprOk = true;
  for (int i = 0; i < 4; i++) { birdSpr[i].setColorDepth(16); if (!birdSpr[i].createSprite(48, 42)) birdSprOk = false; }
  if (!birdSprOk) for (int i = 0; i < 4; i++) birdSpr[i].deleteSprite();   // short of memory: the bird is drawn pixel by pixel instead (never into a missing sprite)
  canvasOk = false;   // the old 160 x 112 sky canvas (35 KB) is no longer made: the sky uses the strip buffer, which leaves that memory for letters
  Serial.printf("LOG home sky: canvas %s, bird sprites %s, strip %s, heap free %u, largest block %u\n", canvasOk ? "ok" : "no", birdSprOk ? "ok" : "no", tcanOk ? "ok" : "no", (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMaxAllocHeap());
  for (int i = 0; i < 4 && birdSprOk; i++) {
    birdSpr[i].fillScreen(CLEAR_PX);
    const char** rows = (i % 2 == 0) ? BIRD_UP : BIRD_DOWN;
    for (int y = 0; y < 42; y++) for (int x = 0; x < 48; x++) { uint16_t c = birdColor(rows[y][i >= 2 ? 47 - x : x]); if (c != CLEAR_PX) birdSpr[i].drawPixel(x, y, c); }
    birdSpr[i].setPivot(24, 21);
  }
}
bool stripReady() {
  if (!tcanOk) { tcan.setColorDepth(16); tcanOk = tcan.createSprite(STRIP_W, STRIP_H) != nullptr;
    if (!tcanOk) { static uint32_t said = 0; if (millis() - said > 5000) { said = millis(); Serial.printf("LOG strip buffer: no memory (heap free %u, largest block %u)\n", (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMaxAllocHeap()); } } }
  return tcanOk; }
void stripFree() { if (tcanOk) { tcan.deleteSprite(); tcanOk = false; } }
void skyFree() {   // the sky's off-screen pictures are only needed on the home screen: give the memory back
  stripFree();   // and the strip buffer (writing and reading need the memory; it comes back on the next move)
  if (!skyMade) return;
  canvas.deleteSprite(); for (int i = 0; i < 4; i++) birdSpr[i].deleteSprite();
  skyMade = false; canvasOk = false;
}
void skyStart() {
  makeSky();
  skyT0 = millis(); skyLast = 0; sparkN = 0; birdAt(0);
  for (auto& c : skyClouds) c.drawnX = cloudX(c, 0);
  for (int k = 0; k < 9; k++) streakDrawn[k] = streakX(k, 0);
  birdPrev = birdRect(); sparkPrev = Rc{0, 0, 0, 0};
}
// one frame of the sky, about 30 a second; called from loop() while the home screen is up and nobody is touching it
void paintHomeStrip(int x, int w) { skyCompose(Rc{x, 0, w, 320}, 0); }
void homeSkyTick() {
  uint32_t now = millis(); if (now - skyLast < 33) return; skyLast = now;
  float t = (now - skyT0) / 1000.0f;
  tft.startWrite();
  for (int k = 0; k < 9; k++) { int x = streakX(k, t), l = 26 + (k % 3) * 10;
    if (x != streakDrawn[k]) { int a = std::min(x, streakDrawn[k]), b = std::max(x, streakDrawn[k]) + l;
      if (b - a > 200) { skyCompose(Rc{streakDrawn[k], 78 + k * 27, l, 2}, t); skyCompose(Rc{x, 78 + k * 27, l, 2}, t); }
      else skyCompose(Rc{a, 78 + k * 27, b - a, 2}, t);
      streakDrawn[k] = x; } }
  for (auto& c : skyClouds) { int x = cloudX(c, t);
    if (x != c.drawnX) { Rc a = cloudRect(c, c.drawnX), b = cloudRect(c, x);
      if (abs(x - c.drawnX) > 100) { skyCompose(a, t); skyCompose(b, t); } else skyCompose(unite(a, b), t);
      c.drawnX = x; } }
  birdAt(t);
  if (bn.trick) { if (sparkN == 10) { memmove(sparks, sparks + 1, 9 * sizeof(Spark)); sparkN = 9; }
    sparks[sparkN++] = Spark{(int16_t)bn.x, (int16_t)(bn.y + 30), now}; }
  Rc br = birdRect(), sr = sparkRect(now), r = unite(birdPrev, br);
  if (sparkPrev.w) r = unite(r, sparkPrev);
  if (sr.w) r = unite(r, sr);
  skyCompose(r, t);
  birdPrev = br; sparkPrev = sr;
  tft.endWrite();
}

// ----- 3. a postcard arrives: the bird flies in with an envelope, drops it, and the NEW tag pops -----
void drawCarry(bool up, int x, int y, int S) { drawSprite(env, x + 5 * S, y + 13 * S, S); drawBirdF(up, x, y, S, S); }
void arrivalAnimation(const std::string& from) {
  const int S = 3, BW = 24 * S, BH = 21 * S + 4 * S + 12 * S;   // the bird plus the envelope under it
  char h[40]; snprintf(h, sizeof h, "A postcard from %s!", from.c_str());
  tft.fillScreen(SCREEN); text(h, 240, 24, SKY, &fonts::Font4, textdatum_t::top_center);
  const int ex = 240 - 7 * S, ey = 196;                         // where the envelope lands
  const int tx = ex - 5 * S, ty = ey - 13 * S;                  // the bird when the envelope is in its feet
  uint32_t next = millis(), t0 = millis(); Rc prev{0, 0, 0, 0};
  for (;;) {   // in from the left, a gentle swoop
    float k = (millis() - t0) / 900.0f; if (k > 1) k = 1;
    float e = easeOut3(k);
    int x = (int)(-80 + (tx + 80) * e), y = (int)(70 + (ty - 70) * e - sinf(e * PI) * 24);
    tft.startWrite(); if (prev.w) tft.fillRect(prev.x, prev.y, prev.w, prev.h, SCREEN);
    drawCarry(wingsUp(), x, y, S); tft.endWrite(); prev = Rc{x, y, BW, BH};
    if (k >= 1) break; frameWait(next, false);
  }
  t0 = millis();
  for (;;) {   // it lets go: the envelope drops a little and bounces while the bird flies off up and right
    float k = (millis() - t0) / 700.0f; if (k > 1) k = 1;
    float e = k * k;
    int bx = (int)(tx + 320 * e), by = (int)(ty - 150 * e);
    int drop = k < .35f ? (int)(10 * k / .35f) : (int)(10 - 6 * sinf((k - .35f) / .65f * PI) * (1 - k));
    tft.startWrite(); tft.fillRect(prev.x, prev.y, prev.w, prev.h, SCREEN); tft.fillRect(ex - 2, ey - 2, 14 * S + 4, 12 * S + 16, SCREEN);
    drawSprite(env, ex, ey + drop, S);
    drawBirdF(wingsUp(), bx, by, S, S);
    tft.endWrite(); prev = Rc{bx, by, 24 * S, 21 * S};
    if (k >= 1) break; frameWait(next, false);
  }
  delay(350);
}
// the NEW tag on the first postcard grows and settles, twice
void popNewTag() {
  if (mailFor(me).empty() || mailFor(me)[0].read) return;
  const Box b{90, 70, 300, 38}; const int x = b.x + b.w - 50, y = b.y + 9;
  for (int i = 0; i < 2; i++) {
    tft.fillRect(x - 4, y - 3, 48, 26, BEAK); text("NEW", x + 20, y + 11, PAPER, &fonts::Font2, textdatum_t::middle_center); delay(140);
    tft.fillRect(x - 4, y - 3, 48, 26, PAPER); tft.fillRect(x, y, 40, 20, BEAK); text("NEW", x + 20, y + 11, PAPER, &fonts::Font0, textdatum_t::middle_center); delay(140);
  }
}

// ----- 4. sending: the card folds into an envelope, the bird swoops in, takes it and flies off -----
void sendAnimation() {
  tft.setClipRect(PX - 2, PY - 2, PW + 4, PH + 4);
  const int S = 3, EW = 14 * S, EH = 12 * S, ex = PX + PW / 2 - EW / 2, ey = PY + PH / 2 - EH / 2 + 20;
  uint32_t next = millis(), t0 = millis(); Rc prev{PX - 2, PY - 2, PW + 4, PH + 4};
  for (;;) {   // fold: the card shrinks down to envelope size
    float k = (millis() - t0) / 320.0f; if (k > 1) k = 1;
    float e = easeInOut(k);
    int w = (int)(PW + (EW - PW) * e), h = (int)(PH + (EH - PH) * e), x = ex + EW / 2 - w / 2, y = (int)(PY + (ey - PY) * e) + (int)((PH - h) * (1 - e) / 2);
    tft.startWrite(); tft.fillRect(prev.x, prev.y, prev.w, prev.h, SCREEN);
    tft.fillRect(x, y, w, h, PAPER); tft.drawRect(x, y, w, h, DEEP); tft.drawRect(x + 1, y + 1, w - 2, h - 2, DEEP);
    tft.endWrite(); prev = Rc{x, y, w, h};
    if (k >= 1) break; frameWait(next, false);
  }
  tft.fillRect(prev.x, prev.y, prev.w, prev.h, SCREEN); drawSprite(env, ex, ey, S);
  const int tx = ex - 5 * S, ty = ey - 13 * S, BW = 24 * S, BH = 21 * S;
  t0 = millis(); prev = Rc{0, 0, 0, 0};
  for (;;) {   // the bird swoops in from the left
    float k = (millis() - t0) / 560.0f; if (k > 1) k = 1;
    float e = easeInOut(k);
    int x = (int)(PX - 80 + (tx - PX + 80) * e), y = (int)(PY + 10 + (ty - PY - 10) * e - sinf(e * PI) * 20);
    tft.startWrite(); if (prev.w) tft.fillRect(prev.x, prev.y, prev.w, prev.h, SCREEN);
    drawSprite(env, ex, ey, S);
    drawBirdF(wingsUp(), x, y, S, S);
    tft.endWrite(); prev = Rc{x, y, BW, BH};
    if (k >= 1) break; frameWait(next, false);
  }
  delay(90);   // it grabs the envelope
  t0 = millis(); prev = Rc{tx, ty, BW, BH + EH};
  for (;;) {   // and flies off up and to the right with it
    float k = (millis() - t0) / 700.0f; if (k > 1) k = 1;
    float e = k * k;
    int x = (int)(tx + 300 * e), y = (int)(ty - 120 * e);
    tft.startWrite(); tft.fillRect(prev.x, prev.y, prev.w, prev.h + 4 * S, SCREEN);
    drawCarry(wingsUp(), x, y, S); tft.endWrite(); prev = Rc{x, y, BW, BH + EH};
    if (k >= 1) break; frameWait(next, false);
  }
  tft.clearClipRect();
}
// after the letter has left: keep it, show where it went, back home
void finishSend(const std::string& to, std::string& j) {
  storeLetter(j);                       // kept here for the recipient
  bool radio = toMac(j);                // and shown on the Mac
  std::string().swap(j);                // let go of the letter's memory before the home sky is rebuilt
  char m[40];
  if (to == "*") snprintf(m, sizeof m, "%s", radio ? "SENT TO EVERYONE!" : "SENT TO EVERYONE (CABLE)");
  else snprintf(m, sizeof m, "SENT TO %s", to.c_str());
  tft.fillScreen(SCREEN); toast(m); delay(1400);
  pts.clear(); strokes.clear(); t0 = 0; presetTo.clear(); page = 0;
  showHome();
}
void sendTo(const std::string& to) {   // the quick way (no folding): used by the fold screen's TAP TO SEND fallback too
  if (!hasInk()) return;
  skyFree();
  Serial.printf("LOG send: %u points, heap free %u, largest block %u\n", (unsigned)pts.size(), (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMaxAllocHeap());
  std::string j = letterJson(me, to);
  screen = WRITE; drawWriting(); sendAnimation();
  finishSend(to, j);
}

// ----- 5. fold and push: SEND opens this. Drag up on the card and it folds in thirds into an envelope,
// then push the envelope up off the top of the screen to send it. Let go early and it unfolds again.
const Box bFoldBack{8, 276, 116, 38}, bFoldTap{356, 276, 116, 38};
const int FOLD_S = 4, FOLD_EW = 14 * FOLD_S, FOLD_EH = 12 * FOLD_S, FOLD_EX = 240 - FOLD_EW / 2, FOLD_EY = 116;
// the bird waits at the top of the screen; the envelope fits in its feet at (bird + 5S, bird + 13S)
const int FOLD_BX = FOLD_EX - 5 * FOLD_S, FOLD_BY = 6, FOLD_BW = 24 * FOLD_S, FOLD_BH = 21 * FOLD_S, FOLD_GRAB = 13 * FOLD_S;
const int FOLD_THIRD = PH / 3;
int foldBirdY = -1000; Rc foldBirdPrev{0, 0, 0, 0};
int foldStage = 0, foldY0 = 0, foldLastY = 0, foldPushY0 = 0, foldEnvY = FOLD_EY, foldBtn = 0, foldArrow = -1;
bool foldDown = false, foldTapShown = false; uint32_t foldLift = 0, foldIdle = 0;
std::string foldTo() { return presetTo.size() ? presetTo : std::string("*"); }
void foldHint(const char* s) { tft.fillRect(128, 278, 224, 34, SCREEN); textFit(s, 240, 295, DEEP, &fonts::Font2, textdatum_t::middle_center, 220); }
void foldButtons() {
  button(bFoldBack, "BACK", false);
  if (foldTapShown) button(bFoldTap, "SEND NOW", true);
}
// a dashed crease across the card
void crease(int y) { for (int x = PX + 6; x < PX + PW - 6; x += 14) { tft.fillRect(x, y - 2, 8, 4, PAPER); tft.fillRect(x + 1, y - 1, 6, 2, DEEP); } }
void enterFold() {
  screen = WRITE; drawWriting();   // the card as it is, then everything around it goes away
  screen = FOLD;
  tft.fillRect(0, 0, PX - 2, 320, SCREEN); tft.fillRect(PX + PW + 2, 0, 480 - PX - PW - 2, 320, SCREEN);
  tft.fillRect(0, PY + PH + 2, 480, 320 - PY - PH - 2, SCREEN);
  crease(PY + FOLD_THIRD); crease(PY + 2 * FOLD_THIRD);
  foldStage = 0; foldDown = false; foldLift = 0; foldEnvY = FOLD_EY; foldArrow = -1; foldIdle = millis(); foldBirdY = -1000;
  foldButtons(); foldHint("DRAG UP TO FOLD");
  liveFold(0);   // the Mac's card lies flat again too
}
void foldDraw(int stage) {
  const int t3 = FOLD_THIRD;
  liveFold(stage);   // the Mac folds its card the same way
  if (stage == 1) {   // the bottom third folds up over the middle
    tft.fillRect(PX - 2, PY + 2 * t3, PW + 4, PH - 2 * t3 + 2, SCREEN);
    tft.fillRect(PX, PY + t3, PW, t3, PAPER); tft.drawRect(PX, PY + t3, PW, t3, DEEP); tft.drawRect(PX + 1, PY + t3 + 1, PW - 2, t3 - 2, DEEP);
    for (int y = PY + t3 + 18; y < PY + 2 * t3 - 8; y += 18) tft.fillRect(PX + 14, y, PW - 28, 1, LINEC);   // the back of the paper
    foldHint("KEEP GOING!");
  } else if (stage == 2) {   // the top third folds down: a folded letter
    tft.fillRect(PX - 2, PY - 2, PW + 4, t3 + 2, SCREEN);
    tft.fillRect(PX, PY + t3, PW, t3, PAPER); tft.drawRect(PX, PY + t3, PW, t3, DEEP); tft.drawRect(PX + 1, PY + t3 + 1, PW - 2, t3 - 2, DEEP);
    tft.drawRect(PX + 4, PY + t3 + 4, PW - 8, t3 - 8, LINEC);
  } else if (stage == 3) {   // it closes up into an envelope
    tft.fillRect(PX - 2, PY - 2, PW + 4, PH + 4, SCREEN);   // clear what's left of the card's frame
    uint32_t a = millis(); Rc prev{PX, PY + t3, PW, t3};
    for (;;) {
      float k = (millis() - a) / 220.0f; if (k > 1) k = 1; float e = easeInOut(k);
      int w = (int)(PW + (FOLD_EW - PW) * e), h = (int)(t3 + (FOLD_EH - t3) * e), x = 240 - w / 2, y = (int)(PY + t3 + (FOLD_EY - PY - t3) * e);
      tft.startWrite(); tft.fillRect(prev.x, prev.y, prev.w, prev.h, SCREEN);
      tft.fillRect(x, y, w, h, PAPER); tft.drawRect(x, y, w, h, DEEP); tft.drawRect(x + 1, y + 1, w - 2, h - 2, DEEP); tft.endWrite();
      prev = Rc{x, y, w, h}; if (k >= 1) break; delay(12);
    }
    tft.fillRect(prev.x, prev.y, prev.w, prev.h, SCREEN);
    drawSprite(env, FOLD_EX, FOLD_EY, FOLD_S);
    std::string n = foldTo() == "*" ? std::string("Everyone") : foldTo();
    char l[24]; snprintf(l, sizeof l, "To %s", n.c_str());
    text(l, 240, FOLD_EY + FOLD_EH + 22, INK, &fonts::Font4, textdatum_t::middle_center);
    foldPushY0 = foldLastY; foldEnvY = FOLD_EY;
    foldBirdY = -1000;   // no bird yet: it only shows up to catch the envelope once it's pushed up
    foldHint("PUSH IT UP!");
  }
}
void foldBirdAt(int y, bool up) {
  tft.startWrite();
  tft.fillRect(foldBirdPrev.x, foldBirdPrev.y, foldBirdPrev.w, foldBirdPrev.h, SCREEN);
  if (foldEnvY < foldBirdPrev.y + foldBirdPrev.h) drawSprite(env, FOLD_EX, foldEnvY, FOLD_S);
  drawBirdF(up, FOLD_BX, y, FOLD_S, FOLD_S); tft.endWrite();
  foldBirdPrev = Rc{FOLD_BX, y, FOLD_BW, FOLD_BH}; foldBirdY = y;
}
void foldEnvAt(int y) {   // move the envelope, wiping only the strip it left
  if (y == foldEnvY) return;
  tft.startWrite();
  if (y < foldEnvY) tft.fillRect(FOLD_EX, y + FOLD_EH, FOLD_EW, foldEnvY - y, SCREEN);
  else tft.fillRect(FOLD_EX, foldEnvY, FOLD_EW, y - foldEnvY, SCREEN);
  drawSprite(env, FOLD_EX, y, FOLD_S); tft.endWrite(); foldEnvY = y;
  if (foldBirdY > -1000 && y < foldBirdY + FOLD_BH) drawBirdF(wingsUp(), FOLD_BX, foldBirdY, FOLD_S, FOLD_S);   // the bird stays in front
}
// it's away. tossed: the envelope flies up and the bird dips down to catch it in mid-air.
// Otherwise it was pushed right up into the bird's feet. Either way the bird flies off with it.
void foldLaunch(bool toss) {
  const std::string to = foldTo();
  skyFree();
  Serial.printf("LOG send: %u points, heap free %u, largest block %u\n", (unsigned)pts.size(), (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMaxAllocHeap());
  std::string j = letterJson(me, to);
  char m[96]; snprintf(m, sizeof m, "{\"e\":\"send\",\"from\":\"%s\",\"to\":\"%s\"}", me.c_str(), to.c_str()); liveSend(m);
  tft.fillRect(0, FOLD_EY + FOLD_EH + 4, 480, 40, SCREEN);   // the "To" line
  const int S = FOLD_S;
  int by = foldBirdY;
  if (toss) {   // up it goes, slowing at the top, while the bird swoops in from the left to catch it there
    const int e0 = foldEnvY, meetEnv = FOLD_BY + FOLD_GRAB;
    uint32_t a = millis(); Rc prev{FOLD_EX, e0, FOLD_EW, FOLD_EH}; foldBirdPrev = Rc{0, 0, 0, 0};
    for (;;) {
      float k = (millis() - a) / 420.0f; if (k > 1) k = 1;
      float e = 1 - (1 - k) * (1 - k) * (1 - k);   // fast, then hanging at the top
      int ey = (int)(e0 + (meetEnv - e0) * e);
      float kb = std::max(0.0f, (k - .15f) / .85f), eb = easeInOut(kb);   // the bird sets off just after
      int bx = (int)(-FOLD_BW + (FOLD_BX + FOLD_BW) * eb); by = (int)(FOLD_BY + 46 * sinf(kb * PI) * (1 - kb));
      tft.startWrite();
      tft.fillRect(prev.x, prev.y, prev.w, prev.h, SCREEN);
      if (foldBirdPrev.w) tft.fillRect(foldBirdPrev.x, foldBirdPrev.y, foldBirdPrev.w, foldBirdPrev.h, SCREEN);
      for (int i = 0; i < 3; i++) tft.fillRect(FOLD_EX + 12 + i * 14, ey + FOLD_EH + 6 + (i % 2) * 8, 3, (int)(30 * (1 - k)), SKY);   // wind
      drawSprite(env, FOLD_EX, ey, S); drawBirdF(wingsUp(), bx, by, S, S);
      tft.endWrite();
      prev = Rc{FOLD_EX, ey, FOLD_EW, FOLD_EH + 40}; foldBirdPrev = Rc{bx, by, FOLD_BW, FOLD_BH}; foldEnvY = ey;
      if (k >= 1) break; delay(10);
    }
    tft.fillRect(prev.x, prev.y, prev.w, prev.h, SCREEN);
  }
  // caught! it holds on for a moment, then flies off up and to the right with it
  tft.startWrite(); tft.fillRect(foldBirdPrev.x, foldBirdPrev.y, foldBirdPrev.w, foldBirdPrev.h + FOLD_EH, SCREEN); tft.fillRect(FOLD_EX, foldEnvY, FOLD_EW, FOLD_EH, SCREEN);
  drawCarry(true, FOLD_BX, by, S); tft.endWrite();
  foldHint("CAUGHT IT!"); delay(260);
  uint32_t a = millis(); Rc prev{FOLD_BX, by, FOLD_BW, FOLD_GRAB + FOLD_EH};
  for (;;) {
    float k = (millis() - a) / 620.0f; if (k > 1) k = 1; float e = k * k;
    int x = (int)(FOLD_BX + 340 * e), y = (int)(by + 18 * sinf(k * PI) - 160 * e);
    tft.startWrite(); tft.fillRect(prev.x, std::max(0, prev.y), prev.w, prev.h, SCREEN);
    drawCarry(wingsUp(), x, y, S); tft.endWrite();
    prev = Rc{x, y, FOLD_BW, FOLD_GRAB + FOLD_EH}; if (k >= 1) break; delay(12);
  }
  foldBirdY = -1000;
  finishSend(to, j);
}
// the arrows beside the card bob up, so it's clear which way to drag
void foldArrows() {
  int o = (int)((millis() / 120) % 6); if (o == foldArrow) return;
  tft.startWrite();
  for (int side = 0; side < 2; side++) {
    int x = side ? PX + PW + 8 : 14;
    tft.fillRect(x, 110, 24, 50, SCREEN);
    drawIcon(ICON_SEND, x, 130 - o * 3, 3, BEAK);
  }
  tft.endWrite(); foldArrow = o;
}
void foldTick(bool t, int x, int y) {
  if (t) {
    foldLift = 0; foldIdle = millis();
    if (!foldDown) {
      foldDown = true; foldY0 = y;
      foldBtn = bFoldBack.hit(x, y) ? 1 : (foldTapShown && bFoldTap.hit(x, y)) ? 2 : 0;
      if (foldStage == 3) foldPushY0 = y;
    }
    foldLastY = y;
    if (foldBtn) return;
    if (foldStage < 3) {
      int dy = foldY0 - y, want = dy > 130 ? 3 : dy > 80 ? 2 : dy > 35 ? 1 : 0;
      while (foldStage < want) foldDraw(++foldStage);
    } else {
      int ey = FOLD_EY - std::max(0, std::min(FOLD_EY, foldPushY0 - y));
      if (ey <= FOLD_BY + FOLD_GRAB + 30) { foldEnvAt(ey); foldLaunch(true); return; }   // pushed way up: off it goes
      foldEnvAt(ey);
    }
    return;
  }
  if (foldDown) {
    if (!foldLift) foldLift = millis();
    if (millis() - foldLift < 70) return;   // a short drop-out mid-drag isn't letting go
    foldDown = false; foldLift = 0; foldIdle = millis();
    if (foldBtn == 1) { liveFold(0); screen = WRITE; drawWriting(); return; }
    if (foldBtn == 2) { sendTo(foldTo()); return; }
    if (foldStage == 3) {
      if (foldPushY0 - foldLastY > 18) { foldLaunch(true); return; }   // a flick up: toss it, the bird catches it
      while (foldEnvY < FOLD_EY) { foldEnvAt(std::min(FOLD_EY, foldEnvY + 12)); delay(12); }   // barely moved: it drops back
      foldHint("PUSH IT UP!");
    } else if (foldStage > 0) enterFold();   // let go early: it unfolds
    return;
  }
  if (foldStage < 3) foldArrows();
  else if (foldBirdY > -1000) {   // the bird hovers, bobbing and flapping, while it waits
    int y = FOLD_BY + (int)lroundf(sinf(millis() / 260.0f) * 3);
    static uint32_t lastB = 0; if (millis() - lastB > 40) { lastB = millis(); foldBirdAt(y, wingsUp()); }
  }
  if (!foldTapShown && millis() - foldIdle > 6000) { foldTapShown = true; foldButtons(); }
}
// ---------- reading a letter ----------
Letter reading; char readTab[28];
void paintReadStrip(int x, int w) { tft.setClipRect(x, 0, w, 320); tft.fillScreen(SCREEN); blankSideTab(readTab); tft.clearClipRect(); }
// plays one side of a postcard with its own timing (long pauses shortened)
void playSide(Letter& L, uint8_t side) {
  uint32_t clock = 0, prevEnd = 0; bool first = true;
  std::vector<uint32_t> start(L.strokes.size());
  for (size_t i = 0; i < L.strokes.size(); i++) {
    Stroke& s = L.strokes[i]; if (s.side != side) continue;
    uint32_t st = L.pts[s.start].t, en = L.pts[s.start + s.count - 1].t;
    uint32_t gap = first ? 0 : std::min((uint32_t)900, st > prevEnd ? st - prevEnd : (uint32_t)0); first = false;
    start[i] = clock + gap; clock = start[i] + (en - st); prevEnd = en;
  }
  uint32_t t0r = millis();
  for (size_t i = 0; i < L.strokes.size(); i++) {
    Stroke& s = L.strokes[i]; if (s.side != side) continue;
    uint32_t base = L.pts[s.start].t;
    while (millis() - t0r < start[i]) delay(2);
    if (s.tool == FILL || s.tool == STAMP) { applyStroke(L.pts, s, true); continue; }
    inkDot(L.pts[s.start].x, L.pts[s.start].y, s.size, inkOf(s));
    for (int k = 1; k < s.count; k++) {
      const Pt& p = L.pts[s.start + k];
      while (millis() - t0r < start[i] + (p.t - base)) delay(1);
      inkLine(L.pts[s.start + k - 1], p, s.size, inkOf(s));
    }
  }
}
void showRead(int num) {
  skyFree();
  bool wasRead = false;
  for (auto& m : mail) if (m.num == num) wasRead = m.read;
  File f = LittleFS.open(mailPath(num, wasRead).c_str(), "r"); if (!f) { showHome(); return; }
  const size_t n = f.size();
  Serial.printf("LOG read: %u bytes, heap free %u, largest block %u\n", (unsigned)n, (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMaxAllocHeap());
  if (n + 8192 > ESP.getMaxAllocHeap()) {   // not enough room in one piece: say so instead of crashing
    f.close(); toast("THIS POSTCARD WON'T FIT IN MEMORY"); delay(1500); showHome(); return; }
  std::string j(n, '\0'); f.read((uint8_t*)&j[0], j.size()); f.close();
  if (!parseLetter(j, reading)) { showHome(); return; }
  screen = READ; btns.clear();
  snprintf(readTab, sizeof readTab, "From %s", reading.from.c_str()); addrTo = reading.to;
  bool hasFront = false, hasBack = false; for (auto& st : reading.strokes) (st.side ? hasBack : hasFront) = true;
  onBack = !hasFront;
  pageTurn(paintReadStrip);
  // the envelope lands, then the front draws itself, the card flips, and the message writes itself
  drawSprite(env, PX + PW / 2 - 21, PY + PH / 2 - 18, 3); delay(500);
  blankSideTab(readTab); playSide(reading, curSide());
  if (hasFront && hasBack) { delay(700); flipAnim(); onBack = true; blankSideTab(readTab); playSide(reading, 1); }
  if (!wasRead) { LittleFS.rename(mailPath(num, false).c_str(), mailPath(num, true).c_str()); for (auto& m : mail) if (m.num == num) m.read = true; }
  addBtn({PX, STRIP_Y, 130, 34}, "REPLY", true, B_WRITEBACK);
  addBtn({PX + 140, STRIP_Y, 110, 34}, "FLIP", false, B_FLIP);
  addBtn({PX + PW - 116, STRIP_Y, 116, 34}, "DONE", false, B_DONE);
}

// ---------- letters arriving from the Mac ----------
void mailArrived(const std::string& json) {
  storeLetter(json);
  std::string to = field(json, "to"), from = field(json, "from");
  if (me.empty() || !same(to, me)) return;
  if (screen == HOME) { page = 0; arrivalAnimation(from); showHome(); popNewTag(); }
  else if (screen == WRITE && !drawing) { char m[40]; snprintf(m, sizeof m, "NEW POSTCARD FROM %s", from.c_str()); toast(m); delay(1300); drawWriting(); }
}
std::string serialLine;
void pollSerial() {
  while (Serial.available()) {
    char c = Serial.read();
    if (c == '\n') {
      if (serialLine.rfind("REPLY ", 0) == 0) { std::string j = serialLine.substr(6); Letter L;
        if (parseLetter(j, L)) { Serial.println("LOG REPLY OK"); mailArrived(j); } else Serial.println("LOG REPLY FAIL"); }
      serialLine.clear();
    } else if (c != '\r' && serialLine.size() < 120000) serialLine += c;
  }
}

// ---------- touch calibration, and starting fresh ----------
void calibrate(bool force) {
  uint16_t cal[8];
  prefs.begin("bluebird", false);
  bool have = prefs.getBytes("cal", cal, sizeof cal) == sizeof cal;
  if (!have || force) {
    tft.fillScreen(PAPER); text("Tap each arrow with the stylus", 240, 150, DEEP, &fonts::Font2, textdatum_t::middle_center);
    tft.calibrateTouch(cal, DEEP, PAPER, 18);
    prefs.putBytes("cal", cal, sizeof cal);
  }
  prefs.end();
  tft.setTouchCalibrate(cal);
}
void offerErase() {
  btns.clear(); heading("Start fresh?");
  text("Erase every name and letter on this device?", 240, 60, PAPER, &fonts::Font2, textdatum_t::top_center);
  addBtn({60, 140, 160, 50}, "KEEP", true, B_BACK); addBtn({260, 140, 160, 50}, "ERASE ALL", false, B_DEL);
  int x, y;
  while (tft.getTouch(&x, &y)) delay(10);
  for (;;) {
    while (!tft.getTouch(&x, &y)) delay(10);
    for (auto& b : btns) if (b.first.hit(x, y)) {
      if (b.second == B_DEL) {
        std::vector<std::string> gone; File d = LittleFS.open("/mail"); File e = d.openNextFile();
        while (e) { std::string nm = e.name(); size_t s = nm.rfind('/'); if (s != std::string::npos) nm = nm.substr(s + 1); gone.push_back("/mail/" + nm); e.close(); e = d.openNextFile(); }
        for (auto& g : gone) LittleFS.remove(g.c_str());
        LittleFS.remove("/names.txt"); names.clear(); mail.clear();
      }
      while (tft.getTouch(&x, &y)) delay(10);
      return;
    }
  }
}

// ---------- setup and loop ----------

// ---------- the screen-to-screen moves ----------
// Three moves, like a handheld's menus: TITLE -> WHO (the logo lifts away, the names drop in), WHO/TYPE -> HOME
// (the name you tapped rises into the greeting bar, the rest slide off, your postcards drop in) and HOME -> WHO IS IT
// FOR? (WRITE TO... rises into the heading bar, the envelopes drop in). Old boxes leave one after another (up off the
// top for headings, off the nearest side for the rest), the new ones drop in from below with a little bounce.
// Each frame only the rectangles that changed are rebuilt, off screen in strips (sky, then every box over it), and
// pushed, so nothing flickers. Taps are ignored while a move plays (about a second).
uint8_t trBg = 0; float trHomeT = 0; uint32_t trMs = 0;   // the sky behind: 0 menu sky (clouds at trMs), 1 home sky at time trHomeT
float trEase(uint8_t e, float k) {
  k = std::max(0.0f, std::min(1.0f, k));
  if (e == 1) return k * k * k;
  if (e == 2) return 1 - (1 - k) * (1 - k) * (1 - k);
  if (e == 3) { const float s2 = 1.4f; float u = k - 1; return u * u * ((s2 + 1) * u + s2) + 1; }
  return k;
}
bool animBox(const Anim& a, float t, Box& out) {
  if (t < a.tShow || t >= a.tHide) return false;
  float k = a.dur > 0 ? trEase(a.ease, (t - a.t0) / a.dur) : (t >= a.t0 ? 1 : 0);
  out = Box{(int)lroundf(a.from.x + (a.to.x - a.from.x) * k), (int)lroundf(a.from.y + (a.to.y - a.from.y) * k),
            (int)lroundf(a.from.w + (a.to.w - a.from.w) * k), (int)lroundf(a.from.h + (a.to.h - a.from.h) * k)};
  if (a.press && t < a.t0) { out.x += 3; out.y += 3; }
  return true;
}
void drawPieceOn(lgfx::LovyanGFX& g, const Piece& p, const Box& b, int ox, int oy) {
  const int x = b.x - ox, y = b.y - oy;
  switch (p.kind) {
    case PK_TEXT:
      if (p.sh) textFitOn(g, p.s.c_str(), x + p.ax + p.sh, y + p.ay + p.sh, p.col2, p.font, (textdatum_t)p.datum, p.maxW);
      textFitOn(g, p.s.c_str(), x + p.ax, y + p.ay, p.col, p.font, (textdatum_t)p.datum, p.maxW); break;
    case PK_FRAME: case PK_BAR: pixFrameOn(g, x, y, b.w - 4, b.h - 4, p.col); break;
    case PK_BTN: buttonOn(g, Box{x, y, b.w - 4, b.h - 4}, p.s.c_str(), p.primary); break;
    case PK_ENV: drawEnvelopeCardOn(g, Box{x, y, b.w - 4, b.h - 4}, p.s.c_str(), p.recent, false); break;
    case PK_HOME: homeItemOn(g, p.s, p.style, p.isNew, x, y, b.w - 4, b.h - 4); break;
    case PK_LOGO:
      if (!logoColOk) { for (int i = 0; i < LOGO_NCOL; i++) logoCol[i] = tft.color565(LOGO_RGB[i][0], LOGO_RGB[i][1], LOGO_RGB[i][2]); logoColOk = true; }
      for (int row = 0; row < LOGO_H; row++) { int yy = y + row * 2; if (yy + 2 <= 0 || yy >= g.height()) continue;
        for (int k = LOGO_ROW[row]; k < LOGO_ROW[row + 1]; k++) g.fillRect(x + LOGO_RUN[k][0] * 2, yy, LOGO_RUN[k][1] * 2, 2, logoCol[LOGO_RUN[k][2]]); }
      break;
    case PK_TENV: { int k = p.style;
      for (int yy = 0; yy < TENV_H[k]; yy++) for (int xx = 0; xx < TENV_W[k]; xx++) { char c = TENV[k][yy][xx]; if (c == '.') continue;
        g.fillRect(x + xx * 2, y + yy * 2, 2, 2, c == 'o' ? INK : c == 'l' ? LINEC : PAPER); } } break;
  }
}
void trCompose(const Rc& r0, const std::vector<Anim>& A, float t) {
  Rc r{std::max(0, r0.x), std::max(0, r0.y), 0, 0}; r.w = std::min(480, r0.x + r0.w) - r.x; r.h = std::min(320, r0.y + r0.h) - r.y;
  if (r.w <= 0 || r.h <= 0) return;
  for (int sy = r.y; sy < r.y + r.h; sy += STRIP_H) {
    const Rc st{r.x, sy, r.w, std::min(STRIP_H, r.y + r.h - sy)};
    if (!stripReady()) {   // no memory for the strip: draw straight onto the screen (it may flicker, but nothing goes missing)
      if (trBg == 1) { tft.setClipRect(st.x, st.y, st.w, st.h); paintSky(tft, 0, 0, 480, 320, trHomeT); tft.clearClipRect(); } else paintMenuSky(st, trMs);
      tft.setClipRect(st.x, st.y, st.w, st.h);
      for (auto& a : A) { Box b; if (!animBox(a, t, b)) continue;
        if (b.x >= st.x + st.w || b.x + b.w <= st.x || b.y >= st.y + st.h || b.y + b.h <= st.y) continue;
        drawPieceOn(tft, a.p, b, 0, 0); }
      tft.clearClipRect();
      continue;
    }
    tcan.setClipRect(0, 0, st.w, st.h);
    if (trBg == 1) paintSky(tcan, st.x, st.y, st.w, st.h, trHomeT);
    else paintMenuSkyOn(tcan, st, trMs, st.x, st.y);
    for (auto& a : A) { Box b; if (!animBox(a, t, b)) continue;
      if (b.x >= st.x + st.w || b.x + b.w <= st.x || b.y >= st.y + st.h || b.y + b.h <= st.y) continue;
      drawPieceOn(tcan, a.p, b, st.x, st.y); }
    tcan.clearClipRect(); tft.setClipRect(st.x, st.y, st.w, st.h); tcan.pushSprite(st.x, st.y); tft.waitDMA(); tft.clearClipRect();
  }
}
// plays the move: olds leave (hero = the tapped one, -1 for none, becomes the new heading's bar), news arrive
void playMove(std::vector<Piece> olds, int hero, std::vector<Piece> news, uint8_t bgOld, uint8_t bgNew) {
  std::vector<Anim> A; const float INF = 1e9f;
  const Box BAR{20, 4, 444, 36};
  float exitEnd = 0; int n = 0;
  for (int i = 0; i < (int)olds.size(); i++) {
    const Piece& p = olds[i]; Anim a{p, p.b, p.b, 0, 0, 0, INF, 1, false};
    if (i == hero) {   // pressed, then it becomes a bar that rises to the top
      a.tHide = .12f; a.press = true; a.t0 = .12f; A.push_back(a);
      Anim bar{p, Box{p.b.x + 3, p.b.y + 3, p.b.w, p.b.h}, BAR, .12f, .30f, .12f, INF, 2, false};
      bar.p.kind = PK_BAR; bar.p.col = p.kind == PK_HOME ? (p.style ? BEAK : PAPER) : p.kind == PK_BTN ? (p.primary ? SKY : PAPER) : PAPER;
      A.push_back(bar); exitEnd = std::max(exitEnd, .42f); continue;
    }
    if (p.kind == PK_TENV) { a.tHide = 0; A.push_back(a); continue; }   // the little envelopes simply go
    const bool top = p.b.y < 62;
    a.t0 = .08f + n * .035f; a.dur = .26f; n++;
    if (top) a.to.y = -p.b.h - 8; else if (p.b.x + p.b.w / 2 < 240) a.to.x = -p.b.w - 8; else a.to.x = 488;
    a.tHide = a.t0 + a.dur; exitEnd = std::max(exitEnd, a.tHide); A.push_back(a);
  }
  const float tBg = exitEnd, tIn = tBg + .04f; float total = tIn;
  if (hero >= 0) for (auto& a : A) if (a.p.kind == PK_BAR) a.tHide = tIn;   // the bar turns into the heading
  // the new screen: in order from the top, left to right
  std::vector<int> order(news.size()); for (int i = 0; i < (int)news.size(); i++) order[i] = i;
  std::stable_sort(order.begin(), order.end(), [&](int a, int b) { return news[a].b.y / 20 != news[b].b.y / 20 ? news[a].b.y < news[b].b.y : news[a].b.x < news[b].b.x; });
  int m = 0;
  for (int oi : order) {
    const Piece& p = news[oi]; Anim a{p, p.b, p.b, tIn, 0, tIn, INF, 2, false};
    if (p.head && hero >= 0) { A.push_back(a); continue; }   // appears in the bar's place
    const bool top = p.b.y < 62;
    a.t0 = a.tShow = tIn + m * .055f; m++;
    if (top) { a.from.y = -p.b.h - 8; a.dur = .26f; a.ease = 2; } else { a.from.y = 330; a.dur = .34f; a.ease = 3; }
    total = std::max(total, a.t0 + a.dur); A.push_back(a);
  }
  total += .02f;
  // play it
  std::vector<Box> prev(A.size()); std::vector<bool> was(A.size(), false);
  for (size_t i = 0; i < A.size(); i++) { was[i] = A[i].tShow <= 0; prev[i] = A[i].from; }   // what's on the screen now: the old screen, unmoved
  trBg = bgOld; bool switched = bgOld == bgNew;
  const uint32_t start = millis(); uint32_t next = start;
  for (;;) {
    float t = (millis() - start) / 1000.0f; const bool last = t >= total; if (last) t = total;
    tft.startWrite();
    if (!switched && t >= tBg) {   // the other sky: rebuilt top to bottom in one sweep
      switched = true; trBg = bgNew; trCompose(Rc{0, 0, 480, 320}, A, t);
      for (size_t i = 0; i < A.size(); i++) was[i] = animBox(A[i], t, prev[i]);
    }
    for (size_t i = 0; i < A.size(); i++) {
      Box b; bool vis = animBox(A[i], t, b);
      if (vis == was[i] && (!vis || (b.x == prev[i].x && b.y == prev[i].y && b.w == prev[i].w && b.h == prev[i].h))) continue;
      Rc r0{prev[i].x, prev[i].y, prev[i].w, prev[i].h}, r1{b.x, b.y, b.w, b.h};
      if (was[i] && vis && meets(r0, r1.x - 120, r1.y - 120, r1.w + 240, r1.h + 240)) trCompose(unite(r0, r1), A, t);
      else { if (was[i]) trCompose(r0, A, t); if (vis) trCompose(r1, A, t); }
      was[i] = vis; if (vis) prev[i] = b;
    }
    tft.endWrite();
    if (last) break;
    next += 16; while ((int32_t)(millis() - next) < 0) delay(1);
  }
  while (touched()) delay(10);
}
std::vector<Piece> layoutDry(void (*fn)()) { rec.clear(); dry = true; fn(); dry = false; std::vector<Piece> r = rec; rec.clear(); return r; }
int findHero(const std::vector<Piece>& olds) {
  if (!tapValid) return -1;
  for (int i = 0; i < (int)olds.size(); i++) { const Piece& p = olds[i];
    if ((p.kind == PK_BTN || p.kind == PK_HOME || p.kind == PK_ENV) && p.b.x == tapBox.x && p.b.y == tapBox.y) return i; }
  return -1;
}
std::vector<Piece> homeNow() {   // the home screen as it is now, as pieces
  std::vector<Piece> r; rec.clear();
  recText(homeHead.c_str(), 240, 10, PAPER, &fonts::Font4, textdatum_t::top_center, 470, 3, DEEP, true);
  recText(homeSub.c_str(), 240, 44, PAPER, &fonts::Font2, textdatum_t::top_center, 470, 2, DEEP, false);
  r = rec; rec.clear();
  for (auto& it : homeItems) { Piece p{}; p.kind = PK_HOME; p.b = Box{it.b.x, it.b.y, it.b.w + 4, it.b.h + 4}; p.s = it.label; p.style = it.style; p.isNew = it.isNew; r.push_back(p); }
  return r;
}
// TITLE -> WHO
void titleToWho() {
  std::vector<Piece> olds;
  const float t = titleT(titleLast);
  { Piece p{}; p.kind = PK_LOGO; p.b = Box{TL_X, TL_Y + titleBob(t), LOGO_W * 2, LOGO_H * 2}; olds.push_back(p); }
  if (titleWordsOn(titleLast)) { rec.clear(); recText("TAP TO START", 240, 259, PAPER, &fonts::Font2, textdatum_t::top_center, 470, 3, DEEP, false); olds.push_back(rec[0]); rec.clear(); }
  for (int i = 0; i < 7; i++) { int k; Rc e = titleEnvRect(i, t, &k); Piece p{}; p.kind = PK_TENV; p.style = k; p.b = Box{e.x, e.y, e.w, e.h}; olds.push_back(p); }
  menuSkyMs = titleLast; trMs = menuSkyMs;
  std::vector<Piece> news = layoutDry(drawWho);
  tapValid = false; playMove(olds, -1, news, 0, 0);
}
// WHO or TYPE -> HOME (after signing in)
void showWhoDry() { if (screen == TYPE) drawType(); else drawWho(); }
void toHomeMoving() {
  trMs = menuSkyMs;
  std::vector<Piece> olds = layoutDry(showWhoDry); int hero = findHero(olds);
  std::vector<Piece> news = layoutDry(showHome);   // also lays out the home screen (homeItems, greeting) and makes its sky
  std::vector<HomeItem> keep = homeItems; std::string kh = homeHead, ks = homeSub;
  homeItems.clear(); homeHead.clear(); homeSub.clear(); trHomeT = 0;   // the home sky behind the move, without its words
  playMove(olds, hero, news, 0, 1);
  homeItems = keep; homeHead = kh; homeSub = ks;
  skyStart(); skyT0 = millis();   // the sky starts moving from where the move left it
}
// HOME -> WHO IS IT FOR?
void homeToPick() {
  std::vector<Piece> olds = homeNow(); int hero = findHero(olds);
  trHomeT = skyLast > skyT0 ? (skyLast - skyT0) / 1000.0f : 0; birdAt(trHomeT);
  homeItems.clear(); homeHead.clear(); homeSub.clear();
  std::vector<Piece> news = layoutDry(drawPick);
  menuSkyMs = millis(); trMs = menuSkyMs;
  playMove(olds, hero, news, 1, 0);
}

void setup() {
  Serial.begin(SERIAL_BAUD);
  tft.init(); tft.setRotation(1); tft.setBrightness(255);
  pts.reserve(MAX_PTS); strokes.reserve(400);   // set aside once, so the drawing never has to grow (and break up) memory later
  stripReady();   // the screen moves' strip buffer, made first so it always gets its block
  Serial.printf("LOG memory at start: heap free %u, largest block %u, strip %s\n", (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMaxAllocHeap(), tcanOk ? "ok" : "MISSING");
  SKY = tft.color565(0x2F, 0x86, 0xEB); DEEP = tft.color565(0x17, 0x49, 0xA8); INK = tft.color565(0x14, 0x35, 0x7F);
  PAPER = tft.color565(0xFF, 0xFF, 0xFF); LINEC = tft.color565(0xC9, 0xDE, 0xF8); SCREEN = tft.color565(0xDC, 0xEB, 0xFC);
  BEAK = tft.color565(0xFF, 0xC2, 0x1A); WING = tft.color565(0x22, 0x70, 0xD6);
  PAL[0] = PAPER; PAL[1] = INK; PAL[2] = SKY; PAL[3] = BEAK; PAL[4] = tft.color565(0xE8, 0x45, 0x3C);
  PAL[5] = tft.color565(0x3D, 0xAA, 0x5C); PAL[6] = tft.color565(0x8A, 0x5A, 0x33); PAL[7] = tft.color565(0xF0, 0x8B, 0xB4); PAL[8] = tft.color565(0x11, 0x11, 0x11);
  makeBird(birdUp, true); makeBird(birdDown, false); makeEnvelope();
  // why did the board last restart? (shown for 3 s only when it was a crash or a power dip, to help find problems)
  esp_reset_reason_t why = esp_reset_reason();
  Serial.printf("LOG reset reason %d\n", (int)why);
  const char* whyText = why == ESP_RST_BROWNOUT ? "LAST RESTART: POWER DIP (try a better USB cable / port)"
                      : why == ESP_RST_PANIC ? "LAST RESTART: CRASH"
                      : (why == ESP_RST_TASK_WDT || why == ESP_RST_INT_WDT || why == ESP_RST_WDT) ? "LAST RESTART: FROZE (watchdog)" : nullptr;
  if (whyText) { tft.fillScreen(PAPER); text(whyText, 240, 160, DEEP, &fonts::Font2, textdatum_t::middle_center); delay(3000); }
  int x, y; bool held = tft.getTouch(&x, &y);
  calibrate(held);
  if (!LittleFS.begin(true)) { tft.fillScreen(PAPER); text("Storage failed: check Tools > Partition Scheme", 240, 160, DEEP, &fonts::Font2, textdatum_t::middle_center); delay(3000); }
  LittleFS.mkdir("/mail");
  loadNames(); loadMail();
  if (held) offerErase();
  radioBegin();
  pts.reserve(MAX_PTS);
  bootFlock();   // the title film's opening: the flock of envelopes spells the logo
  showTitle();   // the title screen (logo, drifting clouds and envelopes) until a tap; bootAnimation is no longer used
  Serial.println("LOG Bluebird device ready");
}

void handleButton(int id) {
  if (screen == WHO) {
    if (id == B_NEW) { typed.clear(); showType(); }
    else if (id == B_MORE) { page++; showWho(); }
    else if (id >= B_NAME && id < B_LETTER) signIn(names[id - B_NAME]);
  } else if (screen == TYPE) {
    if (id >= B_KEY && id < B_NAME) { if (typed.size() < 12) { char c = (char)(id - B_KEY); typed += typed.empty() ? c : (char)tolower(c); } drawTyped(); }
    else if (id == B_SPACE) { if (!typed.empty() && typed.size() < 12 && typed.back() != ' ') typed += ' '; drawTyped(); }
    else if (id == B_DEL) { if (!typed.empty()) typed.pop_back(); drawTyped(); }
    else if (id == B_BACK) showWho();
    else if (id == B_OK) {
      while (!typed.empty() && typed.back() == ' ') typed.pop_back();
      if (typed.empty()) return;
      std::string n = typed; for (auto& x : names) if (same(x, n)) n = x;
      signIn(n);
    }
  } else if (screen == HOME) {
    if (id == B_WRITE) { page = 0; homeToPick(); }
    else if (id == B_NOTYOU) { me.clear(); page = 0; showWho(); }
    else if (id == B_MORE) { page++; showHome(); }
    else if (id >= B_LETTER) showRead(id - B_LETTER);
  } else if (screen == TOPICK) {
    if (id == B_EVERYONE) startWriting("*");
    else if (id == B_BACK) { page = 0; showHome(); }
    else if (id == B_MORE) { page++; showPick(); }
    else if (id >= B_NAME && id < B_LETTER) { pickTap(id); startWriting(names[id - B_NAME]); }
  } else if (screen == READ) {
    if (id == B_WRITEBACK) startWriting(reading.from);
    else if (id == B_DONE) { page = 0; showHome(); }
    else if (id == B_FLIP) { flipAnim(); onBack = !onBack; blankSideTab(readTab); for (auto& st : reading.strokes) if (st.side == curSide()) applyStroke(reading.pts, st, false); }
  }
}

// ---------- the buttons on the drawing screen ----------
// Each edge of the screen is split between its buttons, so a near miss still counts; buttons act when the pen lifts.
// HOME and CLEAR throw work away, so they need a direct hit.
enum : int { U_NONE = 0, U_PEN, U_FILL, U_ERASE, U_STAMP, U_UNDO, U_FLIP, U_SEND, U_HOME, U_CLEAR, U_COLOR, U_CLOSE, U_SIZE = 20, U_STAMPK = 30, U_INK = 40 };
int uiAt(int x, int y) {
  if (paletteOpen) {
    for (int i = 0; i < 8; i++) { Box b = palBox(i); if (x >= b.x - 3 && x < b.x + b.w + 3 && y >= b.y - 4 && y < b.y + b.h + 4) return U_INK + i; }
    return U_CLOSE;
  }
  if (x < PX - 1) {
    if (onBack) return y < 158 ? U_PEN : U_ERASE;
    return y < 80 ? U_PEN : y < 158 ? U_FILL : y < 236 ? U_ERASE : U_STAMP;
  }
  if (x > PX + PW + 1) {
    if (bHome.hit(x, y)) return U_HOME;
    if (bClear.hit(x, y)) return U_CLEAR;
    return y < 94 ? U_SEND : y < 162 ? U_FLIP : y < 226 ? U_UNDO : U_NONE;
  }
  if (y > PY + PH + 1) {
    if (tool == STAMP) return U_STAMPK + constrain((x - PX) / 94, 0, 3);
    if (x < PX + 173) return U_COLOR;
    return U_SIZE + constrain((x - (PX + 176)) / 50, 0, 3);
  }
  return U_NONE;
}
void liveEnd();
void doUi(int id) {
  if (id == U_PEN) { tool = PEN; drawTools(); }
  else if (id == U_FILL) { if (!onBack) { tool = FILL; drawTools(); } }
  else if (id == U_ERASE) { tool = ERASE; drawTools(); }
  else if (id == U_STAMP) { if (!onBack) { tool = STAMP; drawTools(); } }
  else if (id == U_FLIP) flipCard();
  else if (id == U_UNDO) {   // undoes the last stroke on this side
    for (int i = (int)strokes.size() - 1; i >= 0; i--) if (strokes[i].side == curSide()) { if (i == (int)strokes.size() - 1) pts.resize(strokes[i].start); strokes.erase(strokes.begin() + i); break; }
    blankSide(); if (sideEmpty()) drawPrompt(); else redrawInk(); drawSend(); }
  else if (id == U_CLEAR) {   // clears this side only
    strokes.erase(std::remove_if(strokes.begin(), strokes.end(), [](const Stroke& st) { return st.side == curSide(); }), strokes.end());
    if (strokes.empty()) { pts.clear(); t0 = 0; }
    drawWriting(); }
  else if (id == U_HOME) { liveEnd(); page = 0; presetTo.clear(); showHome(); }
  else if (id == U_SEND) { if (hasInk()) { foldTapShown = false; enterFold(); } else if (sideHasInk(0) || sideHasInk(1)) needBothSides(); }
  else if (id == U_COLOR) { paletteOpen = true; drawPalette(); }
  else if (id >= U_SIZE && id < U_SIZE + 4) { sizeIdx = id - U_SIZE; drawStrip(); }
  else if (id >= U_STAMPK && id < U_STAMPK + 4) { stampIdx = id - U_STAMPK; drawStrip(); }
  else if (id >= U_INK && id < U_INK + 8) { inkIdx = POT_ORDER[id - U_INK]; if (tool == ERASE) tool = PEN; paletteOpen = false; restoreCard(); drawTools(); }
  else if (id == U_CLOSE) { paletteOpen = false; restoreCard(); }
}

// starts a new stroke at a screen position on the paper
void startStroke(int x, int y) {
  if (sideEmpty()) blankSide();   // clears the prompt
  if (t0 == 0) t0 = millis();
  Pt p{(int16_t)(x - PX), (int16_t)(y - PY), (uint32_t)(millis() - t0)};
  uint8_t size = tool == ERASE ? ERASE_SIZES[sizeIdx] : tool == STAMP ? stampIdx : tool == FILL ? 0 : PEN_SIZES[sizeIdx];
  uint8_t color = tool == ERASE ? 0 : tool == STAMP ? STAMP_COLOR[stampIdx] : inkIdx;
  strokes.push_back(Stroke{(uint8_t)tool, size, (uint16_t)pts.size(), 1, color, curSide()}); pts.push_back(p);
  applyStroke(pts, strokes.back(), true);
  drawing = tool == PEN || tool == ERASE;            // a fill or a stamp is a single tap
  livePen(p.x, p.y, !drawing);
  if (!drawing) drawSend();
}

void loop() {
  int x, y;
  pollSerial();
  if (rxAckPending) { rxAckPending = false;
    uint8_t a[7] = {'B', 'P', 'A', (uint8_t)(rxAckId & 255), (uint8_t)(rxAckId >> 8), (uint8_t)(rxAckSeq & 255), (uint8_t)(rxAckSeq >> 8)};
    esp_now_send(BCAST, a, sizeof a); }
  if (rxReady) { std::string j(rxBuf.begin(), rxBuf.end()); rxDone = rxId; rxTotal = 0; rxReady = false; mailArrived(j); }

  bool t = tft.getTouch(&x, &y);
  if (screen == TITLE) {   // any tap goes on to "Who are you?"
    if (t && !wasTouch) { while (touched()) delay(10); wasTouch = false; titleToWho(); return; }
    if (!t) titleTick();
    wasTouch = t; delay(8); return;
  }
  if (screen == FOLD) {
    if (millis() - lastLiveStart > 5000) liveStart();
    foldTick(t, x, y); wasTouch = t; delay(8); return;
  }
  if (screen != WRITE) {
    if (t && !wasTouch) for (size_t i = 0; i < btns.size(); i++) if (btns[i].first.hit(x, y)) { int id = btns[i].second; tapBox = btns[i].first; tapValid = true; handleButton(id); tapValid = false; break; }
    if (screen == HOME && !t) homeSkyTick();   // the bird flies about while it waits
    else if ((screen == WHO || screen == TYPE || screen == TOPICK) && !t) menuSkyTick();   // the clouds drift behind the menus
    wasTouch = t; delay(8); return;
  }
  // the writing screen
  if (millis() - lastLiveStart > 5000) liveStart();   // a heartbeat, so a Mac that connects late still sees it
  // Resistive touch is noisy: the first reading after the pen lands is often off, readings jitter,
  // and light pressure drops out for a moment mid-stroke. So the first readings are skipped, the rest
  // are smoothed, sudden jumps are ignored, and a stroke only ends once the pen has been up a little while.
  static uint32_t lastSeen = 0; static float sx = 0, sy = 0; static int settle = 0, rejects = 0; static bool arming = false; static int pressUi = U_NONE;
  const uint32_t now = millis();
  if (t) {
    const bool inPaper = !paletteOpen && x >= PX + 2 && x < PX + PW - 2 && y >= PY + TAB_H + 2 && y < PY + PH - 2;
    const bool fresh = !wasTouch && !drawing && !arming;
    lastSeen = now;
    if (fresh) {
      if (inPaper && pts.size() < MAX_PTS) { arming = true; settle = PEN_SETTLE; sx = x; sy = y; }
      else pressUi = uiAt(x, y);   // a button: it acts when the pen lifts
    } else if (arming) {
      sx = (sx + x) / 2; sy = (sy + y) / 2;
      if (--settle <= 0) { arming = false; startStroke((int)sx, (int)sy); }
    } else if (drawing && pts.size() < MAX_PTS) {
      const bool jump = fabsf(x - sx) + fabsf(y - sy) > PEN_JUMP;   // a reading that jumps far away is usually a glitch...
      if (jump && ++rejects < 3) { /* skip it */ }
      else {
        if (jump) { sx = x; sy = y; }   // ...unless it keeps happening: then the pen really moved
        rejects = 0;
        sx += (x - sx) * PEN_SMOOTH; sy += (y - sy) * PEN_SMOOTH;
        const int px = constrain((int)lroundf(sx), PX + 2, PX + PW - 3), py = constrain((int)lroundf(sy), PY + TAB_H + 2, PY + PH - 3);
        Pt p{(int16_t)(px - PX), (int16_t)(py - PY), (uint32_t)(now - t0)};
        const Pt last = pts.back();
        if (abs(p.x - last.x) + abs(p.y - last.y) >= 2) {
          inkLine(last, p, strokes.back().size, inkOf(strokes.back()));
          pts.push_back(p); strokes.back().count++; livePen(p.x, p.y, false);
        }
      }
    }
  } else if (pressUi != U_NONE && now - lastSeen > PEN_LIFT_MS) { int id = pressUi; pressUi = U_NONE; doUi(id); }
  else if (arming && now - lastSeen > PEN_LIFT_MS) { arming = false; startStroke((int)sx, (int)sy); drawing = false; drawSend(); }   // a quick tap leaves a dot
  else if (drawing && now - lastSeen > PEN_LIFT_MS) { drawing = false; drawSend(); }
  // FLIP wiggles every few seconds while it's the thing to do next (never while the pen is down)
  if (!t && !drawing && !arming && pressUi == U_NONE && !paletteOpen && now - lastSeen > 1500 && needFlip()) {
    uint32_t p = (now - lastSeen - 1500) % 3000;
    int dx = p < 420 ? (int)lroundf(sinf(p / 420.0f * 3 * PI) * 3) : 0;
    if (dx != flipDx) { flipDx = dx; drawFlip(); }
  } else if (flipDx) { flipDx = 0; drawFlip(); }
  wasTouch = t;
  delay(4);
}
