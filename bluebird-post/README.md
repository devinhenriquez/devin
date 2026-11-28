# Bluebird Post

Write a letter by hand on a small pen device. A pixel bluebird carries it to the big screen, where it writes itself again, stroke by stroke. Then the ink takes flight.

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
2. **Your mailbox:** letters to you, NEW ones marked. Tap one and it writes itself. WRITE BACK answers it.
3. **Write:** pen, thick pen, eraser, undo on the left; SEND, HOME, CLEAR on the right.
4. **Send to…** EVERYONE (opens on the big screen) or one person (sealed into their mailbox).
5. **NOT YOU?** hands the device to the next person.

Hold the screen while pressing reset to recalibrate the touch, or to erase all names and letters.

## On the Mac

Click **PRESENTATION MODE**, then **CONNECT DEVICE**, pick the port, then **FULL SCREEN**.

Keys: **D** delivers the last saved letter (backup if the hardware acts up) · **R** replay · **T** how-to · **F** full screen · **W** write from the Mac · **P** let private letters open on the big screen.

**First test:** upload the device sketch, close the Arduino Serial Monitor, open the page in Chrome, CONNECT DEVICE, pick the board's port, then write and send to EVERYONE.

**Wireless:** upload the receiver to the plain ESP32, plug it into the Mac, connect the page to *its* port, and power the screen board from a power bank.

## Troubleshooting

- Colors inverted → set `INVERT_COLORS true`. Red and blue swapped → `SWAP_RED_BLUE true`.
- "Storage failed" on the device → set the Partition Scheme above and upload again.
- The page sees nothing → close the Serial Monitor; the baud is 921600 on both sides.
