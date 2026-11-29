/*
  Bluebird Post — the receiver
  Board: any plain ESP32 dev board, plugged into the Mac by USB.

  It listens for letters from the pen device over ESP-NOW, puts the pieces back together,
  and passes each finished letter to the Mac as one line starting "LETTER ".
  While someone is making a postcard it also passes the device's live hints ("LIVE " lines: pen position, ink, side).
  It also carries replies the other way: when the Mac page sends a line starting "REPLY ",
  it sends that letter to the pen device and reports "LOG REPLY OK" or "LOG REPLY FAIL".

  Setup: Boards Manager "esp32" by Espressif, board "ESP32 Dev Module". No extra libraries.
*/

#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <esp_arduino_version.h>
#include <vector>
#include <string>

#define SERIAL_BAUD   921600   // must match the Mac page
#define RADIO_CHANNEL 1        // must match the device

const uint8_t BCAST[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
const int CHUNK = 238;

// incoming pieces are stored here until the whole letter has arrived
std::vector<char> buf; std::vector<bool> got;
uint16_t curId = 0, curTotal = 0, gotCount = 0, lastDone = 0;
volatile bool ready = false;
// acks are sent from loop(), not from inside the radio callback
volatile bool ackPending = false; volatile uint16_t ackIdV = 0, ackSeqV = 0;
// answers from the device to the reply pieces we send
volatile int gotAckSeq = -1; volatile uint16_t gotAckId = 0;
// the newest live hint (someone is making a postcard); older ones are simply replaced
char liveBuf[244]; volatile int liveLen = 0; volatile bool liveReady = false;

#if ESP_ARDUINO_VERSION_MAJOR >= 3
void onRecv(const esp_now_recv_info_t* info, const uint8_t* d, int len) {
#else
void onRecv(const uint8_t* mac, const uint8_t* d, int len) {
#endif
  if (len >= 7 && d[0] == 'B' && d[1] == 'P' && d[2] == 'A') { gotAckId = d[3] | (d[4] << 8); gotAckSeq = d[5] | (d[6] << 8); return; }
  if (len > 3 && len <= 243 && d[0] == 'B' && d[1] == 'P' && d[2] == 'L') { if (!liveReady) { memcpy(liveBuf, d + 3, len - 3); liveLen = len - 3; liveReady = true; } return; }
  if (len < 10 || d[0] != 'B' || d[1] != 'P' || d[2] != 'D' || ready) return;
  uint16_t id = d[3] | (d[4] << 8), seq = d[5] | (d[6] << 8), total = d[7] | (d[8] << 8); int n = d[9];
  if (n > len - 10 || total == 0 || seq >= total) return;
  if (id == lastDone){ ackIdV = id; ackSeqV = seq; ackPending = true; return; }   // a repeat of a letter already passed on
  if (id != curId || total != curTotal) {   // a new letter starts
    curId = id; curTotal = total; gotCount = 0;
    buf.assign((size_t)total * CHUNK, 0); got.assign(total, false);
  }
  if (!got[seq]) { memcpy(buf.data() + (size_t)seq * CHUNK, d + 10, n); got[seq] = true; gotCount++;
    if (seq == total - 1) buf.resize((size_t)(total - 1) * CHUNK + n); }
  ackIdV = id; ackSeqV = seq; ackPending = true;
  if (gotCount == total) ready = true;
}

// sends a reply to the device in numbered pieces, waiting for the device to confirm each one
bool radioSend(const std::string& msg) {
  static uint16_t letterId = 30000; letterId++;
  uint16_t total = (msg.size() + CHUNK - 1) / CHUNK; uint8_t b[250];
  for (uint16_t seq = 0; seq < total; seq++) {
    int n = min((int)CHUNK, (int)(msg.size() - (size_t)seq * CHUNK));
    b[0] = 'B'; b[1] = 'P'; b[2] = 'D'; b[3] = letterId & 255; b[4] = letterId >> 8; b[5] = seq & 255; b[6] = seq >> 8; b[7] = total & 255; b[8] = total >> 8; b[9] = n;
    memcpy(b + 10, msg.data() + (size_t)seq * CHUNK, n);
    bool ok = false;
    for (int attempt = 0; attempt < 6 && !ok; attempt++) {
      gotAckSeq = -1; esp_now_send(BCAST, b, 10 + n);
      uint32_t w = millis(); while (millis() - w < 60) { if (gotAckSeq == seq && gotAckId == letterId) { ok = true; break; } delay(1); }
    }
    if (!ok) return false;
  }
  return true;
}
std::string line;

void setup() {
  Serial.begin(SERIAL_BAUD);
  WiFi.mode(WIFI_STA); WiFi.disconnect();
  esp_wifi_set_channel(RADIO_CHANNEL, WIFI_SECOND_CHAN_NONE);
  if (esp_now_init() != ESP_OK) { Serial.println("LOG radio failed to start"); return; }
  esp_now_register_recv_cb(onRecv);
  esp_now_peer_info_t p = {}; memcpy(p.peer_addr, BCAST, 6); p.channel = RADIO_CHANNEL; p.encrypt = false; esp_now_add_peer(&p);
  Serial.println("LOG Bluebird receiver ready");
}

void loop() {
  while (Serial.available()) {   // replies written on the Mac
    char c = Serial.read();
    if (c == '\n') { if (line.rfind("REPLY ", 0) == 0) Serial.println(radioSend(line.substr(6)) ? "LOG REPLY OK" : "LOG REPLY FAIL"); line.clear(); }
    else if (c != '\r' && line.size() < 120000) line += c;
  }
  if (ackPending) {
    ackPending = false;
    uint8_t a[7] = {'B', 'P', 'A', (uint8_t)(ackIdV & 255), (uint8_t)(ackIdV >> 8), (uint8_t)(ackSeqV & 255), (uint8_t)(ackSeqV >> 8)};
    esp_now_send(BCAST, a, sizeof a);
  }
  if (liveReady) { Serial.print("LIVE "); Serial.write((const uint8_t*)liveBuf, liveLen); Serial.println(); liveReady = false; }
  if (ready) {
    Serial.print("LETTER "); Serial.write((const uint8_t*)buf.data(), buf.size()); Serial.println();
    lastDone = curId; ready = false; curTotal = 0;   // ready for the next letter (resends of an old piece are ignored by id)
  }
  delay(1);
}
