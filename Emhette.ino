/*
  Emhette.

  A project that creates an web API interface for a Emhette (Hood) and uses a
  texas instruments TI-CC1101 radio to to send commands to the hood.

  When starting up, listens for any  signals from the hood's remote and prints
  out the payload - use this to setup your own remote codes.

  It uses the Elica hood remote (433.92 MHz OOK) and prints one line per
  button press. The remote repeats each frame three times; that is still
  one press.

    t=<milliseconds since boot> 0x<code>


  The API is configured to handle the most simple setup:
  Toggle the onboard light of the hood
  Increase the hood speed
  Decrease the hoos speed

  Each function are created as an API endpoint where the code is with HTTP POST.
  The API end points are implemented as POST so that opening the address in a browser, 
  or a client that prefetches links, cannot turn the light on or move the fan.

  Only the status endPoint can be retreived by a browser. 

  Each request needs Authorization: Bearer <API_TOKEN> from secrets.h.

    POST /api/light/toggle
    POST /api/fan/increase
    POST /api/fan/decrease
    GET or POST /api/status

  Over-the-air updates use the Arduino IDE network port emhette.local.
  The upload password is the same API_TOKEN from secrets.h. The board must
  be set to a 4 MB flash size that includes an OTA slot. The first upload
  of an OTA build is over USB. After that, later uploads can go over the air.

  A normal boot still prints the IP address, "Radio detected", and
  "Ready - running version(...)". During an upload the serial monitor
  prints "OTA start", the percent complete, and "OTA end". Hood commands
  are skipped while the upload is in progress. If the upload fails, the
  radio returns to receive. If startup halts after Wi-Fi is connected,
  OTA still answers, so a later upload can replace that sketch.

  Board:  LOLIN(WEMOS) D1 R2 & mini (ESP8266)
  Library: RadioLib 7.5.0
  Serial:  115200

  Wireing:
  CC1101 module   WeMos D1 Mini
  GND             G
  VCC             3V3          (never 5V)
  SCK             D5 / GPIO14
  MISO            D6 / GPIO12
  MOSI            D7 / GPIO13
  CSN             D8 / GPIO15
  GDO0            D1 / GPIO5
  GDO2            not connected
*/

#ifndef ESP8266
#error This sketch is for the WeMos D1 Mini (ESP8266).
#endif

#define RADIOLIB_GODMODE (1)

#include "secrets.h"
#include <Arduino.h>
#include <ArduinoOTA.h>
#include <ESP8266WebServer.h>
#include <ESP8266WiFi.h>
#include <ESP8266mDNS.h>
#include <RadioLib.h>
#include <include/WiFiState.h>

static const char sketchVersion[] = "0.1.1";

static const uint8_t PIN_CSN = 15; // D8
static const uint8_t PIN_GDO0 = 5; // D1

static const float RF_FREQUENCY_MHZ = 433.92f;
static const float BIT_RATE_KBPS = 10.0f;
static const float RX_BANDWIDTH_KHZ = 203.0f;
static const float PRESS_MIN_PEAK_DBM = -42.0f;

static const uint32_t PRESS_MIN_HIGH_US = 20000;
static const uint32_t MIN_PULSE_US = 80;
static const uint32_t BURST_GAP_US = 10000;
static const uint32_t PRESS_GAP_US = 100000;
// Copies of one press arrive within this window and count as a single press.
static const uint32_t REPEAT_QUIET_MS = 400;
static const uint16_t kMaxEdges = 2048;

// Measured chip time. A long step is two short steps.
static const uint16_t kShortUs = 360;
static const uint16_t kLongUs = 720;
// Quiet carrier between the three copies of one press.
static const uint16_t kFrameGapUs = 13400;
static const uint8_t kFrameBits = 18;
static const uint8_t kFrameRepeats = 3;

// Codes captured from the remote.
static const uint32_t kToggleLight = 0x1DFB5;
static const uint32_t kIncreaseFanSpeed = 0x1DF97;
static const uint32_t kDecreaseFanSpeed = 0x1DF90;

CC1101 radio = new Module(PIN_CSN, PIN_GDO0, RADIOLIB_NC, RADIOLIB_NC);
static ESP8266WebServer server(80);
static uint8_t radioVersion = 0;

static volatile uint32_t edgeUs[kMaxEdges];
static volatile uint8_t edgeLevel[kMaxEdges];
static volatile uint16_t edgeCount = 0;
static volatile bool edgeOverflow = false;

static uint32_t localUs[kMaxEdges];
static uint8_t localLevel[kMaxEdges];

static bool otaStarted = false;
static bool apiStarted = false;
static bool radioListening = false;
static bool otaBusy = false;

static bool pressOpen = false;
static uint32_t pressStartMs = 0;
static float pressPeakRssi = -200.0f;
static uint32_t lastReportMs = 0;
static uint32_t lastReportCode = 0;

void IRAM_ATTR onGdo0() {
  uint32_t now = micros();
  uint8_t level = (GPI & (1u << PIN_GDO0)) ? 1 : 0;
  uint16_t index = edgeCount;
  if (index >= kMaxEdges) {
    edgeOverflow = true;
    return;
  }
  edgeUs[index] = now;
  edgeLevel[index] = level;
  edgeCount = index + 1;
}

static void serviceNetwork() {
  if (!otaStarted) {
    return;
  }
  ArduinoOTA.handle();
  MDNS.update();
  if (apiStarted) {
    server.handleClient();
  }
}

static void halt(const __FlashStringHelper *what, int16_t code) {
  Serial.print(what);
  Serial.print(F(" failed, code "));
  Serial.println(code);
  while (true) {
    serviceNetwork();
    delay(1);
  }
}

static int16_t configureOok() {
  int16_t state = radio.setOOK(true);
  if (state != RADIOLIB_ERR_NONE) {
    return state;
  }

  // ASK/OOK must not run frequency-offset compensation, or the
  // demodulator walks off the carrier.
  state = radio.SPIsetRegValue(RADIOLIB_CC1101_REG_FOCCFG,
                               RADIOLIB_CC1101_FOC_BS_CS_GATE_OFF |
                                   RADIOLIB_CC1101_FOC_PRE_K |
                                   RADIOLIB_CC1101_FOC_POST_K |
                                   RADIOLIB_CC1101_FOC_LIMIT_NO_COMPENSATION);
  if (state != RADIOLIB_ERR_NONE) {
    return state;
  }

  state = radio.SPIsetRegValue(RADIOLIB_CC1101_REG_FSCTRL1, 0x06);
  if (state != RADIOLIB_ERR_NONE) {
    return state;
  }

  state = radio.SPIsetRegValue(RADIOLIB_CC1101_REG_BSCFG,
                               RADIOLIB_CC1101_BS_LIMIT_12_5, 1, 0);
  if (state != RADIOLIB_ERR_NONE) {
    return state;
  }

  state = radio.SPIsetRegValue(RADIOLIB_CC1101_REG_AGCCTRL2,
                               RADIOLIB_CC1101_MAX_DVGA_GAIN_0 |
                                   RADIOLIB_CC1101_LNA_GAIN_REDUCE_0_DB |
                                   RADIOLIB_CC1101_MAGN_TARGET_42_DB);
  if (state != RADIOLIB_ERR_NONE) {
    return state;
  }

  state = radio.SPIsetRegValue(RADIOLIB_CC1101_REG_AGCCTRL1, 0x00);
  if (state != RADIOLIB_ERR_NONE) {
    return state;
  }

  // In OOK the low bits of AGCCTRL0 are the decision boundary.
  state = radio.SPIsetRegValue(RADIOLIB_CC1101_REG_AGCCTRL0,
                               RADIOLIB_CC1101_HYST_LEVEL_LOW |
                                   RADIOLIB_CC1101_WAIT_TIME_8_SAMPLES |
                                   RADIOLIB_CC1101_AGC_FREEZE_NEVER |
                                   RADIOLIB_CC1101_ASK_OOK_BOUNDARY_12_DB);
  if (state != RADIOLIB_ERR_NONE) {
    return state;
  }

  state = radio.SPIsetRegValue(RADIOLIB_CC1101_REG_FREND1, 0xB6);
  if (state != RADIOLIB_ERR_NONE) {
    return state;
  }

  // The DC blocking filter removes an OOK carrier.
  radio.SPIwriteRegister(RADIOLIB_CC1101_REG_MDMCFG2,
                         RADIOLIB_CC1101_DEM_DCFILT_OFF |
                             RADIOLIB_CC1101_MOD_FORMAT_ASK_OOK |
                             RADIOLIB_CC1101_SYNC_MODE_NONE);
  return RADIOLIB_ERR_NONE;
}

// receiveDirectAsync() rewrites the pin function. Put the OOK slicer back
// and return the radio to receive.
static void finishOokRx() {
  radio.SPIsendCommand(RADIOLIB_CC1101_CMD_IDLE);
  radio.SPIwriteRegister(RADIOLIB_CC1101_REG_MDMCFG2,
                         RADIOLIB_CC1101_DEM_DCFILT_OFF |
                             RADIOLIB_CC1101_MOD_FORMAT_ASK_OOK |
                             RADIOLIB_CC1101_SYNC_MODE_NONE);
  radio.SPIwriteRegister(RADIOLIB_CC1101_REG_IOCFG0,
                         RADIOLIB_CC1101_GDOX_SERIAL_DATA_ASYNC);
  radio.SPIwriteRegister(RADIOLIB_CC1101_REG_IOCFG2,
                         RADIOLIB_CC1101_GDOX_SERIAL_DATA_ASYNC);
  radio.SPIwriteRegister(RADIOLIB_CC1101_REG_PKTCTRL0,
                         RADIOLIB_CC1101_PKT_FORMAT_ASYNCHRONOUS |
                             RADIOLIB_CC1101_LENGTH_CONFIG_INFINITE);
  radio.SPIsendCommand(RADIOLIB_CC1101_CMD_RX);
}

static void ensureReceiving() {
  static uint32_t lastCheckMs = 0;
  uint32_t now = millis();
  if (now - lastCheckMs < 2000) {
    return;
  }
  lastCheckMs = now;

  int16_t marc = radio.SPIgetRegValue(RADIOLIB_CC1101_REG_MARCSTATE, 4, 0);
  if (marc == RADIOLIB_CC1101_MARC_STATE_RX) {
    return;
  }
  if (radio.receiveDirectAsync() == RADIOLIB_ERR_NONE) {
    finishOokRx();
  }
}

// Drop glitches, then merge edges that no longer change level.
static uint16_t compactEdges(uint32_t *us, uint8_t *level, uint16_t count) {
  if (count == 0) {
    return 0;
  }

  uint16_t kept = 1;
  for (uint16_t i = 1; i < count; i++) {
    if ((uint32_t)(us[i] - us[kept - 1]) < MIN_PULSE_US) {
      us[kept - 1] = us[i];
      level[kept - 1] = level[i];
      continue;
    }
    us[kept] = us[i];
    level[kept] = level[i];
    kept++;
  }

  uint16_t unique = 1;
  for (uint16_t i = 1; i < kept; i++) {
    if (level[i] == level[unique - 1]) {
      us[unique - 1] = us[i];
    } else {
      us[unique] = us[i];
      level[unique] = level[i];
      unique++;
    }
  }
  return unique;
}

static bool shortPulse(uint32_t duration) {
  return duration >= 200 && duration < 520;
}

static bool longPulse(uint32_t duration) {
  return duration >= 520 && duration <= 1000;
}

// A frame is a short high, then 18 bits.
// Bit 0 is a short low and a long high. Bit 1 is a long low and a short high.
// `endEdge` is the first edge that is not part of this slice.
static bool decodeAt(uint16_t start, uint16_t endEdge, uint32_t *code) {
  if ((uint16_t)(start + 37) > endEdge) {
    return false;
  }
  if (localLevel[start] != 1 ||
      !shortPulse(localUs[start + 1] - localUs[start])) {
    return false;
  }
  uint32_t span = localUs[start + 37] - localUs[start];
  if (span < 14000 || span > 26000) {
    return false;
  }

  uint32_t value = 0;
  for (uint8_t bit = 0; bit < kFrameBits; bit++) {
    uint16_t i = start + 1 + (uint16_t)bit * 2;
    if (localLevel[i] != 0 || localLevel[i + 1] != 1) {
      return false;
    }
    uint32_t low = localUs[i + 1] - localUs[i];
    uint32_t high = localUs[i + 2] - localUs[i + 1];
    value <<= 1;
    if (shortPulse(low) && longPulse(high)) {
      continue;
    }
    if (longPulse(low) && shortPulse(high)) {
      value |= 1;
      continue;
    }
    return false;
  }
  *code = value;
  return true;
}

static uint32_t highTimeUs(uint16_t count) {
  uint32_t high = 0;
  for (uint16_t i = 0; i + 1 < count; i++) {
    if (localLevel[i]) {
      high += localUs[i + 1] - localUs[i];
    }
  }
  return high;
}

// First valid frame in this capture. The later copies are the same press.
static bool decodePress(uint16_t count, uint32_t *code) {
  uint16_t kept = compactEdges(localUs, localLevel, count);
  uint16_t cursor = 0;
  while (cursor + 1 < kept) {
    uint16_t gapIndex = kept - 1;
    for (uint16_t j = cursor; j + 1 < kept; j++) {
      uint32_t dur = localUs[j + 1] - localUs[j];
      if (localLevel[j] == 0 && dur >= BURST_GAP_US) {
        gapIndex = j;
        break;
      }
      gapIndex = j + 1;
    }

    for (uint16_t i = cursor; i < gapIndex; i++) {
      if (decodeAt(i, gapIndex, code)) {
        return true;
      }
    }

    if (gapIndex >= kept - 1 || localLevel[gapIndex] != 0) {
      break;
    }
    cursor = gapIndex + 1;
  }
  return false;
}

static void waitUs(uint32_t duration) {
  while (duration > 1000) {
    delayMicroseconds(1000);
    duration -= 1000;
  }
  if (duration > 0) {
    delayMicroseconds(duration);
  }
}

static void carrier(bool on) {
  if (on) {
    GPOS = (1u << PIN_GDO0);
  } else {
    GPOC = (1u << PIN_GDO0);
  }
}

static void sendLevel(bool on, uint16_t durationUs) {
  carrier(on);
  waitUs(durationUs);
}

// One frame: start pulse, then 18 bits, MSB first.
static void sendFrame(uint32_t code) {
  sendLevel(true, kShortUs);
  for (int8_t bit = kFrameBits - 1; bit >= 0; bit--) {
    if ((code >> bit) & 1) {
      sendLevel(false, kLongUs);
      sendLevel(true, kShortUs);
    } else {
      sendLevel(false, kShortUs);
      sendLevel(true, kLongUs);
    }
  }
}

static bool waitForTx() {
  uint32_t start = millis();
  while ((uint32_t)(millis() - start) < 15) {
    if (radio.SPIgetRegValue(RADIOLIB_CC1101_REG_MARCSTATE, 4, 0) ==
        RADIOLIB_CC1101_MARC_STATE_TX) {
      return true;
    }
    delayMicroseconds(50);
  }
  return false;
}

static void restoreReceive() {
  carrier(false);
  pinMode(PIN_GDO0, INPUT);
  finishOokRx();
  noInterrupts();
  edgeCount = 0;
  edgeOverflow = false;
  interrupts();
  attachInterrupt(digitalPinToInterrupt(PIN_GDO0), onGdo0, CHANGE);
}

// Send `code` as three OOK frames. In transmit the radio stops driving GDO0,
// and this board keys the carrier on that same wire. WiFi is paused for those
// frames so its interrupts do not stretch the carrier steps, then woken again
// before this returns.
static bool transmit(uint32_t code) {
  if (otaBusy) {
    Serial.println(F("tx skipped"));
    return false;
  }
  code &= (1ul << kFrameBits) - 1;

  Serial.print(F("tx start 0x"));
  Serial.println(code, HEX);
  Serial.flush();

  detachInterrupt(digitalPinToInterrupt(PIN_GDO0));
  WiFiState savedWifi;
  bool wifiPaused = WiFi.shutdown(savedWifi);
  delay(1);

  radio.SPIsendCommand(RADIOLIB_CC1101_CMD_IDLE);
  radio.SPIwriteRegister(RADIOLIB_CC1101_REG_IOCFG0,
                         RADIOLIB_CC1101_GDOX_HIGH_Z);
  radio.SPIwriteRegister(RADIOLIB_CC1101_REG_IOCFG2,
                         RADIOLIB_CC1101_GDOX_HIGH_Z);
  radio.SPIwriteRegister(RADIOLIB_CC1101_REG_MDMCFG2,
                         RADIOLIB_CC1101_DEM_DCFILT_OFF |
                             RADIOLIB_CC1101_MOD_FORMAT_ASK_OOK |
                             RADIOLIB_CC1101_SYNC_MODE_NONE);
  radio.SPIwriteRegister(RADIOLIB_CC1101_REG_PKTCTRL0,
                         RADIOLIB_CC1101_PKT_FORMAT_ASYNCHRONOUS |
                             RADIOLIB_CC1101_LENGTH_CONFIG_INFINITE);

  pinMode(PIN_GDO0, OUTPUT);
  carrier(false);
  radio.SPIsendCommand(RADIOLIB_CC1101_CMD_TX);

  bool transmitting = waitForTx();
  if (transmitting) {
    for (uint8_t copy = 0; copy < kFrameRepeats; copy++) {
      sendFrame(code);
      carrier(false);
      if (copy + 1 < kFrameRepeats) {
        waitUs(kFrameGapUs);
      }
    }
  }

  radio.SPIsendCommand(RADIOLIB_CC1101_CMD_IDLE);
  if (wifiPaused) {
    WiFi.resumeFromShutdown(savedWifi);
    delay(1);
  }
  restoreReceive();
  Serial.println(transmitting ? F("tx done") : F("tx failed"));
  return transmitting;
}

static bool toggleLight() { return transmit(kToggleLight); }

static bool increaseFanSpeed() { return transmit(kIncreaseFanSpeed); }

static bool decreaseFanSpeed() { return transmit(kDecreaseFanSpeed); }

// Listen for one new button press. Prints it once and returns the code.
// Returns 0 when nothing new is ready. The remote's three close copies
// are the same press, so a repeat inside REPEAT_QUIET_MS is not printed again.
static uint32_t receive() {
  uint16_t count;
  uint32_t lastUs;
  bool full;

  noInterrupts();
  count = edgeCount;
  full = edgeOverflow || count >= kMaxEdges;
  lastUs = count ? edgeUs[count - 1] : 0;
  interrupts();

  if (count == 0) {
    pressOpen = false;
    pressPeakRssi = -200.0f;
    ensureReceiving();
    delay(1);
    return 0;
  }

  if (!pressOpen) {
    pressOpen = true;
    pressStartMs = millis();
  }

  float rssi = radio.getRSSI();
  if (rssi > pressPeakRssi) {
    pressPeakRssi = rssi;
  }

  // Keep collecting until the carrier has been quiet, or the edge buffer fills.
  bool quiet = (uint32_t)(micros() - lastUs) >= PRESS_GAP_US;
  if (!quiet && !full) {
    return 0;
  }

  noInterrupts();
  count = edgeCount;
  if (count > kMaxEdges) {
    count = kMaxEdges;
  }
  for (uint16_t i = 0; i < count; i++) {
    localUs[i] = edgeUs[i];
    localLevel[i] = edgeLevel[i];
  }
  edgeCount = 0;
  edgeOverflow = false;
  interrupts();

  float peak = pressPeakRssi;
  uint32_t started = pressStartMs;
  pressOpen = false;
  pressPeakRssi = -200.0f;

  if (peak < PRESS_MIN_PEAK_DBM || highTimeUs(count) < PRESS_MIN_HIGH_US) {
    return 0;
  }

  uint32_t code = 0;
  if (!decodePress(count, &code)) {
    return 0;
  }
  if (code == lastReportCode &&
      (uint32_t)(millis() - lastReportMs) < REPEAT_QUIET_MS) {
    return 0;
  }

  lastReportCode = code;
  lastReportMs = millis();
  Serial.print(F("t="));
  Serial.print(started);
  Serial.print(F(" 0x"));
  Serial.println(code, HEX);
  return code;
}

static bool authorized() {
  if (!server.hasHeader("Authorization")) {
    return false;
  }
  String expected = String(F("Bearer ")) + API_TOKEN;
  return server.header("Authorization") == expected;
}

static void sendJson(int status, const String &body) {
  server.send(status, "application/json", body + '\n');
}

static String jsonBody(bool ok, const char *command, uint32_t code,
                       const char *error) {
  String body = String(F("{\"ok\":")) + (ok ? F("true") : F("false"));
  body += F(",\"command\":\"");
  body += command;
  body += F("\",\"code\":\"0x");
  body += String(code, HEX);
  body += '"';
  if (error != nullptr) {
    body += F(",\"error\":\"");
    body += error;
    body += '"';
  }
  body += '}';
  return body;
}

static void handleAction(const char *command, uint32_t code, bool (*action)()) {
  if (!authorized()) {
    sendJson(401, String(F("{\"ok\":false,\"error\":\"unauthorized\"}")));
    return;
  }
  bool ok = action();
  sendJson(ok ? 200 : 500,
           jsonBody(ok, command, code, ok ? nullptr : "transmit failed"));
}

static void handleToggleLight() {
  handleAction("toggleLight", kToggleLight, toggleLight);
}

static void handleIncreaseFanSpeed() {
  handleAction("increaseFanSpeed", kIncreaseFanSpeed, increaseFanSpeed);
}

static void handleDecreaseFanSpeed() {
  handleAction("decreaseFanSpeed", kDecreaseFanSpeed, decreaseFanSpeed);
}

// The radio is ready when the same chip is still answering and it is in
// receive. Transmit starts from that state. WiFi is not part of this check:
// this handler only runs when the network call has already arrived.
static const char *radioStatus() {
  int16_t version = radio.getChipVersion();
  if (version < 0 || version != radioVersion) {
    return "radio not detected";
  }
  int16_t marc = radio.SPIgetRegValue(RADIOLIB_CC1101_REG_MARCSTATE, 4, 0);
  if (marc != RADIOLIB_CC1101_MARC_STATE_RX) {
    return "radio not receiving";
  }
  return "ready";
}

static void handleStatus() {
  if (!authorized()) {
    sendJson(401, String(F("{\"ok\":false,\"error\":\"unauthorized\"}")));
    return;
  }

  const char *status = radioStatus();
  bool ready = strcmp(status, "ready") == 0;
  String body = String(F("{\"ok\":")) + (ready ? F("true") : F("false"));
  body += F(",\"version\":\"");
  body += sketchVersion;
  body += F("\",\"radio\":\"0x");
  body += String(radioVersion, HEX);
  body += F("\",\"status\":\"");
  body += status;
  body += F("\"}");
  sendJson(200, body);
}

static void connectWifi() {
  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

  uint32_t start = millis();
  while (WiFi.status() != WL_CONNECTED) {
    if ((uint32_t)(millis() - start) > 20000) {
      Serial.println(F("WiFi not connected"));
      while (true) {
        serviceNetwork();
        delay(1);
      }
    }
    delay(250);
  }
  Serial.println(WiFi.localIP());
}

static void startRadio() {
  int16_t state = radio.begin(RF_FREQUENCY_MHZ, BIT_RATE_KBPS, 5.0f,
                              RX_BANDWIDTH_KHZ, 10, 16);
  int16_t version = state == RADIOLIB_ERR_NONE ? radio.getChipVersion() : -1;
  bool detected = version == RADIOLIB_CC1101_VERSION_CURRENT ||
                  version == RADIOLIB_CC1101_VERSION_LEGACY ||
                  version == RADIOLIB_CC1101_VERSION_CLONE;
  if (!detected) {
    Serial.println(F("Radio not detected"));
    while (true) {
      serviceNetwork();
      delay(1);
    }
  }

  radioVersion = (uint8_t)version;
  Serial.print(F("Radio detected 0x"));
  Serial.println(radioVersion, HEX);

  state = configureOok();
  if (state != RADIOLIB_ERR_NONE) {
    halt(F("OOK setup"), state);
  }
  state = radio.receiveDirectAsync();
  if (state != RADIOLIB_ERR_NONE) {
    halt(F("receive"), state);
  }
  finishOokRx();

  pinMode(PIN_GDO0, INPUT);
  attachInterrupt(digitalPinToInterrupt(PIN_GDO0), onGdo0, CHANGE);
  radioListening = true;
}

static void startApi() {
  server.on("/api/status", HTTP_ANY, handleStatus);
  server.on("/api/light/toggle", HTTP_POST, handleToggleLight);
  server.on("/api/fan/increase", HTTP_POST, handleIncreaseFanSpeed);
  server.on("/api/fan/decrease", HTTP_POST, handleDecreaseFanSpeed);
  server.begin();
  apiStarted = true;
}

static void pauseRadioForOta() {
  if (!radioListening) {
    return;
  }
  detachInterrupt(digitalPinToInterrupt(PIN_GDO0));
  radio.SPIsendCommand(RADIOLIB_CC1101_CMD_IDLE);
}

static void printOtaError(ota_error_t error) {
  if (error == OTA_AUTH_ERROR) {
    Serial.println(F("OTA auth failed"));
  } else if (error == OTA_BEGIN_ERROR) {
    Serial.println(F("OTA begin failed"));
  } else if (error == OTA_CONNECT_ERROR) {
    Serial.println(F("OTA connect failed"));
  } else if (error == OTA_RECEIVE_ERROR) {
    Serial.println(F("OTA receive failed"));
  } else if (error == OTA_END_ERROR) {
    Serial.println(F("OTA end failed"));
  } else {
    Serial.println(F("OTA error"));
  }
}

// Advertise emhette.local for both the API and Arduino IDE uploads.
// ArduinoOTA.begin() starts mDNS, so startApi does not call MDNS.begin again.
// The upload password is API_TOKEN from secrets.h.
static void startOta() {
  ArduinoOTA.setHostname("emhette");
  ArduinoOTA.setPassword(API_TOKEN);
  ArduinoOTA.onStart([]() {
    otaBusy = true;
    Serial.println(F("OTA start"));
    pauseRadioForOta();
  });
  ArduinoOTA.onEnd([]() { Serial.println(F("OTA end")); });
  ArduinoOTA.onProgress([](unsigned int progress, unsigned int total) {
    static unsigned int lastPercent = 101;
    if (total == 0) {
      return;
    }
    unsigned int percent = progress * 100 / total;
    if (percent == lastPercent) {
      return;
    }
    lastPercent = percent;
    Serial.print(F("OTA "));
    Serial.println(percent);
  });
  ArduinoOTA.onError([](ota_error_t error) {
    printOtaError(error);
    otaBusy = false;
    if (radioListening) {
      restoreReceive();
    }
  });
  ArduinoOTA.begin();
  otaStarted = true;
}

void setup() {
  Serial.begin(115200);
  delay(300);

  connectWifi();
  startOta();
  startRadio();
  startApi();
  Serial.print(F("Ready - running version("));
  Serial.print(sketchVersion);
  Serial.println(")");
}

void loop() {
  ArduinoOTA.handle();
  server.handleClient();
  MDNS.update();
  receive();
}
