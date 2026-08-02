# Wiring — NodeMCU v2 (ESP8266) → Nokia 5110 (PCD8544)

Pin assignments come from [`include/pins.h`](include/pins.h). The display is driven
in **software SPI** (5-argument `Adafruit_PCD8544` constructor in
[`src/main.cpp`](src/main.cpp)), so these are ordinary GPIOs — no hardware SPI
peripheral is involved and nothing else may share them.

## Connection table

| 5110 module pin | Common silkscreen labels | NodeMCU pin | GPIO   | Notes |
|-----------------|--------------------------|-------------|--------|-------|
| Reset           | `RST`, `RESET`           | **D0**      | GPIO16 | Plain output. Blocks deep sleep (see below). |
| Chip select     | `CE`, `CS`, `SCE`        | **D1**      | GPIO5  | Active low. |
| Data/Command    | `DC`, `D/C`, `A0`        | **D2**      | GPIO4  | |
| Data in         | `DIN`, `DN`, `MOSI`, `SDA` | **D7**    | GPIO13 | |
| Clock           | `CLK`, `SCLK`, `SCK`     | **D5**      | GPIO14 | |
| Supply          | `VCC`                    | **3V3**     | —      | **3.3 V only.** Never VIN/5V. |
| Ground          | `GND`                    | **GND**     | —      | |
| Backlight       | `BL`, `LED`, `LIGHT`     | **D6**      | GPIO12 | PWM-dimmed; see backlight section. |

Pin *order* varies between modules — the red and blue PCB variants are not the
same. Always go by the silkscreen label, not by position.

```
   NodeMCU v2                       Nokia 5110
  +-----------+                    +-------------+
  |        D0 |------------------->| RST         |
  |        D1 |------------------->| CE          |
  |        D2 |------------------->| DC          |
  |        D5 |------------------->| CLK         |
  |        D6 |---[ backlight ]--->| BL          |
  |        D7 |------------------->| DIN         |
  |       3V3 |------------------->| VCC         |
  |       GND |--------+---------->| GND         |
  +-----------+        |           +-------------+
                       |
                     common ground (required if the display
                     is powered from anything but the NodeMCU)
```

## Logic levels

The PCD8544 runs at 2.7–3.3 V and its inputs are **not** 5 V tolerant. The
NodeMCU's GPIOs are 3.3 V, so all six signal lines connect directly — no level
shifter, no series resistors needed.

If your module is one of the "5 V ready" breakouts with an onboard regulator and
level shifter, feed it 5 V from `VIN` instead of 3V3 and leave the signal wiring
unchanged.

## Backlight on D6

The bare LED pin on most blue-PCB modules has **no current-limiting resistor**;
four white LEDs at 3.3 V will pull far more than the ~12 mA an ESP8266 GPIO can
safely source. Two options:

**A. Direct drive, dim but simplest** — D6 → 220 Ω → `BL`. Caps current near
10 mA. Fine for indoor viewing.

**B. Transistor drive, full brightness** — use a small N-channel MOSFET
(2N7000, BSS138) or NPN (2N3904):

```
  3V3 ---[ 100R ]--- BL (5110)
                      |
                     drain
  D6 ---[ 220R ]--- gate      (2N7000)
                     source
                      |
                     GND
```

Add a 100 kΩ gate-to-source pulldown so the backlight stays off while the ESP
boots and D6 floats.

Either way, `analogWrite(PIN_BACKLIGHT, ...)` in `applyDisplaySettings()`
([`src/main.cpp:61`](src/main.cpp#L61)) maps the web UI's 0–100 slider onto the
ESP8266's 0–1023 PWM range.

Red-PCB modules usually *do* have an onboard backlight resistor — check for a
resistor next to the `LED` pin, or measure BL-to-VCC resistance before wiring.
If one is present, option A without the extra resistor is fine.

## Contrast

`setContrast()` (Vop) is set from the web UI and stored in settings. Modules vary
a lot; a value of **50–60** is the usual starting point. All-black or all-blank
after a correct wiring check is nearly always contrast, not wiring.

## Pin choices worth knowing

- **Strapping pins avoided.** GPIO0 (D3), GPIO2 (D4), and GPIO15 (D8) determine
  boot mode and are left free. Pulling any of them the wrong way at power-on
  bricks the boot.
- **D0/GPIO16 is deliberate.** It's the only pin here that can't do PWM or
  interrupts, which is exactly why RESET — a set-once output — lives on it.
- **This blocks deep sleep.** Deep-sleep wake requires GPIO16 tied to the ESP's
  RST pin, which the display's RESET line now occupies. Hence the modem-sleep
  approach in `wifiSleep()` / `wifiWakeAndConnect()` rather than
  `ESP.deepSleep()`. Moving the display RESET elsewhere is the prerequisite for
  ever switching to deep sleep.
- **A0 is in use** by `randomSeed(analogRead(A0) ^ micros())` at boot — leave it
  floating or don't rely on it for anything else.

## Bring-up checklist

1. Wire VCC/GND first, power up, confirm the module doesn't get warm.
2. Flash and watch the LCD: `setup()` draws the "Setup mode" screen immediately
   after `display.begin()`, so a blank screen after reset means wiring or
   contrast, not application logic.
3. Nothing at all → check CE (D1) and DC (D2); these two swapped is the single
   most common mistake, and it produces a completely blank or garbage screen.
4. Faint/ghosted rows → raise contrast in the web UI at `192.168.4.1` during the
   60-second setup window.
5. Random flicker or dropouts → keep the jumper leads short. Software SPI has no
   drive strength to spare on long unshielded wires.
