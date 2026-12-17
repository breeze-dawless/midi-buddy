# MIDI-Buddy

Turns joysticks, gamepads and other USB controllers into a MIDI controller.

- Every axis, button and hat direction becomes a block that you assign to CCs, notes, pitchbend, aftertouch or program changes.
- Up to 4 targets per axis and per button, curves you can draw, dead zones, layers, axis splitting.
- 128 presets, CC names for 450+ synths and grooveboxes, English and German interface (Settings → Language).
- Runs in Chrome/Edge (`web/MIDI-Buddy.html`) or as a desktop app for Windows and Mac that also works with DAWs.
- Optional: an Adafruit Feather RP2040 USB Host plays the presets standalone, e.g. straight into a Synthstrom Deluge.

## Download: which version should I use?

Grab **MIDI-Buddy-Windows.zip** or **MIDI-Buddy-Mac.zip** from the [Releases](../../releases) page. Each ZIP contains two versions of MIDI-Buddy (plus the manual in English and German):

| | **HTML file** (`MIDI-Buddy.html`) | **App** (`MIDI-Buddy.exe` / `MIDI-Buddy.app`) |
|---|---|---|
| **Best for** | Quick testing | Everyday use, live sets and DAWs |
| **Setup** | None – just open it in Chrome or Edge | Unzip once and start it |
| **Runs in the background** | No – the browser slows it down when the window is minimized or covered | Yes – keeps reading your controller even when minimized or while your DAW is in front |
| **Works with DAWs** | Only while the browser window stays visible | Yes, via a virtual MIDI port (IAC Driver on Mac, loopMIDI or Windows MIDI Services loopback on Windows) |
| **MIDI permission** | Browser asks for MIDI access | Allowed automatically |

**In short:** use the **HTML file** to try MIDI-Buddy and plan your presets in a minute, and the **app** when you want it running in the background and connected to your DAW. Both have the same features, and you can move presets between them with *Presets ▾ → Export all / Import*.

## Repository

| Folder | Content |
|---|---|
| `web/` | MIDI-Buddy as a single HTML file — open it in Chrome or Edge |
| `desktop/` | Electron wrapper for Windows and Mac, plus the small Windows launcher (`launcher/`) |
| `firmware/JoystickMIDI/` | Firmware for the Adafruit Feather RP2040 USB Host (Arduino) |
| `docs/` | Manual in English (`Manual`) and German (`Handbuch`), HTML and PDF |
| `tools/` | Build script for the desktop apps, README text generator |

## Quick start

Open `web/MIDI-Buddy.html` in Chrome or Edge, plug in a controller, press a button, click **Enable MIDI**, choose an output and switch to **Send: on**. See `docs/Manual_EN.pdf` for everything else.

### Firmware

Arduino IDE with the Earle Philhower RP2040 core, board **Adafruit Feather RP2040 USB Host**:
CPU Speed 120 MHz · USB Stack **Adafruit TinyUSB** · Flash Size **8MB (Sketch: 7MB, FS: 1MB)**.
Libraries: *Pico PIO USB*, *MIDI Library* (Forty Seven Effects).

### Desktop apps

`tools/build.sh` builds the Windows and Mac apps on Linux (Node.js, llvm-lipo, rcodesign and mingw-w64 required).

## Credits

MIDI-Buddy builds on the work of many people. Full list with licenses in section 14 of the manual.

- Device CC lists: [midi.guide](https://midi.guide) / pencilresearch/midi — CC BY-SA 4.0
- Font TopazPlus a1200: dMG/t!s^dS! (amigafonts) — GPL with font exception
- Electron, Chromium, Node.js — MIT / BSD and others
- Firmware: Arduino-Pico (Earle F. Philhower, III, LGPL 2.1), TinyUSB & Adafruit TinyUSB (Ha Thach / Adafruit, MIT), Pico-PIO-USB (sekigon-gonnoc, MIT), Arduino MIDI Library (Francois Best, lathoub, MIT), Raspberry Pi Pico SDK & LittleFS (BSD-3-Clause)

## License

MIDI-Buddy is free software under the **GNU General Public License 3.0** (see `LICENSE`). The Feather firmware is included and free to use if you build and set it up yourself; a ready-made chip or help is available on request.

Contact: Instagram [@schrecklichschoen](https://instagram.com/schrecklichschoen)
