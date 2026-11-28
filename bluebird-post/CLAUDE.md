# Bluebird Post

Devin's final project for NMDE (due **December 6**). An ESP32 pen device sends handwritten letters to a Mac page, where a pixel bluebird delivers them and they rewrite themselves stroke by stroke. Replaced the earlier "Breath Song" idea (see `../breath-song/`).

## Files
- `index.html` — the Mac page: one self-contained file (HTML, CSS, JS). Edit it directly.
- `arduino/BluebirdDevice/BluebirdDevice.ino` — the 3.5" ESP32 ST7796 resistive touchscreen (LovyanGFX). Screens: WHO, TYPE, HOME (mailbox), WRITE, TOPICK (send to), READ. Letters and names live in LittleFS (`/mail/N.u` unread, `.r` read, `/names.txt`).
- `arduino/BluebirdReceiver/BluebirdReceiver.ino` — plain ESP32 on the Mac's USB; bridges ESP-NOW and serial.

## Protocol (serial, 921600 baud, one line per message)
- Device → Mac: `LETTER {"from","to","s":[["p",3,[x,y,t,...]]]}` (`to` is a name or `*` for everyone); `LETTER {"hello":"Name"}` on sign-in.
- Mac → device: `REPLY {...}`; device answers `LOG REPLY OK` / `LOG REPLY FAIL`.
- Radio packets: `B`,`P`, type (`D` data / `A` ack), id, seq, total, len, up to 238 bytes; acks sent from `loop()`, 6 retries × 60 ms.

## Design
White and blue only: --sky #2F86EB, --deep #1749A8, --ink #14357F, --line #C9DEF8, --mist #EEF5FF, one warm accent --beak #FFC21A. Silkscreen for display text, DotGothic16 for body. The bird is a solid deep-blue pixel silhouette (two poses, wings up and down); resting and landed birds use wings up. Small ink birds lift off finished letters.

## Working notes
- Chrome only (Web Serial). Works from GitHub Pages (https) or opened as a local file.
- `#present` = presentation mode. Key D delivers the last saved letter as a demo backup.
- Letters are kept in localStorage (`bluebird-letters`, `bluebird-names`).
- A Figma walkthrough (page "Walkthrough") mirrors the flow for critique.
