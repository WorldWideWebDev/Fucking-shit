/*
  CYD 3.5" (ESP32-3248S035R) - Weather + Clock dashboard with Web UI
  -------------------------------------------------------------------
  Second display, same firmware family as the 3.2" "cyd" (ESP32-2432S032N).
  This version: 480x320 layout, ST7796 driver, resistive touch (XPT2046).

  - NTP time with automatic CET/CEST switching
  - Current weather + 4-day forecast from Open-Meteo (free, no API key)
  - Hand-drawn weather icons, night dimming of the backlight
  - Household weather page at http://cyd2.local (or the board's IP), with 7-day forecast
  - Indoor readings from the ESP_weather station (its /json address is set on the settings page)
  - Up to two Bluetooth thermometers read directly (no hub needed): SwitchBot Meter family,
    Xiaomi Mijia LYWSD03MMC with pvvx/ATC custom firmware, and BTHome v2 sensors
  - Sleep screen: analog clock with date, indoor + outdoor temperature and the next bin collection.
    Comes on after a few minutes without touch (settings page, 0 = off); a touch wakes the display.
  - Calendar screen: tap a day to see everything on it (bins, holidays, school holidays); tap again to close.
  - Extra screens: bin collection (Riederhof, Hitzendorf), bus 711 departures, month calendar.
    Screens change automatically, by swiping, with the BOOT button, or from the web page.
    Swipe left = next screen, swipe right = previous. Swiping needs the touch calibration:
    without one, the first touch starts it (tap the four corner arrows with the stylus).
    Reminder banner 2 days before each bin collection.
    Dates and times are in the "BINS + BUS 711" block below: update them once a year.
  - Settings page at http://cyd2.local/settings:
      live status, settings saved on the board, refresh, screen test, touch calibration, restart
      appearance: colour order fix, colour inversion, 180 degree turn, background, accent colour, text brightness
  - Wireless updates (OTA): network port "cyd2" in the IDE, or upload a .bin at http://cyd2.local/update
  - WiFi name/password are saved on the board. If WiFi fails, the board opens its own
    network "CYD2-Einrichtung" (open http://192.168.4.1/settings to enter new WiFi details)

  Libraries (Arduino Library Manager):
    - TFT_eSPI   by Bodmer   (replace its User_Setup.h with the one for the 3.5" board)
    - ArduinoJson by Benoit Blanchon (v7)
    - NimBLE-Arduino by h2zero (1.4.x). To fit the flash, only its "observer" role is built:
      in libraries/NimBLE-Arduino/src/nimconfig.h remove the // in front of
      CONFIG_BT_NIMBLE_ROLE_CENTRAL_DISABLED, ..._PERIPHERAL_DISABLED and ..._BROADCASTER_DISABLED
  Board: "ESP32 Dev Module", Flash Mode DIO,
  Tools -> Partition Scheme -> "Minimal SPIFFS (1.9MB APP with OTA)" (needed for the web update)

  IMPORTANT: TFT_eSPI has only ONE User_Setup.h. Before compiling for the 3.2" "cyd" again,
  put that board's User_Setup.h back.
*/

#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include <ArduinoOTA.h>
#include <Update.h>
#include <Preferences.h>
#include <ArduinoJson.h>
#include <TFT_eSPI.h>
#include <NimBLEDevice.h>
#include <time.h>
#include <esp_arduino_version.h>

#ifndef TOUCH_CS
#error "TOUCH_CS is not set: use the User_Setup.h for the 3.5 inch board (ESP32-3248S035R)"
#endif

// ================= FIXED SETTINGS =================
const char* WIFI_SSID = "YOUR_WIFI";
const char* WIFI_PASS = "YOUR_PASSWORD";
const char* HOSTNAME  = "cyd2";                           // -> http://cyd2.local
const char* FW_VERSION = "2026-12-26 CYD2 3.5\" (Fahrplan 2027 + Warnungen)";
const char* AP_NAME    = "CYD2-Einrichtung";                // fallback network if WiFi fails
const char* TZ_INFO   = "CET-1CEST,M3.5.0,M10.5.0/3";     // Central Europe

const uint32_t WEATHER_INTERVAL_MS = 15UL * 60UL * 1000UL;  // 15 min
const uint32_t WEATHER_RETRY_MS    = 60UL * 1000UL;
// ==================================================

// ---- screen size (landscape) ----
const int SCR_W = 480;
const int SCR_H = 320;
const int RIGHT_X    = SCR_W - 8;  // right margin

// Month grid of the calendar screen (defined up here because the Arduino build declares
// every function at the top of the sketch, and calLayout() returns this type).
struct CalLayout { long first; int lead, days, rows, ch; };

// ---- settings editable in the web UI (stored in flash) ----
struct Settings {
  String city      = "Graz";
  float  lat       = 47.0707;
  float  lon       = 15.4395;
  int    blDay     = 150;     // 0-255
  int    blNight   = 40;
  int    nightFrom = 22;      // hour
  int    nightTo   = 7;
  int    blPin     = 27;      // backlight GPIO
  bool   swapRB    = true;    // swap red and blue in the colour palette
  bool   invert    = false;   // colour inversion of the panel
  bool   flip      = false;   // turn the picture by 180 degrees
  int    bgTheme   = 0;       // 0 navy, 1 black, 2 charcoal
  int    accent    = 0;       // 0 amber, 1 cyan, 2 green, 3 pink
  int    textLevel = 2;       // 0 soft, 1 normal, 2 bright
  String inUrl     = "http://192.168.0.130/json";   // indoor station, empty = off
  int    cycleSec  = 15;      // automatic screen change in seconds, 0 = off
  int    sleepMin  = 2;       // analog clock sleep screen after this many minutes without touch, 0 = off
  String inName    = "Wohnzimmer";  // name of the ESP_weather room
  bool   sbOn      = true;          // read a SwitchBot meter over Bluetooth
  String sbName    = "Büro";        // name of the SwitchBot room
  String sbMac     = "";            // which SwitchBot; empty = first one found
  bool   bt2On     = true;          // second Bluetooth thermometer
  String bt2Name   = "Raum 3";
  String bt2Mac    = "";            // empty = next one found
} cfg;

const int BL_PIN_CHOICES[] = {27, 21, 22, 32, 33, 25, 26, 5, 18, 19, 23};

TFT_eSPI tft = TFT_eSPI();

// ---- umlauts on the screen ----
// The built-in fonts only have plain ASCII letters. drawText() draws "ä" as "a" plus two
// dots above it (also ö, ü, Ä, Ö, Ü); "ß" becomes "ss". textW() measures the same way.
// Every text on the screen goes through these two, so texts can be written normally.
String plainTextMarks(const String& s, int16_t* marks, bool* caps, int* nMarks) {
  String o;
  int n = 0;
  for (unsigned i = 0; i < s.length(); i++) {
    uint8_t c = s[i];
    if (c == 0xC3 && i + 1 < s.length()) {
      uint8_t d = s[++i];
      char base = 0; bool cap = false;
      switch (d) {
        case 0xA4: base = 'a'; break;  case 0xB6: base = 'o'; break;  case 0xBC: base = 'u'; break;
        case 0x84: base = 'A'; cap = true; break;  case 0x96: base = 'O'; cap = true; break;
        case 0x9C: base = 'U'; cap = true; break;
        case 0x9F: o += "ss"; continue;
        default: continue;                                  // other accented letters: left out
      }
      if (marks && n < 8) { marks[n] = o.length(); caps[n] = cap; n++; }
      o += base;
    } else if (c >= 0x80) {
      while (i + 1 < s.length() && ((uint8_t)s[i + 1] & 0xC0) == 0x80) i++;   // skip other UTF-8 signs
    } else {
      o += (char)c;
    }
  }
  if (nMarks) *nMarks = n;
  return o;
}

String plainText(const String& s) { return plainTextMarks(s, nullptr, nullptr, nullptr); }

int16_t textW(const String& s, uint8_t font) { return tft.textWidth(plainText(s), font); }

int16_t drawText(const String& s, int32_t x, int32_t y, uint8_t font) {
  int16_t marks[8]; bool caps[8]; int n = 0;
  String p = plainTextMarks(s, marks, caps, &n);
  int16_t w = tft.drawString(p, x, y, font);
  if (!n || font < 1 || font > 4) return w;
  // top-left corner of the text, from the datum
  uint8_t dt = tft.getTextDatum();
  int16_t tw = tft.textWidth(p, font), th = tft.fontHeight(font);
  int32_t left = x - (dt % 3 == 1 ? tw / 2 : dt % 3 == 2 ? tw : 0);
  int32_t top  = y - (dt / 3 == 1 ? th / 2 : dt / 3 == 2 ? th : 0);
  // dot size, spacing and height for small letters / capitals, per font
  int ds = font == 4 ? 3 : font == 2 ? 2 : 1;
  int gap = font == 4 ? 3 : font == 2 ? 2 : 1;
  for (int i = 0; i < n; i++) {
    int32_t cx = left + tft.textWidth(p.substring(0, marks[i]), font) +
                 tft.textWidth(p.substring(marks[i], marks[i] + 1), font) / 2;
    int32_t dy = top + (font == 4 ? (caps[i] ? 0 : 5) : font == 2 ? (caps[i] ? 0 : 2) : 0);
    tft.fillRect(cx - gap - ds, dy, ds, ds, tft.textcolor);
    tft.fillRect(cx + gap, dy, ds, ds, tft.textcolor);
  }
  return w;
}
WebServer server(80);
Preferences prefs;

String wifiSsid, wifiPass;   // stored on the board
bool   apMode = false;       // true when the fallback network is open

// ---- touch (XPT2046, resistive) ----
const uint16_t TOUCH_Z_MIN = 400;     // pressure needed to count as a tap
const int TOUCH_CAL_VERSION = 2;      // older saved calibrations (made while the stylus was still down) are discarded
uint16_t touchCal[5] = {0, 0, 0, 0, 0};
bool     touchCalOk  = false;         // calibration saved on the board
bool     calibrateNow = false;        // set by the web page, run from loop()
uint32_t lastTouchAt = 0;
int      lastTouchX = -1, lastTouchY = -1;

uint16_t rgb(uint8_t r, uint8_t g, uint8_t b) {
  if (cfg.swapRB) { uint8_t t = r; r = b; b = t; }
  return ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3);
}

uint16_t C_BG, C_LINE, C_TEXT, C_DIM, C_ACCENT, C_COLD, C_SUN, C_CLOUD, C_DARKCLOUD, C_RAIN, C_WHITE;

const char* BG_NAMES[]     = {"Marineblau", "Schwarz", "Anthrazit"};
const char* ACCENT_NAMES[] = {"Bernstein", "Cyan", "Grün", "Pink"};
const char* TEXT_NAMES[]   = {"Weich", "Normal", "Hell"};

void buildPalette() {
  switch (cfg.bgTheme) {
    case 1:  C_BG = rgb(0, 0, 0);    C_LINE = rgb(48, 48, 56); break;
    case 2:  C_BG = rgb(22, 24, 28); C_LINE = rgb(60, 64, 72); break;
    default: C_BG = rgb(8, 12, 30);  C_LINE = rgb(40, 50, 84); break;
  }
  switch (cfg.accent) {
    case 1:  C_ACCENT = rgb(60, 220, 255);  break;
    case 2:  C_ACCENT = rgb(110, 240, 120); break;
    case 3:  C_ACCENT = rgb(255, 110, 190); break;
    default: C_ACCENT = rgb(255, 176, 40);  break;
  }
  switch (cfg.textLevel) {
    case 0:  C_TEXT = rgb(200, 204, 214); C_DIM = rgb(120, 128, 150); break;
    case 1:  C_TEXT = rgb(235, 238, 245); C_DIM = rgb(150, 160, 185); break;
    default: C_TEXT = rgb(255, 255, 255); C_DIM = rgb(185, 195, 220); break;
  }
  C_COLD      = rgb(90, 180, 255);
  C_SUN       = rgb(255, 210, 0);
  C_CLOUD     = rgb(225, 230, 240);
  C_DARKCLOUD = rgb(120, 128, 148);
  C_RAIN      = rgb(70, 160, 255);
  C_WHITE     = rgb(255, 255, 255);
}

#define FC_DAYS 7

struct Weather {
  bool  valid = false;
  float temp, feels, wind;
  int   humidity, code;
  bool  isDay;
  int   dCode[FC_DAYS];         // screen shows the first 4, web page all 7
  float dMax[FC_DAYS], dMin[FC_DAYS];
  char  updated[6] = "--:--";
} wx;

String   lastWxError = "noch nicht abgerufen";

// ---- indoor station (ESP_weather /json) ----
struct Indoor {
  bool     valid = false;
  float    temp, hum, press, sea, hours;
  bool     hasChange = false;
  float    change;               // hPa over the station's window (usually 3 h)
  int      altEst, altAct, rssi;
  String   trend;
  uint32_t at = 0;               // millis() of the last good reading
} in;
String   lastInError = "noch nicht abgerufen";
uint32_t nextIndoor = 0;
const uint32_t INDOOR_INTERVAL_MS = 60UL * 1000UL;
const uint32_t INDOOR_STALE_MS    = 5UL * 60UL * 1000UL;

bool indoorFresh() { return in.valid && millis() - in.at < INDOOR_STALE_MS; }

// ---- Bluetooth thermometers ----
// The CYD listens continuously at a low duty cycle (shares the radio with WiFi):
// 50 s passive (every broadcast is reported at once) then 10 s active (also asks for the
// scan response, which carries SwitchBot's device type and battery).
//
// SwitchBot (OpenWonderLabs/SwitchBotAPI-BLE, devicetypes/meter.md):
//   manufacturer data, company ID 0x0969: payload byte 8 = 0.1 C, byte 9 = sign + whole C, byte 10 = humidity
//   service data 0xFD3D (scan response): byte 0 = device type, byte 2 = battery %
// Xiaomi LYWSD03MMC with custom firmware (github.com/pvvx/ATC_MiThermometer):
//   service data 0x181A, 13 bytes = "ATC1441" format, 15 bytes = "pvvx custom" format
// BTHome v2 (bthome.io), unencrypted: service data 0xFCD2
// Original Xiaomi firmware (0xFE95, encrypted) is recognised and listed, but can't be read.
//
// Everything the Bluetooth task writes uses fixed char buffers (no String).
struct BtSensor {
  volatile bool valid = false;
  float    temp = NAN, hum = NAN;
  int      batt = -1, rssi = 0;
  char     type = 0;                 // see btModel()
  char     mac[18] = "";
  volatile uint32_t at = 0;          // millis() of the last reading
  volatile uint32_t pktAt = 0;       // millis() of the last packet of any kind from this device
} bt[2];                             // [0] = thermometer 1 (SwitchBot so far), [1] = thermometer 2

struct BtSeen { char mac[18]; char type; int rssi; float temp; uint32_t at; };
const int SEEN_N = 8;
BtSeen   btSeen[SEEN_N];             // thermometers heard recently (for the settings page)
volatile bool btChanged = false;     // new reading -> redraw the screen line
char     btWant[2][18];              // MAC each slot listens to (copy of cfg, for the BLE task)
char     btPending[2][18];           // auto-picked devices, saved from loop()
volatile uint32_t blePkts = 0, blePktsMin = 0;   // all Bluetooth packets heard (counter / last minute)
bool     bleActivePhase = false;
NimBLEScan* bleScan = nullptr;

bool btFresh(int i) { return bt[i].valid && millis() - bt[i].at < INDOOR_STALE_MS; }
bool btSlotOn(int i) { return cfg.sbOn && (i == 0 || cfg.bt2On); }
bool btSlotShown(int i) { return btSlotOn(i) && (i == 0 || btWant[1][0] || bt[1].valid); }

const char* btModel(char t) {
  switch (t) {
    case 'T': return "SwitchBot Meter";
    case 'i': return "SwitchBot Meter Plus";
    case 'w': return "SwitchBot Indoor/Outdoor";
    case '4': return "SwitchBot Meter Pro";
    case '5': return "SwitchBot Meter Pro CO2";
    case 'A': return "Mijia (ATC-Firmware)";
    case 'P': return "Mijia (pvvx-Firmware)";
    case 'B': return "BTHome-Sensor";
    case 'X': return "Mijia mit Originalfirmware (verschlüsselt, nicht lesbar)";
    default:  return "Thermometer";
  }
}
bool isSwitchBotThermo(char t) { return t == 'T' || t == 'i' || t == 'w' || t == '4' || t == '5'; }

void syncBtWant() {   // call after cfg.sbMac / cfg.bt2Mac change
  strlcpy(btWant[0], cfg.sbMac.c_str(), 18);
  strlcpy(btWant[1], cfg.bt2Mac.c_str(), 18);
}

int seenIndex(const char* mac) {
  for (int i = 0; i < SEEN_N; i++) if (strcmp(btSeen[i].mac, mac) == 0) return i;
  return -1;
}

int16_t le16(const std::string& d, int i) { return (int16_t)((uint8_t)d[i] | ((uint8_t)d[i + 1] << 8)); }
int16_t be16(const std::string& d, int i) { return (int16_t)(((uint8_t)d[i] << 8) | (uint8_t)d[i + 1]); }

// BTHome v2 objects: id -> data length. Returns false if encrypted or nothing useful.
bool parseBTHome(const std::string& d, float& temp, float& hum, int& batt) {
  if (d.size() < 3 || (d[0] & 0x01)) return false;   // bit 0 = encrypted
  static const uint8_t LEN[] = {   // index = object id 0x00 - 0x2F (bthome.io/format)
    1, 1, 2, 2, 3, 3, 2, 2, 2, 1, 3, 3, 2, 2, 2, 1,    // 0x00 packet id, 0x01 battery, 0x02 temp, 0x03 humidity ...
    1, 1, 2, 2, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,    // 0x10 - 0x1F
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1};   // 0x20 - 0x2F (0x2E humidity, 1 byte)
  size_t i = 1;
  bool got = false;
  while (i < d.size()) {
    uint8_t id = d[i++];
    int len = id < sizeof(LEN) ? LEN[id] : (id == 0x45 ? 2 : 0);
    if (!len || i + len > d.size()) break;
    if (id == 0x01) batt = (uint8_t)d[i];
    else if (id == 0x02) { temp = le16(d, i) / 100.0f; got = true; }
    else if (id == 0x45) { temp = le16(d, i) / 10.0f; got = true; }
    else if (id == 0x03) hum = (uint16_t)le16(d, i) / 100.0f;
    else if (id == 0x2E) hum = (uint8_t)d[i];
    i += len;
  }
  return got;
}

class BtCallbacks : public NimBLEAdvertisedDeviceCallbacks {
  void onResult(NimBLEAdvertisedDevice* d) override {
    blePkts++;
    char mac[18];
    strlcpy(mac, d->getAddress().toString().c_str(), sizeof mac);
    int rssi = d->getRSSI();
    int seen = seenIndex(mac);
    for (int k = 0; k < 2; k++) if (strcmp(mac, btWant[k]) == 0) bt[k].pktAt = millis();

    char type = 0;
    int  batt = -1;
    float temp = NAN, hum = NAN;
    std::string md = d->haveManufacturerData() ? d->getManufacturerData() : std::string();
    bool sbMd = md.size() >= 13 && (uint8_t)md[0] == 0x69 && (uint8_t)md[1] == 0x09;

    if (d->haveServiceData()) {
      std::string sd = d->getServiceData(NimBLEUUID((uint16_t)0xFD3D));
      if (sd.empty()) sd = d->getServiceData(NimBLEUUID((uint16_t)0x0D00));   // older SwitchBot firmware
      if (sd.size() >= 3 && isSwitchBotThermo(sd[0] & 0x7F)) {
        type = sd[0] & 0x7F;
        batt = sd[2] & 0x7F;
        if (!sbMd && sd.size() >= 6 && type != 'w') {   // older firmware: readings in service data
          uint8_t dec = sd[3] & 0x0F, ip = sd[4];
          temp = (ip & 0x7F) + dec * 0.1f;
          if (!(ip & 0x80)) temp = -temp;
          hum = sd[5] & 0x7F;
        }
      }
      if (!type) {
        std::string x = d->getServiceData(NimBLEUUID((uint16_t)0x181A));
        if (x.size() == 13) {          // ATC1441 format, big endian
          type = 'A'; temp = be16(x, 6) / 10.0f; hum = (uint8_t)x[8]; batt = (uint8_t)x[9];
        } else if (x.size() >= 15) {   // pvvx custom format, little endian
          type = 'P'; temp = le16(x, 6) / 100.0f; hum = (uint16_t)le16(x, 8) / 100.0f; batt = (uint8_t)x[12];
        }
      }
      if (!type) {
        std::string x = d->getServiceData(NimBLEUUID((uint16_t)0xFCD2));
        if (x.size() >= 3 && parseBTHome(x, temp, hum, batt)) type = 'B';
      }
      if (!type) {                     // original Xiaomi firmware: product id 0x055B = LYWSD03MMC
        std::string x = d->getServiceData(NimBLEUUID((uint16_t)0xFE95));
        if (x.size() >= 4 && (uint8_t)x[2] == 0x5B && (uint8_t)x[3] == 0x05) type = 'X';
      }
    }

    // SwitchBot readings from the broadcast alone, once we know this device is a SwitchBot thermometer
    if (sbMd && isnan(temp)) {
      bool known = (seen >= 0 && isSwitchBotThermo(btSeen[seen].type)) || isSwitchBotThermo(type) ||
                   strcmp(mac, btWant[0]) == 0 || strcmp(mac, btWant[1]) == 0;
      if (known) {
        uint8_t dec = md[10] & 0x0F, ip = md[11];
        temp = (ip & 0x7F) + dec * 0.1f;
        if (!(ip & 0x80)) temp = -temp;
        hum = md[12] & 0x7F;
        if (!type) type = seen >= 0 && btSeen[seen].type ? btSeen[seen].type : 'T';
      }
    }
    if (!type) return;                 // not a thermometer we know
    bool reading = !isnan(temp) && temp >= -40 && temp <= 85 && hum >= 0 && hum <= 100;

    // remember it for the settings page (also when this packet only told us the device type)
    int slot = seen;
    if (slot < 0) {
      slot = 0;
      for (int i = 1; i < SEEN_N; i++) if (btSeen[i].at < btSeen[slot].at) slot = i;
      strlcpy(btSeen[slot].mac, mac, sizeof btSeen[slot].mac);
      btSeen[slot].temp = NAN;
    }
    btSeen[slot].type = type; btSeen[slot].rssi = rssi; btSeen[slot].at = millis();
    if (reading) btSeen[slot].temp = temp;
    if (type == 'X') return;           // original Xiaomi firmware: encrypted
    if (!reading) {                    // e.g. a SwitchBot scan response: keep the battery level
      for (int k = 0; k < 2; k++) if (batt >= 0 && strcmp(mac, btWant[k]) == 0) bt[k].batt = batt;
      return;
    }

    for (int k = 0; k < 2; k++) {
      if (!btSlotOn(k)) continue;
      const char* want = btWant[k][0] ? btWant[k] : btPending[k];
      if (!want[0]) {                  // auto-pick: first free thermometer
        int other = 1 - k;
        const char* otherWant = btWant[other][0] ? btWant[other] : btPending[other];
        if (strcmp(mac, otherWant) == 0) continue;
        strlcpy(btPending[k], mac, 18);
        want = btPending[k];
      }
      if (strcmp(mac, want) != 0) continue;
      BtSensor& s = bt[k];
      s.temp = temp; s.hum = hum; s.rssi = rssi; s.type = type;
      if (batt >= 0) s.batt = batt;
      strlcpy(s.mac, mac, sizeof s.mac);
      s.at = millis();
      s.pktAt = s.at;
      s.valid = true;
      btChanged = true;
      break;
    }
  }
};

void scanDone(NimBLEScanResults) {}

void setupBle() {
  syncBtWant();
  NimBLEDevice::init("");
  bleScan = NimBLEDevice::getScan();
  bleScan->setAdvertisedDeviceCallbacks(new BtCallbacks(), true);   // true = report every packet
  bleScan->setInterval(200);        // milliseconds
  bleScan->setWindow(50);           // listen 25 % of the time, leaves the radio free for WiFi
  bleScan->setMaxResults(0);        // don't keep a result list, saves memory
}

// Keep the scan running, alternating 10 s active / 50 s passive.
void bleService() {
  if (!bleScan) return;
  if (!cfg.sbOn) { if (bleScan->isScanning()) bleScan->stop(); return; }
  if (bleScan->isScanning()) return;
  bleActivePhase = !bleActivePhase;
  bleScan->setActiveScan(bleActivePhase);
  bleScan->start(bleActivePhase ? 10 : 50, scanDone, false);
}

// For the screen font, which has no umlauts
String screenText(String s) {
  return s;                     // drawText() now draws umlauts itself
}

// =====================================================================
// BINS + BUS 711  -  edit the dates and times here
// =====================================================================
// Data from the handover page "Bus 711 & Müll Riederhof" (updated 2026-12-26).
// Bin collection, Marktgemeinde Hitzendorf (hitzendorf.gv.at -> Müllabfuhr): {year, month, day}
// Restmüll and Altpapier: whole municipality, two days in a row; the date is the FIRST day,
// bin out by 05:00. Gelber Sack: Bereich B (incl. Riederhof), bags out by 05:00.
// Nov/Dec 2027 dates are worked out from the collection rhythm: check them against the
// printed 2027 Umweltkalender.
struct BinDate { uint16_t y; uint8_t m, d; };
const BinDate RESTMUELL[]   = {{2026, 11, 13}, {2026, 12, 11}, {2027,  1, 28}, {2027,  2, 25}, {2027,  3, 25},
                               {2027,  4, 22}, {2027,  5, 21}, {2027,  6, 17}, {2027,  7, 15}, {2027,  8, 12},
                               {2027,  9,  9}, {2027, 10,  7}, {2027, 11,  4}, {2027, 12,  2}, {2027, 12, 30}};
const BinDate ALTPAPIER[]   = {{2026, 11,  4}, {2026, 12, 16}, {2027,  2,  9}, {2027,  3, 23}, {2027,  5,  4},
                               {2027,  6, 15}, {2027,  7, 27}, {2027,  9,  7}, {2027, 10, 19}, {2027, 11, 30}};
const BinDate GELBER_SACK[] = {{2026, 11, 30}, {2027,  1, 11}, {2027,  2, 22}, {2027,  4,  5}, {2027,  5, 18},
                               {2027,  6, 28}, {2027,  8,  9}, {2027,  9, 20}, {2027, 11,  2}, {2027, 12, 13}};

// How long the built-in data lasts. From 3 weeks before, the screen asks for new data.
const BinDate DATA_BINS_UNTIL   = {2027, 12, 30};   // last bin date entered
const BinDate DATA_BUS_CHANGE   = {2027, 12, 12};   // next yearly timetable change
const BinDate DATA_SCHOOL_UNTIL = {2027,  9, 12};   // school holidays entered until
const int DATA_WARN_DAYS = 21;
const int REMINDER_DAYS = 2;            // banner from 2 days before until the evening before

// Bus 711, RegioBus Regelfahrplan 2027, valid from 2026-12-13 "bis auf Weiteres"
// (verbundlinie.at 94-711-m-j27-1). Stops: Riederhof bei Graz and Graz Hauptbahnhof (Steig G).
// Minutes after midnight: HM(7, 25) = 07:25. On weekdays some buses run only on school
// days (S) or only on school-free days (F), so there are two weekday lists.
#define HM(h, m) ((h) * 60 + (m))
#define VIA_S7 0x8000            // bus towards Premstaetten, then S7 train to Graz Hbf
const bool BUS_EXAMPLE = false;
const char* BUS_STOP_HOME = "Riederhof";          // shown on screen
const char* BUS_STOP_CITY = "Graz Hbf";
// Departures at Riederhof bei Graz -> Graz Hauptbahnhof
// Direct buses only (about 16 min to the city, 22-30 min to Graz Hbf).
const uint16_t HBF_SCHOOL[]   = {HM(5, 21), HM(6, 44), HM(7, 11), HM(7, 29), HM(8, 45), HM(9, 45), HM(10, 45), HM(11, 45), HM(12, 51),
                                 HM(13, 51), HM(14, 51), HM(15, 51), HM(16, 51), HM(17, 50), HM(18, 45), HM(19, 46), HM(21, 53)};
const uint16_t HBF_NOSCHOOL[] = {HM(5, 21), HM(6, 44), HM(7, 11), HM(7, 42), HM(8, 45), HM(9, 45), HM(10, 45), HM(11, 45), HM(12, 45),
                                 HM(13, 45), HM(14, 45), HM(15, 45), HM(16, 45), HM(17, 47), HM(18, 45), HM(19, 46), HM(21, 53)};
const uint16_t HBF_SATURDAY[] = {HM(7, 57), HM(9, 57), HM(11, 55), HM(13, 55), HM(15, 55), HM(17, 55), HM(19, 57), HM(21, 53)};
const uint16_t HBF_SUNDAY[]   = {HM(9, 58), HM(11, 55), HM(13, 55), HM(15, 55), HM(17, 55), HM(19, 57), HM(21, 53)};   // + public holidays
// Departures at Graz Hauptbahnhof (Steig G) -> Riederhof bei Graz
const uint16_t RIED_SCHOOL[]   = {HM(6, 51), HM(7, 53), HM(8, 53), HM(9, 53), HM(10, 52), HM(11, 52), HM(12, 51), HM(13, 51),
                                  HM(14, 51), HM(15, 51), HM(16, 51), HM(17, 55), HM(18, 55), HM(20, 42), HM(22, 16)};
const uint16_t RIED_NOSCHOOL[] = {HM(6, 54), HM(7, 53), HM(8, 53), HM(9, 53), HM(10, 52), HM(11, 52), HM(12, 51), HM(13, 51),
                                  HM(14, 51), HM(15, 51), HM(16, 51), HM(17, 55), HM(18, 55), HM(20, 42), HM(22, 16)};
const uint16_t RIED_SATURDAY[] = {HM(7, 40), HM(9, 40), HM(11, 40), HM(13, 40), HM(15, 40), HM(17, 40), HM(19, 40), HM(22, 16)};
const uint16_t RIED_SUNDAY[]   = {HM(9, 40), HM(11, 40), HM(13, 40), HM(15, 40), HM(17, 40), HM(19, 40), HM(22, 16)};

// School-free weekdays in Styria, school year 2026/27 (oesterreich.gv.at). {from, to} inclusive.
// 24 + 31 Dec also run the school-holiday timetable (inside the Christmas break).
struct DateRange { uint16_t y1; uint8_t m1, d1; uint16_t y2; uint8_t m2, d2; };
const DateRange SCHOOL_FREE[] = {
  {2026, 10, 27, 2026, 11,  2},   // Herbstferien + Allerseelen
  {2026, 12, 24, 2027,  1,  6},   // Weihnachtsferien
  {2027,  2, 15, 2027,  2, 20},   // Semesterferien
  {2027,  3, 19, 2027,  3, 29},   // Josefitag + Osterferien
  {2027,  5, 15, 2027,  5, 17},   // Pfingstferien (Tuesday after Whit Monday is a school day)
  {2027,  7, 10, 2027,  9, 12},   // Sommerferien
};
// =====================================================================

struct BusTable { const uint16_t* t; int n; };
#define TBL(a) { a, (int)(sizeof(a) / sizeof(a[0])) }
// index = dayType(): 0 school day, 1 Saturday, 2 Sunday/holiday, 3 school-free weekday
const BusTable BUS_TO_CITY[4] = {TBL(HBF_SCHOOL),  TBL(HBF_SATURDAY),  TBL(HBF_SUNDAY),  TBL(HBF_NOSCHOOL)};
const BusTable BUS_TO_HOME[4] = {TBL(RIED_SCHOOL), TBL(RIED_SATURDAY), TBL(RIED_SUNDAY), TBL(RIED_NOSCHOOL)};

struct BinType { const char* tftName; const char* webName; const BinDate* list; int n; };
const BinType BINS[3] = {
  {"Restmüll",    "Restmüll",    RESTMUELL,   (int)(sizeof(RESTMUELL) / sizeof(RESTMUELL[0]))},
  {"Altpapier",   "Altpapier",   ALTPAPIER,   (int)(sizeof(ALTPAPIER) / sizeof(ALTPAPIER[0]))},
  {"Gelber Sack", "Gelber Sack", GELBER_SACK, (int)(sizeof(GELBER_SACK) / sizeof(GELBER_SACK[0]))},
};
const char* BIN_WEB_COLOR[3] = {"#55595f", "#d93a3a", "#f2c500"};

// Days since 1970-01-01 for a calendar date.
long dayNumber(int y, int m, int d) {
  y -= m <= 2;
  const long era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = (unsigned)(y - era * 400);
  const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + (long)doe - 719468;
}
long dayNumber(const tm& t) { return dayNumber(t.tm_year + 1900, t.tm_mon + 1, t.tm_mday); }
int  weekdayOf(long dn) { return (int)(((dn + 4) % 7 + 7) % 7); }     // 0 = Sunday
const char* WD_SHORT[] = {"So", "Mo", "Di", "Mi", "Do", "Fr", "Sa"};

// Is there a collection of bin type idx on day dn?
bool binOnDay(int idx, long dn) {
  for (int i = 0; i < BINS[idx].n; i++)
    if (dayNumber(BINS[idx].list[i].y, BINS[idx].list[i].m, BINS[idx].list[i].d) == dn) return true;
  return false;
}

// Next collection on or after 'today'. Returns days until it (-1 = none listed).
int nextBin(int idx, long today, int& y, int& m, int& d) {
  for (int i = 0; i < BINS[idx].n; i++) {
    const BinDate& b = BINS[idx].list[i];
    long dn = dayNumber(b.y, b.m, b.d);
    if (dn >= today) { y = b.y; m = b.m; d = b.d; return (int)(dn - today); }
  }
  return -1;
}

// "Restmuell morgen, Altpapier uebermorgen" - empty when nothing is due soon.
String binReminder(long today) {
  String s;
  for (int i = 0; i < 3; i++) {
    int by, bm, bd;
    int d = nextBin(i, today, by, bm, bd);
    if (d >= 1 && d <= REMINDER_DAYS) {
      if (s.length()) s += ", ";
      s += BINS[i].tftName;
      s += d == 1 ? String(" morgen") : d == 2 ? String(" übermorgen") : " in " + String(d) + " Tagen";
    }
  }
  return s;
}

// Austrian public holidays (the bus runs its Sunday timetable on these).
long easterDay(int y) {
  int a = y % 19, b = y / 100, c = y % 100, d = b / 4, e = b % 4, f = (b + 8) / 25, g = (b - f + 1) / 3;
  int h = (19 * a + b - d - g + 15) % 30, i = c / 4, k = c % 4, l = (32 + 2 * e + 2 * i - h - k) % 7;
  int m = (a + 11 * h + 22 * l) / 451, month = (h + l - 7 * m + 114) / 31, day = (h + l - 7 * m + 114) % 31 + 1;
  return dayNumber(y, month, day);
}
// Name of an Austrian public holiday, or nullptr.
const char* holidayName(int y, int m, int d) {
  struct Fixed { uint8_t m, d; const char* name; };
  static const Fixed FIXED[] = {
    {1, 1, "Neujahr"}, {1, 6, "Hl. Drei Könige"}, {5, 1, "Staatsfeiertag"}, {8, 15, "Mariä Himmelfahrt"},
    {10, 26, "Nationalfeiertag"}, {11, 1, "Allerheiligen"}, {12, 8, "Mariä Empfängnis"},
    {12, 25, "Christtag"}, {12, 26, "Stefanitag"}};
  for (auto& f : FIXED) if (f.m == m && f.d == d) return f.name;
  long dn = dayNumber(y, m, d), e = easterDay(y);
  if (dn == e)      return "Ostersonntag";
  if (dn == e + 1)  return "Ostermontag";
  if (dn == e + 39) return "Christi Himmelfahrt";
  if (dn == e + 49) return "Pfingstsonntag";
  if (dn == e + 50) return "Pfingstmontag";
  if (dn == e + 60) return "Fronleichnam";
  return nullptr;
}
bool isHoliday(int y, int m, int d) {
  const char* n = holidayName(y, m, d);
  return n && strcmp(n, "Ostersonntag") != 0 && strcmp(n, "Pfingstsonntag") != 0;   // those are Sundays anyway
}
// Other days worth marking (not public holidays): shown in the accent colour.
const char* specialDayName(int y, int m, int d) {
  if (m == 12 && d == 24) return "Heiliger Abend";
  if (m == 12 && d == 31) return "Silvester";
  if (m == 3 && d == 19)  return "Josefitag (Landespatron)";
  return nullptr;
}
bool isSchoolFree(long dn) {
  for (const auto& r : SCHOOL_FREE)
    if (dn >= dayNumber(r.y1, r.m1, r.d1) && dn <= dayNumber(r.y2, r.m2, r.d2)) return true;
  return false;
}
// 0 = school day, 1 = Saturday, 2 = Sunday / holiday, 3 = school-free weekday
int dayType(long dn) {
  // convert day number back to a date for the holiday check
  time_t secs = (time_t)dn * 86400;
  struct tm u; gmtime_r(&secs, &u);
  int wd = weekdayOf(dn);
  if (wd == 0 || isHoliday(u.tm_year + 1900, u.tm_mon + 1, u.tm_mday)) return 2;
  if (wd == 6) return 1;
  if (u.tm_mon == 11 && (u.tm_mday == 24 || u.tm_mday == 31)) return 3;   // 24 + 31 Dec: always school-free
  return isSchoolFree(dn) ? 3 : 0;
}

// Empty while the built-in data is fine, otherwise e.g. "Neue Daten nötig: Müll bis 30.12.".
String dataWarning(long today) {
  struct Item { const BinDate* d; const char* name; };
  const Item items[] = {{&DATA_BINS_UNTIL, "Müll"}, {&DATA_BUS_CHANGE, "Bus"}, {&DATA_SCHOOL_UNTIL, "Ferien"}};
  String s;
  for (const auto& it : items) {
    if (dayNumber(it.d->y, it.d->m, it.d->d) - today > DATA_WARN_DAYS) continue;
    s += s.length() ? ", " : "Neue Daten nötig: ";
    s += String(it.name) + " bis " + String(it.d->d) + "." + String(it.d->m) + ".";
  }
  return s;
}

// Next departures from now (today only). Returns how many were found.
int busNext(bool toCity, const tm& t, uint16_t* out, int maxN) {
  const BusTable& tb = (toCity ? BUS_TO_CITY : BUS_TO_HOME)[dayType(dayNumber(t))];
  int now = t.tm_hour * 60 + t.tm_min, n = 0;
  for (int i = 0; i < tb.n && n < maxN; i++) if ((tb.t[i] & 0x7FFF) >= now) out[n++] = tb.t[i];
  return n;
}
// First departure tomorrow, -1 if none.
int busFirstTomorrow(bool toCity, const tm& t) {
  const BusTable& tb = (toCity ? BUS_TO_CITY : BUS_TO_HOME)[dayType(dayNumber(t) + 1)];
  return tb.n ? (tb.t[0] & 0x7FFF) : -1;
}

// ---- screens ----
enum { PAGE_WEATHER = 0, PAGE_BINS = 1, PAGE_BUS = 2, PAGE_CAL = 3, PAGE_COUNT = 4 };
int      page = PAGE_WEATHER;
uint32_t nextPageAt = 0;
const uint32_t MANUAL_HOLD_MS = 60UL * 1000UL;    // after a manual change, stay 1 min
const int BOOT_BTN = 0;
int      curBL = 0;
bool     forceWeather = true;
bool     needRedraw = false;
int      lastSec = -1, lastMin = -1, lastDay = -1;
uint32_t nextWeather = 0;
bool     sleeping = false;          // analog clock sleep screen is showing
uint32_t lastActivity = 0;          // millis() of the last touch / manual screen change
int      calSel = 0;                // day of the month opened on the calendar screen, 0 = none

// ---------------- settings storage ----------------
void loadSettings() {
  prefs.begin("cyd", false);
  cfg.city      = prefs.getString("city", cfg.city);
  cfg.lat       = prefs.getFloat("lat", cfg.lat);
  cfg.lon       = prefs.getFloat("lon", cfg.lon);
  cfg.blDay     = prefs.getInt("blDay", cfg.blDay);
  cfg.blNight   = prefs.getInt("blNight", cfg.blNight);
  cfg.nightFrom = prefs.getInt("nFrom", cfg.nightFrom);
  cfg.nightTo   = prefs.getInt("nTo", cfg.nightTo);
  cfg.blPin     = prefs.getInt("blPin", cfg.blPin);
  cfg.swapRB    = prefs.getBool("swapRB", cfg.swapRB);
  cfg.invert    = prefs.getBool("inv", cfg.invert);
  cfg.flip      = prefs.getBool("flip", cfg.flip);
  cfg.bgTheme   = prefs.getInt("bgT", cfg.bgTheme);
  cfg.accent    = prefs.getInt("acc", cfg.accent);
  cfg.textLevel = prefs.getInt("txt", cfg.textLevel);
  cfg.inUrl     = prefs.getString("inUrl", cfg.inUrl);
  cfg.cycleSec  = prefs.getInt("cycS", cfg.cycleSec);
  cfg.sleepMin  = prefs.getInt("slpM", cfg.sleepMin);
  cfg.inName    = prefs.getString("inName", cfg.inName);
  cfg.sbOn      = prefs.getBool("sbOn", cfg.sbOn);
  cfg.sbName    = prefs.getString("sbName", cfg.sbName);
  cfg.sbMac     = prefs.getString("sbMac", cfg.sbMac);
  cfg.bt2On     = prefs.getBool("bt2On", cfg.bt2On);
  cfg.bt2Name   = prefs.getString("bt2Name", cfg.bt2Name);
  cfg.bt2Mac    = prefs.getString("bt2Mac", cfg.bt2Mac);
  wifiSsid      = prefs.getString("ssid", "");
  wifiPass      = prefs.getString("pass", "");
  touchCalOk    = prefs.getBool("tcalOk", false) && prefs.getInt("tcalV", 0) == TOUCH_CAL_VERSION &&
                  prefs.getBytes("tcal", touchCal, sizeof touchCal) == sizeof touchCal;
  prefs.end();
}

void saveSettings() {
  prefs.begin("cyd", false);
  prefs.putString("city", cfg.city);
  prefs.putFloat("lat", cfg.lat);
  prefs.putFloat("lon", cfg.lon);
  prefs.putInt("blDay", cfg.blDay);
  prefs.putInt("blNight", cfg.blNight);
  prefs.putInt("nFrom", cfg.nightFrom);
  prefs.putInt("nTo", cfg.nightTo);
  prefs.putInt("blPin", cfg.blPin);
  prefs.putBool("swapRB", cfg.swapRB);
  prefs.putBool("inv", cfg.invert);
  prefs.putBool("flip", cfg.flip);
  prefs.putInt("bgT", cfg.bgTheme);
  prefs.putInt("acc", cfg.accent);
  prefs.putInt("txt", cfg.textLevel);
  prefs.putString("inUrl", cfg.inUrl);
  prefs.putInt("cycS", cfg.cycleSec);
  prefs.putInt("slpM", cfg.sleepMin);
  prefs.putString("inName", cfg.inName);
  prefs.putBool("sbOn", cfg.sbOn);
  prefs.putString("sbName", cfg.sbName);
  prefs.putString("sbMac", cfg.sbMac);
  prefs.putBool("bt2On", cfg.bt2On);
  prefs.putString("bt2Name", cfg.bt2Name);
  prefs.putString("bt2Mac", cfg.bt2Mac);
  prefs.putString("ssid", wifiSsid);
  prefs.putString("pass", wifiPass);
  prefs.end();
}

void saveTouchCal() {
  prefs.begin("cyd", false);
  prefs.putBytes("tcal", touchCal, sizeof touchCal);
  prefs.putBool("tcalOk", touchCalOk);
  prefs.putInt("tcalV", TOUCH_CAL_VERSION);
  prefs.end();
}

// Rotation, colour inversion and touch calibration of the panel.
void applyDisplay() {
  tft.setRotation(cfg.flip ? 3 : 1);
  tft.invertDisplay(cfg.invert);
  if (touchCalOk) tft.setTouch(touchCal);
}

// ---------------- backlight ----------------
void initBacklight() {
#if ESP_ARDUINO_VERSION_MAJOR >= 3
  ledcAttach(cfg.blPin, 5000, 8);
#else
  ledcSetup(0, 5000, 8);
  ledcAttachPin(cfg.blPin, 0);
#endif
}
void setBacklight(int v) {
  curBL = constrain(v, 0, 255);
#if ESP_ARDUINO_VERSION_MAJOR >= 3
  ledcWrite(cfg.blPin, curBL);
#else
  ledcWrite(0, curBL);
#endif
}
bool isNight(const tm& t) {
  int h = t.tm_hour;
  if (cfg.nightFrom == cfg.nightTo) return false;
  if (cfg.nightFrom < cfg.nightTo) return h >= cfg.nightFrom && h < cfg.nightTo;
  return h >= cfg.nightFrom || h < cfg.nightTo;
}
void applyBacklight() {
  struct tm t;
  if (getLocalTime(&t, 0)) setBacklight(isNight(t) ? cfg.blNight : cfg.blDay);
  else setBacklight(cfg.blDay);
}

// ---------------- helpers ----------------
const char* wmoText(int c) {
  if (c == 0) return "Klar";
  if (c == 1) return "Meist klar";
  if (c == 2) return "Teils wolkig";
  if (c == 3) return "Bedeckt";
  if (c == 45 || c == 48) return "Nebel";
  if (c >= 51 && c <= 57) return "Nieselregen";
  if (c >= 61 && c <= 65) return "Regen";
  if (c == 66 || c == 67) return "Eisregen";
  if (c >= 71 && c <= 77) return "Schnee";
  if (c >= 80 && c <= 82) return "Regenschauer";
  if (c == 85 || c == 86) return "Schneeschauer";
  if (c >= 95) return "Gewitter";
  return "Unbekannt";
}

const char* resetReasonText() {
  switch (esp_reset_reason()) {
    case ESP_RST_POWERON:  return "Eingeschaltet";
    case ESP_RST_SW:       return "Software-Neustart";
    case ESP_RST_PANIC:    return "Absturz";
    case ESP_RST_INT_WDT:  return "Interrupt-Watchdog";
    case ESP_RST_TASK_WDT: return "Task-Watchdog";
    case ESP_RST_WDT:      return "Watchdog";
    case ESP_RST_BROWNOUT: return "Unterspannung (Brownout)";
    case ESP_RST_EXT:      return "Reset-Taste";
    default:               return "Sonstiges";
  }
}

String esc(const String& s) {
  String o;
  for (char c : s) {
    if (c == '<') o += "&lt;";
    else if (c == '>') o += "&gt;";
    else if (c == '"') o += "&quot;";
    else if (c == '&') o += "&amp;";
    else o += c;
  }
  return o;
}

// Largest built-in font (4, then 2) in which the text fits into maxW pixels.
int fitFont(const String& s, int maxW) {
  if (textW(s, 4) <= maxW) return 4;
  if (textW(s, 2) <= maxW) return 2;
  return 1;
}

// ---------------- icons ----------------
void drawSun(int cx, int cy, int r) {
  tft.fillCircle(cx, cy, r / 2, C_SUN);
  float w = max(2, r / 9);
  for (int i = 0; i < 8; i++) {
    float a = i * PI / 4;
    tft.drawWideLine(cx + cos(a) * r * 0.70f, cy + sin(a) * r * 0.70f,
                     cx + cos(a) * r * 0.95f, cy + sin(a) * r * 0.95f, w, C_SUN, C_BG);
  }
}

void drawMoon(int cx, int cy, int r) {
  tft.fillCircle(cx, cy, r / 2, C_CLOUD);
  tft.fillCircle(cx + r / 4, cy - r / 5, r / 2 - 1, C_BG);
}

void drawCloud(int cx, int cy, int r, uint16_t col) {
  tft.fillCircle(cx - r * 0.38f, cy + r * 0.08f, r * 0.30f, col);
  tft.fillCircle(cx + r * 0.02f, cy - r * 0.12f, r * 0.42f, col);
  tft.fillCircle(cx + r * 0.42f, cy + r * 0.10f, r * 0.30f, col);
  tft.fillRoundRect(cx - r * 0.68f, cy + r * 0.08f, r * 1.40f, r * 0.32f, r * 0.15f, col);
}

void drawIcon(int cx, int cy, int r, int code, bool day) {
  tft.fillRect(cx - r, cy - r, 2 * r + 1, 2 * r + 1, C_BG);

  if (code == 0) { day ? drawSun(cx, cy, r) : drawMoon(cx, cy, r); return; }

  if (code == 1 || code == 2) {
    int x = cx - r * 0.3f, y = cy - r * 0.3f, rr = r * 0.7f;
    day ? drawSun(x, y, rr) : drawMoon(x, y, rr);
    drawCloud(cx + r * 0.1f, cy + r * 0.15f, r * 0.8f, C_CLOUD);
    return;
  }

  if (code == 3) { drawCloud(cx, cy, r, C_CLOUD); return; }

  if (code == 45 || code == 48) {
    for (int i = 0; i < 4; i++)
      tft.fillRoundRect(cx - r * 0.8f + (i % 2) * r * 0.15f, cy - r * 0.45f + i * r * 0.3f,
                        r * 1.45f, max(2, r / 8), max(1, r / 16), C_CLOUD);
    return;
  }

  bool storm = code >= 95;
  bool snow  = (code >= 71 && code <= 77) || code == 85 || code == 86;
  drawCloud(cx, cy - r * 0.25f, r * 0.9f, storm ? C_DARKCLOUD : C_CLOUD);
  int top = cy + r * 0.25f;

  if (storm) {
    tft.fillTriangle(cx + r * 0.10f, top - r * 0.05f, cx - r * 0.25f, top + r * 0.35f,
                     cx + r * 0.02f, top + r * 0.35f, C_SUN);
    tft.fillTriangle(cx - r * 0.05f, top + r * 0.30f, cx + r * 0.22f, top + r * 0.30f,
                     cx - r * 0.12f, top + r * 0.72f, C_SUN);
  } else if (snow) {
    for (int i = -1; i <= 1; i++)
      tft.fillCircle(cx + i * r * 0.4f, top + r * 0.15f + (i == 0 ? 0 : r * 0.25f),
                     max(2, r / 10), C_WHITE);
  } else {
    float w = max(2, r / 10);
    for (int i = -1; i <= 1; i++) {
      float x = cx + i * r * 0.4f;
      tft.drawWideLine(x + r * 0.1f, top, x - r * 0.1f, top + r * 0.45f, w, C_RAIN, C_BG);
    }
  }
}

void drawDegree(int x, int y, int r, uint16_t col) {
  tft.drawCircle(x, y, r, col);
  if (r > 2) tft.drawCircle(x, y, r - 1, col);
}

// ---------------- screen layout (480 x 320) ----------------
// Header      y   0 -  30  date left, room / city right (font 4)
// Clock       y  34 - 130  HH:MM (7-segment font, double size) + seconds
// Bin strip   y 134 - 160
// Current     y 162 - 250
// Line        y 252
// Forecast    y 254 - 320
const int HDR_Y   = 4;
const int HDR_SPLIT = 206;      // the room line starts right of this x
const int CLK_Y   = 34;
const int STRIP_Y = 134, STRIP_H = 26;
const int CUR_Y   = 162, CUR_H = 88;
const int FC_LINE = 252, FC_Y = 254;

// ---------------- screen sections ----------------
void drawIndoorLine();

void drawHeader(const tm& t) {
  if (sleeping) return;
  static const char* WT[]  = {"So", "Mo", "Di", "Mi", "Do", "Fr", "Sa"};
  static const char* MON[] = {"Jan", "Feb", "Mrz", "Apr", "Mai", "Jun", "Jul", "Aug", "Sep", "Okt", "Nov", "Dez"};
  char buf[32];
  snprintf(buf, sizeof buf, "%s %d. %s %d", WT[t.tm_wday], t.tm_mday, MON[t.tm_mon], t.tm_year + 1900);
  tft.setTextDatum(TL_DATUM);
  tft.setTextColor(C_DIM, C_BG);
  tft.setTextPadding(HDR_SPLIT - 10);
  drawText(buf, 8, HDR_Y, 4);
  tft.setTextPadding(0);

  tft.fillRect(HDR_SPLIT, 0, SCR_W - HDR_SPLIT, 31, C_BG);
  if (cfg.inUrl.length() || cfg.sbOn) { drawIndoorLine(); return; }

  String right = screenText(cfg.city);
  if (wx.valid) { right += "  akt. "; right += wx.updated; }
  tft.setTextDatum(TR_DATUM);
  tft.setTextColor(WiFi.status() == WL_CONNECTED ? C_DIM : rgb(255, 70, 70), C_BG);
  drawText(right, RIGHT_X, HDR_Y, fitFont(right, RIGHT_X - HDR_SPLIT));
}

// Top-right of the screen, e.g. "Wohnz. 21.6°C  45%  1024 hPa ▲" or "Buero 17.8°C  62%".
// With both rooms set up, the line switches between them every few seconds.
int hdrRoom = 0;   // index into the list of rooms shown (ESP_weather, thermometer 1, thermometer 2)

void drawRoomLine(String name, bool fresh, float temp, float hum, bool hasP, float sea, bool hasChange, float change) {
  const int F = 4;
  tft.setTextDatum(TL_DATUM);
  name = screenText(name);
  if (name.isEmpty()) name = "Innen";
  if (!fresh) {
    String s = name + " --";
    tft.setTextColor(C_DIM, C_BG);
    drawText(s, RIGHT_X - textW(s, F), HDR_Y, F);
    return;
  }
  char t[12], rest[24];
  snprintf(t, sizeof t, "%.1f", temp);
  int arrowW = (hasP && hasChange) ? 18 : 0;
  auto restText = [&](int level) {   // 0 full, 1 without "hPa", 2 without pressure
    if (hasP && level == 0)      snprintf(rest, sizeof rest, "  %d%%  %d hPa", (int)lroundf(hum), (int)lroundf(sea));
    else if (hasP && level == 1) snprintf(rest, sizeof rest, "  %d%%  %d", (int)lroundf(hum), (int)lroundf(sea));
    else                         snprintf(rest, sizeof rest, "  %d%%", (int)lroundf(hum));
  };
  auto width = [&](const String& label) {
    return textW(label + " ", F) + textW(t, F) + 9 + textW("C", F) + textW(rest, F) + arrowW;
  };
  const int MAXW = RIGHT_X - HDR_SPLIT - 4;
  String label = name;
  restText(0);
  if (width(label) > MAXW) restText(1);
  while (width(label) > MAXW && label.length() > 4) {          // shorten the room name: "Wohnzimmer" -> "Wohnz."
    String base = label.endsWith(".") ? label.substring(0, label.length() - 2) : label.substring(0, label.length() - 1);
    label = base + ".";
  }
  if (width(label) > MAXW) { restText(2); arrowW = 0; }

  int x = RIGHT_X - width(label);
  tft.setTextColor(C_DIM, C_BG);
  drawText(label + " ", x, HDR_Y, F);     x += textW(label + " ", F);
  tft.setTextColor(C_TEXT, C_BG);
  drawText(t, x, HDR_Y, F);               x += textW(t, F);
  drawDegree(x + 4, HDR_Y + 5, 3, C_TEXT);      x += 9;
  drawText("C", x, HDR_Y, F);             x += textW("C", F);
  drawText(rest, x, HDR_Y, F);            x += textW(rest, F);
  if (arrowW) {
    int cx = x + 10, cy = HDR_Y + 11;
    if (change > 0.5f)       tft.fillTriangle(cx - 6, cy + 4, cx + 6, cy + 4, cx, cy - 6, C_ACCENT);   // rising
    else if (change < -0.5f) tft.fillTriangle(cx - 6, cy - 4, cx + 6, cy - 4, cx, cy + 6, C_COLD);     // falling
    else                     tft.fillTriangle(cx - 4, cy - 6, cx - 4, cy + 6, cx + 6, cy, C_DIM);      // steady
  }
}

// Rooms shown at the top: 0 = ESP_weather, 1 = thermometer 1, 2 = thermometer 2
int roomList(int* out) {
  int n = 0;
  if (cfg.inUrl.length()) out[n++] = 0;
  if (btSlotShown(0)) out[n++] = 1;
  if (btSlotShown(1)) out[n++] = 2;
  return n;
}

void drawIndoorLine() {
  if (sleeping) return;
  int rooms[3], n = roomList(rooms);
  tft.fillRect(HDR_SPLIT, 0, SCR_W - HDR_SPLIT, 31, C_BG);
  if (!n) return;
  int room = rooms[hdrRoom % n];
  if (room == 0) drawRoomLine(cfg.inName, indoorFresh(), in.temp, in.hum, true, in.sea, in.hasChange, in.change);
  else {
    int k = room - 1;
    drawRoomLine(k == 0 ? cfg.sbName : cfg.bt2Name, btFresh(k), bt[k].temp, bt[k].hum, false, 0, false, 0);
  }
}

// HH:MM in the 7-segment font at double size, seconds in font 6.
// Fonts drawn at double size don't paint their own background, so the area is cleared first.
void drawClock(const tm& t, bool full) {
  char hm[6], ss[3];
  strftime(hm, sizeof hm, "%H:%M", &t);
  strftime(ss, sizeof ss, "%S", &t);

  tft.setTextSize(2);
  int wHM = textW("88:88", 7);
  tft.setTextSize(1);
  int wS  = textW("88", 6);
  int x0  = (SCR_W - (wHM + 14 + wS)) / 2;

  tft.setTextDatum(TL_DATUM);
  if (full) {
    tft.fillRect(x0, CLK_Y, wHM, 96, C_BG);
    tft.setTextSize(2);
    tft.setTextColor(C_TEXT);
    drawText(hm, x0, CLK_Y, 7);
    tft.setTextSize(1);
  }
  tft.setTextColor(C_ACCENT, C_BG);
  tft.setTextPadding(wS);
  drawText(ss, x0 + wHM + 14, CLK_Y + 46, 6);
  tft.setTextPadding(0);
}

void drawCurrent() {
  if (page != PAGE_WEATHER || sleeping) return;
  tft.fillRect(0, CUR_Y, SCR_W, CUR_H, C_BG);
  if (!wx.valid) {
    tft.setTextDatum(MC_DATUM);
    tft.setTextColor(C_DIM, C_BG);
    if (apMode) {
      drawText("WLAN einrichten:", SCR_W / 2, CUR_Y + 14, 4);
      drawText(String("Netz ") + AP_NAME, SCR_W / 2, CUR_Y + 44, 4);
      drawText("dann http://192.168.4.1/settings", SCR_W / 2, CUR_Y + 72, 4);
    } else {
      drawText("Lade Wetter...", SCR_W / 2, CUR_Y + 44, 4);
    }
    return;
  }

  drawIcon(60, CUR_Y + 44, 40, wx.code, wx.isDay);

  char buf[24];
  int t = lroundf(wx.temp);
  snprintf(buf, sizeof buf, "%d", t);
  tft.setTextDatum(TL_DATUM);
  tft.setTextColor(t <= 0 ? C_COLD : C_TEXT, C_BG);
  drawText(buf, 120, CUR_Y + 2, 6);
  int w = textW(buf, 6);
  drawDegree(120 + w + 10, CUR_Y + 10, 6, t <= 0 ? C_COLD : C_TEXT);
  drawText("C", 120 + w + 19, CUR_Y + 4, 4);

  tft.setTextColor(C_TEXT, C_BG);
  drawText(wmoText(wx.code), 120, CUR_Y + 56, 4);

  const int x = 300;
  tft.setTextColor(C_DIM, C_BG);
  snprintf(buf, sizeof buf, "Gefühlt %d", (int)lroundf(wx.feels));
  drawText(buf, x, CUR_Y + 2, 4);
  drawDegree(x + textW(buf, 4) + 5, CUR_Y + 8, 3, C_DIM);
  snprintf(buf, sizeof buf, "Feuchte %d%%", wx.humidity);
  drawText(buf, x, CUR_Y + 30, 4);
  snprintf(buf, sizeof buf, "Wind %d km/h", (int)lroundf(wx.wind));
  drawText(buf, x, CUR_Y + 58, 4);
}

void drawForecast(const tm& now) {
  if (page != PAGE_WEATHER || sleeping) return;
  tft.fillRect(0, FC_Y, SCR_W, SCR_H - FC_Y, C_BG);
  if (!wx.valid) return;
  static const char* DAYS[] = {"So", "Mo", "Di", "Mi", "Do", "Fr", "Sa"};

  for (int i = 0; i < 4; i++) {
    int cx = 60 + i * 120;
    tft.setTextDatum(TC_DATUM);
    tft.setTextColor(i == 0 ? C_ACCENT : C_DIM, C_BG);
    drawText(i == 0 ? "Heute" : DAYS[(now.tm_wday + i) % 7], cx, FC_Y + 1, 2);

    drawIcon(cx - 30, FC_Y + 42, 20, wx.dCode[i], true);

    char b[8];
    tft.setTextDatum(TL_DATUM);
    snprintf(b, sizeof b, "%d", (int)lroundf(wx.dMax[i]));
    tft.setTextColor(C_TEXT, C_BG);
    drawText(b, cx + 2, FC_Y + 18, 4);
    drawDegree(cx + 2 + textW(b, 4) + 4, FC_Y + 24, 3, C_TEXT);

    snprintf(b, sizeof b, "%d", (int)lroundf(wx.dMin[i]));
    tft.setTextColor(C_COLD, C_BG);
    drawText(b, cx + 2, FC_Y + 40, 4);
    drawDegree(cx + 2 + textW(b, 4) + 4, FC_Y + 46, 3, C_COLD);
  }
}

uint16_t bannerColor() { return rgb(196, 40, 40); }

// Weather screen: red strip between clock and current weather when a bin is due soon.
void drawWeatherStrip(const tm* t) {
  if (page != PAGE_WEATHER || sleeping) return;
  String r = t ? binReminder(dayNumber(*t)) : String();
  String w = (t && !r.length()) ? dataWarning(dayNumber(*t)) : String();
  tft.fillRect(0, STRIP_Y, SCR_W, STRIP_H, r.length() ? bannerColor() : w.length() ? C_ACCENT : C_BG);
  if (r.length()) {
    String s = "Rausstellen: " + r;
    tft.setTextDatum(MC_DATUM);
    tft.setTextColor(C_WHITE, bannerColor());
    drawText(s, SCR_W / 2, STRIP_Y + STRIP_H / 2, fitFont(s, SCR_W - 16));
  } else if (w.length()) {                 // built-in data runs out soon
    tft.setTextDatum(MC_DATUM);
    tft.setTextColor(C_BG, C_ACCENT);
    drawText(w, SCR_W / 2, STRIP_Y + STRIP_H / 2, fitFont(w, SCR_W - 16));
  } else {
    tft.drawFastHLine(8, STRIP_Y + STRIP_H / 2, SCR_W - 16, C_LINE);
  }
}

void drawFrame() {
  tft.fillScreen(C_BG);
  tft.drawFastHLine(8, FC_LINE, SCR_W - 16, C_LINE);
  struct tm t;
  bool ht = getLocalTime(&t, 0);
  drawWeatherStrip(ht ? &t : nullptr);
}

// Title row for the extra screens, returns the y where the content starts.
int drawPageTitle(const tm& t, const char* title, bool busBadge) {
  tft.fillRect(0, 32, SCR_W, SCR_H - 32, C_BG);
  tft.setTextDatum(TL_DATUM);
  int x = 8;
  if (busBadge) {
    uint16_t blue = rgb(40, 120, 220);
    tft.fillRoundRect(8, 38, 70, 32, 7, blue);
    tft.setTextDatum(MC_DATUM);
    tft.setTextColor(C_WHITE, blue);
    drawText("711", 43, 54, 4);
    tft.setTextDatum(TL_DATUM);
    x = 90;
  }
  tft.setTextColor(C_TEXT, C_BG);
  drawText(title, x, 42, 4);
  char hm[6];
  strftime(hm, sizeof hm, "%H:%M", &t);
  tft.setTextDatum(TR_DATUM);
  tft.setTextColor(C_ACCENT, C_BG);
  drawText(hm, RIGHT_X, 42, 4);

  int y = 78;
  String r = binReminder(dayNumber(t));
  if (r.length()) {
    String s = "Rausstellen: " + r;
    tft.fillRoundRect(4, y, SCR_W - 8, 30, 8, bannerColor());
    tft.setTextDatum(MC_DATUM);
    tft.setTextColor(C_WHITE, bannerColor());
    drawText(s, SCR_W / 2, y + 15, fitFont(s, SCR_W - 24));
    y += 36;
  } else {
    y += 6;
  }
  return y;
}

void drawDataWarningLine(const tm& t);

void drawBinsPage(const tm& t) {
  int y = drawPageTitle(t, "Müll Riederhof", false);
  long today = dayNumber(t);
  const uint16_t dot[3] = {rgb(85, 89, 95), rgb(217, 58, 58), rgb(242, 197, 0)};
  for (int i = 0; i < 3; i++) {
    int by, bm, bd;
    int d = nextBin(i, today, by, bm, bd);
    tft.fillCircle(26, y + 28, 14, dot[i]);
    tft.drawCircle(26, y + 28, 14, C_DIM);

    tft.setTextDatum(TL_DATUM);
    tft.setTextColor(C_TEXT, C_BG);
    drawText(BINS[i].tftName, 52, y + 4, 4);

    char date[24], rel[20];
    if (d < 0) {
      strcpy(date, "keine Termine");
      strcpy(rel, "neue eintragen");
    } else {
      snprintf(date, sizeof date, "%s %d.%d.%d", WD_SHORT[weekdayOf(dayNumber(by, bm, bd))], bd, bm, by);
      if (d == 0)      strcpy(rel, "heute");
      else if (d == 1) strcpy(rel, "morgen");
      else if (d == 2) strcpy(rel, "übermorgen");
      else             snprintf(rel, sizeof rel, "in %d Tagen", d);
    }
    tft.setTextColor(C_DIM, C_BG);
    drawText(date, 52, y + 32, 4);
    bool soon = d >= 0 && d <= REMINDER_DAYS;
    int rw = textW(rel, 4);
    if (soon) {                       // red pill for "morgen" / "übermorgen"
      tft.fillRoundRect(RIGHT_X - rw - 20, y + 12, rw + 20, 32, 16, bannerColor());
      tft.setTextDatum(MC_DATUM);
      tft.setTextColor(C_WHITE, bannerColor());
      drawText(rel, RIGHT_X - (rw + 20) / 2, y + 28, 4);
    } else {
      tft.setTextDatum(TR_DATUM);
      tft.setTextColor(C_DIM, C_BG);
      drawText(rel, RIGHT_X, y + 16, 4);
    }
    y += 64;
  }
  if (y <= SCR_H - 22) drawDataWarningLine(t);
}

// One direction of the bus page: label, then the next 3 departures.
void drawBusBlock(const tm& t, bool toCity, int y) {
  char label[48];
  snprintf(label, sizeof label, "%s  >  %s", toCity ? BUS_STOP_HOME : BUS_STOP_CITY, toCity ? BUS_STOP_CITY : BUS_STOP_HOME);
  tft.setTextDatum(TL_DATUM);
  tft.setTextColor(C_DIM, C_BG);
  drawText(label, 8, y, 2);

  uint16_t dep[3];
  int n = busNext(toCity, t, dep, 3);
  int now = t.tm_hour * 60 + t.tm_min;
  if (n == 0) {
    tft.setTextColor(C_TEXT, C_BG);
    drawText("Heute keine Fahrt mehr", 8, y + 24, 4);
    int f = busFirstTomorrow(toCity, t);
    if (f >= 0) {
      char b[32];
      snprintf(b, sizeof b, "Morgen ab %02d:%02d", f / 60, f % 60);
      tft.setTextColor(C_DIM, C_BG);
      drawText(b, 8, y + 56, 4);
    }
    return;
  }
  int x = 8;
  for (int i = 0; i < n; i++) {
    int m = dep[i] & 0x7FFF;
    char b[8];
    snprintf(b, sizeof b, "%02d:%02d", m / 60, m % 60);
    tft.setTextColor(i == 0 ? C_ACCENT : C_TEXT, C_BG);
    drawText(b, x, y + 18, 6);
    x += textW(b, 6) + 4;
    if (dep[i] & VIA_S7) {               // small "S7" tag: change to the train
      tft.setTextColor(C_DIM, C_BG);
      drawText("S7", x, y + 46, 2);
      x += textW("S7", 2);
    }
    x += 28;
  }
  int mins = (dep[0] & 0x7FFF) - now;
  char b[40];
  if (dep[0] & VIA_S7) {                 // explain the change once, for the next departure
    int m = dep[0] & 0x7FFF;
    snprintf(b, sizeof b, "in %d min, %02d:%02d mit Umstieg S7", m - now, m / 60, m % 60);
  }
  else if (mins == 0)  strcpy(b, "fährt jetzt");
  else if (mins <= 90) snprintf(b, sizeof b, "nächster in %d min", mins);
  else                 snprintf(b, sizeof b, "nächster in %d h %d min", mins / 60, mins % 60);
  tft.setTextColor(mins <= 10 ? C_ACCENT : C_DIM, C_BG);
  drawText(b, 8, y + 66, 4);
}

// Bottom-left line on the bin and bus screens while the built-in data runs out.
void drawDataWarningLine(const tm& t) {
  String w = dataWarning(dayNumber(t));
  if (!w.length()) return;
  tft.setTextDatum(BL_DATUM);
  tft.setTextColor(C_ACCENT, C_BG);
  drawText(w, 8, SCR_H - 2, fitFont(w, 280) == 4 ? 2 : fitFont(w, 280));
}

void drawBusPage(const tm& t) {
  static const char* TYPE[] = {"Schultag", "Samstag", "Sonn-/Feiertag", "Werktag schulfrei"};
  int y = drawPageTitle(t, "Bus", true);
  drawBusBlock(t, true, y);
  drawBusBlock(t, false, y + 98);
  tft.setTextDatum(BR_DATUM);
  tft.setTextColor(C_DIM, C_BG);
  String foot = String("Fahrplan: ") + TYPE[dayType(dayNumber(t))];
  if (BUS_EXAMPLE) foot += "  (BEISPIELZEITEN)";
  drawText(foot, RIGHT_X, SCR_H - 2, 2);
  drawDataWarningLine(t);
}

// Grid of the month calendar, shared by drawing and by the tap on a day.
const int CAL_X0 = 4, CAL_CW = 40, CAL_TOP = 92;
CalLayout calLayout(const tm& t) {
  CalLayout L;
  int y = t.tm_year + 1900, mo = t.tm_mon + 1;
  L.first = dayNumber(y, mo, 1);
  L.lead  = (weekdayOf(L.first) + 6) % 7;                // Monday = 0
  L.days  = (int)(dayNumber(mo == 12 ? y + 1 : y, mo == 12 ? 1 : mo + 1, 1) - L.first);
  L.rows  = (L.lead + L.days + 6) / 7;
  L.ch    = L.rows > 5 ? 37 : 42;
  return L;
}

// Right side of the calendar screen when a day is tapped: everything on that day.
void drawCalDetail(const tm& t, int day, int px) {
  static const char* MONTHS[] = {"Jänner", "Februar", "März", "April", "Mai", "Juni", "Juli",
                                 "August", "September", "Oktober", "November", "Dezember"};
  static const char* WDAY[] = {"SONNTAG", "MONTAG", "DIENSTAG", "MITTWOCH", "DONNERSTAG", "FREITAG", "SAMSTAG"};
  int y = t.tm_year + 1900, mo = t.tm_mon + 1;
  long today = dayNumber(t), dn = dayNumber(y, mo, day);
  int wd = weekdayOf(dn), dd = (int)(dn - today);
  uint16_t red = rgb(255, 95, 95);
  const uint16_t dotCol[3] = {rgb(165, 168, 175), rgb(230, 60, 60), rgb(250, 205, 0)};
  const int rx = (px + SCR_W) / 2;
  tft.fillRoundRect(px - 2, 34, SCR_W - px, SCR_H - 38, 8, C_LINE);
  tft.setTextDatum(TC_DATUM);
  tft.setTextColor(C_TEXT, C_LINE);
  drawText(WDAY[wd], rx, 40, 4);
  tft.setTextColor(dd == 0 ? C_ACCENT : C_TEXT, C_LINE);
  drawText(String(day), rx, 68, 8);
  tft.setTextColor(C_DIM, C_LINE);
  drawText(MONTHS[t.tm_mon], rx, 146, 4);
  char rel[24];
  if (dd == 0)       strcpy(rel, "heute");
  else if (dd == 1)  strcpy(rel, "morgen");
  else if (dd == 2)  strcpy(rel, "übermorgen");
  else if (dd == -1) strcpy(rel, "gestern");
  else if (dd > 0)   snprintf(rel, sizeof rel, "in %d Tagen", dd);
  else               snprintf(rel, sizeof rel, "vor %d Tagen", -dd);
  drawText(rel, rx, 174, 2);

  int ey = 198, items = 0;
  auto item = [&](const char* text, uint16_t col, int dot) {
    if (items >= 4) return;
    int nx = px + 6;
    if (dot >= 0) { tft.fillCircle(px + 12, ey + 12, 6, dotCol[dot]); nx = px + 24; }
    int font = fitFont(text, SCR_W - 8 - nx);
    tft.setTextDatum(TL_DATUM);
    tft.setTextColor(col, C_LINE);
    drawText(text, nx, ey + (font == 4 ? 0 : font == 2 ? 4 : 8), font);
    ey += 28; items++;
  };
  for (int b = 0; b < 3; b++) if (binOnDay(b, dn)) item(BINS[b].tftName, C_TEXT, b);
  const char* h = holidayName(y, mo, day);
  if (h) item(h, red, -1);
  const char* sp = specialDayName(y, mo, day);
  if (sp) item(sp, C_ACCENT, -1);
  if (wd != 0 && wd != 6 && !h && isSchoolFree(dn)) item("Schulfrei / Ferien", C_DIM, -1);
  if (!items) item(wd == 0 || wd == 6 ? "Wochenende" : "Keine Termine", C_DIM, -1);
}

// Tap on the calendar screen: open / close a day. Returns true if the tap was used.
bool calendarTap(int x, int y) {
  struct tm t;
  if (page != PAGE_CAL || !getLocalTime(&t, 0)) return false;
  CalLayout L = calLayout(t);
  int col = (x - CAL_X0) / CAL_CW, row = (y - (CAL_TOP - 4)) / L.ch;
  int day = 0;
  if (x >= CAL_X0 && col < 7 && y >= CAL_TOP - 4 && row < L.rows) {
    int d = row * 7 + col - L.lead + 1;
    if (d >= 1 && d <= L.days) day = d;
  }
  if (!day && !calSel) return false;
  calSel = (day == calSel) ? 0 : day;                     // same day again or outside the grid = close
  nextPageAt = millis() + MANUAL_HOLD_MS;
  needRedraw = true;
  return true;
}

// Month calendar (left) + today and the next events (right), like a desk e-paper calendar.
// Holidays and Sundays in red, school holidays shaded, coloured dots for bin collections.
void drawCalendarPage(const tm& t) {
  static const char* MONTHS[] = {"Jänner", "Februar", "März", "April", "Mai", "Juni", "Juli",
                                 "August", "September", "Oktober", "November", "Dezember"};
  static const char* WDAY[] = {"SONNTAG", "MONTAG", "DIENSTAG", "MITTWOCH", "DONNERSTAG", "FREITAG", "SAMSTAG"};
  static const char* WD[] = {"Mo", "Di", "Mi", "Do", "Fr", "Sa", "So"};
  tft.fillRect(0, 32, SCR_W, SCR_H - 32, C_BG);
  int y = t.tm_year + 1900, mo = t.tm_mon + 1;
  long today = dayNumber(t);
  uint16_t red = rgb(255, 95, 95);
  const uint16_t dotCol[3] = {rgb(165, 168, 175), rgb(230, 60, 60), rgb(250, 205, 0)};

  // ---------- left: month grid ----------
  const int x0 = CAL_X0, cw = CAL_CW, top = CAL_TOP;
  char title[24];
  snprintf(title, sizeof title, "%s %d", MONTHS[t.tm_mon], y);
  tft.setTextDatum(TL_DATUM);
  tft.setTextColor(C_TEXT, C_BG);
  drawText(title, 8, 36, 4);
  tft.drawFastHLine(6, 66, 7 * cw - 2, C_LINE);

  tft.setTextDatum(TC_DATUM);
  for (int c = 0; c < 7; c++) {
    tft.setTextColor(c == 6 ? red : C_DIM, C_BG);
    drawText(WD[c], x0 + c * cw + cw / 2, 70, 2);
  }
  CalLayout L = calLayout(t);
  long first = L.first;
  int lead = L.lead, days = L.days;
  const int ch = L.ch;
  if (calSel > days) calSel = 0;

  for (int d = 1; d <= days; d++) {
    int idx = lead + d - 1, col = idx % 7, row = idx / 7;
    int cx = x0 + col * cw, cy = top + row * ch;
    long dn = first + d - 1;
    bool hol = holidayName(y, mo, d) != nullptr;
    bool special = specialDayName(y, mo, d) != nullptr;
    bool ferien = col < 5 && !hol && isSchoolFree(dn);
    if (ferien) tft.fillRoundRect(cx + 2, cy - 2, cw - 4, ch - 3, 5, C_LINE);
    uint16_t fg = (col == 6 || hol) ? red : special ? C_ACCENT : (col == 5 ? C_DIM : C_TEXT);
    if (dn == today) {                                   // today: filled circle
      tft.fillCircle(cx + cw / 2, cy + 13, 15, C_ACCENT);
      fg = C_BG;
    }
    tft.setTextDatum(MC_DATUM);
    tft.setTextColor(fg);                                // no background: keeps circle and shading clean
    drawText(String(d), cx + cw / 2, cy + 14, 4);

    int n = 0, which[3];
    for (int b = 0; b < 3; b++) if (binOnDay(b, dn)) which[n++] = b;
    for (int i = 0; i < n; i++)
      tft.fillCircle(cx + cw / 2 - (n - 1) * 5 + i * 10, cy + ch - 6, 3, dotCol[which[i]]);
    if (d == calSel) {                                   // tapped day: accent frame
      tft.drawRoundRect(cx + 1, cy - 3, cw - 2, ch - 1, 6, C_ACCENT);
      tft.drawRoundRect(cx + 2, cy - 2, cw - 4, ch - 3, 5, C_ACCENT);
    }
  }

  // ---------- right: today + coming up, or the tapped day ----------
  const int px = 7 * cw + 12;                            // panel left edge
  if (calSel) { drawCalDetail(t, calSel, px); return; }
  tft.drawFastVLine(px - 6, 36, SCR_H - 40, C_LINE);
  const int rx = (px + SCR_W) / 2;
  tft.setTextDatum(TC_DATUM);
  tft.setTextColor(C_TEXT, C_BG);
  drawText(WDAY[t.tm_wday], rx, 38, 4);
  tft.setTextColor(C_ACCENT, C_BG);
  drawText(String(t.tm_mday), rx, 66, 8);
  tft.setTextColor(C_DIM, C_BG);
  drawText(MONTHS[t.tm_mon], rx, 146, 4);
  tft.drawFastHLine(px, 178, SCR_W - px - 4, C_LINE);

  // next 3 events: bin collections, holidays, special days
  int shown = 0, ey = 184;
  for (long dn = today; dn < today + 120 && shown < 3; dn++) {
    time_t secs = (time_t)dn * 86400;
    struct tm u; gmtime_r(&secs, &u);
    int uy = u.tm_year + 1900, um = u.tm_mon + 1, ud = u.tm_mday;
    const char* names[5]; uint16_t cols[5]; int bin[5]; int k = 0;
    for (int b = 0; b < 3; b++) if (binOnDay(b, dn)) { names[k] = BINS[b].tftName; cols[k] = C_TEXT; bin[k++] = b; }
    const char* h = holidayName(uy, um, ud);
    if (h) { names[k] = h; cols[k] = red; bin[k++] = -1; }
    const char* sp = specialDayName(uy, um, ud);
    if (sp) { names[k] = sp; cols[k] = C_ACCENT; bin[k++] = -1; }
    for (int i = 0; i < k && shown < 3; i++, shown++) {
      int dd = (int)(dn - today);
      char when[24];
      if (dd == 0)      strcpy(when, "heute");
      else if (dd == 1) strcpy(when, "morgen");
      else if (dd == 2) strcpy(when, "übermorgen");
      else              snprintf(when, sizeof when, "%s %d.%d.", WD_SHORT[weekdayOf(dn)], ud, um);
      bool urgent = bin[i] >= 0 && dd >= 1 && dd <= REMINDER_DAYS;
      tft.setTextDatum(TL_DATUM);
      if (urgent) {                                      // bin due soon: red label
        int w = textW(when, 2) + 12;
        tft.fillRoundRect(px, ey, w, 18, 9, bannerColor());
        tft.setTextColor(C_WHITE, bannerColor());
        drawText(when, px + 6, ey + 1, 2);
      } else {
        tft.setTextColor(C_DIM, C_BG);
        drawText(when, px, ey + 1, 2);
      }
      int nx = px;
      if (bin[i] >= 0) { tft.fillCircle(px + 6, ey + 31, 5, dotCol[bin[i]]); nx = px + 16; }
      int font = fitFont(names[i], SCR_W - 4 - nx);
      tft.setTextColor(cols[i], C_BG);
      drawText(names[i], nx, ey + (font == 4 ? 18 : font == 2 ? 22 : 26), font);
      ey += 44;
    }
  }
}

void drawHeader(const tm& t);
void bootMessage(const String& msg);
void drawClock(const tm& t, bool full);
void drawCurrent();
void drawForecast(const tm& now);

// ---------------- sleep screen: analog clock (left) + info (right) ----------------
const int SL_CX = 160, SL_CY = 160, SL_R = 138;
const int SL_PX = 334;                                   // info column

void sleepHand(float a, int len, int tail, float w, uint16_t col) {
  float s = sinf(a), c = cosf(a);
  tft.drawWideLine(SL_CX - s * tail, SL_CY + c * tail, SL_CX + s * len, SL_CY - c * len, w, col, C_BG);
}

void drawSleepFace() {
  tft.fillScreen(C_BG);
  uint16_t minor = rgb(70, 80, 122);
  for (int i = 0; i < 60; i++) {
    float a = i * PI / 30, s = sinf(a), c = cosf(a);
    bool big = i % 5 == 0;
    int r0 = SL_R - (big ? 14 : 5);
    tft.drawWideLine(SL_CX + s * r0, SL_CY - c * r0, SL_CX + s * SL_R, SL_CY - c * SL_R,
                     big ? 4 : 1.5f, big ? C_TEXT : minor, C_BG);
  }
  tft.drawFastVLine(SL_PX - 12, 36, 248, C_LINE);
}

// Hands: hour + minute in text colour, ticking amber second hand. Only the old second
// hand is erased each second (hour and minute when the minute changes), then all are
// drawn again on top. The hands stay inside the tick ring, so the ticks never need repair.
void drawSleepHands(const tm& t, bool reset) {
  static float pH, pM, pS;
  static bool have = false;
  if (reset) have = false;
  float aS = t.tm_sec * PI / 30;
  float aM = t.tm_min * PI / 30;                          // minute hand moves once a minute: less redrawing
  float aH = ((t.tm_hour % 12) + t.tm_min / 60.0f) * PI / 6;
  if (have) {
    sleepHand(pS, 120, 26, 6, C_BG);
    if (pM != aM || pH != aH) { sleepHand(pM, 110, 14, 9, C_BG); sleepHand(pH, 72, 12, 12, C_BG); }
  }
  sleepHand(aH, 72, 12, 9, C_TEXT);
  sleepHand(aM, 110, 14, 6, C_TEXT);
  sleepHand(aS, 120, 26, 2.5f, C_ACCENT);
  tft.fillCircle(SL_CX, SL_CY, 6, C_ACCENT);
  pH = aH; pM = aM; pS = aS; have = true;
}

// Right column: weekday, date, indoor, outdoor, next bin collection.
void drawSleepInfo(const tm& t) {
  static const char* WDAY[] = {"SONNTAG", "MONTAG", "DIENSTAG", "MITTWOCH", "DONNERSTAG", "FREITAG", "SAMSTAG"};
  static const char* MONTHS[] = {"Jänner", "Februar", "März", "April", "Mai", "Juni", "Juli",
                                 "August", "September", "Oktober", "November", "Dezember"};
  const int x = SL_PX, w = SCR_W - x - 4;
  tft.fillRect(x, 30, w + 4, SCR_H - 34, C_BG);
  tft.setTextDatum(TL_DATUM);
  tft.setTextColor(C_DIM, C_BG);
  drawText(WDAY[t.tm_wday], x, 40, 2);
  char b[32];
  snprintf(b, sizeof b, "%d. %s", t.tm_mday, MONTHS[t.tm_mon]);
  tft.setTextColor(C_TEXT, C_BG);
  drawText(b, x, 60, fitFont(b, w));
  tft.drawFastHLine(x, 96, w, C_LINE);

  auto temp = [&](float v, int y) {                       // "23.6 °C" in font 4
    char s[12];
    snprintf(s, sizeof s, "%.1f", v);
    tft.setTextColor(C_TEXT, C_BG);
    drawText(s, x, y, 4);
    int tx = x + textW(s, 4);
    drawDegree(tx + 5, y + 5, 3, C_TEXT);
    drawText("C", tx + 10, y, 4);
  };
  int y = 108;
  if (cfg.inUrl.length()) {
    String n = screenText(cfg.inName);
    tft.setTextColor(C_DIM, C_BG);
    drawText(n.length() ? n : String("Innen"), x, y, 2);
    if (indoorFresh()) temp(in.temp, y + 18);
    else { tft.setTextColor(C_DIM, C_BG); drawText("--", x, y + 18, 4); }
    y += 56;
  }
  tft.setTextColor(C_DIM, C_BG);
  drawText("Außen", x, y, 2);
  if (wx.valid) {
    temp(wx.temp, y + 18);
    tft.setTextColor(C_DIM, C_BG);
    drawText(wmoText(wx.code), x, y + 46, 2);
  } else {
    drawText("--", x, y + 18, 4);
  }

  // next bin collection (within 14 days), red when it is due tomorrow / the day after
  long today = dayNumber(t);
  int best = -1, bd = 999, by = 0, bm = 0, bdd = 0;
  for (int i = 0; i < 3; i++) {
    int yy, mm, dd2;
    int d = nextBin(i, today, yy, mm, dd2);
    if (d >= 0 && d < bd) { bd = d; best = i; by = yy; bm = mm; bdd = dd2; }
  }
  if (best >= 0 && bd <= 14) {
    char when[16];
    if (bd == 0)      strcpy(when, "heute");
    else if (bd == 1) strcpy(when, "morgen");
    else              snprintf(when, sizeof when, "%s %d.%d.", WD_SHORT[weekdayOf(dayNumber(by, bm, bdd))], bdd, bm);
    snprintf(b, sizeof b, "%s %s", BINS[best].tftName, when);
    bool soon = bd <= REMINDER_DAYS;
    uint16_t bg = soon ? bannerColor() : C_LINE;
    tft.fillRoundRect(x - 2, 254, w + 4, 30, 15, bg);
    tft.setTextDatum(MC_DATUM);
    tft.setTextColor(soon ? C_WHITE : C_TEXT, bg);
    drawText(b, x + w / 2, 269, fitFont(b, w - 8) == 4 ? 2 : fitFont(b, w - 8));
  }
}

// Full redraw of the current screen.
void drawPage() {
  struct tm t;
  bool ht = getLocalTime(&t, 0);
  if (sleeping) {
    if (!ht) { tft.fillScreen(C_BG); bootMessage("Warte auf Uhrzeit..."); return; }
    drawSleepFace();
    drawSleepHands(t, true);
    drawSleepInfo(t);
    return;
  }
  if (page == PAGE_WEATHER) {
    drawFrame();
    drawCurrent();
    if (ht) { drawHeader(t); drawClock(t, true); drawForecast(t); }
    return;
  }
  tft.fillScreen(C_BG);
  if (!ht) {
    bootMessage("Warte auf Uhrzeit...");
    return;
  }
  drawHeader(t);
  if (page == PAGE_BINS)      drawBinsPage(t);
  else if (page == PAGE_BUS)  drawBusPage(t);
  else                        drawCalendarPage(t);
}

uint32_t pageDwellMs(int p) {
  uint32_t s = (uint32_t)max(cfg.cycleSec, 3) * 1000UL;
  return p == PAGE_WEATHER ? 2 * s : s;      // weather + clock stays twice as long
}

void showPage(int p, bool manual) {
  if (manual) { lastActivity = millis(); sleeping = false; }
  calSel = 0;
  page = ((p % PAGE_COUNT) + PAGE_COUNT) % PAGE_COUNT;
  nextPageAt = millis() + (manual ? MANUAL_HOLD_MS : pageDwellMs(page));
  needRedraw = true;
}

void bootMessage(const String& msg) {
  tft.fillRect(0, SCR_H / 2 - 20, SCR_W, 40, C_BG);
  tft.setTextDatum(MC_DATUM);
  tft.setTextColor(C_TEXT, C_BG);
  drawText(msg, SCR_W / 2, SCR_H / 2, 4);
}

// Progress bar under bootMessage() for the updates. done/total as a fraction 0..1.
void drawProgress(float frac) {
  const int bw = 400, bx = (SCR_W - bw) / 2, by = SCR_H / 2 + 30;
  tft.drawRect(bx - 1, by - 1, bw + 2, 16, C_DIM);
  tft.fillRect(bx, by, (int)(bw * constrain(frac, 0.0f, 1.0f)), 14, C_ACCENT);
}

// ---------------- touch ----------------
void runTouchCalibration();

// Swipe left or up = next screen, right or down = previous screen. A plain tap does nothing.
// Swiping needs screen coordinates, so without a saved calibration the first touch
// starts the calibration (four corner arrows).
// The raw readings are used while the stylus moves (the library's own getTouch() rejects
// readings that change between samples, which is exactly what a swipe does), and only the
// start and end points are converted to screen coordinates with the calibration.
const int SWIPE_MIN_PX = 50;          // horizontal distance that counts as a swipe
const uint16_t SWIPE_Z_MIN = 250;     // lighter pressure is enough while swiping
String lastGesture = "noch keine";    // shown on the settings page (status "Touch")
void serviceTouch() {
  static uint32_t nextPoll = 0, downAt = 0;
  static bool down = false;
  static uint8_t upCount = 0, n = 0;
  static uint16_t ring[4][2];         // last raw samples, the end point is taken a bit before lift-off
  static uint16_t start[2];
  static bool woke = false;           // this touch woke the display: it is not a swipe or tap
  if ((int32_t)(millis() - nextPoll) < 0) return;
  nextPoll = millis() + 15;

  uint16_t z = tft.getTouchRawZ();
  if (!touchCalOk) {
    if (z > TOUCH_Z_MIN) runTouchCalibration();
    return;
  }
  if (z > SWIPE_Z_MIN) {
    uint16_t rx, ry;
    tft.getTouchRaw(&rx, &ry);
    if (!down) {
      down = true; n = 0; downAt = millis();
      if (sleeping) { showPage(PAGE_WEATHER, true); woke = true; }
    }
    lastActivity = millis();
    if (n == 2) { start[0] = rx; start[1] = ry; }      // skip the first, noisy samples
    ring[n % 4][0] = rx; ring[n % 4][1] = ry;
    if (n < 250) n++;
    upCount = 0;
    lastTouchAt = millis();
    return;
  }
  if (!down || ++upCount < 5) return;  // lifted for ~75 ms = gesture finished
  down = false;
  if (woke) { woke = false; lastGesture = "aufgeweckt"; return; }
  if (n < 4) { lastGesture = "zu kurz (" + String(n) + " Messungen)"; return; }
  uint16_t sx = start[0], sy = start[1];
  uint16_t ex = ring[(n - 2) % 4][0], ey = ring[(n - 2) % 4][1];
  tft.convertRawXY(&sx, &sy);
  tft.convertRawXY(&ex, &ey);
  lastTouchX = ex; lastTouchY = ey;
  // Positions just outside the screen come back as negative numbers stored in uint16_t.
  int x0 = (int16_t)sx, y0 = (int16_t)sy, x1 = (int16_t)ex, y1 = (int16_t)ey;
  int dx = x1 - x0, dy = y1 - y0;
  // Any direction works: left or up = next screen, right or down = previous.
  const char* what = "kein Wischen";
  bool horiz = abs(dx) >= abs(dy);
  int d = horiz ? dx : dy;
  if (abs(dx) < 25 && abs(dy) < 25 && millis() - downAt < 800) {      // a tap
    what = calendarTap((x0 + x1) / 2, (y0 + y1) / 2) ? "Tipp: Kalendertag" : "Tipp";
  } else if (abs(d) >= SWIPE_MIN_PX) {
    what = horiz ? (d < 0 ? "nach links: weiter" : "nach rechts: zurück")
                 : (d < 0 ? "nach oben: weiter" : "nach unten: zurück");
    showPage(page + (d < 0 ? 1 : -1), true);
  }
  lastGesture = String(what) + " (von " + String(x0) + "," + String(y0) + " nach " + String(x1) + "," + String(y1) +
                ", " + String(millis() - downAt) + " ms, " + String(n) + " Messungen)";
}

// Tap the four corner arrows with the stylus. Blocks until all four are tapped.
void runTouchCalibration() {
  setBacklight(max(cfg.blDay, 120));
  tft.setRotation(cfg.flip ? 3 : 1);
  tft.fillScreen(C_BG);
  tft.setTextDatum(MC_DATUM);
  // The touch that started this must not count as the first corner: wait until the stylus
  // has been off the screen for half a second.
  tft.setTextColor(C_TEXT, C_BG);
  drawText("Touch einrichten: Stift loslassen", SCR_W / 2, SCR_H / 2, 4);
  uint32_t upSince = millis(), t1 = millis();
  while (millis() - upSince < 500 && millis() - t1 < 10000) {
    if (tft.getTouchRawZ() > 150) upSince = millis();
    delay(20);
  }
  tft.fillScreen(C_BG);
  tft.setTextColor(C_TEXT, C_BG);
  drawText("Touch kalibrieren", SCR_W / 2, SCR_H / 2 - 30, 4);
  tft.setTextColor(C_DIM, C_BG);
  drawText("Mit dem Stift auf die Pfeilspitze in jeder Ecke tippen", SCR_W / 2, SCR_H / 2 + 8, 2);
  tft.calibrateTouch(touchCal, C_ACCENT, C_BG, 24);
  touchCalOk = true;
  saveTouchCal();
  tft.setTouch(touchCal);
  lastActivity = millis();
  tft.fillScreen(C_BG);
  bootMessage("Touch kalibriert - jetzt wischen");
  uint32_t t0 = millis();                                  // wait until the stylus is lifted
  while (tft.getTouchRawZ() > TOUCH_Z_MIN && millis() - t0 < 3000) delay(20);
  delay(1200);
  applyBacklight();
  needRedraw = true;
}

// ---------------- weather ----------------
bool fetchWeather() {
  if (WiFi.status() != WL_CONNECTED) { lastWxError = "WLAN nicht verbunden"; return false; }

  char url[384];
  snprintf(url, sizeof url,
           "https://api.open-meteo.com/v1/forecast?latitude=%.4f&longitude=%.4f"
           "&current=temperature_2m,relative_humidity_2m,apparent_temperature,is_day,"
           "weather_code,wind_speed_10m"
           "&daily=weather_code,temperature_2m_max,temperature_2m_min"
           "&timezone=auto&forecast_days=7",
           cfg.lat, cfg.lon);

  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  if (!http.begin(client, url)) { lastWxError = "HTTP-Start fehlgeschlagen"; return false; }
  http.setTimeout(10000);

  int code = http.GET();
  if (code != HTTP_CODE_OK) {
    lastWxError = "HTTP-Fehler " + String(code);
    Serial.println(lastWxError);
    http.end();
    return false;
  }
  String body = http.getString();
  http.end();

  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, body);
  if (err) {
    lastWxError = String("JSON-Fehler: ") + err.c_str();
    Serial.println(lastWxError);
    return false;
  }

  JsonObject cur = doc["current"];
  wx.temp     = cur["temperature_2m"];
  wx.feels    = cur["apparent_temperature"];
  wx.humidity = cur["relative_humidity_2m"];
  wx.wind     = cur["wind_speed_10m"];
  wx.code     = cur["weather_code"];
  wx.isDay    = cur["is_day"].as<int>() == 1;

  JsonObject d = doc["daily"];
  for (int i = 0; i < FC_DAYS; i++) {
    wx.dCode[i] = d["weather_code"][i];
    wx.dMax[i]  = d["temperature_2m_max"][i];
    wx.dMin[i]  = d["temperature_2m_min"][i];
  }

  struct tm t;
  if (getLocalTime(&t, 0)) strftime(wx.updated, sizeof wx.updated, "%H:%M", &t);
  wx.valid = true;
  lastWxError = "";
  Serial.printf("Weather OK: %.1f C, code %d\n", wx.temp, wx.code);
  return true;
}

// ---------------- indoor station ----------------
bool fetchIndoor() {
  if (!cfg.inUrl.length()) { lastInError = "aus"; return false; }
  if (WiFi.status() != WL_CONNECTED) { lastInError = "WLAN nicht verbunden"; return false; }

  WiFiClient client;
  HTTPClient http;
  http.setConnectTimeout(1500);
  http.setTimeout(1500);
  if (!http.begin(client, cfg.inUrl)) { lastInError = "Adresse ungültig"; return false; }
  int code = http.GET();
  if (code != HTTP_CODE_OK) {
    lastInError = code < 0 ? "nicht erreichbar" : "HTTP-Fehler " + String(code);
    http.end();
    return false;
  }
  String body = http.getString();
  http.end();

  JsonDocument doc;
  if (deserializeJson(doc, body) || !doc["ok"].as<bool>()) { lastInError = "unerwartete Antwort"; return false; }

  in.temp      = doc["temp"]      | NAN;
  in.hum       = doc["humidity"]  | NAN;
  in.press     = doc["pressure"]  | NAN;
  in.sea       = doc["sealevel"]  | NAN;
  in.altEst    = doc["altEst"]    | 0;
  in.altAct    = doc["altActual"] | 0;
  in.hours     = doc["hours"]     | 0.0f;
  in.rssi      = doc["rssi"]      | 0;
  in.trend     = doc["trend"]     | "";
  in.hasChange = !doc["change"].isNull();
  in.change    = doc["change"]    | 0.0f;
  in.at        = millis();
  in.valid     = !isnan(in.temp);
  lastInError  = in.valid ? "" : "keine Temperatur";
  return in.valid;
}

// ---------------- web UI ----------------
void handleApi() {
  JsonDocument j;
  struct tm t;
  char buf[32];
  if (getLocalTime(&t, 0)) { strftime(buf, sizeof buf, "%Y-%m-%d %H:%M:%S", &t); j["time"] = buf; }
  else j["time"] = "nicht synchronisiert";

  unsigned long up = millis() / 1000;
  snprintf(buf, sizeof buf, "%lu T %02lu:%02lu:%02lu", up / 86400, (up / 3600) % 24, (up / 60) % 60, up % 60);
  j["uptime"] = buf;
  j["ip"]     = WiFi.localIP().toString();
  j["rssi"]   = String(WiFi.RSSI()) + " dBm";
  j["heap"]   = String(ESP.getFreeHeap() / 1024) + " KB frei";
  j["reset"]  = resetReasonText();
  j["bl"]     = "GPIO " + String(cfg.blPin) + ", Stufe " + String(curBL) + "/255";
  j["fw"]     = FW_VERSION;
  {
    struct tm tn;
    String w = getLocalTime(&tn, 0) ? dataWarning(dayNumber(tn)) : String();
    j["data"] = w.length() ? w : String("aktuell (Müll bis 30.12.2027, Busfahrplan bis 12.12.2027, Schulferien bis 12.9.2027)");
  }
  if (cfg.sleepMin <= 0) j["sleep"] = "aus";
  else if (sleeping)     j["sleep"] = "Analoguhr wird angezeigt";
  else {
    long left = (long)cfg.sleepMin * 60 - (long)((millis() - lastActivity) / 1000);
    j["sleep"] = "wach, Analoguhr in " + String(left > 0 ? left : 0) + " s";
  }
  {
    String ts = touchCalOk ? String("kalibriert") : String("nicht kalibriert (die erste Berührung startet die Kalibrierung)");
    if (lastTouchAt) {
      ts += ", zuletzt berührt vor " + String((millis() - lastTouchAt) / 1000) + " s";
    }
    ts += ". Letzte Geste: " + lastGesture;
    j["touch"] = ts;
  }
  if (!cfg.inUrl.length()) j["inst"] = "aus";
  else if (indoorFresh())  j["inst"] = "OK, " + String(in.temp, 1) + " °C, vor " + String((millis() - in.at) / 1000) + " s";
  else                     j["inst"] = "keine aktuellen Daten (" + lastInError + ")";
  for (int k = 0; k < 2; k++) {
    String st;
    if (!btSlotOn(k))   st = "aus";
    else if (btFresh(k)) st = String("OK, ") + btModel(bt[k].type) + " " + String(bt[k].mac) + ", " + String(bt[k].temp, 1) +
                              " °C" + (bt[k].batt >= 0 ? ", Batterie " + String(bt[k].batt) + " %" : String()) +
                              ", Signal " + String(bt[k].rssi) + " dBm, vor " + String((millis() - bt[k].at) / 1000) + " s";
    else if (bt[k].valid) st = "seit über 5 Minuten keine Werte";
    else st = btWant[k][0] ? "wartet auf " + String(btWant[k]) : String("sucht …");
    if (btSlotOn(k) && !btFresh(k) && btWant[k][0])
      st += bt[k].pktAt ? " (letztes Paket vor " + String((millis() - bt[k].pktAt) / 1000) + " s)" : String(" (noch kein Paket gehört)");
    j[k == 0 ? "sbst" : "bt2st"] = st;
  }
  j["blest"] = !cfg.sbOn ? String("aus") :
               String(bleScan && bleScan->isScanning() ? (bleActivePhase ? "Suche läuft (aktiv)" : "Suche läuft (passiv)") : "Suche startet …") +
               ", " + String(blePktsMin) + " Pakete in der letzten Minute";
  j["net"]    = apMode ? String("Einrichtungsnetz ") + AP_NAME + " offen" : "WLAN " + WiFi.SSID();

  if (wx.valid) {
    j["wx"]   = lastWxError.length() ? "zuletzt " + String(wx.updated) + " (letzter Versuch: " + lastWxError + ")"
                                     : "OK, aktualisiert " + String(wx.updated);
    j["temp"] = String(wx.temp, 1) + " °C (gefühlt " + String(wx.feels, 1) + " °C)";
    j["cond"] = String(wmoText(wx.code)) + " (code " + String(wx.code) + ")";
    j["hum"]  = String(wx.humidity) + " %, Wind " + String(wx.wind, 0) + " km/h";
  } else {
    j["wx"] = lastWxError; j["temp"] = "-"; j["cond"] = "-"; j["hum"] = "-";
  }

  String out;
  serializeJson(j, out);
  server.send(200, "application/json", out);
}

// ---------------- household weather page (http://cyd2.local) ----------------
const char HOME_HTML[] PROGMEM = R"rawliteral(<!doctype html>
<html lang="de"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>Wetter</title>
<style>
:root{--bg:#0b1020;--card:#151c33;--fg:#eef1f8;--dim:#93a0bf;--acc:#ffb02e;--cold:#5ab4ff;
--sun:#ffd200;--cloud:#dfe4ee;--dark:#7a849c;--rain:#46a0ff;color-scheme:dark}
@media (prefers-color-scheme:light){:root{--bg:#eef2f8;--card:#ffffff;--fg:#141a2b;--dim:#5b6684;
--acc:#c97300;--cold:#1d74c4;--sun:#f2b300;--cloud:#a7b2c6;--dark:#6b7487;--rain:#2a86e0;color-scheme:light}}
*{box-sizing:border-box}
body{margin:0;background:var(--bg);color:var(--fg);
font-family:system-ui,-apple-system,"Segoe UI",Roboto,sans-serif;
padding:20px max(16px,env(safe-area-inset-right)) 28px max(16px,env(safe-area-inset-left))}
.wrap{max-width:720px;margin:0 auto;display:flex;flex-direction:column;gap:16px}
header{display:flex;justify-content:space-between;align-items:baseline;gap:12px;flex-wrap:wrap;color:var(--dim);font-size:16px}
#city{font-weight:600;color:var(--fg)}
.clock{font-size:clamp(64px,18vw,120px);font-weight:300;letter-spacing:-.03em;line-height:1;font-variant-numeric:tabular-nums}
.clock small{font-size:.3em;color:var(--acc);margin-left:8px;font-weight:500;letter-spacing:0}
.now{background:var(--card);border-radius:16px;padding:20px;display:grid;grid-template-columns:auto 1fr;gap:20px;align-items:center}
.now svg{width:104px;height:104px;display:block}
.temp{font-size:60px;font-weight:600;line-height:1;font-variant-numeric:tabular-nums}
.temp.cold{color:var(--cold)}
.cond{font-size:19px;margin-top:6px}
.facts{display:flex;gap:8px 20px;flex-wrap:wrap;color:var(--dim);margin-top:12px;font-size:15px}
.facts b{color:var(--fg);font-weight:600}
.fc-h{font-size:15px;color:var(--dim);margin:4px 0 -6px}
.rooms{display:flex;flex-direction:column;gap:16px}.rooms:empty{display:none}
.in{background:var(--card);border-radius:16px;padding:16px 20px}
.in h2{font-size:15px;font-weight:600;color:var(--dim);margin:0 0 10px;letter-spacing:.02em}
.in-grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(150px,1fr));gap:14px 20px}
.in .k{color:var(--dim);font-size:13px}
.in .v{font-size:22px;font-weight:600;font-variant-numeric:tabular-nums}
.in .v small{font-size:14px;font-weight:400;color:var(--dim)}
.in .big{font-size:34px}
.up{color:var(--acc)}.down{color:var(--cold)}
.in .foot{color:var(--dim);font-size:13px;margin-top:12px}
.two{display:grid;grid-template-columns:1fr 1fr;gap:16px}
@media (max-width:620px){.two{grid-template-columns:1fr}}
.bin{display:grid;grid-template-columns:18px 1fr auto;align-items:center;gap:4px 10px;padding:7px 0;border-top:1px solid rgba(128,128,128,.15)}
.bin:first-of-type{border-top:0}
.bin .dot{width:14px;height:14px;border-radius:50%;grid-row:span 2;box-shadow:0 0 0 1px rgba(128,128,128,.4)}
.bin b{font-size:17px}.bin .k{grid-column:2}.bin .r{grid-row:1/3;grid-column:3;color:var(--dim);text-align:right}
.bin .r.soon{color:var(--acc);font-weight:600}
.alert{background:#c42828;color:#fff;border-radius:12px;padding:10px 14px;font-weight:600}
.dir{margin:4px 0 12px}.dir .times{font-size:22px;font-weight:600;font-variant-numeric:tabular-nums;display:flex;gap:16px;flex-wrap:wrap}
.dir .times span:first-child{color:var(--acc)}
.ctl{display:flex;gap:8px;align-items:center;flex-wrap:wrap;color:var(--dim);font-size:14px}
.ctl button{background:var(--card);color:var(--fg);border:1px solid rgba(128,128,128,.3);border-radius:8px;padding:6px 12px;font:inherit;cursor:pointer}
.ctl button.on{border-color:var(--acc);color:var(--acc)}
.days{display:grid;grid-template-columns:repeat(7,1fr);gap:8px}
.day{background:var(--card);border-radius:14px;padding:12px 4px;text-align:center;min-width:0}
.day .n{color:var(--dim);font-size:14px}
.day .dt{color:var(--dim);font-size:12px;opacity:.8}
.day.today .n{color:var(--acc);font-weight:600}
.day svg{width:48px;height:48px;margin:6px auto;display:block}
.t{display:flex;justify-content:center;gap:6px;flex-wrap:wrap}
.hi{font-weight:600;font-variant-numeric:tabular-nums}
.lo{color:var(--cold);font-variant-numeric:tabular-nums}
footer{color:var(--dim);font-size:13px;display:flex;justify-content:space-between;flex-wrap:wrap;gap:8px}
footer a{color:var(--dim)}
.msg{color:var(--dim);padding:24px 0;grid-column:1/-1;text-align:center}
@media (max-width:620px){.days{grid-template-columns:1fr;gap:6px}
.day{display:grid;grid-template-columns:4.5em 40px 1fr auto;align-items:center;gap:12px;padding:8px 14px;text-align:left}
.day .dt{display:none}.day svg{width:40px;height:40px;margin:0}
.day .c{color:var(--dim);font-size:14px;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
.t{justify-content:flex-end;gap:10px}}
.day .c{display:none}
@media (max-width:620px){.day .c{display:block}}
@media (max-width:440px){
.now{grid-template-columns:1fr;text-align:center}.now svg{margin:0 auto}.facts{justify-content:center}}
</style></head><body><div class="wrap">
<header><span id="date"></span><span id="city"></span></header>
<div class="clock" id="clock">--:--</div>
<div class="now" id="now"><div class="msg">Wetter wird geladen …</div></div>
<div class="alert" id="alert" hidden></div>
<div id="rooms" class="rooms"></div>
<div class="two"><div class="in" id="bins"></div><div class="in" id="bus"></div></div>
<div class="ctl">Anzeige am Gerät:
<button id="p0" onclick="pg(0)">Wetter</button><button id="p1" onclick="pg(1)">Müll</button><button id="p2" onclick="pg(2)">Bus</button><button id="p3" onclick="pg(3)">Kalender</button>
<button onclick="pg('next')">Weiter ▶</button><span id="cyc"></span></div>
<div class="fc-h">7-Tage-Vorhersage</div>
<div class="days" id="days"></div>
<footer><span id="upd"></span><a href="/settings">Einstellungen</a></footer>
</div>
<script>
const $=id=>document.getElementById(id);
function txt(c){if(c==0)return'Klarer Himmel';if(c==1)return'Überwiegend klar';if(c==2)return'Teilweise bewölkt';if(c==3)return'Bedeckt';
if(c==45||c==48)return'Nebel';if(c>=51&&c<=57)return'Nieselregen';if(c>=61&&c<=65)return'Regen';if(c==66||c==67)return'Gefrierender Regen';
if(c>=71&&c<=77)return'Schnee';if(c>=80&&c<=82)return'Regenschauer';if(c==85||c==86)return'Schneeschauer';if(c>=95)return'Gewitter';return'Unbekannt'}
function sun(x,y,r){let s=`<circle cx="${x}" cy="${y}" r="${r*.5}" fill="var(--sun)"/>`;
for(let i=0;i<8;i++){const a=i*Math.PI/4;s+=`<line x1="${x+Math.cos(a)*r*.7}" y1="${y+Math.sin(a)*r*.7}" x2="${x+Math.cos(a)*r*.95}" y2="${y+Math.sin(a)*r*.95}" stroke="var(--sun)" stroke-width="${Math.max(2,r*.11)}" stroke-linecap="round"/>`}return s}
function moon(x,y,r){return `<circle cx="${x}" cy="${y}" r="${r*.5}" fill="var(--cloud)"/><circle cx="${x+r*.25}" cy="${y-r*.2}" r="${r*.5-1}" fill="var(--card)"/>`}
function cloud(x,y,r,c){return `<g fill="${c}"><circle cx="${x-r*.38}" cy="${y+r*.08}" r="${r*.3}"/><circle cx="${x+r*.02}" cy="${y-r*.12}" r="${r*.42}"/><circle cx="${x+r*.42}" cy="${y+r*.1}" r="${r*.3}"/><rect x="${x-r*.68}" y="${y+r*.08}" width="${r*1.4}" height="${r*.32}" rx="${r*.15}"/></g>`}
function icon(code,day){const x=32,y=32,r=28;let s='';
if(code==0)s=day?sun(x,y,r):moon(x,y,r);
else if(code==1||code==2){s=(day?sun(x-r*.3,y-r*.3,r*.7):moon(x-r*.3,y-r*.3,r*.7))+cloud(x+r*.1,y+r*.15,r*.8,'var(--cloud)')}
else if(code==3)s=cloud(x,y,r,'var(--cloud)');
else if(code==45||code==48){for(let i=0;i<4;i++)s+=`<rect x="${x-r*.8+(i%2)*r*.15}" y="${y-r*.45+i*r*.3}" width="${r*1.45}" height="${r*.12}" rx="${r*.06}" fill="var(--cloud)"/>`}
else{const storm=code>=95,snow=(code>=71&&code<=77)||code==85||code==86;s=cloud(x,y-r*.25,r*.9,storm?'var(--dark)':'var(--cloud)');const t=y+r*.25;
if(storm)s+=`<polygon points="${x+r*.1},${t-r*.05} ${x-r*.25},${t+r*.35} ${x+r*.02},${t+r*.35}" fill="var(--sun)"/><polygon points="${x-r*.05},${t+r*.3} ${x+r*.22},${t+r*.3} ${x-r*.12},${t+r*.72}" fill="var(--sun)"/>`;
else if(snow){for(let i=-1;i<=1;i++)s+=`<circle cx="${x+i*r*.4}" cy="${t+r*.15+(i?r*.25:0)}" r="${r*.1}" fill="var(--fg)"/>`}
else{for(let i=-1;i<=1;i++){const xx=x+i*r*.4;s+=`<line x1="${xx+r*.1}" y1="${t}" x2="${xx-r*.1}" y2="${t+r*.45}" stroke="var(--rain)" stroke-width="${r*.1}" stroke-linecap="round"/>`}}}
return `<svg viewBox="0 0 64 64" aria-hidden="true">${s}</svg>`}
function tick(){const d=new Date();const p=n=>String(n).padStart(2,'0');
$('clock').innerHTML=`${p(d.getHours())}:${p(d.getMinutes())}<small>${p(d.getSeconds())}</small>`;
$('date').textContent=d.toLocaleDateString('de-DE',{weekday:'long',day:'numeric',month:'long',year:'numeric'})}
function render(w){$('city').textContent=w.city||'';renderRooms(w);renderBins(w.bins);renderBus(w.bus);showPg(w.page,w.cycle);
if(!w.valid){$('now').innerHTML='<div class="msg">Warte auf die erste Wetteraktualisierung …</div>';$('days').innerHTML='';return}
const t=Math.round(w.temp);
$('now').innerHTML=icon(w.code,w.isDay)+`<div><div class="temp${t<=0?' cold':''}">${t}&deg;C</div><div class="cond">${txt(w.code)}</div>
<div class="facts"><span>Gefühlt <b>${Math.round(w.feels)}&deg;</b></span><span>Luftfeuchtigkeit <b>${w.hum}%</b></span><span>Wind <b>${Math.round(w.wind)} km/h</b></span></div></div>`;
$('days').innerHTML=w.days.map((d,i)=>{const dt=new Date();dt.setDate(dt.getDate()+i);
const n=i?dt.toLocaleDateString('de-DE',{weekday:'short'}).replace('.',''):'Heute';
return `<div class="day${i?'':' today'}"><div><div class="n">${n}</div><div class="dt">${dt.getDate()}.${dt.getMonth()+1}.</div></div>${icon(d.code,true)}<div class="c">${txt(d.code)}</div><div class="t"><span class="hi">${Math.round(d.max)}&deg;</span><span class="lo">${Math.round(d.min)}&deg;</span></div></div>`}).join('');
$('upd').textContent='Aktualisiert um '+w.updated+' Uhr'}
const TR={'Collecting data...':'Daten werden gesammelt …'};
function f1(v){return (v==null||isNaN(v))?'–':Number(v).toFixed(1).replace('.',',')}
function esc(t){return String(t??'').replace(/[&<>"]/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;'}[c]))}
function dew(t,h){const a=17.62,b=243.12,g=Math.log(h/100)+a*t/(b+t);return b*g/(a-g)}
function absHum(t,h){return 6.112*Math.exp(17.67*t/(t+243.5))*h*2.1674/(273.15+t)}
function item(k,v){return `<div><div class="k">${k}</div>${v}</div>`}
function espCard(o){const title=esc((o.name||'Innen').toUpperCase());
if(!o.fresh||o.temp==null)return `<div class="in"><h2>${title}</h2><div class="k">Innenstation nicht erreichbar. Die Werte erscheinen wieder, sobald sie antwortet.</div></div>`;
let ch;if(o.change==null)ch=`<div class="v"><small>wird gesammelt (${f1(o.hours)} h)</small></div>`;
else{const c=o.change,cls=c>0.5?'up':c<-0.5?'down':'',ar=c>0.5?'▲':c<-0.5?'▼':'▶';
ch=`<div class="v ${cls}">${ar} ${c>0?'+':''}${f1(c)} <small>hPa in ${Math.round(o.hours)||3} h</small></div>`}
const trend=esc(TR[o.trend]||o.trend||'–');
return `<div class="in"><h2>${title}</h2><div class="in-grid">
${item('Temperatur',`<div class="v big">${f1(o.temp)} °C</div>`)}
${item('Luftfeuchtigkeit',`<div class="v">${Math.round(o.hum)} %</div>`)}
${item('Luftdruck (Meereshöhe)',`<div class="v">${f1(o.sea)} <small>hPa</small></div>`)}
${item('Luftdruck an der Station',`<div class="v">${f1(o.press)} <small>hPa</small></div>`)}
${item('Änderung',ch)}
${item('Tendenz',`<div class="v" style="font-size:17px">${trend}</div>`)}
</div><div class="foot">Höhe ${o.altAct} m (aus Luftdruck geschätzt ${o.altEst} m) · Signal ${o.rssi} dBm · vor ${o.age} s</div></div>`}
function btCard(o){const title=esc((o.name||'Thermometer').toUpperCase());
if(!o.fresh||o.temp==null)return `<div class="in"><h2>${title}</h2><div class="k">${o.temp==null?'Suche das Thermometer über Bluetooth …':'Seit über 5 Minuten keine Werte empfangen. Ist das Thermometer in Reichweite und die Batterie voll?'}</div></div>`;
const t=o.temp,h=o.hum,svp=0.6108*Math.exp(17.27*t/(t+237.3)),vpd=svp*(1-h/100);
const batt=o.batt>=0?`${o.batt} %`:'–',low=o.batt>=0&&o.batt<20?' class="down"':'';
return `<div class="in"><h2>${title}</h2><div class="in-grid">
${item('Temperatur',`<div class="v big">${f1(t)} °C</div>`)}
${item('Luftfeuchtigkeit',`<div class="v">${Math.round(h)} %</div>`)}
${item('Taupunkt',`<div class="v">${f1(dew(t,h))} °C</div>`)}
${item('Absolute Feuchte',`<div class="v">${f1(absHum(t,h))} <small>g/m³</small></div>`)}
${item('Dampfdruckdefizit (VPD)',`<div class="v">${(vpd).toFixed(2).replace('.',',')} <small>kPa</small></div>`)}
${item('Batterie',`<div class="v"><span${low}>${batt}</span></div>`)}
</div><div class="foot">${esc(o.model||'Thermometer')} per Bluetooth · Signal ${o.rssi} dBm · vor ${o.age} s</div></div>`}
function renderRooms(w){$('rooms').innerHTML=(w.in?espCard(w.in):'')+(w.bt||[]).map(btCard).join('')}
function rel(d){return d<0?'keine Termine':d==0?'heute':d==1?'morgen':d==2?'übermorgen':'in '+d+' Tagen'}
function renderBins(b){const el=$('bins'),al=$('alert');if(!b){el.innerHTML='';al.hidden=true;return}
el.innerHTML='<h2>MÜLL · RIEDERHOF</h2>'+b.map(x=>`<div class="bin"><span class="dot" style="background:${x.col}"></span><b>${x.name}</b><span class="r${x.days>=0&&x.days<=2?' soon':''}">${rel(x.days)}</span><span class="k">${x.date||'keine weiteren Termine eingetragen'}</span></div>`).join('');
const due=b.filter(x=>x.days>=1&&x.days<=2);al.hidden=!due.length;
al.textContent='Rausstellen: '+due.map(x=>x.name+' '+rel(x.days)).join(', ')}
function hm(m){return String(Math.floor(m/60)).padStart(2,'0')+':'+String(m%60).padStart(2,'0')}
function renderBus(b){const el=$('bus');if(!b){el.innerHTML='';return}
const S7=32768,dir=(from,to,list,tom)=>{let t;if(list.length){const m=(list[0]&32767)-b.now;t=`<div class="times">${list.map(x=>`<span>${hm(x&32767)}${x&S7?'<small style="font-size:12px;opacity:.7"> S7</small>':''}</span>`).join('')}</div><div class="k">${m==0?'fährt jetzt':'nächster in '+(m<90?m+' min':Math.floor(m/60)+' h '+m%60+' min')}${list[0]&S7?' · mit Umstieg in die S7 (Premstätten-Tobelbad)':''}</div>`}
else t=`<div class="k">Heute keine Fahrt mehr${tom>=0?' · morgen ab '+hm(tom):''}</div>`;
return `<div class="dir"><div class="k">${from} → ${to}</div>${t}</div>`};
el.innerHTML='<h2>BUS 711</h2>'+dir(b.home,b.city,b.toCity,b.toCityTomorrow)+dir(b.city,b.home,b.toHome,b.toHomeTomorrow)+`<div class="foot">Fahrplan heute: ${b.type||''}${b.example?' · Beispielzeiten':''}</div>`}
function showPg(p,c){for(let i=0;i<4;i++){const e=$('p'+i);if(e)e.className=i==p?'on':''}$('cyc').textContent=c>0?'· wechselt alle '+c+' s':'· automatischer Wechsel aus'}
async function pg(p){try{const r=await fetch('/page?p='+p);const j=await r.json();showPg(j.page,null);$('cyc').textContent='· bleibt 1 min'}catch(e){}}
async function load(){try{const r=await fetch('/api/weather');render(await r.json())}catch(e){$('upd').textContent='Anzeige nicht erreichbar, neuer Versuch …'}}
tick();setInterval(tick,1000);load();setInterval(load,60000);
</script></body></html>)rawliteral";

void handleHome() {
  server.send_P(200, "text/html; charset=utf-8", HOME_HTML);
}

void handleWeatherApi() {
  JsonDocument j;
  j["city"]  = cfg.city;
  if (cfg.sbOn) {
    JsonArray arr = j["bt"].to<JsonArray>();
    for (int k = 0; k < 2; k++) {
      if (!btSlotShown(k)) continue;
      JsonObject o = arr.add<JsonObject>();
      o["name"]  = k == 0 ? cfg.sbName : cfg.bt2Name;
      o["fresh"] = btFresh(k);
      if (bt[k].valid) {
        o["temp"]  = bt[k].temp;
        o["hum"]   = bt[k].hum;
        o["batt"]  = bt[k].batt;
        o["rssi"]  = bt[k].rssi;
        o["model"] = btModel(bt[k].type);
        o["age"]   = (millis() - bt[k].at) / 1000;
      }
    }
  }
  if (cfg.inUrl.length()) {
    JsonObject o = j["in"].to<JsonObject>();
    o["name"]  = cfg.inName;
    o["fresh"] = indoorFresh();
    if (in.valid) {
      o["temp"]   = in.temp;
      o["hum"]    = in.hum;
      o["press"]  = in.press;
      o["sea"]    = in.sea;
      o["altEst"] = in.altEst;
      o["altAct"] = in.altAct;
      o["hours"]  = in.hours;
      if (in.hasChange) o["change"] = in.change; else o["change"] = nullptr;
      o["trend"]  = in.trend;
      o["rssi"]   = in.rssi;
      o["age"]    = (millis() - in.at) / 1000;
    }
  }
  // screens, bins, bus
  j["page"]  = page;
  j["cycle"] = cfg.cycleSec;
  struct tm t;
  if (getLocalTime(&t, 0)) {
    long today = dayNumber(t);
    JsonArray bins = j["bins"].to<JsonArray>();
    for (int i = 0; i < 3; i++) {
      int by, bm, bd;
      int d = nextBin(i, today, by, bm, bd);
      JsonObject o = bins.add<JsonObject>();
      o["name"] = BINS[i].webName;
      o["col"]  = BIN_WEB_COLOR[i];
      o["days"] = d;
      if (d >= 0) {
        char buf[24];
        snprintf(buf, sizeof buf, "%s %d.%d.%d", WD_SHORT[weekdayOf(dayNumber(by, bm, bd))], bd, bm, by);
        o["date"] = buf;
      }
    }
    JsonObject bus = j["bus"].to<JsonObject>();
    bus["example"] = BUS_EXAMPLE;
    static const char* TYPE_WEB[] = {"Schultag", "Samstag", "Sonn-/Feiertag", "Werktag, schulfrei"};
    bus["type"] = TYPE_WEB[dayType(dayNumber(t))];
    bus["home"] = BUS_STOP_HOME;
    bus["city"] = BUS_STOP_CITY;
    bus["now"]  = t.tm_hour * 60 + t.tm_min;
    for (int dir = 0; dir < 2; dir++) {
      uint16_t dep[4];
      int n = busNext(dir == 0, t, dep, 4);
      JsonArray a = bus[dir == 0 ? "toCity" : "toHome"].to<JsonArray>();
      for (int i = 0; i < n; i++) a.add(dep[i]);
      bus[dir == 0 ? "toCityTomorrow" : "toHomeTomorrow"] = busFirstTomorrow(dir == 0, t);
    }
  }
  j["valid"] = wx.valid;
  if (wx.valid) {
    j["temp"]    = wx.temp;
    j["feels"]   = wx.feels;
    j["hum"]     = wx.humidity;
    j["wind"]    = wx.wind;
    j["code"]    = wx.code;
    j["isDay"]   = wx.isDay;
    j["updated"] = wx.updated;
    JsonArray days = j["days"].to<JsonArray>();
    for (int i = 0; i < FC_DAYS; i++) {
      JsonObject d = days.add<JsonObject>();
      d["code"] = wx.dCode[i];
      d["max"]  = wx.dMax[i];
      d["min"]  = wx.dMin[i];
    }
  }
  String out;
  serializeJson(j, out);
  server.send(200, "application/json", out);
}

void handleRoot() {
  String h;
  h.reserve(5600);
  h += F("<!doctype html><html lang='de'><head><meta charset='utf-8'>"
         "<meta name='viewport' content='width=device-width,initial-scale=1'>"
         "<title>CYD2 Einstellungen</title><style>"
         "body{font-family:system-ui,sans-serif;background:#0a0e1c;color:#e8ebf2;margin:0;padding:16px}"
         "h1{font-size:1.4em;margin:0 0 12px}h2{font-size:1em;color:#ffb84d;margin:0 0 10px}"
         ".card{background:#161c30;border-radius:10px;padding:14px;margin-bottom:14px;max-width:560px}"
         "table{width:100%;border-collapse:collapse}td{padding:4px 0;vertical-align:top}"
         "td:first-child{color:#8c96b0;width:40%}"
         "label{display:block;margin:8px 0 3px;color:#8c96b0;font-size:.9em}"
         "input,select{width:100%;box-sizing:border-box;padding:7px;border-radius:6px;border:1px solid #2a3350;"
         "background:#0a0e1c;color:#e8ebf2}"
         ".row{display:flex;gap:10px}.row>div{flex:1}"
         "button,.btn{display:inline-block;margin:10px 8px 0 0;padding:8px 14px;border:0;border-radius:6px;"
         "background:#ffb84d;color:#0a0e1c;font-weight:600;text-decoration:none;cursor:pointer}"
         ".btn.alt{background:#2a3350;color:#e8ebf2}.small{color:#8c96b0;font-size:.85em}"
         "label.chk{display:flex;gap:8px;align-items:center;color:#e8ebf2}label.chk input{width:auto}"
         "</style></head><body><h1>CYD2 Einstellungen</h1>"
         "<p class='small'><a style='color:#ffb84d' href='/'>&larr; Wetterseite</a></p>");

  h += F("<div class='card'><h2>Status</h2><table>"
         "<tr><td>Uhrzeit</td><td id='time'>…</td></tr>"
         "<tr><td>Laufzeit</td><td id='uptime'>…</td></tr>"
         "<tr><td>Letzter Neustart</td><td id='reset'>…</td></tr>"
         "<tr><td>Firmware</td><td id='fw'>…</td></tr>"
         "<tr><td>Netzwerk</td><td id='net'>…</td></tr>"
         "<tr><td>Innenstation</td><td id='inst'>…</td></tr>"
         "<tr><td>Bluetooth</td><td id='blest'>…</td></tr>"
         "<tr><td>Thermometer 1</td><td id='sbst'>…</td></tr>"
         "<tr><td>Thermometer 2</td><td id='bt2st'>…</td></tr>"
         "<tr><td>Touch</td><td id='touch'>…</td></tr>"
         "<tr><td>Ruhebildschirm</td><td id='sleep'>…</td></tr>"
         "<tr><td>Müll- und Busdaten</td><td id='data'>…</td></tr>"
         "<tr><td>IP</td><td id='ip'>…</td></tr>"
         "<tr><td>WLAN-Signal</td><td id='rssi'>…</td></tr>"
         "<tr><td>Speicher</td><td id='heap'>…</td></tr>"
         "<tr><td>Hintergrundbeleuchtung</td><td id='bl'>…</td></tr>"
         "</table></div>");

  h += F("<div class='card'><h2>Wetter</h2><table>"
         "<tr><td>Status</td><td id='wx'>…</td></tr>"
         "<tr><td>Temperatur</td><td id='temp'>…</td></tr>"
         "<tr><td>Wetterlage</td><td id='cond'>…</td></tr>"
         "<tr><td>Luftfeuchte / Wind</td><td id='hum'>…</td></tr>"
         "</table></div>");

  h += F("<div class='card'><h2>Einstellungen</h2><form method='post' action='/save'>");
  h += "<label>Raumname der Innenstation</label><input name='inName' maxlength='20' value='" + esc(cfg.inName) + "'>";
  h += "<label>Innenstation (Adresse der JSON-Daten, leer = aus)</label><input name='inUrl' maxlength='96' placeholder='http://192.168.0.130/json' value='" + esc(cfg.inUrl) + "'>";
  h += "<label>Ruhebildschirm (Analoguhr) nach … Minuten ohne Berührung (0 = aus)</label><input type='number' min='0' max='120' name='slpM' value='" + String(cfg.sleepMin) + "'>";
  h += "<label>Bildschirme automatisch wechseln alle … Sekunden (0 = aus, Wetter bleibt doppelt so lange)</label><input type='number' min='0' max='600' name='cycS' value='" + String(cfg.cycleSec) + "'>";
  h += "<label class='chk'><input type='checkbox' name='sbOn' value='1'" + String(cfg.sbOn ? " checked" : "") +
       "> Bluetooth-Thermometer lesen (SwitchBot, Mijia mit pvvx-Firmware, BTHome)</label>";
  h += "<div class='row'><div><label>Thermometer 1: Raumname</label><input name='sbName' maxlength='20' value='" + esc(cfg.sbName) + "'></div>";
  h += "<div><label>Thermometer 1: Gerät (leer = erstes gefundenes)</label><input name='sbMac' maxlength='17' placeholder='automatisch' value='" + esc(cfg.sbMac) + "'></div></div>";
  h += "<label class='chk'><input type='checkbox' name='bt2On' value='1'" + String(cfg.bt2On ? " checked" : "") +
       "> Thermometer 2 verwenden</label>";
  h += "<div class='row'><div><label>Thermometer 2: Raumname</label><input name='bt2Name' maxlength='20' value='" + esc(cfg.bt2Name) + "'></div>";
  h += "<div><label>Thermometer 2: Gerät (leer = nächstes gefundenes)</label><input name='bt2Mac' maxlength='17' placeholder='automatisch' value='" + esc(cfg.bt2Mac) + "'></div></div>";
  {
    String found;
    for (int i = 0; i < SEEN_N; i++) {
      if (!btSeen[i].mac[0] || millis() - btSeen[i].at > INDOOR_STALE_MS) continue;
      found += "<li><code>" + String(btSeen[i].mac) + "</code> " + btModel(btSeen[i].type);
      if (btSeen[i].type != 'X' && !isnan(btSeen[i].temp)) found += ", " + String(btSeen[i].temp, 1) + " °C";
      found += ", Signal " + String(btSeen[i].rssi) + " dBm</li>";
    }
    h += "<p class='small'>Gefundene Thermometer: " + (found.length() ? "<ul>" + found + "</ul>" : String("noch keine (die Suche läuft ständig). ")) +
         "Um ein bestimmtes Gerät zu nehmen, seine Adresse oben eintragen.</p>";
  }
  h += "<label>Ortsname (nur Anzeige)</label><input name='city' maxlength='24' value='" + esc(cfg.city) + "'>";
  h += "<div class='row'><div><label>Breitengrad</label><input name='lat' value='" + String(cfg.lat, 4) + "'></div>";
  h += "<div><label>Längengrad</label><input name='lon' value='" + String(cfg.lon, 4) + "'></div></div>";
  h += "<div class='row'><div><label>Helligkeit Tag (0-255)</label><input type='number' min='0' max='255' name='blDay' value='" + String(cfg.blDay) + "'></div>";
  h += "<div><label>Helligkeit Nacht (0-255)</label><input type='number' min='0' max='255' name='blNight' value='" + String(cfg.blNight) + "'></div></div>";
  h += "<div class='row'><div><label>Nacht ab (Uhr)</label><input type='number' min='0' max='23' name='nFrom' value='" + String(cfg.nightFrom) + "'></div>";
  h += "<div><label>Nacht bis (Uhr)</label><input type='number' min='0' max='23' name='nTo' value='" + String(cfg.nightTo) + "'></div></div>";
  auto sel = [&](const char* label, const char* name, const char** names, int n, int cur) {
    h += "<label>" + String(label) + "</label><select name='" + String(name) + "'>";
    for (int i = 0; i < n; i++)
      h += "<option value='" + String(i) + "'" + (i == cur ? " selected" : "") + ">" + names[i] + "</option>";
    h += "</select>";
  };
  h += "<div class='row'><div>"; sel("Hintergrund", "bgT", BG_NAMES, 3, cfg.bgTheme);
  h += "</div><div>";             sel("Akzentfarbe", "acc", ACCENT_NAMES, 4, cfg.accent);
  h += "</div><div>";             sel("Text", "txt", TEXT_NAMES, 3, cfg.textLevel);
  h += "</div></div>";
  h += "<label class='chk'><input type='checkbox' name='swapRB' value='1'" + String(cfg.swapRB ? " checked" : "") +
       "> Rot und Blau tauschen (anhaken, wenn Orange auf dem Display blau aussieht)</label>";
  h += "<label class='chk'><input type='checkbox' name='inv' value='1'" + String(cfg.invert ? " checked" : "") +
       "> Farben invertieren (anhaken, wenn das Bild wie ein Negativ aussieht)</label>";
  h += "<label class='chk'><input type='checkbox' name='flip' value='1'" + String(cfg.flip ? " checked" : "") +
       "> Bild um 180° drehen (danach den Touch neu kalibrieren)</label>";
  h += "<label>Pin der Hintergrundbeleuchtung (Ändern startet das Gerät neu)</label><select name='blPin'>";
  for (int p : BL_PIN_CHOICES) {
    h += "<option value='" + String(p) + "'" + (p == cfg.blPin ? " selected" : "") + ">GPIO " + String(p) + "</option>";
  }
  h += "</select>";
  h += "<div class='row'><div><label>WLAN-Name</label><input name='ssid' maxlength='32' value='" + esc(wifiSsid) + "'></div>";
  h += "<div><label>WLAN-Passwort (leer lassen = unverändert)</label><input type='password' name='pass' maxlength='64' autocomplete='new-password'></div></div>";
  h += F("<p class='small'>Wer WLAN-Name oder Passwort ändert, startet das Gerät neu.</p>"
         "<button type='submit'>Speichern</button></form></div>");

  h += F("<div class='card'><h2>Werkzeuge</h2>"
         "<a class='btn' href='/refresh'>Wetter jetzt aktualisieren</a>"
         "<a class='btn alt' href='/screentest'>Bildschirmtest (Rot, Grün, Blau, Weiß)</a>"
         "<a class='btn alt' href='/calibrate' onclick=\"return confirm('Touch jetzt kalibrieren? Danach mit dem Stift die vier Pfeile in den Ecken des Displays antippen.')\">Touch kalibrieren</a>"
         "<a class='btn alt' href='/update'>Firmware-Update</a>"
         "<a class='btn alt' href='/restart' onclick=\"return confirm('Gerät neu starten?')\">Neustart</a>"
         "<p class='small'>Auf dem Display nach links oder oben wischen = nächster Bildschirm, nach rechts oder unten = zurück. "
         "Im Kalender einen Tag antippen = Details. Auf der Analoguhr: antippen = aufwecken. "
         "Rohdaten: <a style='color:#ffb84d' href='/api'>/api</a>. "
         "Der Status aktualisiert sich alle 5 s.</p></div>");

  h += F("<script>async function u(){try{const r=await fetch('/api');const j=await r.json();"
         "for(const k in j){const e=document.getElementById(k);if(e)e.textContent=j[k];}}catch(e){}}"
         "setInterval(u,5000);u();</script></body></html>");

  server.send(200, "text/html; charset=utf-8", h);
}

void redirectHome() {
  server.sendHeader("Location", "/settings");
  server.send(303);
}

void handleSave() {
  int oldPin = cfg.blPin;
  bool oldFlip = cfg.flip;
  cfg.city      = server.arg("city").substring(0, 24);
  cfg.lat       = constrain(server.arg("lat").toFloat(), -90.0f, 90.0f);
  cfg.lon       = constrain(server.arg("lon").toFloat(), -180.0f, 180.0f);
  cfg.blDay     = constrain(server.arg("blDay").toInt(), 0, 255);
  cfg.blNight   = constrain(server.arg("blNight").toInt(), 0, 255);
  cfg.nightFrom = constrain(server.arg("nFrom").toInt(), 0, 23);
  cfg.nightTo   = constrain(server.arg("nTo").toInt(), 0, 23);
  cfg.blPin     = server.arg("blPin").toInt();
  cfg.swapRB    = server.hasArg("swapRB");
  cfg.invert    = server.hasArg("inv");
  cfg.flip      = server.hasArg("flip");
  cfg.bgTheme   = constrain(server.arg("bgT").toInt(), 0, 2);
  cfg.accent    = constrain(server.arg("acc").toInt(), 0, 3);
  cfg.textLevel = constrain(server.arg("txt").toInt(), 0, 2);
  if (server.hasArg("cycS")) cfg.cycleSec = constrain(server.arg("cycS").toInt(), 0, 600);
  if (server.hasArg("slpM")) cfg.sleepMin = constrain(server.arg("slpM").toInt(), 0, 120);
  if (server.hasArg("inName")) { cfg.inName = server.arg("inName").substring(0, 20); cfg.inName.trim(); }
  if (server.hasArg("sbName")) { cfg.sbName = server.arg("sbName").substring(0, 20); cfg.sbName.trim(); }
  if (server.hasArg("bt2Name")) { cfg.bt2Name = server.arg("bt2Name").substring(0, 20); cfg.bt2Name.trim(); }
  cfg.sbOn  = server.hasArg("sbOn");
  cfg.bt2On = server.hasArg("bt2On");
  for (int k = 0; k < 2; k++) {
    String m = server.arg(k == 0 ? "sbMac" : "bt2Mac"); m.trim(); m.toLowerCase();
    String& cur = k == 0 ? cfg.sbMac : cfg.bt2Mac;
    if (m != cur || !btSlotOn(k)) { cur = btSlotOn(k) ? m : cur; bt[k].valid = false; bt[k].pktAt = 0; btPending[k][0] = 0; }
  }
  syncBtWant();
  String newIn = server.arg("inUrl"); newIn.trim();
  if (newIn.length() && !newIn.startsWith("http")) newIn = "http://" + newIn;
  if (newIn != cfg.inUrl) { cfg.inUrl = newIn; in.valid = false; nextIndoor = millis(); }

  bool wifiChanged = false;
  String newSsid = server.arg("ssid"); newSsid.trim();
  String newPass = server.arg("pass");
  if (newSsid.length() && newSsid != wifiSsid) { wifiSsid = newSsid; wifiChanged = true; }
  if (newPass.length() && newPass != wifiPass) { wifiPass = newPass; wifiChanged = true; }

  saveSettings();
  buildPalette();
  if (cfg.flip != oldFlip && touchCalOk) { touchCalOk = false; saveTouchCal(); }   // the old calibration is mirrored now
  applyDisplay();

  if (wifiChanged) {
    server.send(200, "text/html; charset=utf-8",
                String("<body style='font-family:sans-serif;padding:16px'>"
                       "Gespeichert. Das Gerät startet neu und verbindet sich mit dem neuen WLAN. "
                       "Danach ist es wieder unter <b>http://") + HOSTNAME + ".local</b> erreichbar.</body>");
    delay(800);
    ESP.restart();
  }

  if (cfg.blPin != oldPin) {
    server.send(200, "text/html; charset=utf-8",
                "<meta http-equiv='refresh' content='8;url=/settings'><body style='font-family:sans-serif'>"
                "Gespeichert. Neustart, um den Pin zu wechseln … die Seite lädt in 8 s neu.</body>");
    delay(500);
    ESP.restart();
  }
  applyBacklight();
  forceWeather = true;
  needRedraw = true;
  redirectHome();
}

void handleScreenTest() {
  setBacklight(255);
  const uint16_t cols[] = {rgb(255, 0, 0), rgb(0, 255, 0), rgb(0, 0, 255), rgb(255, 255, 255)};
  for (uint16_t c : cols) { tft.fillScreen(c); delay(700); }
  applyBacklight();
  needRedraw = true;
  redirectHome();
}

void handleCalibrate() {
  server.send(200, "text/html; charset=utf-8",
              "<meta name='viewport' content='width=device-width,initial-scale=1'>"
              "<body style='font-family:sans-serif;background:#0a0e1c;color:#e8ebf2;padding:16px;line-height:1.5'>"
              "<h2 style='color:#ffb84d'>Touch kalibrieren</h2>"
              "<p>Auf dem Display erscheint nacheinander in jeder Ecke ein Pfeil. Tippe jedes Mal mit dem Stift "
              "genau auf die Pfeilspitze.</p>"
              "<p>Solange die vier Ecken nicht angetippt sind, wartet das Gerät und diese Webseite antwortet nicht. "
              "Wer abbrechen will, trennt kurz den Strom.</p>"
              "<p><a style='color:#ffb84d' href='/settings'>Zurück zu den Einstellungen</a> (wenn fertig)</p></body>");
  calibrateNow = true;
}

// ---------------- firmware update in the browser (http://cyd2.local/update) ----------------
const char UPDATE_HTML[] PROGMEM = R"rawliteral(<!doctype html>
<html lang="de"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>CYD2 Firmware-Update</title>
<style>
body{font-family:system-ui,sans-serif;background:#0a0e1c;color:#e8ebf2;margin:0;padding:16px}
.card{background:#161c30;border-radius:10px;padding:16px;max-width:560px}
h1{font-size:1.4em;margin:0 0 12px}a{color:#ffb84d}p{color:#8c96b0;line-height:1.5}
input[type=file]{display:block;margin:12px 0;color:#e8ebf2;max-width:100%}
button{padding:9px 16px;border:0;border-radius:6px;background:#ffb84d;color:#0a0e1c;font-weight:600;cursor:pointer}
button:disabled{opacity:.5;cursor:default}
.bar{height:12px;background:#0a0e1c;border:1px solid #2a3350;border-radius:6px;overflow:hidden;margin-top:14px}
.bar div{height:100%;width:0;background:#ffb84d;transition:width .2s}
#msg{margin-top:10px;color:#e8ebf2}
</style></head><body>
<h1>Firmware-Update</h1>
<p><a href="/settings">&larr; Einstellungen</a></p>
<div class="card">
<p>Wähle die <b>.bin</b>-Datei und klicke auf Hochladen. Das dauert etwa 30 Sekunden.
Danach startet das Gerät neu. Einstellungen und WLAN bleiben erhalten.</p>
<input type="file" id="f" accept=".bin">
<button id="go">Hochladen</button>
<div class="bar"><div id="p"></div></div>
<div id="msg"></div>
</div>
<script>
const f=document.getElementById('f'),go=document.getElementById('go'),p=document.getElementById('p'),msg=document.getElementById('msg');
go.onclick=()=>{
 if(!f.files.length){msg.textContent='Bitte zuerst eine .bin-Datei auswählen.';return}
 const file=f.files[0];
 if(!file.name.toLowerCase().endsWith('.bin')){msg.textContent='Das ist keine .bin-Datei.';return}
 const fd=new FormData();fd.append('firmware',file,file.name);
 const x=new XMLHttpRequest();x.open('POST','/update');
 x.upload.onprogress=e=>{if(e.lengthComputable){const v=Math.round(e.loaded/e.total*100);p.style.width=v+'%';msg.textContent='Hochladen … '+v+' %'}};
 x.onload=()=>{if(x.status==200){p.style.width='100%';msg.textContent='Fertig. Das Gerät startet neu, die Wetterseite lädt gleich neu …';
   setTimeout(()=>location.href='/',15000)}else{msg.textContent='Fehler: '+x.responseText+' Das Gerät läuft weiter mit der alten Firmware.';go.disabled=false}};
 x.onerror=()=>{msg.textContent='Verbindung unterbrochen. Seite neu laden und nochmal versuchen.';go.disabled=false};
 go.disabled=true;x.send(fd);
};
</script></body></html>)rawliteral";

String updateError;

void handleUpdateUpload() {
  HTTPUpload& up = server.upload();
  if (up.status == UPLOAD_FILE_START) {
    updateError = "";
    Serial.printf("Web update: %s\n", up.filename.c_str());
    setBacklight(cfg.blDay);
    tft.fillScreen(C_BG);
    bootMessage("Update...");
    drawProgress(0);
    if (!Update.begin(UPDATE_SIZE_UNKNOWN, U_FLASH)) updateError = Update.errorString();
  } else if (up.status == UPLOAD_FILE_WRITE) {
    if (updateError.isEmpty()) {
      if (Update.write(up.buf, up.currentSize) != up.currentSize) updateError = Update.errorString();
      drawProgress(Update.progress() / 1100000.0f);   // firmware is about 1.1 MB
    }
  } else if (up.status == UPLOAD_FILE_END) {
    if (updateError.isEmpty() && !Update.end(true)) updateError = Update.errorString();
    if (updateError.isEmpty()) Serial.printf("Web update OK, %u bytes\n", up.totalSize);
  } else if (up.status == UPLOAD_FILE_ABORTED) {
    Update.abort();
    updateError = "Upload abgebrochen";
  }
}

void handleUpdateDone() {
  if (updateError.isEmpty() && !Update.hasError()) {
    server.send(200, "text/plain; charset=utf-8", "OK");
    bootMessage("Neustart...");
    delay(800);
    ESP.restart();
  } else {
    if (updateError.isEmpty()) updateError = Update.errorString();
    server.send(500, "text/plain; charset=utf-8", updateError);
    Serial.printf("Web update failed: %s\n", updateError.c_str());
    needRedraw = true;
  }
}

void setupWeb() {
  server.on("/", handleHome);
  server.on("/settings", handleRoot);
  server.on("/api", handleApi);
  server.on("/api/weather", handleWeatherApi);
  server.on("/save", HTTP_POST, handleSave);
  server.on("/refresh", []() { forceWeather = true; redirectHome(); });
  server.on("/page", []() {
    String p = server.arg("p");
    if (p == "next")      showPage(page + 1, true);
    else if (p == "prev") showPage(page - 1, true);
    else if (p.length())  showPage(p.toInt(), true);
    server.send(200, "application/json", "{\"page\":" + String(page) + "}");
  });
  server.on("/screentest", handleScreenTest);
  server.on("/calibrate", handleCalibrate);
  server.on("/update", HTTP_GET, []() { server.send_P(200, "text/html; charset=utf-8", UPDATE_HTML); });
  server.on("/update", HTTP_POST, handleUpdateDone, handleUpdateUpload);
  server.on("/restart", []() {
    server.send(200, "text/html; charset=utf-8",
                "<meta http-equiv='refresh' content='8;url=/settings'><body style='font-family:sans-serif'>"
                "Neustart … die Seite lädt in 8 s neu.</body>");
    delay(500);
    ESP.restart();
  });
  server.onNotFound([]() { server.send(404, "text/plain", "Not found"); });
  server.begin();
}

void setupOTA() {
  ArduinoOTA.setHostname(HOSTNAME);
  ArduinoOTA.onStart([]() {
    setBacklight(cfg.blDay);
    tft.fillScreen(C_BG);
    bootMessage("Update...");
  });
  ArduinoOTA.onProgress([](unsigned int done, unsigned int total) {
    drawProgress((float)done / total);
  });
  ArduinoOTA.onError([](ota_error_t e) { Serial.printf("OTA error %u\n", e); });
  ArduinoOTA.begin();
  MDNS.addService("http", "tcp", 80);
}

// ---------------- main ----------------
void setup() {
  Serial.begin(115200);
  delay(200);
  Serial.printf("\nBoot, reset reason: %s\n", resetReasonText());

  loadSettings();
  buildPalette();
  Serial.printf("Backlight pin: GPIO %d\n", cfg.blPin);

  tft.init();
  applyDisplay();
  tft.fillScreen(C_BG);
  initBacklight();
  setBacklight(cfg.blDay);
  Serial.println("Display init done");

  bootMessage("WLAN verbinden...");
  WiFi.setHostname(HOSTNAME);
  WiFi.mode(WIFI_STA);
  WiFi.setTxPower(WIFI_POWER_11dBm);
  WiFi.setAutoReconnect(true);
  // WiFi details written in the code are saved on the board, so later .bin updates
  // (built without your password) keep working.
  if (strcmp(WIFI_SSID, "YOUR_WIFI") != 0 && (wifiSsid != WIFI_SSID || wifiPass != WIFI_PASS)) {
    wifiSsid = WIFI_SSID;
    wifiPass = WIFI_PASS;
    saveSettings();
  }
  if (wifiSsid.length()) WiFi.begin(wifiSsid.c_str(), wifiPass.c_str());
  uint32_t start = millis();
  while (wifiSsid.length() && WiFi.status() != WL_CONNECTED && millis() - start < 20000) delay(250);

  if (WiFi.status() == WL_CONNECTED) {
    String ip = WiFi.localIP().toString();
    Serial.printf("WiFi OK. Weather page: http://%s.local  or  http://%s  (settings: /settings)\n", HOSTNAME, ip.c_str());
    bootMessage(ip);
    delay(1500);
  } else {
    // Open our own network so the WiFi details can be entered in the browser,
    // and keep trying the home network in the background.
    Serial.printf("WiFi failed - opening setup network '%s' (http://192.168.4.1/settings)\n", AP_NAME);
    WiFi.mode(WIFI_AP_STA);
    WiFi.softAP(AP_NAME);
    if (wifiSsid.length()) WiFi.begin(wifiSsid.c_str(), wifiPass.c_str());
    apMode = true;
    bootMessage("WLAN-Fehler");
    delay(1500);
  }

  setupOTA();
  setupWeb();
  setupBle();

  configTzTime(TZ_INFO, "pool.ntp.org", "time.google.com");
  bootMessage("Zeit holen...");
  struct tm t;
  start = millis();
  while (!getLocalTime(&t, 0) && millis() - start < 15000) delay(200);

  pinMode(BOOT_BTN, INPUT_PULLUP);
  page = PAGE_WEATHER;
  nextPageAt = millis() + pageDwellMs(page);
  drawPage();
  applyBacklight();
}

void loop() {
  server.handleClient();
  ArduinoOTA.handle();

  if (calibrateNow) { calibrateNow = false; runTouchCalibration(); }

  // Home WiFi came back while the setup network was open: close it again.
  if (apMode && WiFi.status() == WL_CONNECTED) {
    WiFi.softAPdisconnect(true);
    WiFi.mode(WIFI_STA);
    apMode = false;
    forceWeather = true;
    needRedraw = true;
    Serial.printf("WiFi OK. Weather page: http://%s.local  or  http://%s\n", HOSTNAME, WiFi.localIP().toString().c_str());
  }

  // BOOT button: next screen
  static bool btnWasDown = false;
  static uint32_t btnAt = 0;
  bool btnDown = digitalRead(BOOT_BTN) == LOW;
  if (btnDown && !btnWasDown && millis() - btnAt > 250) { btnAt = millis(); showPage(page + 1, true); }
  btnWasDown = btnDown;

  // Touch: swipe left / right = next / previous screen
  serviceTouch();

  // automatic screen change (not while the analog clock is showing)
  if (cfg.cycleSec > 0 && !apMode && !sleeping && (int32_t)(millis() - nextPageAt) >= 0) showPage(page + 1, false);

  struct tm t;
  bool haveTime = getLocalTime(&t, 0);

  // No touch for a while: analog clock sleep screen
  if (!sleeping && cfg.sleepMin > 0 && !apMode && haveTime &&
      millis() - lastActivity > (uint32_t)cfg.sleepMin * 60000UL) {
    sleeping = true;
    calSel = 0;
    needRedraw = true;
  }

  if (needRedraw) {
    needRedraw = false;
    drawPage();
    lastSec = haveTime ? t.tm_sec : -1;
    lastMin = haveTime ? t.tm_min : -1;
    lastDay = haveTime ? t.tm_mday : -1;
  }

  if (haveTime && t.tm_sec != lastSec) {
    lastSec = t.tm_sec;
    bool newMin = (t.tm_min != lastMin);
    bool newDay = (t.tm_mday != lastDay);
    if (sleeping) {
      drawSleepHands(t, false);
      if (newMin) drawSleepInfo(t);
    } else if (page == PAGE_WEATHER) {
      drawClock(t, newMin);
      if (newMin) { drawHeader(t); drawWeatherStrip(&t); }
      if (newDay) drawForecast(t);
    } else if (newMin) {
      drawHeader(t);
      if (page == PAGE_BINS)     drawBinsPage(t);
      else if (page == PAGE_BUS) drawBusPage(t);
      else if (newDay)           drawCalendarPage(t);
    }
    if (newMin) {
      lastMin = t.tm_min;
      setBacklight(isNight(t) ? cfg.blNight : cfg.blDay);
    }
    if (newDay) lastDay = t.tm_mday;
  }

  // Bluetooth thermometers: keep listening, remember auto-picked devices
  bleService();
  for (int k = 0; k < 2; k++) {
    String& cur = k == 0 ? cfg.sbMac : cfg.bt2Mac;
    if (cur.isEmpty() && btPending[k][0]) {
      cur = btPending[k];
      btPending[k][0] = 0;
      syncBtWant();
      saveSettings();
    }
  }
  static uint32_t pktMinuteAt = 0;
  if (millis() - pktMinuteAt >= 60000) { pktMinuteAt = millis(); blePktsMin = blePkts; blePkts = 0; }
  if (btChanged) {
    btChanged = false;
    int rooms[3], n = roomList(rooms);
    if (haveTime && n && rooms[hdrRoom % n] != 0) drawIndoorLine();
  }

  // Several rooms: switch the line at the top every 5 s
  static uint32_t nextRoomSwitch = 0;
  {
    int rooms[3], n = roomList(rooms);
    if (n > 1 && (int32_t)(millis() - nextRoomSwitch) >= 0) {
      nextRoomSwitch = millis() + 5000;
      hdrRoom = (hdrRoom + 1) % n;
      if (haveTime) drawIndoorLine();
    }
  }

  if (cfg.inUrl.length() && !apMode && (int32_t)(millis() - nextIndoor) >= 0) {
    bool wasFresh = indoorFresh();
    bool ok = fetchIndoor();
    nextIndoor = millis() + INDOOR_INTERVAL_MS;
    if ((ok || wasFresh != indoorFresh()) && haveTime) { drawHeader(t); if (sleeping) drawSleepInfo(t); }
  }

  if (forceWeather || (int32_t)(millis() - nextWeather) >= 0) {
    forceWeather = false;
    bool ok = fetchWeather();
    nextWeather = millis() + (ok ? WEATHER_INTERVAL_MS : WEATHER_RETRY_MS);
    if (ok) {
      drawCurrent();
      if (haveTime) { drawForecast(t); drawHeader(t); if (sleeping) drawSleepInfo(t); }
    }
  }

  delay(5);
}
