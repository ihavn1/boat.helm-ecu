/**
 * @file main.cpp
 * @brief Main entry point for boat.helm-ecu
 * 
 * Implements COLREGs-compliant navigation lights and sound signals for pleasure boats <15m.
 * Built on SensESP platform with SignalK protocol for communication.
 * 
 * GPIO Pin Mapping (AZ-Delivery ESP32 Dev Kit C V4):
 * - GPIO 25: Masthead Light (Relay 1)
 * - GPIO 26: Port Sidelight (Relay 2)
 * - GPIO 27: Starboard Sidelight (Relay 3)
 * - GPIO 14: Sternlight (Relay 4)
 * - GPIO 12: All-round White (Relay 5)
 * - GPIO 13: All-round Red Upper (Relay 6)
 * - GPIO 15: All-round Red Lower (Relay 7)
 * - GPIO 32: Yellow Towing Light (Relay 8)
 * - GPIO 4: Horn (Relay 9)
 * - GPIO 18: Display lighting PWM (N-MOSFET)
 * 
 * Active-LOW control (production): HIGH=OFF, LOW=ON
 * Active-HIGH testing mode: Set ACTIVE_HIGH_RELAYS in platformio.ini
 * 
 * See HARDWARE.md for complete pin mapping, reserved pins, and wiring diagrams.
 */

#include <Arduino.h>
#include <ArduinoJson.h>
#include <SPIFFS.h>
#include <LittleFS.h>
#include <esp_wifi.h>
#include <Preferences.h>
#include "ecu_nvs_verify.h"
#include "ecu_shutdown_coordinator.h"
#include "ecu_shutdown_interfaces.h"
#include "esp32_shutdown_adapters.h"
#include "esp32_shutdown_monitor.h"
#include <esp_partition.h>
#include <esp_arduino_version.h>
#include <WiFi.h>
#include <esp_wifi.h>
#include "sensesp_app_builder.h"
#include "sensesp/system/led_blinker.h"
#include "sensesp/ui/ui_controls.h"
#include "sensesp/ui/config_item.h"
#include "sensesp/system/hash.h"
#include "signalk_integration.h"
#include "web_api.h"

#include "secrets.h"

#ifndef WIFI_SSID
#error "WIFI_SSID not defined. Define it in src/secrets.h."
#endif

#ifndef WIFI_PASSWORD
#error "WIFI_PASSWORD not defined. Define it in src/secrets.h."
#endif

#ifndef ADMIN_USER
#error "ADMIN_USER not defined. Define it in src/secrets.h."
#endif

#ifndef ADMIN_PASS
#error "ADMIN_PASS not defined. Define it in src/secrets.h."
#endif

#ifndef AP_PASSWORD
#error "AP_PASSWORD not defined. Define it in src/secrets.h."
#endif

#ifndef OTA_PASSWORD
#error "OTA_PASSWORD not defined. Define it in src/secrets.h."
#endif

// Project includes
#include "ESP32RelayController.h"
#include "ESP32Timer.h"
#include "LightController.h"
#include "SoundController.h"
#include "NavigationLightsECU.h"
#include "DisplayThemeDimming.h"

using namespace sensesp;

// Helper to access protected http_server_ member
namespace {
    class SensESPAppAccessor : public SensESPApp {
    public:
        static HTTPServer* getHttpServer(SensESPApp* app) {
            return static_cast<SensESPAppAccessor*>(app)->http_server_.get();
        }
    };
}

namespace {
    void ensureHttpAuthConfig(const char* username, const char* password) {
        const String config_path = "/system/httpserver";
        const String hash_path = String("/") + sensesp::Base64Sha1(config_path);
        if (SPIFFS.exists(hash_path) || SPIFFS.exists(config_path)) {
            return;
        }

        StaticJsonDocument<128> doc;
        doc["auth_required"] = true;
        doc["username"] = username;
        doc["password"] = password;

        File f = SPIFFS.open(config_path, "w");
        if (!f) {
            Serial.println("WARNING: Failed to write HTTP auth config");
            return;
        }
        serializeJson(doc, f);
        f.close();
        Serial.println("HTTP auth credentials written to /system/httpserver");
    }
}

namespace {
    constexpr uint32_t AP_CHECK_INTERVAL_MS = 1000;
    constexpr uint32_t STA_RESUME_DELAY_MS = 30000;
    constexpr uint32_t FALLBACK_ACTIVE_WINDOW_MS = 30000;

    bool g_sta_suspended = false;
    uint32_t g_last_ap_client_ms = 0;
    uint32_t g_last_ap_check_ms = 0;
    sensesp::HTTPServer* g_http_server = nullptr;
    bool g_captive_portal_enabled = true;

    void suspendStaIfNeeded() {
        if (g_sta_suspended) {
            return;
        }
        if (WiFi.status() == WL_CONNECTED) {
            return;
        }

        WiFi.disconnect(true);
        WiFi.mode(WIFI_AP);
        g_sta_suspended = true;
    }

    void resumeStaIfNeeded() {
        if (!g_sta_suspended) {
            return;
        }

        WiFi.mode(WIFI_AP_STA);
        WiFi.begin();
        g_sta_suspended = false;
    }

    void setCaptivePortalEnabled(bool enabled) {
        if (!g_http_server || g_captive_portal_enabled == enabled) {
            return;
        }
        g_http_server->set_captive_portal(enabled);
        g_captive_portal_enabled = enabled;
    }

    void stopWifiScanIfNeeded() {
        if (!g_sta_suspended) {
            return;
        }
        const int scan_status = WiFi.scanComplete();
        if (scan_status == WIFI_SCAN_RUNNING) {
            esp_wifi_scan_stop();
            WiFi.scanDelete();
        }
    }

    void manageStaApPriority() {
        const uint32_t now = millis();
        if (now - g_last_ap_check_ms < AP_CHECK_INTERVAL_MS) {
            return;
        }
        g_last_ap_check_ms = now;

        const int ap_clients = WiFi.softAPgetStationNum();
        // Ensure WiFi stack is initialized; no additional action needed here.

        const bool fallback_active = isFallbackUiActive(FALLBACK_ACTIVE_WINDOW_MS);

        if (ap_clients > 0 && fallback_active) {
            g_last_ap_client_ms = now;
            suspendStaIfNeeded();
            setCaptivePortalEnabled(false);
            stopWifiScanIfNeeded();
            return;
        }

        if (ap_clients > 0 && !fallback_active) {
            resumeStaIfNeeded();
            setCaptivePortalEnabled(true);
            return;
        }

        if (g_sta_suspended && (now - g_last_ap_client_ms >= STA_RESUME_DELAY_MS)) {
            resumeStaIfNeeded();
            setCaptivePortalEnabled(true);
        }
    }
}

// GPIO pin definitions
// Production: Active-LOW opto-isolated relay module (LOW=ON, HIGH=OFF)
// Testing: Set ACTIVE_HIGH_RELAYS in platformio.ini for active-HIGH relays (HIGH=ON, LOW=OFF)
const uint8_t PIN_MASTHEAD_LIGHT = 25;
const uint8_t PIN_PORT_SIDELIGHT = 26;
const uint8_t PIN_STARBOARD_SIDELIGHT = 27;
const uint8_t PIN_STERNLIGHT = 14;
const uint8_t PIN_ALLROUND_WHITE = 12;
const uint8_t PIN_ALLROUND_RED_UPPER = 13;
const uint8_t PIN_ALLROUND_RED_LOWER = 15;
const uint8_t PIN_YELLOW_TOWING_LIGHT = 32;
const uint8_t PIN_HORN = 4;
const uint8_t PIN_SHUTDOWN = 34;
constexpr uint8_t PIN_DISPLAY_LIGHTING_PWM = 18;
constexpr uint8_t DISPLAY_LIGHTING_PWM_CHANNEL = 8;
constexpr uint32_t DISPLAY_LIGHTING_PWM_FREQUENCY = 1000;
constexpr uint8_t DISPLAY_LIGHTING_PWM_RESOLUTION = 8;

// Global objects (need to persist across loop iterations)
ESP32RelayController* relay_controller = nullptr;
ESP32Timer* timer = nullptr;
LightController* light_controller = nullptr;
SoundController* sound_controller = nullptr;
NavigationLightsECU* ecu = nullptr;

namespace {
class HelmPersistence : public ecu_common::IShutdownPersistence {
public:
    bool load() {
        Preferences preferences;
        if (!preferences.begin(NVS_NAMESPACE, true)) {
            return false;
        }
        has_stored_state_ = preferences.isKey(NVS_KEY);
        placeholder_state_ = preferences.getBool(NVS_KEY, false);
        stored_state_ = placeholder_state_;
        preferences.end();
        return true;
    }

    bool save() override {
        if (has_stored_state_ && placeholder_state_ == stored_state_) {
            return true;
        }

        Preferences preferences;
        if (!preferences.begin(NVS_NAMESPACE, false)) {
            return reportSaveFailure();
        }
        const bool saved = ecu_common::writeAndVerifyNvsValue(
            placeholder_state_, sizeof(placeholder_state_),
            [&preferences](bool value) {
                return preferences.putBool(NVS_KEY, value);
            },
            [this, &preferences](bool& value) {
                if (!preferences.isKey(NVS_KEY)) {
                    return false;
                }
                value = preferences.getBool(NVS_KEY, !placeholder_state_);
                return true;
            });
        preferences.end();
        if (!saved) {
            return reportSaveFailure();
        }

        has_stored_state_ = true;
        stored_state_ = placeholder_state_;
        save_failure_logged_ = false;
        return true;
    }

private:
    static constexpr const char* NVS_NAMESPACE = "helm-state";
    static constexpr const char* NVS_KEY = "placeholder";

    bool reportSaveFailure() {
        if (!save_failure_logged_) {
            Serial.println("ERROR: Failed to persist Helm shutdown state");
            save_failure_logged_ = true;
        }
        return false;
    }

    bool placeholder_state_ = false;
    bool stored_state_ = false;
    bool has_stored_state_ = false;
    bool save_failure_logged_ = false;
};

}

// Hardware capability configuration (runtime-configurable via SensESP web UI)
bool g_has_nuc_lights = true;     // Configurable: Does boat have NUC (Not Under Command) lights?
bool g_has_towing_lights = true;  // Configurable: Does boat have towing lights?
std::shared_ptr<CheckboxConfig> g_config_has_nuc = nullptr;     // Config objects for reading current values
std::shared_ptr<CheckboxConfig> g_config_has_towing = nullptr;

namespace {
class DutyCycleConfig : public NumberConfig {
public:
    DutyCycleConfig(float& value, String& config_path, const char* setting_name)
        : NumberConfig(value, config_path), setting_name_(setting_name) {}

    bool from_json(const JsonObject& config) override {
        if (!config["value"].is<float>()) {
            Serial.printf("ERROR: Rejected non-numeric %s duty cycle\n", setting_name_);
            return false;
        }
        const float value = config["value"].as<float>();
        if (!std::isfinite(value) || value < 0.0f || value > 100.0f) {
            Serial.printf("ERROR: Rejected out-of-range %s duty cycle: %.2f\n",
                          setting_name_, value);
            return false;
        }
        return NumberConfig::from_json(config);
    }

private:
    const char* setting_name_;
};

constexpr float DEFAULT_DAY_DUTY_PERCENT = 100.0f;
constexpr float DEFAULT_DARK_DUTY_PERCENT = 30.0f;
constexpr float DEFAULT_RED_NIGHT_DUTY_PERCENT = 10.0f;
constexpr float DEFAULT_AUTO_DUTY_PERCENT = 100.0f;

float g_day_duty_percent = DEFAULT_DAY_DUTY_PERCENT;
float g_dark_duty_percent = DEFAULT_DARK_DUTY_PERCENT;
float g_red_night_duty_percent = DEFAULT_RED_NIGHT_DUTY_PERCENT;
float g_auto_duty_percent = DEFAULT_AUTO_DUTY_PERCENT;
String g_day_duty_config_path = "/Lighting/DisplayTheme/Day";
String g_dark_duty_config_path = "/Lighting/DisplayTheme/Dark";
String g_red_night_duty_config_path = "/Lighting/DisplayTheme/RedNight";
String g_auto_duty_config_path = "/Lighting/DisplayTheme/Auto";
std::shared_ptr<DutyCycleConfig> g_config_day_duty;
std::shared_ptr<DutyCycleConfig> g_config_dark_duty;
std::shared_ptr<DutyCycleConfig> g_config_red_night_duty;
std::shared_ptr<DutyCycleConfig> g_config_auto_duty;
DisplayThemeDimming g_display_theme_dimming;
bool g_display_lighting_pwm_ready = false;
int g_last_display_lighting_pwm_duty = -1;

void validateLoadedDutyCycle(const std::shared_ptr<DutyCycleConfig>& config,
                             float& value, float default_value, const char* name) {
    if (std::isfinite(value) && value >= 0.0f && value <= 100.0f) {
        return;
    }
    Serial.printf("WARNING: Invalid saved %s duty cycle; restoring %.0f%% default\n",
                  name, default_value);
    value = default_value;
    if (!config->save()) {
        Serial.printf("ERROR: Failed to save default %s duty cycle\n", name);
    }
}

void setupDisplayLightingConfig() {
    g_config_day_duty = std::make_shared<DutyCycleConfig>(
        g_day_duty_percent, g_day_duty_config_path, "day");
    ConfigItem(g_config_day_duty)
        ->set_title("Day lighting duty cycle")
        ->set_description("PWM duty cycle for displayTheme day (0-100%).")
        ->set_config_schema(
            R"schema({"type":"object","properties":{"value":{"title":"Duty cycle (%)","type":"number","minimum":0,"maximum":100}}})schema");
    validateLoadedDutyCycle(g_config_day_duty, g_day_duty_percent,
                            DEFAULT_DAY_DUTY_PERCENT, "day");

    g_config_dark_duty = std::make_shared<DutyCycleConfig>(
        g_dark_duty_percent, g_dark_duty_config_path, "dark");
    ConfigItem(g_config_dark_duty)
        ->set_title("Dark lighting duty cycle")
        ->set_description("PWM duty cycle for displayTheme dark (0-100%).")
        ->set_config_schema(
            R"schema({"type":"object","properties":{"value":{"title":"Duty cycle (%)","type":"number","minimum":0,"maximum":100}}})schema");
    validateLoadedDutyCycle(g_config_dark_duty, g_dark_duty_percent,
                            DEFAULT_DARK_DUTY_PERCENT, "dark");

    g_config_red_night_duty = std::make_shared<DutyCycleConfig>(
        g_red_night_duty_percent, g_red_night_duty_config_path, "red-night");
    ConfigItem(g_config_red_night_duty)
        ->set_title("Red-night lighting duty cycle")
        ->set_description("PWM duty cycle for displayTheme red-night (0-100%).")
        ->set_config_schema(
            R"schema({"type":"object","properties":{"value":{"title":"Duty cycle (%)","type":"number","minimum":0,"maximum":100}}})schema");
    validateLoadedDutyCycle(g_config_red_night_duty, g_red_night_duty_percent,
                            DEFAULT_RED_NIGHT_DUTY_PERCENT, "red-night");

    g_config_auto_duty = std::make_shared<DutyCycleConfig>(
        g_auto_duty_percent, g_auto_duty_config_path, "auto");
    ConfigItem(g_config_auto_duty)
        ->set_title("Automatic lighting duty cycle")
        ->set_description("PWM duty cycle for displayTheme auto (0-100%).")
        ->set_config_schema(
            R"schema({"type":"object","properties":{"value":{"title":"Duty cycle (%)","type":"number","minimum":0,"maximum":100}}})schema");
    validateLoadedDutyCycle(g_config_auto_duty, g_auto_duty_percent,
                            DEFAULT_AUTO_DUTY_PERCENT, "auto");
}

void applyDisplayLightingDutyCycle() {
    if (!g_display_lighting_pwm_ready) {
        return;
    }
    const uint32_t duty = DisplayThemeDimming::pwmDuty(
        g_display_theme_dimming.dutyCyclePercent(
            g_day_duty_percent, g_dark_duty_percent, g_red_night_duty_percent,
            g_auto_duty_percent));
    if (static_cast<int>(duty) == g_last_display_lighting_pwm_duty) {
        return;
    }

#if ESP_ARDUINO_VERSION_MAJOR >= 3
    if (!ledcWriteChannel(DISPLAY_LIGHTING_PWM_CHANNEL, duty)) {
        Serial.println("ERROR: Failed to update display lighting PWM duty cycle");
        return;
    }
#else
    ledcWrite(DISPLAY_LIGHTING_PWM_CHANNEL, duty);
#endif
    g_last_display_lighting_pwm_duty = static_cast<int>(duty);
}

void setupDisplayLightingPwm() {
    pinMode(PIN_DISPLAY_LIGHTING_PWM, OUTPUT);
    digitalWrite(PIN_DISPLAY_LIGHTING_PWM, LOW);
#if ESP_ARDUINO_VERSION_MAJOR >= 3
    g_display_lighting_pwm_ready = ledcAttachChannel(
        PIN_DISPLAY_LIGHTING_PWM, DISPLAY_LIGHTING_PWM_FREQUENCY,
        DISPLAY_LIGHTING_PWM_RESOLUTION, DISPLAY_LIGHTING_PWM_CHANNEL);
#else
    const double actual_frequency = ledcSetup(
        DISPLAY_LIGHTING_PWM_CHANNEL, DISPLAY_LIGHTING_PWM_FREQUENCY,
        DISPLAY_LIGHTING_PWM_RESOLUTION);
    if (actual_frequency > 0) {
        ledcAttachPin(PIN_DISPLAY_LIGHTING_PWM, DISPLAY_LIGHTING_PWM_CHANNEL);
        g_display_lighting_pwm_ready = true;
    }
#endif
    if (!g_display_lighting_pwm_ready) {
        Serial.println("ERROR: Failed to initialize display lighting PWM on GPIO 18");
        return;
    }
    applyDisplayLightingDutyCycle();
}
}

void setup() {
    // Initialize logging subsystem
    SetupLogging();
    
    // Initialize serial communication
    Serial.begin(115200);
    while (!Serial && millis() < 3000) {
        delay(10);
    }
    
    Serial.println("\n\n");
    Serial.println("========================================");
    Serial.println("Navigation Lights & Signal ECU");
    Serial.println("Version 1.0.0 - Production");
#ifdef ACTIVE_HIGH_RELAYS
    Serial.println("Relay Mode: ACTIVE-HIGH (Testing)");
#else
    Serial.println("Relay Mode: ACTIVE-LOW (Production)");
#endif
    Serial.println("========================================");
    
    // Check partition table
    Serial.println("\nPartition Information:");
    esp_partition_iterator_t pi = esp_partition_find(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, NULL);
    if (pi != NULL) {
        do {
            const esp_partition_t* p = esp_partition_get(pi);
            Serial.printf("  %s: size=%dKB, address=0x%x\n", p->label, p->size/1024, p->address);
        } while ((pi = esp_partition_next(pi)) != NULL);
        esp_partition_iterator_release(pi);
    }
    
    // Initialize SensESP application FIRST (it manages SPIFFS for config storage)
    Serial.println("\nInitializing SensESP (SPIFFS used for config storage)...");
    Serial.printf("Configuring WiFi for auto-connect: SSID=%s\n", WIFI_SSID);
    SensESPAppBuilder builder;
    ensureHttpAuthConfig(ADMIN_USER, ADMIN_PASS);
    sensesp_app = (&builder)
        ->set_wifi_client(WIFI_SSID, WIFI_PASSWORD)
        ->set_wifi_access_point("helm-ecu", AP_PASSWORD)
        ->set_hostname("helm-ecu")
        ->enable_ota(OTA_PASSWORD)
        ->get_app();
    
    // Add hardware capability configuration items (appear in SensESP web UI)
    // Use ConfigItem() to register checkboxes with SensESP's configuration system
    g_config_has_nuc = std::make_shared<CheckboxConfig>(
        g_has_nuc_lights,
        "NUC Lights Installed",
        "/Hardware/NUC_Lights"
    );
    ConfigItem(g_config_has_nuc)
        ->set_title("NUC Lights")
        ->set_description("Does this boat have NUC (Not Under Command) lights installed?")
        ->set_requires_restart(true);
    g_has_nuc_lights = g_config_has_nuc->get_value();
    
    g_config_has_towing = std::make_shared<CheckboxConfig>(
        g_has_towing_lights,
        "Towing Lights Installed",
        "/Hardware/Towing_Lights"
    );
    ConfigItem(g_config_has_towing)
        ->set_title("Towing Lights")
        ->set_description("Does this boat have towing lights installed?")
        ->set_requires_restart(true);
    g_has_towing_lights = g_config_has_towing->get_value();

    setupDisplayLightingConfig();
    setupDisplayLightingPwm();
    
    Serial.println("\nHardware configuration:");
    Serial.printf("  NUC Lights: %s\n", g_has_nuc_lights ? "Installed" : "Not Installed");
    Serial.printf("  Towing Lights: %s\n", g_has_towing_lights ? "Installed" : "Not Installed");
    
    // SPIFFS is already mounted by SensESP; confirm availability for web UI files
    Serial.println("\nValidating SPIFFS for web UI files...");
    if (!SPIFFS.begin(false)) {  // false = don't auto-format
        Serial.println("WARNING: SPIFFS mount failed - web UI not available");
        Serial.println("Run 'pio run --target uploadfs' to upload web UI files");
    } else {
        Serial.println("SPIFFS mounted successfully");
        Serial.printf("  Total: %d bytes, Used: %d bytes\n", SPIFFS.totalBytes(), SPIFFS.usedBytes());
    }
    
    // Initialize hardware layer
    relay_controller = new ESP32RelayController(
        PIN_MASTHEAD_LIGHT,
        PIN_PORT_SIDELIGHT,
        PIN_STARBOARD_SIDELIGHT,
        PIN_STERNLIGHT,
        PIN_ALLROUND_WHITE,
        PIN_ALLROUND_RED_UPPER,
        PIN_ALLROUND_RED_LOWER,
        PIN_YELLOW_TOWING_LIGHT,
        PIN_HORN
    );
    relay_controller->begin();
    
    // Create timer
    timer = new ESP32Timer();
    
    // Create controllers
    light_controller = new LightController(*relay_controller);
    sound_controller = new SoundController(*relay_controller, *timer);
    
    // Create ECU facade
    ecu = new NavigationLightsECU(*light_controller, *sound_controller);
    
    // Setup SignalK integration
    setupSignalK(*ecu, g_display_theme_dimming);
    
    // Setup Web API for fallback UI
    HTTPServer* http_server = SensESPAppAccessor::getHttpServer(sensesp_app.get());
    setupWebAPI(http_server, ecu);
    setupStaticFiles(http_server);
    g_http_server = http_server;

    static ecu_common::IClock* helm_clock = new ecu_common::Esp32Clock();
    static HelmPersistence* helm_persistence = new HelmPersistence();
    if (!helm_persistence->load()) {
        Serial.println("ERROR: Failed to load Helm shutdown state");
    }
    static ecu_common::ISleepController* helm_sleeper =
        new ecu_common::Esp32DeepSleepController();
    static ecu_common::ShutdownCoordinator* helm_coordinator =
        new ecu_common::ShutdownCoordinator(*helm_clock, *helm_persistence,
                                            *helm_sleeper, 0);
    static ecu_common::Esp32ShutdownMonitor* helm_monitor =
        new ecu_common::Esp32ShutdownMonitor(PIN_SHUTDOWN, *helm_coordinator);
    helm_monitor->begin();
    
    Serial.println("\nSystem initialized successfully");
    Serial.println("Connect to http://boat-helm-ecu.local for configuration");
    Serial.println("Web API available at http://boat-helm-ecu.local/api/status");
}

void loop() {
    // CRITICAL: Process SensESP event loop (handles WiFi, HTTP server, WebSocket)
    // This MUST be called - it runs the ReactESP event loop which drives RepeatSensors
    static auto event_loop = sensesp_app->get_event_loop();
    event_loop->tick();
    applyDisplayLightingDutyCycle();

    // Prefer AP responsiveness when a client is connected in fallback mode.
    manageStaApPriority();
    
    // Update ECU (processes sound controller timers)
    if (ecu != nullptr) {
        ecu->update();
    }
}
