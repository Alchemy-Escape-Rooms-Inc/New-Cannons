#include <Adafruit_VL6180X.h>
#include <VL53L0X.h>
#include <ArduinoOTA.h>
#include <PubSubClient.h>
#include <WiFi.h>
#include <Wire.h>
#include <esp_task_wdt.h>  // For watchdog timer

#include <Arduino.h>
#include "boardkit.hpp"

#include "config/MqttConfig.h"
#include "state/CannonStateView.h"
#include "state/ControllerState.h"
#include "telemetry/CannonTelemetry.h"
#include "telemetry/ControllerTelemetrySource.h"

#ifdef FIRE_LEDS
#include "fx/FireLeds.h"
fx::FireLeds fireLeds(manifest::FIRE_LED_PIN, manifest::FIRE_LED_COUNT);
#define FIRE_LEDS_BEGIN()   fireLeds.begin()
#define FIRE_LEDS_TRIGGER() fireLeds.trigger()
#define FIRE_LEDS_TICK()    fireLeds.tick()
#define FIRE_LEDS_ON()      fireLeds.on()
#define FIRE_LEDS_OFF()     fireLeds.off()
#define FIRE_LEDS_SOLID(r,g,b) fireLeds.solid(r,g,b)
#else
#define FIRE_LEDS_ON()
#define FIRE_LEDS_OFF()
#define FIRE_LEDS_SOLID(r,g,b)
#define FIRE_LEDS_BEGIN()
#define FIRE_LEDS_TRIGGER()
#define FIRE_LEDS_TICK()
#endif

// ============================================================================
// VERSION - Sourced from MANIFEST.h (single source of truth)
// ============================================================================
#define VERSION manifest::FIRMWARE_VERSION

// ============================================================================
// CONFIGURATION CONSTANTS — Sourced from MANIFEST.h (single source of truth)
// ============================================================================
// All values below are pulled from the manifest. To change any value,
// edit MANIFEST.h — not this file. This bridge exists so that every
// reference to config:: throughout main.cpp continues to work unchanged.
// ============================================================================
namespace config {
  // Cannon Identity — sourced from manifest
  constexpr uint8_t CANNON_ID = manifest::CANNON_ID;

  // Filter coefficients — sourced from manifest
  constexpr float DISTANCE_FILTER_ALPHA = manifest::DISTANCE_FILTER_ALPHA;
  constexpr float ANGLE_FILTER_ALPHA = manifest::ANGLE_FILTER_ALPHA;

  // Change detection thresholds — sourced from manifest
  constexpr float MAX_ANGLE_JUMP_DEG = manifest::MAX_ANGLE_JUMP_DEG;
  constexpr int MIN_ANGLE_CHANGE_DEG = manifest::MIN_ANGLE_CHANGE_DEG;
  constexpr uint8_t MIN_DISTANCE_CHANGE_MM = manifest::MIN_DISTANCE_CHANGE_MM;

  // Angle amplification — sourced from manifest
  constexpr float ANGLE_REST_DEG = manifest::ANGLE_REST_DEG;
  constexpr float ANGLE_AMPLIFICATION = manifest::ANGLE_AMPLIFICATION;

  // Timing — sourced from manifest
  constexpr uint32_t STATUS_REPORT_INTERVAL_MS = manifest::STATUS_REPORT_INTERVAL_MS;
  constexpr uint32_t WATCHTOWER_HEARTBEAT_MS = manifest::WATCHTOWER_HEARTBEAT_MS;
  constexpr uint32_t STARTUP_SETTLE_MS = manifest::STARTUP_SETTLE_MS;
  constexpr uint32_t MQTT_RECONNECT_CHECK_MS = manifest::MQTT_RECONNECT_CHECK_MS;
  constexpr uint32_t WATCHDOG_TIMEOUT_S = manifest::WATCHDOG_TIMEOUT_S;

  // Hardware — sourced from manifest
  constexpr int BUTTON_PIN = manifest::BUTTON_PIN;
  constexpr int BUTTON_DEBOUNCE_MS = manifest::BUTTON_DEBOUNCE_MS;
  constexpr uint8_t ALS_FALLBACK_ADDR = manifest::ALS_FALLBACK_ADDR;
  constexpr int I2C_SDA_PIN = manifest::I2C_SDA_PIN;
  constexpr int I2C_SCL_PIN = manifest::I2C_SCL_PIN;
  constexpr uint32_t I2C_FREQUENCY = manifest::I2C_FREQUENCY;

  // VL6180X Error Codes — sourced from manifest
  constexpr uint8_t VL6180X_ERR_ECE_FAIL = manifest::VL6180X_ERR_ECE_FAIL;
  constexpr uint8_t VL6180X_ERR_VCSEL_WD = manifest::VL6180X_ERR_VCSEL_WD;
}

// ============================================================================
// STATE MANAGEMENT
// ============================================================================
enum class ResetState { IDLE, PENDING, IN_PROGRESS };
static ResetState resetState = ResetState::IDLE;
static unsigned long resetStartTime = 0;

// Boot grace period for the Watchtower RESET command.
// PubSubClient's callback does NOT expose the MQTT retain bit, so we cannot test
// msg.retained directly. A RETAINED "RESET" sitting on .../command is replayed by
// the broker the instant we (re)subscribe — i.e. within milliseconds of connect —
// and would reboot us forever (the Cannon2 reboot loop). A real operator RESET is
// always sent while the board has been up and running. So we IGNORE any RESET that
// arrives within RESET_GRACE_MS of the last MQTT connect: the retained replay is
// blocked, a genuine RESET (seconds+ after boot) still works. lastMqttConnectMs is
// stamped at every successful connect/subscribe (setup + reconnection).
static unsigned long lastMqttConnectMs = 0;
static const unsigned long RESET_GRACE_MS = 8000;  // 8s after connect

// ============================================================================
// FORWARD DECLARATIONS
// ============================================================================
void sendStartupStatus();
void scanI2CDevices();
void handleReset();
void handleMqttReconnection();
void onMqttMessage(char *topic, byte *payload, unsigned int length);
void sendWatchtowerStatus();
void watchtowerHeartbeat();

// Watchtower Protocol Topics
char WATCHTOWER_COMMAND_TOPIC[64];  // MermaidsTale/Cannon1/command
char WATCHTOWER_STATUS_TOPIC[64];   // MermaidsTale/Cannon1/status
char WATCHTOWER_LOG_TOPIC[64];      // MermaidsTale/Cannon1/log
// v3.5.0: Unreal publishes this only when a virtual cannonball really leaves the
// cannon (it was loaded AND the rope was pulled). It drives the muzzle-flash lights.
char UNREAL_SHOT_TOPIC[64];         // MermaidsTale/Unreal/CannonShot1
uint32_t lastWatchtowerHeartbeat = 0;

// Helper function to build cannon-specific topics
void buildCannonTopic(char* out, size_t cap, const char* suffix) {
  snprintf(out, cap, "MermaidsTale/Cannon%d/%s", config::CANNON_ID, suffix);
}

// ============================================================================
// GLOBAL OBJECTS
// ============================================================================
static uint8_t detectedALS_ADDR = 0x00;
static bool alsAddressDetected = false;

Adafruit_VL6180X distanceSensor = Adafruit_VL6180X();
VL53L0X distanceSensor53;  // v3.4.0: look-alike ToF at the same address 0x29
enum class TofChip : uint8_t { None, VL6180X, VL53L0X };
static TofChip tofChip = TofChip::None;
bool vl6180xInitialized = false;  // "ToF ready" (either chip); name kept for status/WatchTower

static const char* tofChipName() {
  switch (tofChip) {
    case TofChip::VL6180X: return "VL6180X";
    case TofChip::VL53L0X: return "VL53L0X";
    default: return "none";
  }
}

// Bring up whichever ToF is fitted at 0x29: VL6180X first, then VL53L0X.
static bool tofBegin() {
  tofChip = TofChip::None;
  if (distanceSensor.begin()) { tofChip = TofChip::VL6180X; return true; }
  distanceSensor53.setTimeout(100);
  if (distanceSensor53.init()) {
    distanceSensor53.setMeasurementTimingBudget(33000);
    distanceSensor53.startContinuous(0);
    tofChip = TofChip::VL53L0X;
    return true;
  }
  return false;
}

// One reading. Returns true with mm (0..255, clamped) when a target is in range.
static bool tofRead(uint8_t &mm, uint8_t &rawStatus) {
  if (tofChip == TofChip::VL6180X) {
    mm = distanceSensor.readRange();
    rawStatus = distanceSensor.readRangeStatus();
    return rawStatus == VL6180X_ERROR_NONE;
  }
  if (tofChip == TofChip::VL53L0X) {
    uint16_t r = distanceSensor53.readRangeContinuousMillimeters();
    if (distanceSensor53.timeoutOccurred() || r >= 8190) { rawStatus = 99; mm = 0; return false; }
    rawStatus = VL6180X_ERROR_NONE;
    mm = (r > 255) ? 255 : (uint8_t)r;
    return true;
  }
  rawStatus = 99; mm = 0; return false;
}
bool als31300Initialized = false;
bool g_bootBusFree = true;   // v3.5.7: result of the boot-time I2C bus clear
ALS31300::Sensor als(config::ALS_FALLBACK_ADDR);

Controller ctrl(
  BoardPins::DevKitS3_DefaultI2C(config::I2C_SDA_PIN, config::I2C_SCL_PIN, config::I2C_FREQUENCY),
  config::BUTTON_PIN,
  Pull::Up,
  ActivePolarity::ActiveLow,
  config::BUTTON_DEBOUNCE_MS
);

ctl::State gstate;
ControllerTelemetrySource tSource(gstate);
WiFiClient wifiClient;
PubSubClient pubSubClient(wifiClient);
ArduinoPubSubClientAdapter mqttAdapter(pubSubClient);

static float getAngleDeg(const ctl::State &s) { return s.getAngleDeg(); }
static bool getLoaded(const ctl::State &s) { return s.getLoaded(); }
static bool getFired(const ctl::State &s) { return s.getFired(); }

cannon::StateView<ctl::State> cView(gstate, &getAngleDeg, &getLoaded, &getFired);

// Build base topic for this cannon - initialized in setup()
char cannonBaseTopic[64] = {0};

// Live sensor snapshot for remote diagnostics: updated every loop, reported by
// sendWatchtowerStatus() so STATUS over MQTT shows what the board actually
// reads (rope-pull button + ball-distance) without a serial cable.
static int  g_liveAngleDeg   = 0;
static int  g_liveDistanceMm = 0;
static bool g_liveDistanceOk = false;
static bool g_liveButton     = false;

telem::TelemetryConfig tcfg{
    cannonBaseTopic,
    "state",
    "changes",
    true,
    0
};
telem::TelemetryPublisher tPub(mqttAdapter, tSource, tcfg);

integ::CannonTelemetry cannonPub(mqttAdapter, "MermaidsTale");

// ============================================================================
// MQTT MESSAGE HANDLER
// ============================================================================
void onMqttMessage(char *topic, byte *payload, unsigned int length) {
  char message[128];
  size_t len = (length < sizeof(message) - 1) ? length : sizeof(message) - 1;
  memcpy(message, payload, len);
  message[len] = '\0';

  String topicStr = String(topic);

  // Build expected topics for this cannon
  char resetTopic[64], statusTopic[64];
  buildCannonTopic(resetTopic, sizeof(resetTopic), "reset");
  buildCannonTopic(statusTopic, sizeof(statusTopic), "status");

  // Unreal fired a real cannonball from this cannon -> muzzle flash. A message
  // arriving right after (re)connect is a replay, not a shot: ignore it.
  if (topicStr == UNREAL_SHOT_TOPIC) {
    if (strcmp(message, "triggered") == 0 && millis() - lastMqttConnectMs >= RESET_GRACE_MS) {
      FIRE_LEDS_TRIGGER();
      Serial.println("[FX] Unreal CannonShot -> muzzle flash");
    }
    return;
  }

  // ════════════════════════════════════════════════════════════════════════
  // WATCHTOWER PROTOCOL COMMANDS - /command topic
  // ════════════════════════════════════════════════════════════════════════
  if (topicStr == WATCHTOWER_COMMAND_TOPIC) {
    // v3.4.1: an empty payload is WatchTower's retained-erase (it blanks commands M3
    // left retained) - not a command. Ignore silently (was "Unknown command:" noise).
    if (len == 0) return;

    // PING - Health check
    if (strcmp(message, "PING") == 0) {
      mqttAdapter.publish(WATCHTOWER_COMMAND_TOPIC, "PONG", false, 0);
      Serial.println("[Watchtower] PING -> PONG");
      return;
    }

    // STATUS - Report current state
    if (strcmp(message, "STATUS") == 0) {
      sendWatchtowerStatus();
      mqttAdapter.publish(WATCHTOWER_COMMAND_TOPIC, "OK", false, 0);
      Serial.println("[Watchtower] STATUS -> OK");
      return;
    }

    // RESET - Reboot the device
    if (strcmp(message, "RESET") == 0) {
      // Reject a RESET that lands inside the post-connect grace window: it is
      // almost certainly a RETAINED RESET the broker replayed on subscribe, not a
      // live operator command. Acting on it would reboot-loop the board. (We can't
      // read the retain bit directly through PubSubClient — see RESET_GRACE_MS.)
      if (millis() - lastMqttConnectMs < RESET_GRACE_MS) {
        mqttAdapter.publish(WATCHTOWER_LOG_TOPIC,
                            "RESET ignored (retained replay within boot grace)", false, 0);
        Serial.println("[Watchtower] RESET ignored — within boot grace (retained replay)");
        return;
      }
      mqttAdapter.publish(WATCHTOWER_COMMAND_TOPIC, "OK", false, 0);
      mqttAdapter.publish(WATCHTOWER_LOG_TOPIC, "RESET command received - rebooting...", false, 0);
      Serial.println("[Watchtower] RESET -> Rebooting...");
      delay(100);
      ESP.restart();
      return;
    }

    // PUZZLE_RESET - Reset state without rebooting
    if (strcmp(message, "PUZZLE_RESET") == 0) {
      // v3.4.1: M3 publishes every command RETAINED (hard-coded in M3), so a board
      // that reconnects mid-game gets the room-reset PUZZLE_RESET replayed and would
      // wipe its Loaded/Fired state. Same boot-grace rule as RESET.
      if (millis() - lastMqttConnectMs < RESET_GRACE_MS) {
        mqttAdapter.publish(WATCHTOWER_LOG_TOPIC,
                            "PUZZLE_RESET ignored (retained replay within boot grace)", false, 0);
        return;
      }
      cView.resetLoadedAndFired();

      // Clear the Gravity Games topics
      char loadedTopic[64], firedTopic[64];
      snprintf(loadedTopic, sizeof(loadedTopic), "MermaidsTale/Cannon%dLoaded", config::CANNON_ID);
      snprintf(firedTopic, sizeof(firedTopic), "MermaidsTale/Cannon%dFired", config::CANNON_ID);
      mqttAdapter.publish(loadedTopic, "clear", false, 0);
      mqttAdapter.publish(firedTopic, "clear", false, 0);

      mqttAdapter.publish(WATCHTOWER_COMMAND_TOPIC, "OK", false, 0);
      mqttAdapter.publish(WATCHTOWER_LOG_TOPIC, "PUZZLE_RESET -> State cleared", false, 0);
      Serial.println("[Watchtower] PUZZLE_RESET -> State cleared");
      return;
    }

    // FIRE_FX - play the muzzle-flash lights only (no Fired message to the game)
    if (strcmp(message, "FIRE_FX") == 0) {
      FIRE_LEDS_TRIGGER();
      mqttAdapter.publish(WATCHTOWER_COMMAND_TOPIC, "OK", false, 0);
      return;
    }

    // LEDS_ON / LEDS_OFF - strip solid orange and stays on (wiring check), or off
    if (strcmp(message, "LEDS_ON") == 0)  { FIRE_LEDS_ON();  mqttAdapter.publish(WATCHTOWER_COMMAND_TOPIC, "OK", false, 0); return; }
    if (strcmp(message, "LEDS_OFF") == 0) { FIRE_LEDS_OFF(); mqttAdapter.publish(WATCHTOWER_COMMAND_TOPIC, "OK", false, 0); return; }

    // LEDS_RGB r,g,b - strip solid in any colour until LEDS_OFF (v3.5.6, wiring / colour check)
    if (strncmp(message, "LEDS_RGB", 8) == 0) {
      int r = 0, g = 0, b = 0;
      if (sscanf(message + 8, " %d,%d,%d", &r, &g, &b) == 3) {
        FIRE_LEDS_SOLID(uint8_t(constrain(r, 0, 255)), uint8_t(constrain(g, 0, 255)), uint8_t(constrain(b, 0, 255)));
        mqttAdapter.publish(WATCHTOWER_COMMAND_TOPIC, "OK", false, 0);
      }
      return;
    }

    // Unknown command
    char logMsg[128];
    snprintf(logMsg, sizeof(logMsg), "Unknown command: %s", message);
    mqttAdapter.publish(WATCHTOWER_LOG_TOPIC, logMsg, false, 0);
    Serial.printf("[Watchtower] %s\n", logMsg);
    return;
  }

  // Handle reset command (legacy)
  if (topicStr == resetTopic && strcmp(message, "true") == 0) {
    Serial.printf("Reset command received for Cannon%d via MQTT\n", config::CANNON_ID);
    resetState = ResetState::PENDING;
    resetStartTime = millis();
  }

  // Handle status request (legacy)
  if (topicStr == statusTopic && strcmp(message, "request") == 0) {
    Serial.printf("Status request received for Cannon%d via MQTT\n", config::CANNON_ID);
    sendStartupStatus();
  }
}

// ============================================================================
// RESET HANDLER (Non-blocking state machine)
// ============================================================================
void handleReset() {
  if (resetState == ResetState::PENDING && millis() - resetStartTime > 100) {
    resetState = ResetState::IN_PROGRESS;

    Serial.printf("Executing sensor reset for Cannon%d...\n", config::CANNON_ID);

    // Build topics for this cannon
    char sensorsTopic[64], resetTopic[64];
    buildCannonTopic(sensorsTopic, sizeof(sensorsTopic), "sensors");
    buildCannonTopic(resetTopic, sizeof(resetTopic), "reset");

    // Reset sensor states
    vl6180xInitialized = false;
    als31300Initialized = false;

    // Reinitialize VL6180X
    if (tofBegin()) {
      vl6180xInitialized = true;
      char m[48]; snprintf(m, sizeof(m), "%s reset OK", tofChipName());
      Serial.println(m);
      mqttAdapter.publish(sensorsTopic, m, false, 0);
    } else {
      Serial.println("VL6180X reset failed");
      mqttAdapter.publish(sensorsTopic, "VL6180X reset failed", false, 0);
    }

    // Reinitialize ALS31300
    uint8_t alsAddr = alsAddressDetected ? detectedALS_ADDR : config::ALS_FALLBACK_ADDR;
    als = ALS31300::Sensor(alsAddr);

    if (als.update()) {
      als31300Initialized = true;
      Serial.println("ALS31300 reset successful");
      mqttAdapter.publish(sensorsTopic, "ALS31300 reset OK", false, 0);
    } else {
      Serial.println("ALS31300 reset failed");
      mqttAdapter.publish(sensorsTopic, "ALS31300 reset failed", false, 0);
    }

    mqttAdapter.publish(resetTopic, "complete", false, 0);
    Serial.println("Reset complete");

    // Send updated status report after reset
    delay(100); // Brief pause to ensure MQTT messages are sent
    sendStartupStatus();

    resetState = ResetState::IDLE;
  }
}

// ============================================================================
// MQTT RECONNECTION HANDLER
// ============================================================================
void handleMqttReconnection() {
  static unsigned long lastMqttCheck = 0;

  if (millis() - lastMqttCheck > config::MQTT_RECONNECT_CHECK_MS) {
    lastMqttCheck = millis();

    if (!mqttAdapter.connected()) {
      Serial.printf("MQTT disconnected for Cannon%d, attempting reconnect...\n", config::CANNON_ID);

      if (mqttAdapter.connect()) {
        // Build topics for this cannon
        char resetTopic[64], statusTopic[64];
        buildCannonTopic(resetTopic, sizeof(resetTopic), "reset");
        buildCannonTopic(statusTopic, sizeof(statusTopic), "status");

        // Resubscribe after reconnection
        mqttAdapter.subscribe(resetTopic, 0);
        mqttAdapter.subscribe(statusTopic, 0);
        mqttAdapter.subscribe(WATCHTOWER_COMMAND_TOPIC, 0);
#ifdef FIRE_LEDS
        mqttAdapter.subscribe(UNREAL_SHOT_TOPIC, 0);
#endif
        // Restart the RESET grace window: a retained RESET will be replayed right
        // now on resubscribe and must be ignored.
        lastMqttConnectMs = millis();
        Serial.printf("MQTT reconnected for Cannon%d and resubscribed\n", config::CANNON_ID);

        // Republish online status
        mqttAdapter.publish(WATCHTOWER_STATUS_TOPIC, "ONLINE", true, 0);
      } else {
        Serial.println("MQTT reconnection failed");
      }
    }
  }
}

// ============================================================================
// STARTUP STATUS (Fixed string concatenation issues)
// ============================================================================
void sendStartupStatus() {
  Serial.printf("=== Cannon%d Startup Status ===\n", config::CANNON_ID);

  char statusMsg[256];
  char detailedMsg[512];
  int statusLen = 0;
  int detailLen = 0;
  bool allGood = true;

  statusLen += snprintf(statusMsg + statusLen, sizeof(statusMsg) - statusLen,
                        "Cannon%d online - ", config::CANNON_ID);

  // Check WiFi
  if (WiFi.status() == WL_CONNECTED) {
    statusLen += snprintf(statusMsg + statusLen, sizeof(statusMsg) - statusLen, "WiFi ✓ ");
    detailLen += snprintf(detailedMsg + detailLen, sizeof(detailedMsg) - detailLen,
                         "WiFi: Connected to %s (IP: %s) | ",
                         WiFi.SSID().c_str(), WiFi.localIP().toString().c_str());
    Serial.printf("✓ WiFi connected to %s (IP: %s)\n",
                  WiFi.SSID().c_str(), WiFi.localIP().toString().c_str());
  } else {
    statusLen += snprintf(statusMsg + statusLen, sizeof(statusMsg) - statusLen, "WiFi ✗ ");

    const char* wifiErrorMsg = "Unknown error";
    if (WiFi.status() == WL_NO_SSID_AVAIL) wifiErrorMsg = "Network not found";
    else if (WiFi.status() == WL_CONNECT_FAILED) wifiErrorMsg = "Connection failed";
    else if (WiFi.status() == WL_CONNECTION_LOST) wifiErrorMsg = "Connection lost";

    detailLen += snprintf(detailedMsg + detailLen, sizeof(detailedMsg) - detailLen,
                         "WiFi: Failed - %s | ", wifiErrorMsg);
    Serial.printf("✗ WiFi: %s\n", wifiErrorMsg);
    allGood = false;
  }

  // Check MQTT
  if (mqttAdapter.connected()) {
    statusLen += snprintf(statusMsg + statusLen, sizeof(statusMsg) - statusLen, "MQTT ✓ ");
    detailLen += snprintf(detailedMsg + detailLen, sizeof(detailedMsg) - detailLen,
                         "MQTT: Connected and subscribed | ");
    Serial.println("✓ MQTT connected and ready");
  } else {
    statusLen += snprintf(statusMsg + statusLen, sizeof(statusMsg) - statusLen, "MQTT ✗ ");
    detailLen += snprintf(detailedMsg + detailLen, sizeof(detailedMsg) - detailLen,
                         "MQTT: Disconnected | ");
    Serial.println("✗ MQTT: Disconnected");
    allGood = false;
  }

  // Check VL6180X
  if (vl6180xInitialized) {
    statusLen += snprintf(statusMsg + statusLen, sizeof(statusMsg) - statusLen, "Distance ✓ ");
    detailLen += snprintf(detailedMsg + detailLen, sizeof(detailedMsg) - detailLen,
                         "ToF: %s online at 0x29 | ", tofChipName());
    Serial.println("✓ VL6180X distance sensor ready");
  } else {
    statusLen += snprintf(statusMsg + statusLen, sizeof(statusMsg) - statusLen, "Distance ✗ ");
    Wire.beginTransmission(0x29);
    uint8_t vl_error = Wire.endTransmission();

    const char* distError = (vl_error != 0)
      ? "Not responding on I2C - Check wiring"
      : "I2C OK but init failed";

    detailLen += snprintf(detailedMsg + detailLen, sizeof(detailedMsg) - detailLen,
                         "VL6180X: %s | ", distError);
    Serial.printf("✗ VL6180X: %s\n", distError);
    allGood = false;
  }

  // Check ALS31300
  if (als31300Initialized) {
    statusLen += snprintf(statusMsg + statusLen, sizeof(statusMsg) - statusLen, "Angle ✓ ");
    uint8_t usedAddr = alsAddressDetected ? detectedALS_ADDR : config::ALS_FALLBACK_ADDR;
    detailLen += snprintf(detailedMsg + detailLen, sizeof(detailedMsg) - detailLen,
                         "ALS31300: Online at 0x%02X | ", usedAddr);
    Serial.printf("✓ ALS31300 angle sensor ready at 0x%02X\n", usedAddr);
  } else {
    statusLen += snprintf(statusMsg + statusLen, sizeof(statusMsg) - statusLen, "Angle ✗ ");
    const char* angleError = alsAddressDetected
      ? "Detected but not responding"
      : "No device detected";

    detailLen += snprintf(detailedMsg + detailLen, sizeof(detailedMsg) - detailLen,
                         "ALS31300: %s | ", angleError);
    Serial.printf("✗ ALS31300: %s\n", angleError);
    allGood = false;
  }

  // Final status
  if (allGood) {
    statusLen += snprintf(statusMsg + statusLen, sizeof(statusMsg) - statusLen,
                         "- Ready to fire! 🎯");
    Serial.println("🎯 All systems ready!");
  } else {
    statusLen += snprintf(statusMsg + statusLen, sizeof(statusMsg) - statusLen,
                         "- Issues detected");
    Serial.println("⚠️ Issues detected");
  }

  // Send to MQTT
  if (mqttAdapter.connected()) {
    char statusTopic[64], diagnosticsTopic[64];
    buildCannonTopic(statusTopic, sizeof(statusTopic), "status");
    buildCannonTopic(diagnosticsTopic, sizeof(diagnosticsTopic), "diagnostics");

    mqttAdapter.publish(statusTopic, statusMsg, true, 0);
    mqttAdapter.publish(diagnosticsTopic, detailedMsg, true, 0);
    Serial.println("Status messages sent via MQTT");
  }

  Serial.println("===============================");
}

// ============================================================================
// I2C SCANNER (Improved ALS detection)
// ============================================================================
void scanI2CDevices() {
  Serial.println("\nScanning I2C bus...");

  char i2cTopic[64];
  buildCannonTopic(i2cTopic, sizeof(i2cTopic), "i2c");
  mqttAdapter.publish(i2cTopic, "Scanning I2C bus...", false, 0);

  int deviceCount = 0;
  alsAddressDetected = false;

  for (uint8_t address = 1; address < 127; address++) {
    Wire.beginTransmission(address);
    uint8_t error = Wire.endTransmission();

    if (error == 0) {
      char deviceMsg[128];
      int msgLen = snprintf(deviceMsg, sizeof(deviceMsg),
                           "I2C device found at address 0x%02X", address);

      // Identify known devices
      if (address == 0x29) {
        msgLen += snprintf(deviceMsg + msgLen, sizeof(deviceMsg) - msgLen,
                          " (VL6180X)");
      }
      // ALS31300 can be at 0x01 or 0x60-0x6F depending on programming
      else if (address == 0x01 || (address >= 0x60 && address <= 0x6F)) {
        // Try to verify this is actually an ALS31300
        Wire.beginTransmission(address);
        Wire.write(0x00);
        if (Wire.endTransmission() == 0) {
          detectedALS_ADDR = address;
          alsAddressDetected = true;
          msgLen += snprintf(deviceMsg + msgLen, sizeof(deviceMsg) - msgLen,
                            " (ALS31300 detected!)");
          Serial.printf("*** ALS31300 found at address 0x%02X ***\n", address);
        } else {
          msgLen += snprintf(deviceMsg + msgLen, sizeof(deviceMsg) - msgLen,
                            " (Possible ALS31300)");
        }
      }

      Serial.println(deviceMsg);
      mqttAdapter.publish(i2cTopic, deviceMsg, false, 0);
      deviceCount++;
    }
  }

  char resultMsg[128];
  if (deviceCount == 0) {
    snprintf(resultMsg, sizeof(resultMsg),
             "No I2C devices found! Check wiring.");
    Serial.println(resultMsg);
  } else {
    snprintf(resultMsg, sizeof(resultMsg),
             "Found %d I2C device(s)%s", deviceCount,
             alsAddressDetected ? " - ALS31300 detected" : "");
    Serial.println(resultMsg);
  }

  mqttAdapter.publish(i2cTopic, resultMsg, false, 0);
  Serial.println();
}

// ============================================================================
// WATCHTOWER PROTOCOL - Status Report
// ============================================================================
void sendWatchtowerStatus() {
  char status[256];
  snprintf(status, sizeof(status),
    "ONLINE | v%s | VL6180X:%s | ALS31300:%s | Angle:%d | Dist:%dmm(%s) | Btn:%s | Uptime:%lums | ToF:%s | IP:%s | OTA:3232%s",
    VERSION,
    vl6180xInitialized ? "OK" : "FAIL",
    als31300Initialized ? "OK" : "FAIL",
    g_liveAngleDeg,
    g_liveDistanceMm,
    g_liveDistanceOk ? "valid" : "no-target",
    g_liveButton ? "PRESSED" : "open",
    millis(),
    tofChipName(),
    WiFi.localIP().toString().c_str(),
#ifdef FIRE_LEDS
    " | FireLEDs:GPIO38x24"
#ifdef FIRE_LED_RGBW
    "-RGBW"
#endif
#else
    ""
#endif
  );

  mqttAdapter.publish(WATCHTOWER_STATUS_TOPIC, status, true, 0);
  Serial.printf("[Watchtower] %s\n", status);
}

// ============================================================================
// WATCHTOWER PROTOCOL - 5-Minute Heartbeat
// ============================================================================
void watchtowerHeartbeat() {
  if (millis() - lastWatchtowerHeartbeat >= config::WATCHTOWER_HEARTBEAT_MS) {
    lastWatchtowerHeartbeat = millis();
    sendWatchtowerStatus();
  }
}

// ============================================================================
// SETUP
// ============================================================================
void setup() {
  Serial.begin(115200);
  FIRE_LEDS_BEGIN();   // strip dark at boot
  delay(config::STARTUP_SETTLE_MS);
  Serial.printf("Starting Cannon%d System...\n", config::CANNON_ID);

  // Initialize cannonBaseTopic string
  snprintf(cannonBaseTopic, sizeof(cannonBaseTopic), "MermaidsTale/Cannon%d", config::CANNON_ID);

  // Initialize Watchtower Protocol topics
  snprintf(WATCHTOWER_COMMAND_TOPIC, sizeof(WATCHTOWER_COMMAND_TOPIC),
           "MermaidsTale/Cannon%d/command", config::CANNON_ID);
  snprintf(WATCHTOWER_STATUS_TOPIC, sizeof(WATCHTOWER_STATUS_TOPIC),
           "MermaidsTale/Cannon%d/status", config::CANNON_ID);
  snprintf(WATCHTOWER_LOG_TOPIC, sizeof(WATCHTOWER_LOG_TOPIC),
           "MermaidsTale/Cannon%d/log", config::CANNON_ID);
  snprintf(UNREAL_SHOT_TOPIC, sizeof(UNREAL_SHOT_TOPIC),
           "MermaidsTale/Unreal/CannonShot%d", config::CANNON_ID);

  // Enable watchdog timer
  esp_task_wdt_config_t wdt_cfg = {
    .timeout_ms = config::WATCHDOG_TIMEOUT_S * 1000U,
    .idle_core_mask = (1U << 0) | (1U << 1),
    .trigger_panic = true,
  };
  esp_task_wdt_reconfigure(&wdt_cfg);  // Arduino core inits TWDT first; reconfigure to our timeout
  esp_task_wdt_add(NULL);
  Serial.printf("Watchdog timer enabled (%ds timeout)\n", config::WATCHDOG_TIMEOUT_S);

  ctrl.begin();
  delay(100);

  // I2C bus recovery (v3.5.7: result kept and reported on /log at boot)
  Serial.println("Attempting I2C bus recovery...");
  g_bootBusFree = ctrl.i2c().clearBus();
  if (g_bootBusFree) {
    Serial.println("I2C bus recovery successful");
  } else {
    Serial.println("I2C bus recovery failed - continuing anyway");
  }

  I2CBus::setActive(&ctrl.i2c());
  ALS31300::Sensor::setCallbacks(
      I2CBus::cbRegisterDevice, I2CBus::cbUnregisterDevice,
      I2CBus::cbChangeAddress, I2CBus::cbWrite, I2CBus::cbRead);

  // Scan I2C bus
  scanI2CDevices();

  // Connect to WiFi
  WiFi.mode(WIFI_STA);
  WiFi.begin(cfg::WIFI_SSID, cfg::WIFI_PASS);
  Serial.print("Connecting to WiFi");

  while (WiFi.status() != WL_CONNECTED) {
    delay(500);
    Serial.print(".");
  }
  Serial.println(" Connected!");

  // Over-the-air updates (mandatory since 2026-09-22): hostname Cannon<ID>, Wi-Fi password.
  {
    static char otaHost[16];
    snprintf(otaHost, sizeof(otaHost), "Cannon%d", config::CANNON_ID);
    ArduinoOTA.setHostname(otaHost);
    ArduinoOTA.setPassword(cfg::WIFI_PASS);
    ArduinoOTA.setPort(3232);
    ArduinoOTA.onStart([]() {
      char t[48]; snprintf(t, sizeof(t), "MermaidsTale/Cannon%d/log", config::CANNON_ID);
      mqttAdapter.publish(t, "OTA update starting", false, 0);
    });
    ArduinoOTA.onProgress([](unsigned int, unsigned int) { esp_task_wdt_reset(); });
    ArduinoOTA.begin();
    Serial.printf("OTA ready: %s @ %s:3232\n", otaHost, WiFi.localIP().toString().c_str());
  }

  // Connect to MQTT
  mqtt::Config mqttConfig;
  mqttConfig.brokerHost = cfg::MQTT_HOST;
  mqttConfig.brokerPort = cfg::MQTT_PORT;

  // Generate dynamic client ID: "cannon-1", "cannon-2", etc.
  static char clientId[32];
  snprintf(clientId, sizeof(clientId), "cannon-%d", config::CANNON_ID);
  mqttConfig.clientId = clientId;

  mqttAdapter.begin(mqttConfig);
  mqttAdapter.connect();
  mqttAdapter.loop();

  if (mqttAdapter.connected()) {
    Serial.println("MQTT connected");

    // Build topics for this cannon
    char resetTopic[64], statusTopic[64];
    buildCannonTopic(resetTopic, sizeof(resetTopic), "reset");
    buildCannonTopic(statusTopic, sizeof(statusTopic), "status");

    pubSubClient.setCallback(onMqttMessage);
    mqttAdapter.subscribe(resetTopic, 0);
    mqttAdapter.subscribe(statusTopic, 0);
    mqttAdapter.subscribe(WATCHTOWER_COMMAND_TOPIC, 0);
#ifdef FIRE_LEDS
    mqttAdapter.subscribe(UNREAL_SHOT_TOPIC, 0);
#endif
    // Start the RESET grace window from first connect: any retained RESET replayed
    // on this initial subscribe will be ignored for RESET_GRACE_MS.
    lastMqttConnectMs = millis();
    Serial.printf("Subscribed to Cannon%d reset, status, and command topics\n", config::CANNON_ID);

    // Publish ONLINE status
    mqttAdapter.publish(WATCHTOWER_STATUS_TOPIC, "ONLINE", true, 0);
  } else {
    Serial.println("MQTT not connected");
    Serial.printf("Broker: %s:%d\n", mqtt::Config().brokerHost, mqtt::Config().brokerPort);
  }

  // Initialize VL6180X
  Serial.println("\n=== VL6180X Initialization ===");
  Serial.println("Checking for VL6180X at address 0x29...");

  Wire.beginTransmission(0x29);
  uint8_t vl_error = Wire.endTransmission();

  if (vl_error == 0) {
    Serial.println("VL6180X detected on I2C bus!");
    if (!tofBegin()) {
      Serial.println("VL6180X detected but initialization failed!");
      vl6180xInitialized = false;
    } else {
      Serial.println("VL6180X initialized successfully!");
      vl6180xInitialized = true;
    }
  } else {
    Serial.printf("ERROR: VL6180X not responding (I2C error: %d)\n", vl_error);
    Serial.printf("Check wiring: SDA=%d, SCL=%d, 3.3V, GND\n",
                  config::I2C_SDA_PIN, config::I2C_SCL_PIN);
    vl6180xInitialized = false;
  }

  // Initialize ALS31300
  Serial.println("\n=== ALS31300 Initialization ===");

  if (alsAddressDetected) {
    Serial.printf("Using detected ALS31300 at address 0x%02X\n", detectedALS_ADDR);
    als = ALS31300::Sensor(detectedALS_ADDR);

    if (als.update()) {
      Serial.println("ALS31300 initialized successfully!");
      als31300Initialized = true;
    } else {
      Serial.println("ALS31300 detected but update failed!");
      als31300Initialized = false;
    }
  } else {
    Serial.printf("No ALS31300 detected. Trying fallback address 0x%02X\n",
                  config::ALS_FALLBACK_ADDR);

    if (als.update()) {
      Serial.println("ALS31300 initialized with fallback address!");
      als31300Initialized = true;
      detectedALS_ADDR = config::ALS_FALLBACK_ADDR;
      alsAddressDetected = true;
    } else {
      Serial.println("ERROR: No ALS31300 found at any address!");
      als31300Initialized = false;
    }
  }

  Serial.println("Setup complete");

  delay(config::STARTUP_SETTLE_MS);
  sendStartupStatus();

  // Initialize Watchtower heartbeat timer and send initial status
  lastWatchtowerHeartbeat = millis();
  sendWatchtowerStatus();
  mqttAdapter.publish(WATCHTOWER_LOG_TOPIC,
                      g_bootBusFree ? "Boot complete | I2C bus at boot: free"
                                    : "Boot complete | I2C bus at boot: SDA STUCK LOW after 9 clocks",
                      false, 0);
  Serial.printf("[Watchtower] Cannon%d ready - v%s\n", config::CANNON_ID, VERSION);
}

// ============================================================================
// SENSOR SELF-HEAL (v3.5.7)
// Until v3.5.6 the sensors were only tried at power-up (or on a manual
// /reset "true"). If the shared I2C bus jammed at boot, the cannon stayed
// blind all day (11-18 I13, and 11-26 08:14 through two games).
// Now: while either sensor is down, every SENSOR_RETRY_MS clear the bus
// (9 clocks + STOP) and retry ONLY the sensor that is down. A working sensor
// is never touched. Reported on /sensors and /log: tries 1-3, every 20th
// (about 10 min), and the moment a sensor comes back.
// ============================================================================
constexpr uint32_t SENSOR_RETRY_MS = 30000;
void autoHealSensors() {
  static uint32_t lastTry = 0;
  static uint32_t tries = 0;
  if (vl6180xInitialized && als31300Initialized) { tries = 0; return; }
  if (resetState != ResetState::IDLE) return;          // a manual reset is running
  if (millis() - lastTry < SENSOR_RETRY_MS) return;
  lastTry = millis();
  tries++;

  const bool vlWas  = vl6180xInitialized;
  const bool alsWas = als31300Initialized;
  const bool busFree = ctrl.i2c().clearBus();

  if (!vl6180xInitialized && tofBegin()) vl6180xInitialized = true;
  if (!als31300Initialized) {
    uint8_t a = alsAddressDetected ? detectedALS_ADDR : config::ALS_FALLBACK_ADDR;
    als = ALS31300::Sensor(a);
    if (als.update()) {
      als31300Initialized = true;
      detectedALS_ADDR = a;
      alsAddressDetected = true;
    }
  }
  esp_task_wdt_reset();

  const bool recovered = (!vlWas && vl6180xInitialized) || (!alsWas && als31300Initialized);
  if (recovered || tries <= 3 || tries % 20 == 0) {
    char m[160];
    snprintf(m, sizeof(m), "AUTO-HEAL try %lu: bus %s | VL6180X:%s | ALS31300:%s%s",
             (unsigned long)tries,
             busFree ? "free" : "SDA STUCK LOW",
             vl6180xInitialized ? "OK" : "FAIL",
             als31300Initialized ? "OK" : "FAIL",
             recovered ? " | RECOVERED" : "");
    Serial.println(m);
    char sensorsTopic[64];
    buildCannonTopic(sensorsTopic, sizeof(sensorsTopic), "sensors");
    mqttAdapter.publish(sensorsTopic, m, false, 0);
    mqttAdapter.publish(WATCHTOWER_LOG_TOPIC, m, false, 0);
  }
  if (recovered) sendWatchtowerStatus();
}

// ============================================================================
// MAIN LOOP
// ============================================================================
void loop() {
  // Feed the watchdog
  esp_task_wdt_reset();
  ArduinoOTA.handle();

  static unsigned long lastStatus = 0;
  static float filteredDistance = 0;
  static bool firstReading = true;

  // MQTT maintenance
  mqttAdapter.loop();
  handleMqttReconnection();
  handleReset();
  autoHealSensors();
  watchtowerHeartbeat();

  ctrl.pollButton();

  // Read distance sensor
  uint8_t mm = 0;
  uint8_t stat = VL6180X_ERROR_NONE;
  static uint8_t lastDistanceError = VL6180X_ERROR_NONE;

  if (vl6180xInitialized) {
    tofRead(mm, stat);

    // Apply distance filtering
    if (stat == VL6180X_ERROR_NONE) {
      if (firstReading) {
        filteredDistance = mm;
      } else {
        filteredDistance = filteredDistance * (1.0f - config::DISTANCE_FILTER_ALPHA)
                         + mm * config::DISTANCE_FILTER_ALPHA;
      }
    }

    // Log error status changes (ignore known non-critical errors)
    if (stat != lastDistanceError) {
      if (stat == VL6180X_ERROR_NONE) {
        Serial.printf("VL6180X OK - Distance: %dmm\n", (int)filteredDistance);
      } else if (stat != config::VL6180X_ERR_ECE_FAIL &&
                 stat != config::VL6180X_ERR_VCSEL_WD) {
        Serial.printf("VL6180X Error %d - Distance: %dmm\n", stat, mm);
      }
      lastDistanceError = stat;
    }
  }

  // Update ALS sensor - use raw angle (no filtering)
  static bool lastAlsStatus = true;
  bool currentAlsStatus = als31300Initialized ? als.update() : false;

  float rawAngle = 0;
  if (currentAlsStatus) {
    float physicalAngle = als.getAngle();  // Raw angle from sensor, no filtering
    if (firstReading) {
      firstReading = false;
    }

    // Amplify physical pivot so Unreal cannon swings farther than the prop.
    // Compute shortest signed delta from rest, scale, then add back to rest.
    float delta = physicalAngle - config::ANGLE_REST_DEG;
    while (delta > 180.0f)  delta -= 360.0f;
    while (delta < -180.0f) delta += 360.0f;
    float amplified = config::ANGLE_REST_DEG + delta * config::ANGLE_AMPLIFICATION;
    while (amplified < 0.0f)    amplified += 360.0f;
    while (amplified >= 360.0f) amplified -= 360.0f;
    rawAngle = amplified;
  }

  // Log ALS status changes
  if (currentAlsStatus != lastAlsStatus) {
    if (currentAlsStatus) {
      Serial.printf("ALS31300 OK - Angle: %d°\n", (int)rawAngle);
    } else {
      Serial.println("ALS31300 read error occurred");
    }
    lastAlsStatus = currentAlsStatus;
  }

  uint16_t deg = (uint16_t)rawAngle;
  gstate.update(millis(), deg, ctrl.button().pressed(),
                (uint8_t)filteredDistance, stat == VL6180X_ERROR_NONE);

  // Publish only significant changes
  static int lastPublishedAngle = -1;
  static uint8_t lastPublishedDistance = 255;
  static bool lastButtonState = false;

  // v3.5.0: the 2 s post-fire pause no longer freezes the board (it froze the
  // lights too). While the hold runs, Loaded/Fired/angle are not re-evaluated -
  // the same as the old delay(2000) - but MQTT, OTA and the lights keep going.
  static uint32_t fireClearAt = 0;
  bool fireHold = (fireClearAt != 0);
  if (fireHold && (int32_t)(millis() - fireClearAt) >= 0) {
    char loadedTopic[64], firedTopic[64];
    snprintf(loadedTopic, sizeof(loadedTopic), "MermaidsTale/Cannon%dLoaded", config::CANNON_ID);
    snprintf(firedTopic, sizeof(firedTopic), "MermaidsTale/Cannon%dFired", config::CANNON_ID);
    mqttAdapter.publish(loadedTopic, "clear", false, 0);
    mqttAdapter.publish(firedTopic, "clear", false, 0);
    Serial.printf("Cannon%d: Reset loaded/fired flags and cleared MQTT\n", config::CANNON_ID);
    fireClearAt = 0;
  }
  uint32_t changed = fireHold ? 0 : cView.update();
  int currentAngle = (int)rawAngle;
  uint8_t currentDistance = (uint8_t)filteredDistance;
  bool currentButton = ctrl.button().pressed();

  g_liveAngleDeg   = currentAngle;
  g_liveDistanceMm = currentDistance;
  g_liveDistanceOk = (vl6180xInitialized && stat == VL6180X_ERROR_NONE);
  g_liveButton     = currentButton;

  // Publish angle changes
  if (changed & cannon::ChangedAngle) {
    int dA = abs(currentAngle - lastPublishedAngle);
    if (dA > 180) dA = 360 - dA;  // 359 -> 0 is a 1-degree move, not 359
    if (lastPublishedAngle < 0 || dA >= config::MIN_ANGLE_CHANGE_DEG) {
      cannonPub.publishAngle(config::CANNON_ID, cView.angleDeg());
      Serial.printf("MQTT: Published angle %d° for Cannon%d\n", (int)cView.angleDeg(), config::CANNON_ID);
      lastPublishedAngle = currentAngle;
    }
  }

  // Log distance changes
  if (vl6180xInitialized && stat == VL6180X_ERROR_NONE) {
    if (abs(currentDistance - lastPublishedDistance) >= config::MIN_DISTANCE_CHANGE_MM) {
      Serial.printf("Distance changed: %dmm\n", currentDistance);
      lastPublishedDistance = currentDistance;
    }
  }

  // Log button changes (mirrored to /log so a rope pull is visible on MQTT —
  // the fire input has never been observed on the wire; this proves/disproves
  // the switch without a serial cable)
  if (currentButton != lastButtonState) {
    Serial.println(currentButton ? "*** BUTTON PRESSED ***" : "*** Button Released ***");
    mqttAdapter.publish(WATCHTOWER_LOG_TOPIC,
                        currentButton ? "BUTTON PRESSED (rope pull)" : "Button released",
                        false, 0);
    lastButtonState = currentButton;
  }

  // Publish events
  if (changed & cannon::ChangedLoaded) {
    if (cView.justLoaded()) {
      cannonPub.publishEvent(config::CANNON_ID, "Loaded");
      Serial.printf("MQTT: Published Loaded event for Cannon%d (distance: %dmm)\n",
                    config::CANNON_ID, currentDistance);
    }
  }
  if (changed & cannon::ChangedFired) {
    if (cView.justFired()) {
      cannonPub.publishEvent(config::CANNON_ID, "Fired");
      Serial.printf("MQTT: Published Fired event for Cannon%d\n", config::CANNON_ID);
    }
    // Reset loaded and fired flags after firing to allow new cycle
    cView.resetLoadedAndFired();

    // Clear Loaded/Fired on MQTT 2 s later (game needs the time); non-blocking
    fireClearAt = millis() + 2000;
    if (fireClearAt == 0) fireClearAt = 1;
  }

  // Periodic status report
  if (millis() - lastStatus > config::STATUS_REPORT_INTERVAL_MS) {
    lastStatus = millis();
    Serial.printf("Status - VL6180X: %s | ALS31300: %s | MQTT: %s | Angle: %d° | Distance: %dmm\n",
                  (vl6180xInitialized && stat == VL6180X_ERROR_NONE) ? "OK" : "Error",
                  (als31300Initialized && currentAlsStatus) ? "OK" : "Error",
                  mqttAdapter.connected() ? "Connected" : "Disconnected",
                  (int)rawAngle,
                  (int)filteredDistance);
  }

  // 50 ms loop pace as before, but keep the light animation smooth meanwhile
  uint32_t paceStart = millis();
  do { FIRE_LEDS_TICK(); delay(5); } while (millis() - paceStart < 50);
}
