// TFT_eSPI setup for the ESP32-3248S035R ("CYD" 3.5", ST7796, 320x480, resistive touch XPT2046)
// Replace the contents of  Arduino/libraries/TFT_eSPI/User_Setup.h  with this file.
// TFT_eSPI keeps only one setup: put the 3.2" board's User_Setup.h back before building for "cyd".

#define USER_SETUP_INFO "CYD ESP32-3248S035R"

// ---- Driver ----
#define ST7796_DRIVER
#define TFT_WIDTH  320
#define TFT_HEIGHT 480

// Colour inversion and red/blue order can be switched on the settings page
// (http://cyd2.local/settings), so nothing needs changing here for that.

// ---- Display pins (fixed on the board, HSPI) ----
#define TFT_MISO 12
#define TFT_MOSI 13
#define TFT_SCLK 14
#define TFT_CS   15
#define TFT_DC    2
#define TFT_RST  -1
// Backlight (GPIO27) is driven with PWM by the sketch, so TFT_BL is not defined here.

// ---- Touch (XPT2046 on the same SPI bus) ----
#define TOUCH_CS 33

#define USE_HSPI_PORT

// ---- Fonts ----
#define LOAD_GLCD
#define LOAD_FONT2
#define LOAD_FONT4
#define LOAD_FONT6
#define LOAD_FONT7
#define LOAD_FONT8      // large digits on the calendar screen
// #define LOAD_GFXFF   // not used, saves flash
// #define SMOOTH_FONT  // not used, saves flash

// ---- SPI speed ----
#define SPI_FREQUENCY        40000000
#define SPI_READ_FREQUENCY   20000000
#define SPI_TOUCH_FREQUENCY   2500000
