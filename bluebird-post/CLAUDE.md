# Bluebird Post

Devin's final project for NMDE (due **December 6**). An ESP32 pen device sends hand-drawn postcards to a Mac page, where a pixel bluebird delivers them and they draw themselves again stroke by stroke (fills pour, stamps pop). Replaced the earlier "Breath Song" idea (see `../breath-song/`).

## Files
- `index.html` — the Mac page: one self-contained file (HTML, CSS, JS). Edit it directly.
- `arduino/BluebirdDevice/BluebirdDevice.ino` — the 3.5" ESP32-32E (ST7796, resistive touch, LovyanGFX, SPI 27 MHz, backlight pin 27). Screens: WHO, TYPE, HOME (mailbox), TOPICK (draw for… — picked before drawing), WRITE (the postcard), READ.
  Tools: pen, fill, eraser, stamps (heart, star, tulip, bird), undo; 4 sizes; 8 inks (0 paper, navy, sky, yellow, red, green, brown, pink). A 4-bit color map of the 376×262 card (cbuf) backs the flood fill; only the front uses it (no fill on the back). Two sides: you start on the back (five wide message lines, divider, address lines, stamp box; pen and eraser only); both sides start on the thinnest pen, FLIP to the front. Each side keeps its own brush size. Layout (device pixels, mirrored by the page's device in CSS %): tools left x4 w44 (front: 4 × h70; back: pen/eraser h148), rail x434 w42 (SEND, FLIP, UNDO, HOME, CLEAR), strip y276 h40 (COLOR 168 wide opens an 8-swatch palette over the card, then 4 sizes; or 4 stamps 88 wide). Edge regions are split between buttons so near misses count; buttons fire on pen lift; HOME/CLEAR need a direct hit. Reading plays the front, flips, then the back. Motion (bird-sized areas only, never on the drawing screen while drawing): bootAnimation (start-up, tap to skip), the HOME sky (homeSkyTick: the bird flies a 12 s routine of cruise with a thought bubble, loop, swoop, barrel roll, climb and dive while clouds and wind streaks drift; each frame rebuilds only the changed rectangles in a 160×112 off-screen sprite and pushes them, words and buttons always in front; HOME buttons are centered, POSTCARD + is yellow), arrivalAnimation + popNewTag (a postcard for you), sendAnimation (fold, swoop, carry off); frames are time-based (~60 fps) and erase only where the bird was. Screens switch directly (a page turn, a fade and a bird wipe were tried and dropped; see git history). Letters and names live in LittleFS (`/mail/N.u` unread, `.r` read, `/names.txt`).
- `arduino/BluebirdReceiver/BluebirdReceiver.ino` — plain ESP32 on the Mac's USB; bridges ESP-NOW and serial.

## Protocol (serial, 921600 baud, one line per message)
- Device → Mac: `LETTER {"from","to","s":[[tool,size,[x,y,t,...],ink],...]}` — tool p pen / e eraser / f fill / s stamp (size = stamp shape); ink 0–7, side (0 front/picture, 1 back/message). Old letters (no ink) go on the back; the first postcards (no side) on the front. `to` is a name or `*` for everyone. `LETTER {"hello":"Name"}` on sign-in. Old strokes without ink are navy; `t` (old thick pen) is a pen.
- Drawing must match on both sides (fills!): squares of `size` centered with `size/2`, lines stepped with integer division, nothing painted above y=22 (the tab row), 4-connected flood fill on the color map. `index.html` mirrors the device code; check parity when changing either.
- Live hints while a postcard is being made: `LIVE {"e":"start","from","to","s"}` (also a heartbeat every 5 s), `LIVE {"e":"pen"|"tap","x","y","c","s"}` (card coordinates, ink, side; pen throttled to 70 ms), `LIVE {"e":"flip","s"}`, `LIVE {"e":"end"}` (HOME). The Mac shows only that it's happening (blank card, nib, sparks, flips), never the drawing; a delivery takes over. Radio type `L` (fire and forget); the receiver passes the newest one on.
- Mac → device: `REPLY {...}`; device answers `LOG REPLY OK` / `LOG REPLY FAIL`.
- Radio packets: `B`,`P`, type (`D` data / `A` ack / `L` live hint, JSON right after the type), id, seq, total, len, up to 238 bytes; acks sent from `loop()`, 6 retries × 60 ms.

## Design
White and blue only: --sky #2F86EB, --deep #1749A8, --ink #14357F, --line #C9DEF8, --mist #EEF5FF, one warm accent --beak #FFC21A. Silkscreen for display text, DotGothic16 for body. The bird is a solid deep-blue pixel silhouette (two poses, wings up and down); resting and landed birds use wings up. Small ink birds lift off finished letters.

## Working notes
- Chrome only (Web Serial). Works from GitHub Pages (https) or opened as a local file.
- Keepsakes (index.html): PRINT / S saves the current postcard as front + back PNGs (1800 × 1200, 6 × 4 in at 300 dpi) via sideCanvas/printSide. The wall: armIdle (presentation mode, 25 s quiet) calls wallStart, which replays today's public postcards one by one and pins them to the clothesline; deliveries and live hints interrupt it (wallInterrupt). V opens the whole wall; EXPORT POSTER saves 2160 × 2700.
- `#present` = presentation mode. Key D delivers the last saved letter as a demo backup.
- Letters are kept in localStorage (`bluebird-letters`, `bluebird-names`).
- Figma: page "Walkthrough · Postcards" is the current click-through (15 frames, flow "Bluebird Post · postcards"); "Walkthrough (old letter version)" is the earlier letter flow.
