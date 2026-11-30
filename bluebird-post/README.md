# Bluebird Post

Make a postcard for someone on a small pen device: a message on the back, a picture on the front. A pixel bluebird carries it to the big screen, where the front draws itself again stroke by stroke (fills pour, stamps pop), the card turns over, and the message writes itself. Then the ink takes flight.

**Live page:** https://devinhenriquez.github.io/devin/bluebird-post/
(Add `#present` to the address for presentation mode.)

## What's here

| Path | What it is |
|---|---|
| `index.html` | The Mac page. Open it in **Chrome** (it talks to the Arduino through Web Serial, which Safari doesn't have). |
| `arduino/BluebirdDevice/` | Upload to the 3.5" ESP32 touchscreen (ST7796, resistive touch). Needs the LovyanGFX library. |
| `arduino/BluebirdReceiver/` | Optional: upload to a plain ESP32 plugged into the Mac, for wireless letters (ESP-NOW). |

## Arduino IDE setup (once)

1. Boards Manager: install **esp32** by Espressif Systems.
2. Library Manager: install **LovyanGFX** by lovyan03 (only the device needs it).
3. Board: **ESP32 Dev Module**. Tools → Partition Scheme: **Default 4MB with spiffs**.
4. Pick the board's USB port and upload.

## On the device

1. **Who are you?** Tap your name, or I'M NEW and type it.
2. **Your mailbox:** postcards to you, NEW ones marked. Tap one and it draws itself. REPLY answers it.
3. **POSTCARD +** then pick who it's for: EVERYONE (opens on the big screen) or one person (sealed into their mailbox).
4. **Make it:** write your message on the back (lines, address, stamp box), then **FLIP** and design the front (both sides are needed before SEND). Big buttons for a hard-to-aim resistive screen: pen, fill, eraser and stamps on the left (just pen and eraser on the back); COLOR (opens a palette of 8 big swatches) and 4 brush sizes, or the 4 stamps, under the card; SEND, FLIP, UNDO, HOME and CLEAR on the right. Buttons act when the pen lifts, and a near miss still counts (except HOME and CLEAR).
5. **NOT YOU?** hands the device to the next person.

Motion on the device: a start-up when it powers on (the bird swoops in and lands by the wordmark; tap to skip), the home screen is a sky where the bird flies loops, swoops, barrel rolls and dives while it waits for a postcard (with a thought bubble of an empty postcard), a bird delivers an envelope when a postcard arrives for you (then the NEW tag pops), and the send animation folds the card and the bird carries it off. Nothing moves while you draw.

Hold the screen while pressing reset to recalibrate the touch, or to erase all names and postcards.

## On the Mac

Click **PRESENTATION MODE**, then **CONNECT DEVICE**, pick the port, then **FULL SCREEN**.

While someone is making a postcard, the Mac shows a blank card with the bird watching and a little nib following the pen (sparks in the ink being used, and the card turns over when they FLIP). The drawing itself only appears when it's delivered.

**Keepsakes:** PRINT (or **S**) saves the postcard on screen as two 6 × 4 in images at 300 dpi, front and back, to print double-sided. In presentation mode, when nobody has drawn for a while, today's postcards to everyone come back one by one and get pinned to a line across the sky. **V** shows the whole wall; EXPORT POSTER saves it as one 8 × 10 in image.

Keys: **D** delivers the last saved postcard (backup if the hardware acts up) · **R** replay · **T** how-to · **F** full screen · **W** draw from the Mac · **P** let private postcards open on the big screen · **S** save to print · **V** the wall.

**First test:** upload the device sketch, close the Arduino Serial Monitor, open the page in Chrome, CONNECT DEVICE, pick the board's port, tap POSTCARD +, choose EVERYONE, draw or write something and press SEND.

**Wireless:** upload the receiver to the plain ESP32, plug it into the Mac, connect the page to *its* port, and power the screen board from a power bank.

## Troubleshooting

- Colors inverted → set `INVERT_COLORS true`. Red and blue swapped → `SWAP_RED_BLUE true`.
- "Storage failed" on the device → set the Partition Scheme above and upload again.
- The page sees nothing → close the Serial Monitor; the baud is 921600 on both sides.
