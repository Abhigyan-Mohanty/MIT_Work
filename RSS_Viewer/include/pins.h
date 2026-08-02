#pragma once

// Nokia 5110 (PCD8544) software-SPI wiring on NodeMCU (ESP8266).
// Strapping pins (GPIO0/2/15/16) are deliberately avoided except D0,
// which is only used as a plain output (display RESET) here.
#define PIN_LCD_SCLK D5  // GPIO14
#define PIN_LCD_DIN  D7  // GPIO13
#define PIN_LCD_DC   D2  // GPIO4
#define PIN_LCD_CS   D1  // GPIO5
#define PIN_LCD_RST  D0  // GPIO16

// PWM-capable pin driving the display backlight LED (through a
// transistor/MOSFET if the backlight draws more than a GPIO can source).
#define PIN_BACKLIGHT D6  // GPIO12
