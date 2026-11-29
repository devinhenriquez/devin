/*
  Bluebird Post — the pen device (post office version)
  Board: 3.5" ESP32 display, 480x320, ST7796 screen, resistive touch (sold as ESP32-3248S035R)

  The flow, all on this device:
    1. WHO ARE YOU?   tap your name, or I'M NEW to type it on the keyboard
    2. YOUR MAILBOX   letters addressed to you; tap one and it writes itself stroke by stroke
    3. WRITE          a letter (draw or write) with the stylus
    4. SEND TO...     EVERYONE (opens on the big screen) or one person (goes into their mailbox)
  Letters to a person are kept on this device until they sign in and read them.
  Every letter also goes to the Mac (USB cable and wirelessly) so the big screen can show it.
  Letters written on the Mac arrive here too and land in the right person's mailbox.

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
#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <esp_arduino_version.h>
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
Preferences prefs;

// ---------- colors ----------
uint16_t SKY, DEEP, INK, PAPER, LINEC, SCREEN, BEAK, WING;

// ---------- layout ----------
const int PX = 52, PY = 8, PW = 376, PH = 304;   // the paper on the writing screen
const int TAB_H = 20, RULE = 24;
struct Box { int x, y, w, h; bool hit(int px, int py) const { return px >= x && px < x + w && py >= y && py < y + h; } };
const Box bPen{6, 20, 36, 36}, bThick{6, 94, 36, 36}, bErase{6, 168, 36, 36}, bUndo{6, 242, 36, 36};
const Box bSend{434, 10, 40, 136}, bHome{434, 156, 40, 70}, bClear{434, 244, 40, 66};

// ---------- the letter being written ----------
enum Tool : uint8_t { PEN, THICK, ERASE };
const uint8_t SIZES[] = {3, 6, 14};
const char TOOLCH[] = {'p', 't', 'e'};
struct Pt { int16_t x, y; uint32_t t; };
struct Stroke { uint8_t tool, size; uint16_t start, count; };
std::vector<Pt> pts; std::vector<Stroke> strokes;
const size_t MAX_PTS = 4000;
Tool tool = PEN;
uint32_t t0 = 0; bool drawing = false, wasTouch = false;

// ---------- people and mail ----------
enum Screen : uint8_t { WHO, TYPE, HOME, WRITE, TOPICK, READ };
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
const char* ICON_THICK[8] = {"........", "..####..", ".######.", ".######.", ".######.", ".######.", "..####..", "........"};
const char* ICON_ERASE[8] = {"....###.", "...#####", "..#####.", ".#####..", "#.###...", "#..#....", ".##.....", "........"};
const char* ICON_UNDO[8]  = {"..#.....", ".##.....", "#######.", ".##....#", "..#....#", ".......#", "..#####.", "........"};
const char* ICON_SEND[8]  = {"...##...", "..####..", ".######.", "########", "...##...", "...##...", "...##...", "........"};
const char* ICON_CLEAR[8] = {".######.", "########", ".#....#.", ".#.#.##.", ".#.#.##.", ".#.#.##.", ".#....#.", ".######."};
const char* ICON_HOME[8]  = {"...##...", "..####..", ".######.", "########", ".##..##.", ".##..##.", ".##..##.", ".######."};
uint16_t birdUp[21][24], birdDown[21][24], env[12][14];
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
// the bird: the solid pixel silhouette from the Bluebird SVGs (poses 1-up and 5-down), at half size
const char* BIRD_UP[21] = {".....###................", ".....###................", "....#####...............", "...#######..............", "....#######.............", "...#########....#.....#.", "....########...###..###.", "...#########..########..", ".....########.########..", ".....################...", ".....###############....", "......############......", ".......#########........", ".........####...........", "........####............", ".......######...........", ".......######...........", "......#######...........", ".....#######............", ".....#######............", ".......###.............."};
const char* BIRD_DOWN[21] = {"........................", "........................", "........................", "........................", "........................", "................#.......", "...............###......", "..............######....", "..............###.......", "............####........", "...........#####........", "........##########......", ".....###############....", "...##################...", "..##########...#######..", "..###########...#######.", "....#.#######.....#.#...", "......#######...........", ".....#######............", ".....#######............", ".......###.............."};
void makeBird(uint16_t (&g)[21][24], bool up) {
  const char** rows = up ? BIRD_UP : BIRD_DOWN;
  for (int y = 0; y < 21; y++) for (int x = 0; x < 24; x++) g[y][x] = rows[y][x] == '#' ? DEEP : CLEAR_PX;
}
void makeEnvelope() {
  for (int y = 0; y < 12; y++) for (int x = 0; x < 14; x++) env[y][x] = CLEAR_PX;
  for (int y = 3; y < 11; y++) for (int x = 1; x < 13; x++) env[y][x] = PAPER;
  for (int x = 1; x < 13; x++) { int y = 3 + (int)roundf(std::min(x - 1, 12 - x) * .55f); env[y][x] = DEEP; }
  env[7][6] = env[7][7] = env[8][6] = env[8][7] = SKY;
  outline(env);
}

// ---------- common drawing ----------
void text(const char* s, int x, int y, uint16_t col, const lgfx::IFont* font, textdatum_t datum) {
  tft.setFont(font); tft.setTextColor(col); tft.setTextDatum(datum); tft.drawString(s, x, y);
}
void button(const Box& b, const char* label, bool primary) {
  tft.fillRect(b.x + 3, b.y + 3, b.w, b.h, DEEP);   // hard shadow
  tft.fillRect(b.x, b.y, b.w, b.h, primary ? SKY : PAPER);
  tft.drawRect(b.x, b.y, b.w, b.h, DEEP); tft.drawRect(b.x + 1, b.y + 1, b.w - 2, b.h - 2, DEEP);
  text(label, b.x + b.w / 2, b.y + b.h / 2 + 1, primary ? PAPER : INK, &fonts::Font2, textdatum_t::middle_center);
}
void heading(const char* s) { tft.fillScreen(SCREEN); text(s, 240, 10, SKY, &fonts::Font4, textdatum_t::top_center); }
void toast(const char* msg) {
  tft.setFont(&fonts::Font2);
  int w = tft.textWidth(msg) + 32;
  tft.fillRect(240 - w / 2, 142, w, 36, DEEP);
  text(msg, 240, 160, PAPER, &fonts::Font2, textdatum_t::middle_center);
}

// ---------- the writing screen ----------
void toolButton(const Box& b, const char* icon[8], bool pressed) {
  tft.fillRect(b.x, b.y, b.w, b.h, pressed ? SKY : PAPER);
  tft.drawRect(b.x, b.y, b.w, b.h, DEEP); tft.drawRect(b.x + 1, b.y + 1, b.w - 2, b.h - 2, DEEP);
  drawIcon(icon, b.x + (b.w - 24) / 2, b.y + (b.h - 24) / 2, 3, DEEP);
}
bool hasInk() { for (auto& s : strokes) if (s.tool != ERASE) return true; return false; }
void drawSend() {
  bool on = hasInk();
  tft.fillRect(bSend.x, bSend.y, bSend.w, bSend.h, on ? SKY : LINEC);
  tft.drawRect(bSend.x, bSend.y, bSend.w, bSend.h, DEEP); tft.drawRect(bSend.x + 1, bSend.y + 1, bSend.w - 2, bSend.h - 2, DEEP);
  drawIcon(ICON_SEND, bSend.x + 8, bSend.y + 38, 3, PAPER);
  text("SEND", bSend.x + bSend.w / 2, bSend.y + 80, PAPER, &fonts::Font0, textdatum_t::middle_center);
}
void drawTools() {
  toolButton(bPen, ICON_PEN, tool == PEN); toolButton(bThick, ICON_THICK, tool == THICK);
  toolButton(bErase, ICON_ERASE, tool == ERASE); toolButton(bUndo, ICON_UNDO, false);
  toolButton(bHome, ICON_HOME, false); toolButton(bClear, ICON_CLEAR, false); drawSend();
}
void drawTabFor(const char* who) {
  char label[24]; snprintf(label, sizeof label, "%s*", who);
  tft.setFont(&fonts::Font2);
  int w = std::max(110, (int)tft.textWidth(label) + 20);
  tft.fillRect(PX, PY, w, TAB_H, SKY);
  tft.drawFastVLine(PX + w, PY, TAB_H + 1, DEEP); tft.drawFastVLine(PX + w + 1, PY, TAB_H + 2, DEEP);
  tft.drawFastHLine(PX, PY + TAB_H, w + 2, DEEP); tft.drawFastHLine(PX, PY + TAB_H + 1, w + 2, DEEP);
  text(label, PX + 8, PY + TAB_H / 2 + 1, PAPER, &fonts::Font2, textdatum_t::middle_left);
  if (presetTo.size() && screen == WRITE) {   // writing back: show who it is for
    char to[28]; snprintf(to, sizeof to, "to %s*", presetTo.c_str());
    text(to, PX + PW - 8, PY + TAB_H / 2 + 1, DEEP, &fonts::Font2, textdatum_t::middle_right);
  }
}
void drawTab() { drawTabFor(me.c_str()); }
void drawRules(int x0, int y0, int x1, int y1) {
  for (int ly = TAB_H + RULE; ly < PH - 4; ly += RULE) {
    if (ly + 1 < y0 || ly > y1) continue;
    int a = std::max(x0, 8), b = std::min(x1, PW - 9); if (a <= b) tft.fillRect(PX + a, PY + ly, b - a + 1, 2, LINEC);
  }
}
void blankPaper() {
  tft.fillRect(PX, PY, PW, PH, PAPER);
  tft.drawRect(PX - 2, PY - 2, PW + 4, PH + 4, DEEP); tft.drawRect(PX - 1, PY - 1, PW + 2, PH + 2, DEEP);
  drawRules(0, 0, PW, PH);
}

// ---------- ink ----------
void stampAt(int x, int y, int s, bool erase, const char* tabName) {
  int h = s / 2, x0 = std::max(2, x - h), y0 = std::max(2, y - h), x1 = std::min(PW - 3, x - h + s - 1), y1 = std::min(PH - 3, y - h + s - 1);
  if (x0 > x1 || y0 > y1) return;
  if (!erase) { tft.fillRect(PX + x0, PY + y0, x1 - x0 + 1, y1 - y0 + 1, INK); return; }
  tft.fillRect(PX + x0, PY + y0, x1 - x0 + 1, y1 - y0 + 1, PAPER);
  drawRules(x0, y0, x1, y1);
  if (y0 <= TAB_H + 2) drawTabFor(tabName);
}
void segmentTo(const Pt& a, const Pt& b, int s, bool erase, const char* tabName) {
  int dx = b.x - a.x, dy = b.y - a.y, n = std::max(1, std::max(abs(dx), abs(dy)));
  for (int i = 1; i <= n; i++) stampAt(a.x + dx * i / n, a.y + dy * i / n, s, erase, tabName);
}
void redrawInk() {
  for (auto& s : strokes) {
    stampAt(pts[s.start].x, pts[s.start].y, s.size, s.tool == ERASE, me.c_str());
    for (int i = 1; i < s.count; i++) segmentTo(pts[s.start + i - 1], pts[s.start + i], s.size, s.tool == ERASE, me.c_str());
  }
}
// a little prompt on the blank paper, so nobody stares at an empty page
const char* PROMPTS[] = {"Draw what you see now", "Draw someone a gift", "Draw your favorite food", "Draw today's weather",
                         "Draw a tiny monster", "Draw your dream trip", "Draw the person nearby", "Draw a bird"};
void drawWriting() {
  tft.fillScreen(SCREEN); drawTools(); blankPaper(); drawTab();
  if (strokes.empty()) {
    text(PROMPTS[random(sizeof PROMPTS / sizeof PROMPTS[0])], PX + PW / 2, PY + 140, SKY, &fonts::Font4, textdatum_t::middle_center);
    text("or write anything", PX + PW / 2, PY + 172, SKY, &fonts::Font2, textdatum_t::middle_center);
  }
  redrawInk();
}

// ---------- letters as text: {"from":"A","to":"B","s":[["p",3,[x,y,t,...]],...]} ----------
std::string letterJson(const std::string& from, const std::string& to) {
  std::string j; j.reserve(pts.size() * 16 + 80);
  j += "{\"from\":\""; j += from; j += "\",\"to\":\""; j += to; j += "\",\"s\":[";
  for (size_t i = 0; i < strokes.size(); i++) {
    auto& s = strokes[i]; char tmp[40];
    snprintf(tmp, sizeof tmp, "%s[\"%c\",%d,[", i ? "," : "", TOOLCH[s.tool], s.size); j += tmp;
    for (int k = 0; k < s.count; k++) { auto& p = pts[s.start + k]; snprintf(tmp, sizeof tmp, "%s%d,%d,%lu", k ? "," : "", p.x, p.y, (unsigned long)p.t); j += tmp; }
    j += "]]";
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
    Stroke st{(uint8_t)(tc == 'e' ? ERASE : tc == 't' ? THICK : PEN), (uint8_t)std::max(1, std::min(size, 20)), (uint16_t)L.pts.size(), 0};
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

// ---------- screens ----------
std::vector<std::pair<Box, int>> btns;   // the buttons on the current screen and what each one does
void addBtn(const Box& b, const char* label, bool primary, int id) { button(b, label, primary); btns.push_back(std::make_pair(b, id)); }
enum : int { B_NEW = 1000, B_MORE, B_BACK, B_WRITE, B_NOTYOU, B_EVERYONE, B_SPACE, B_DEL, B_OK, B_WRITEBACK, B_DONE, B_KEY = 2000, B_NAME = 3000, B_LETTER = 4000 };

void showWho() {
  screen = WHO; btns.clear(); heading("Who are you?");
  text("Tap your name, or add yourself.", 240, 42, DEEP, &fonts::Font2, textdatum_t::top_center);
  const int per = 9; int pages = std::max(1, (int)((names.size() + per - 1) / per)); page %= pages;
  for (int i = 0; i < per; i++) {
    int k = page * per + i; if (k >= (int)names.size()) break;
    char l[20]; snprintf(l, sizeof l, "%s*", names[k].c_str());
    addBtn({20 + (i % 3) * 150, 66 + (i / 3) * 56, 136, 44}, l, false, B_NAME + k);
  }
  if (pages > 1) addBtn({20, 266, 136, 42}, "MORE NAMES", false, B_MORE);
  addBtn({320, 266, 140, 42}, "I'M NEW +", true, B_NEW);
}
void drawTyped() {
  tft.fillRect(90, 42, 300, 40, PAPER); tft.drawRect(90, 42, 300, 40, DEEP); tft.drawRect(91, 43, 298, 38, DEEP);
  std::string s = typed + "_"; text(s.c_str(), 240, 63, INK, &fonts::Font4, textdatum_t::middle_center);
}
void showType() {
  screen = TYPE; btns.clear(); heading("Type your name"); drawTyped();
  const char* rows[3] = {"QWERTYUIOP", "ASDFGHJKL", "ZXCVBNM"};
  for (int r = 0; r < 3; r++) {
    int n = strlen(rows[r]), x0 = (480 - (n * 46 - 4)) / 2;
    for (int i = 0; i < n; i++) { char l[2] = {rows[r][i], 0}; addBtn({x0 + i * 46, 96 + r * 48, 42, 42}, l, false, B_KEY + rows[r][i]); }
  }
  addBtn({12, 250, 96, 44}, "BACK", false, B_BACK); addBtn({116, 250, 170, 44}, "SPACE", false, B_SPACE);
  addBtn({294, 250, 84, 44}, "DEL", false, B_DEL); addBtn({386, 250, 82, 44}, "OK", true, B_OK);
}
void showHome() {
  screen = HOME; btns.clear();
  char h[40]; snprintf(h, sizeof h, "Hi, %s*", me.c_str()); heading(h);
  std::vector<MailInfo> mine = mailFor(me);
  char sub[48]; if (mine.empty()) snprintf(sub, sizeof sub, "No letters yet. Draw or write one!");
  else snprintf(sub, sizeof sub, "You have %d letter%s.", (int)mine.size(), mine.size() > 1 ? "s" : "");
  text(sub, 240, 42, DEEP, &fonts::Font2, textdatum_t::top_center);
  const int per = 4; int pages = std::max(1, (int)((mine.size() + per - 1) / per)); page %= pages;
  for (int i = 0; i < per; i++) {
    int k = page * per + i; if (k >= (int)mine.size()) break;
    char l[40]; snprintf(l, sizeof l, "From %s*", mine[k].from.c_str());
    Box b{20, 70 + i * 52, 300, 44}; addBtn(b, l, false, B_LETTER + mine[k].num);
    if (!mine[k].read) { tft.fillRect(b.x + b.w - 50, b.y + 12, 40, 20, BEAK); text("NEW", b.x + b.w - 30, b.y + 23, PAPER, &fonts::Font0, textdatum_t::middle_center); }
  }
  drawSprite(birdUp, 376, 72, 2);
  addBtn({336, 124, 128, 72}, "WRITE", true, B_WRITE);
  addBtn({336, 206, 128, 42}, "NOT YOU?", false, B_NOTYOU);
  if (pages > 1) addBtn({336, 258, 128, 42}, "MORE", false, B_MORE);
}
void showPick() {
  screen = TOPICK; btns.clear(); heading("Send to...");
  addBtn({20, 44, 440, 40}, "EVERYONE  (the big screen)", true, B_EVERYONE);
  std::vector<int> others; for (int i = 0; i < (int)names.size(); i++) if (!same(names[i], me)) others.push_back(i);
  const int per = 9; int pages = std::max(1, (int)((others.size() + per - 1) / per)); page %= pages;
  if (others.empty()) text("Nobody else has signed in yet.", 240, 150, DEEP, &fonts::Font2, textdatum_t::middle_center);
  for (int i = 0; i < per; i++) {
    int k = page * per + i; if (k >= (int)others.size()) break;
    char l[20]; snprintf(l, sizeof l, "%s*", names[others[k]].c_str());
    addBtn({20 + (i % 3) * 150, 96 + (i / 3) * 54, 136, 44}, l, false, B_NAME + others[k]);
  }
  addBtn({20, 268, 180, 40}, "BACK TO MY LETTER", false, B_BACK);
  if (pages > 1) addBtn({320, 268, 140, 40}, "MORE NAMES", false, B_MORE);
}
void startWriting(const std::string& to) {
  presetTo = to; pts.clear(); strokes.clear(); t0 = 0; tool = PEN; screen = WRITE; btns.clear(); drawWriting();
}
void signIn(const std::string& n) {
  me = n; addName(n); page = 0;
  std::string hello = "{\"hello\":\"" + n + "\"}"; toMac(hello);   // the Mac adds a mailbox for them
  showHome();
}

// ---------- sending ----------
void sendAnimation() {
  tft.setClipRect(PX - 2, PY - 2, PW + 4, PH + 4);
  for (int k = 1; k <= 8; k++) {
    float f = 1 - k / 9.0f; int w = PW * f, h = PH * f;
    tft.fillRect(PX - 2, PY - 2, PW + 4, PH + 4, SCREEN);
    tft.fillRect(PX + (PW - w) / 2, PY + (PH - h) / 2, w, h, PAPER); tft.drawRect(PX + (PW - w) / 2, PY + (PH - h) / 2, w, h, DEEP);
    delay(28);
  }
  tft.fillRect(PX - 2, PY - 2, PW + 4, PH + 4, SCREEN);
  const int S = 3, ex = PX + PW / 2 - 7 * S, ey = PY + PH / 2 - 6 * S;
  drawSprite(env, ex, ey, S);
  int prevX = PX - 60, prevY = PY + 40;
  for (int k = 0; k <= 16; k++) {
    float e = k / 16.0f; e = e * e * (3 - 2 * e);
    int bx = PX - 60 + (ex - 15 - (PX - 60)) * e, by = PY + 40 + (ey - 48 - (PY + 40)) * e;
    tft.fillRect(prevX, prevY, 24 * S, 21 * S, SCREEN); drawSprite(env, ex, ey, S);
    if (k % 2) drawSprite(birdUp, bx, by, S); else drawSprite(birdDown, bx, by, S);
    prevX = bx; prevY = by; delay(22);
  }
  for (int k = 1; k <= 18; k++) {
    float e = k / 18.0f; e *= e;
    int nx = ex - 15 + 260 * e, ny = ey - 48 - 90 * e;
    tft.fillRect(prevX, prevY, 24 * S, 21 * S + 40, SCREEN);
    drawSprite(env, nx + 15, ny + 44, S);
    if (k % 2) drawSprite(birdUp, nx, ny, S); else drawSprite(birdDown, nx, ny, S);
    prevX = nx; prevY = ny; delay(22);
  }
  tft.clearClipRect();
}
void sendTo(const std::string& to) {
  if (!hasInk()) return;
  std::string j = letterJson(me, to);
  screen = WRITE; drawWriting(); sendAnimation();
  storeLetter(j);                       // kept here for the recipient
  bool radio = toMac(j);                // and shown on the Mac
  char m[40];
  if (to == "*") snprintf(m, sizeof m, "%s", radio ? "SENT TO EVERYONE!" : "SENT TO EVERYONE (CABLE)");
  else snprintf(m, sizeof m, "SENT TO %s*", to.c_str());
  tft.fillScreen(SCREEN); toast(m); delay(1400);
  pts.clear(); strokes.clear(); t0 = 0; presetTo.clear(); page = 0;
  showHome();
}

// ---------- reading a letter ----------
Letter reading;
void showRead(int num) {
  bool wasRead = false;
  for (auto& m : mail) if (m.num == num) wasRead = m.read;
  File f = LittleFS.open(mailPath(num, wasRead).c_str(), "r"); if (!f) { showHome(); return; }
  std::string j(f.size(), '\0'); f.read((uint8_t*)&j[0], j.size()); f.close();
  if (!parseLetter(j, reading)) { showHome(); return; }
  screen = READ; btns.clear();
  tft.fillScreen(SCREEN); blankPaper(); drawTabFor(reading.from.c_str());
  // the envelope lands, then the letter writes itself with its own timing
  drawSprite(env, PX + PW / 2 - 21, PY + PH / 2 - 18, 3); delay(500);
  blankPaper(); drawTabFor(reading.from.c_str());
  uint32_t clock = 0, prevEnd = 0; bool first = true;
  std::vector<uint32_t> start(reading.strokes.size());
  for (size_t i = 0; i < reading.strokes.size(); i++) {
    Stroke& s = reading.strokes[i]; uint32_t st = reading.pts[s.start].t, en = reading.pts[s.start + s.count - 1].t;
    uint32_t gap = first ? 0 : std::min((uint32_t)900, st > prevEnd ? st - prevEnd : (uint32_t)0); first = false;
    start[i] = clock + gap; clock = start[i] + (en - st); prevEnd = en;
  }
  uint32_t t0r = millis();
  for (size_t i = 0; i < reading.strokes.size(); i++) {
    Stroke& s = reading.strokes[i]; uint32_t base = reading.pts[s.start].t;
    while (millis() - t0r < start[i]) delay(2);
    stampAt(reading.pts[s.start].x, reading.pts[s.start].y, s.size, s.tool == ERASE, reading.from.c_str());
    for (int k = 1; k < s.count; k++) {
      const Pt& p = reading.pts[s.start + k];
      while (millis() - t0r < start[i] + (p.t - base)) delay(1);
      segmentTo(reading.pts[s.start + k - 1], p, s.size, s.tool == ERASE, reading.from.c_str());
    }
  }
  if (!wasRead) { LittleFS.rename(mailPath(num, false).c_str(), mailPath(num, true).c_str()); for (auto& m : mail) if (m.num == num) m.read = true; }
  addBtn({PX + 40, PY + PH - 46, 150, 36}, "WRITE BACK", true, B_WRITEBACK);
  addBtn({PX + PW - 160, PY + PH - 46, 120, 36}, "DONE", false, B_DONE);
}

// ---------- letters arriving from the Mac ----------
void mailArrived(const std::string& json) {
  storeLetter(json);
  std::string to = field(json, "to"), from = field(json, "from");
  if (me.empty() || !same(to, me)) return;
  if (screen == HOME) { toast("A NEW LETTER FOR YOU!"); delay(1200); showHome(); }
  else if (screen == WRITE && !drawing) { char m[40]; snprintf(m, sizeof m, "NEW LETTER FROM %s*", from.c_str()); toast(m); delay(1300); drawWriting(); }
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
  text("Erase every name and letter on this device?", 240, 60, DEEP, &fonts::Font2, textdatum_t::top_center);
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
void setup() {
  Serial.begin(SERIAL_BAUD);
  tft.init(); tft.setRotation(1); tft.setBrightness(255);
  SKY = tft.color565(0x2F, 0x86, 0xEB); DEEP = tft.color565(0x17, 0x49, 0xA8); INK = tft.color565(0x14, 0x35, 0x7F);
  PAPER = tft.color565(0xFF, 0xFF, 0xFF); LINEC = tft.color565(0xC9, 0xDE, 0xF8); SCREEN = tft.color565(0xDC, 0xEB, 0xFC);
  BEAK = tft.color565(0xFF, 0xC2, 0x1A); WING = tft.color565(0x22, 0x70, 0xD6);
  makeBird(birdUp, true); makeBird(birdDown, false); makeEnvelope();
  int x, y; bool held = tft.getTouch(&x, &y);
  calibrate(held);
  if (!LittleFS.begin(true)) { tft.fillScreen(PAPER); text("Storage failed: check Tools > Partition Scheme", 240, 160, DEEP, &fonts::Font2, textdatum_t::middle_center); delay(3000); }
  LittleFS.mkdir("/mail");
  loadNames(); loadMail();
  if (held) offerErase();
  radioBegin();
  pts.reserve(MAX_PTS);
  showWho();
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
    if (id == B_WRITE) startWriting("");
    else if (id == B_NOTYOU) { me.clear(); page = 0; showWho(); }
    else if (id == B_MORE) { page++; showHome(); }
    else if (id >= B_LETTER) showRead(id - B_LETTER);
  } else if (screen == TOPICK) {
    if (id == B_EVERYONE) sendTo("*");
    else if (id == B_BACK) { screen = WRITE; btns.clear(); drawWriting(); }
    else if (id == B_MORE) { page++; showPick(); }
    else if (id >= B_NAME && id < B_LETTER) sendTo(names[id - B_NAME]);
  } else if (screen == READ) {
    if (id == B_WRITEBACK) startWriting(reading.from);
    else if (id == B_DONE) { page = 0; showHome(); }
  }
}

// starts a new stroke at a screen position on the paper
void startStroke(int x, int y) {
  if (strokes.empty()) { blankPaper(); drawTab(); }
  if (t0 == 0) t0 = millis();
  Pt p{(int16_t)(x - PX), (int16_t)(y - PY), (uint32_t)(millis() - t0)};
  strokes.push_back(Stroke{(uint8_t)tool, SIZES[tool], (uint16_t)pts.size(), 1}); pts.push_back(p);
  stampAt(p.x, p.y, SIZES[tool], tool == ERASE, me.c_str()); drawing = true;
}

void loop() {
  int x, y;
  pollSerial();
  if (rxAckPending) { rxAckPending = false;
    uint8_t a[7] = {'B', 'P', 'A', (uint8_t)(rxAckId & 255), (uint8_t)(rxAckId >> 8), (uint8_t)(rxAckSeq & 255), (uint8_t)(rxAckSeq >> 8)};
    esp_now_send(BCAST, a, sizeof a); }
  if (rxReady) { std::string j(rxBuf.begin(), rxBuf.end()); rxDone = rxId; rxTotal = 0; rxReady = false; mailArrived(j); }

  bool t = tft.getTouch(&x, &y);
  if (screen != WRITE) {
    if (t && !wasTouch) for (size_t i = 0; i < btns.size(); i++) if (btns[i].first.hit(x, y)) { int id = btns[i].second; handleButton(id); break; }
    wasTouch = t; delay(8); return;
  }
  // the writing screen
  // Resistive touch is noisy: the first reading after the pen lands is often off, readings jitter,
  // and light pressure drops out for a moment mid-stroke. So the first readings are skipped, the rest
  // are smoothed, sudden jumps are ignored, and a stroke only ends once the pen has been up a little while.
  static uint32_t lastSeen = 0; static float sx = 0, sy = 0; static int settle = 0, rejects = 0; static bool arming = false;
  const uint32_t now = millis();
  if (t) {
    const bool inPaper = x >= PX + 2 && x < PX + PW - 2 && y >= PY + TAB_H + 2 && y < PY + PH - 2;
    const bool fresh = !wasTouch && !drawing && !arming;
    lastSeen = now;
    if (fresh) {
      if (inPaper && pts.size() < MAX_PTS) { arming = true; settle = PEN_SETTLE; sx = x; sy = y; }
      else if (bPen.hit(x, y))   { tool = PEN;   drawTools(); }
      else if (bThick.hit(x, y)) { tool = THICK; drawTools(); }
      else if (bErase.hit(x, y)) { tool = ERASE; drawTools(); }
      else if (bUndo.hit(x, y) && !strokes.empty()) { pts.resize(strokes.back().start); strokes.pop_back(); blankPaper(); drawTab(); redrawInk(); drawSend(); }
      else if (bClear.hit(x, y)) { pts.clear(); strokes.clear(); t0 = 0; drawWriting(); }
      else if (bHome.hit(x, y))  { page = 0; presetTo.clear(); showHome(); }
      else if (bSend.hit(x, y) && hasInk()) { if (presetTo.size()) sendTo(presetTo); else { page = 0; showPick(); } }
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
          segmentTo(last, p, strokes.back().size, strokes.back().tool == ERASE, me.c_str());
          pts.push_back(p); strokes.back().count++;
        }
      }
    }
  } else if (arming && now - lastSeen > PEN_LIFT_MS) { arming = false; startStroke((int)sx, (int)sy); drawing = false; drawSend(); }   // a quick tap leaves a dot
  else if (drawing && now - lastSeen > PEN_LIFT_MS) { drawing = false; drawSend(); }
  wasTouch = t;
  delay(4);
}
