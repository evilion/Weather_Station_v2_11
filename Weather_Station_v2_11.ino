#define ENABLE_GxEPD2_GFX 0

#include <Arduino.h>
#include <SPI.h>
#include <math.h>
#include <time.h>
#include <ESP8266WiFi.h>
#include <ESP8266HTTPClient.h>
#include <ESP8266WebServer.h>
#include <DNSServer.h>
#include <LittleFS.h>
#include <coredecls.h>
extern "C" {
#include <user_interface.h>
}
#include <ArduinoJson.h>
#include <GxEPD2_3C.h>
#include <Fonts/FreeSans9pt7b.h>
#include <Fonts/FreeSansBold9pt7b.h>
#include <Fonts/FreeSansBold12pt7b.h>
#include <Fonts/FreeSansBold24pt7b.h>

#include "secrets.h"

// -----------------------------------------------------------------------------
// Hardware: ESP8266MOD + Good Display GDEY042Z98, 4.2", 400x300, B/W/Red
// Existing wiring retained from the previous project.
// -----------------------------------------------------------------------------
constexpr uint8_t CS_PIN   = 15;  // GPIO15 / D8
constexpr uint8_t BUSY_PIN = 3;   // GPIO3  / RX, confirmed display BUSY wiring
constexpr uint8_t RES_PIN  = 5;   // GPIO5  / D1
constexpr uint8_t DC_PIN   = 4;   // GPIO4  / D2
// D0/GPIO16 is the confirmed free pin. D3/GPIO0 and D4/GPIO2 are boot straps,
// RX/GPIO3 is occupied by E-Ink BUSY, A0 is analog, TX carries diagnostics.
// GPIO16 has no internal pull-up on ESP8266. For active-LOW operation, wire a
// momentary button D0-to-GND AND an external ~10k pull-up from D0 to 3.3V.
constexpr uint8_t CONFIG_BUTTON_PIN = 16; // D0 / GPIO16, active LOW at runtime
// Keep false while no physical button + external pull-up are installed. Change
// only this line to true after completing that hardware.
constexpr bool ENABLE_CONFIG_BUTTON = false;
constexpr uint32_t CONFIG_BUTTON_RUNTIME_ARM_DELAY_MS = 5000UL;
constexpr uint32_t CONFIG_BUTTON_HOLD_MS = 3000UL;
constexpr uint16_t CONFIG_BUTTON_SAMPLE_INTERVAL_MS = 30;
constexpr uint8_t CONFIG_BUTTON_RELEASE_SAMPLES = 8;
constexpr uint8_t CONFIG_BUTTON_DEBOUNCE_SAMPLES = 8;
constexpr uint8_t CONFIG_BUTTON_FINAL_SAMPLES = 4;

// A quarter-height page buffer uses much less ESP8266 RAM than a full-screen
// three-colour buffer. drawScreen() is therefore called once per page.
constexpr uint16_t PAGE_HEIGHT = GxEPD2_420c_GDEY042Z98::HEIGHT / 4;
GxEPD2_3C<GxEPD2_420c_GDEY042Z98, PAGE_HEIGHT> display(
  GxEPD2_420c_GDEY042Z98(CS_PIN, DC_PIN, RES_PIN, BUSY_PIN)
);

// Battery policy. Between updates Wi-Fi is off, the E-Ink controller is in deep
// sleep and the ESP8266 is in timed light sleep (no extra wiring required).
constexpr bool NIGHT_PAUSE_ENABLED = true;    // no updates during the night
constexpr uint16_t NIGHT_START_MINUTE = 23 * 60;
constexpr uint16_t NIGHT_END_MINUTE = 6 * 60;
// Setup opens by itself whenever Wi-Fi (or the city/API key) does not work. The
// first time it stays open longer; then briefly after every failed retry, at
// least once an hour, except during the night pause. No button is ever needed.
constexpr uint32_t PORTAL_IDLE_TIMEOUT_MS = 10UL * 60UL * 1000UL;
constexpr uint32_t PORTAL_REPEAT_TIMEOUT_MS = 3UL * 60UL * 1000UL;
constexpr uint8_t WIFI_ATTEMPTS = 4;
constexpr uint32_t WIFI_ATTEMPT_TIMEOUT_MS = 15000UL;
constexpr uint32_t WIFI_FAST_TIMEOUT_MS = 8000UL;
// Red accents.
constexpr float FROST_C = 0.0f;
constexpr float HEAT_C = 30.0f;
constexpr float STRONG_WIND_MS = 10.8f;       // Beaufort 6
constexpr float STRONG_GUST_MS = 13.9f;       // 50 km/h
constexpr uint8_t FORECAST_DAYS = 4;
constexpr uint16_t DNS_PORT = 53;
constexpr uint16_t WEB_PORT = 80;
constexpr char CONFIG_PATH[] = "/weather-config.json";
constexpr char SETUP_AP_NAME[] = "WeatherStation-Setup";
constexpr char SETUP_AP_PASSWORD[] = "weather1"; // WPA2 needs at least 8 characters
static_assert(sizeof(SETUP_AP_PASSWORD) > 8, "Hotspot password is too short");
const IPAddress SETUP_AP_IP(192, 168, 4, 1);
const IPAddress SETUP_AP_NETMASK(255, 255, 255, 0);
constexpr float DANGEROUS_SUSTAINED_WIND_MS = 20.8f; // 75 km/h local fallback
constexpr float DANGEROUS_GUST_MS = 25.0f;           // 90 km/h local fallback
constexpr float HPA_TO_MMHG = 0.750061683f;

struct StationConfig
{
  String ssid;
  String password;
  String city;
  String country;
  String apiKey;

  bool isValid() const
  {
    return ssid.length() > 0 && ssid.length() <= 32 &&
           password.length() <= 64 &&
           city.length() > 0 && city.length() <= 64 &&
           apiKey.length() > 0 && apiKey.length() <= 128 &&
           country.length() == 2 &&
           country[0] >= 'A' && country[0] <= 'Z' &&
           country[1] >= 'A' && country[1] <= 'Z';
  }
};

struct CurrentWeather
{
  bool valid = false;
  long timestampUtc = 0;
  long timezoneOffset = 0;
  long sunriseUtc = 0;
  long sunsetUtc = 0;
  float latitude = NAN;
  float longitude = NAN;
  float temperature = NAN;
  float feelsLike = NAN;
  int humidity = 0;
  int pressure = 0;
  float windSpeedMs = 0.0f;
  float windGustMs = NAN;
  int windDegrees = 0;
  int weatherId = 800;
  String description;
};

struct DailyForecast
{
  bool valid = false;
  int year = 0;
  int yearDay = -1;
  long representativeUtc = 0;
  int representativeHourDistance = 99;
  float minimum = 999.0f;
  float maximum = -999.0f;
  float precipitationProbability = 0.0f;
  int weatherId = 800;
};

struct WeatherAlert
{
  bool active = false;
  bool official = false;
  bool upcoming = false;
  uint8_t priority = 0;
  long startUtc = 0;
  long endUtc = 0;
  String label;
  String secondaryLabel;
};

struct NextDaySummary
{
  bool valid = false;
  float minimum = 999.0f;
  float maximum = -999.0f;
  float precipitationProbability = 0.0f;
};

enum PortalTestState : uint8_t { TEST_IDLE, TEST_REQUESTED, TEST_CONNECTING, TEST_DONE };
struct PortalTest
{
  PortalTestState state = TEST_IDLE;
  bool ok = false;
  uint8_t attempt = 0;
  uint32_t sinceMs = 0;
  String message;
  StationConfig config;
};

// Start (or end, if it is already falling) of precipitation within 24 hours.
struct PrecipitationOutlook
{
  bool valid = false;
  bool now = false;      // falling at the moment
  bool snow = false;
  long changeUtc = 0;    // start or end; 0 = no change within 24 hours
};

uint16_t batteryMv = 0; // cell voltage before every update; 0 = no reading
bool batteryEmpty = false; // updates are paused until the cell is charged
NextDaySummary nextDay;
PrecipitationOutlook outlook;
// Pressure history in RAM; it survives light sleep but not a power loss.
constexpr uint8_t PRESSURE_SLOTS = 6;
struct PressureSample { long utc = 0; int hpa = 0; };
PressureSample pressureHistory[PRESSURE_SLOTS];
// Access point of the last good connection (RAM only): makes reconnects quick.
String wifiHintSsid;
uint8_t wifiHintBssid[6] = {0};
int32_t wifiHintChannel = 0;
int32_t portalApChannel = 1;
bool alertsUnavailable = false;
uint8_t failedUpdates = 0;
bool noDataShown = false;
bool screenCleared = false; // redraw even if the next update fails
bool setupScreenShown = false;
String setupScreenReason;
bool setupNeeded = false; // last failure can be fixed on the setup page

StationConfig stationConfig;
CurrentWeather currentWeather;
DailyForecast forecast[FORECAST_DAYS];
WeatherAlert weatherAlert;
String lastError;
bool littleFsReady = false;

enum RuntimeConfigButtonState : uint8_t
{
  CONFIG_BUTTON_DISABLED,
  CONFIG_BUTTON_WAIT_RELEASE,
  CONFIG_BUTTON_IDLE,
  CONFIG_BUTTON_DEBOUNCE_LOW,
  CONFIG_BUTTON_HOLD_LOW,
  CONFIG_BUTTON_FINAL_LOW
};
RuntimeConfigButtonState configButtonState = CONFIG_BUTTON_DISABLED;
uint32_t configButtonEnableAtMs = 0;
uint32_t configButtonLastSampleMs = 0;
uint32_t configButtonHoldStartedMs = 0;
uint8_t configButtonStableSamples = 0;

// -----------------------------------------------------------------------------
// Small utilities
// -----------------------------------------------------------------------------
int16_t maxI16(int16_t a, int16_t b)
{
  return a > b ? a : b;
}

void initializeRuntimeConfigButton(uint32_t bootStartedMs)
{
  if (!ENABLE_CONFIG_BUTTON)
  {
    configButtonState = CONFIG_BUTTON_DISABLED;
    Serial.println(F("Runtime Setup button: DISABLED (ENABLE_CONFIG_BUTTON=false)"));
    return;
  }

  // GPIO16 supports INPUT/OUTPUT and INPUT_PULLDOWN_16, but not INPUT_PULLUP.
  // Use plain INPUT with the required external ~10k pull-up to 3.3V. This runs
  // only after normal startup; no D0 sampling occurs during boot.
  pinMode(CONFIG_BUTTON_PIN, INPUT);
  configButtonEnableAtMs = bootStartedMs + CONFIG_BUTTON_RUNTIME_ARM_DELAY_MS;
  configButtonLastSampleMs = 0;
  configButtonStableSamples = 0;
  configButtonState = CONFIG_BUTTON_WAIT_RELEASE;
  Serial.println(F("Runtime Setup button: ENABLED on D0/GPIO16 with external pull-up."));
  Serial.println(F("Do not hold D0 button during reset/power-on. Runtime release is required before arming."));
  Serial.print(F("Runtime button arm-after millis: "));
  Serial.println(configButtonEnableAtMs);
}

bool runtimeConfigButtonLongPressDetected()
{
  if (!ENABLE_CONFIG_BUTTON || configButtonState == CONFIG_BUTTON_DISABLED)
    return false;

  const uint32_t now = millis();
  if (static_cast<int32_t>(now - configButtonEnableAtMs) < 0)
    return false;
  if (now - configButtonLastSampleMs < CONFIG_BUTTON_SAMPLE_INTERVAL_MS)
    return false;
  configButtonLastSampleMs = now;

  const int reading = digitalRead(CONFIG_BUTTON_PIN);
  switch (configButtonState)
  {
    case CONFIG_BUTTON_WAIT_RELEASE:
      // A button held during boot cannot trigger Setup. It must first be released
      // HIGH for several samples, then pressed again at runtime.
      if (reading == HIGH)
      {
        if (++configButtonStableSamples >= CONFIG_BUTTON_RELEASE_SAMPLES)
        {
          configButtonState = CONFIG_BUTTON_IDLE;
          configButtonStableSamples = 0;
          Serial.println(F("D0 Setup button armed after stable HIGH release."));
        }
      }
      else configButtonStableSamples = 0;
      return false;

    case CONFIG_BUTTON_IDLE:
      if (reading == LOW)
      {
        configButtonState = CONFIG_BUTTON_DEBOUNCE_LOW;
        configButtonStableSamples = 1;
        Serial.println(F("D0 Setup button LOW detected; starting debounce samples."));
      }
      return false;

    case CONFIG_BUTTON_DEBOUNCE_LOW:
      if (reading == HIGH)
      {
        configButtonState = CONFIG_BUTTON_IDLE;
        configButtonStableSamples = 0;
        Serial.println(F("D0 forced Setup cancelled: HIGH during debounce."));
        return false;
      }
      if (++configButtonStableSamples >= CONFIG_BUTTON_DEBOUNCE_SAMPLES)
      {
        configButtonState = CONFIG_BUTTON_HOLD_LOW;
        configButtonHoldStartedMs = now;
        Serial.println(F("D0 debounce confirmed; continuous 3-second LOW hold required."));
      }
      return false;

    case CONFIG_BUTTON_HOLD_LOW:
      if (reading == HIGH)
      {
        configButtonState = CONFIG_BUTTON_IDLE;
        configButtonStableSamples = 0;
        Serial.print(F("D0 forced Setup cancelled: HIGH after hold ms="));
        Serial.println(now - configButtonHoldStartedMs);
        return false;
      }
      if (now - configButtonHoldStartedMs >= CONFIG_BUTTON_HOLD_MS)
      {
        configButtonState = CONFIG_BUTTON_FINAL_LOW;
        configButtonStableSamples = 0;
        Serial.println(F("D0 3-second hold reached; confirming final LOW samples."));
      }
      return false;

    case CONFIG_BUTTON_FINAL_LOW:
      if (reading == HIGH)
      {
        configButtonState = CONFIG_BUTTON_IDLE;
        configButtonStableSamples = 0;
        Serial.println(F("D0 forced Setup cancelled: HIGH during final confirmation."));
        return false;
      }
      if (++configButtonStableSamples >= CONFIG_BUTTON_FINAL_SAMPLES)
      {
        configButtonState = CONFIG_BUTTON_DISABLED;
        Serial.println(F("D0 forced Setup reason: runtime LOW held 3 seconds and final LOW confirmed."));
        return true;
      }
      return false;

    default:
      return false;
  }
}

void localTm(long utcEpoch, long offsetSeconds, tm &out)
{
  time_t shifted = static_cast<time_t>(utcEpoch + offsetSeconds);
  gmtime_r(&shifted, &out);
}

String formatClock(long utcEpoch, long offsetSeconds)
{
  tm value;
  localTm(utcEpoch, offsetSeconds, value);
  char buffer[8];
  snprintf(buffer, sizeof(buffer), "%02d:%02d", value.tm_hour, value.tm_min);
  return String(buffer);
}

String formatHeaderDate(long utcEpoch, long offsetSeconds)
{
  static const char *months[] = {
    "Jan", "Feb", "Mar", "Apr", "May", "Jun",
    "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"
  };
  tm value;
  localTm(utcEpoch, offsetSeconds, value);
  char buffer[16];
  // Header date only; no continuously running clock is shown here.
  snprintf(buffer, sizeof(buffer), "%d %s %04d",
           value.tm_mday, months[value.tm_mon], value.tm_year + 1900);
  return String(buffer);
}

String weekdayName(long utcEpoch, long offsetSeconds)
{
  static const char *weekdays[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
  tm value;
  localTm(utcEpoch, offsetSeconds, value);
  return String(weekdays[value.tm_wday]);
}

String windDirection(int degrees)
{
  static const char *names[] = {"N", "NE", "E", "SE", "S", "SW", "W", "NW"};
  int normalized = degrees % 360;
  if (normalized < 0) normalized += 360;
  return String(names[((normalized + 22) / 45) % 8]);
}

String compactFloat(float value, uint8_t decimals = 0)
{
  if (isnan(value)) return "--";
  return String(value, decimals);
}

void capitalizeFirst(String &text)
{
  if (text.length() > 0 && text[0] >= 'a' && text[0] <= 'z')
  {
    text.setCharAt(0, text[0] - ('a' - 'A'));
  }
}

void resetForecast()
{
  for (uint8_t i = 0; i < FORECAST_DAYS; ++i)
  {
    forecast[i] = DailyForecast();
  }
}

String normalizedCountry(String country)
{
  country.trim();
  country.toUpperCase();
  return country;
}

bool configurationsEqual(const StationConfig &a, const StationConfig &b)
{
  return a.ssid == b.ssid && a.password == b.password &&
         a.city == b.city && a.country == b.country &&
         a.apiKey == b.apiKey;
}

void logConfigurationSummary(const __FlashStringHelper *stage,
                             const StationConfig &config, bool valid)
{
  // SSID/city/country and key length are diagnostics requested for persistence
  // troubleshooting. Password and API-key contents are never printed.
  Serial.print(F("CONFIG "));
  Serial.print(stage);
  Serial.print(F(": valid="));
  Serial.print(valid ? F("YES") : F("NO"));
  Serial.print(F(", SSID="));
  Serial.print(config.ssid);
  Serial.print(F(", city="));
  Serial.print(config.city);
  Serial.print(F(", country="));
  Serial.print(config.country);
  Serial.print(F(", API key length="));
  Serial.println(config.apiKey.length());
}

bool initializeFileSystem()
{
  // Diagnostic/safe boot: never format automatically. A reboot, existing-file
  // read error or transient mount failure must not erase configuration data.
  // The library default is autoFormat=true, which would wipe the settings.
  LittleFS.setConfig(LittleFSConfig(false));
  littleFsReady = LittleFS.begin() || LittleFS.begin();
  if (littleFsReady)
  {
    Serial.println(F("LittleFS mount result: OK (no format performed)"));
    return true;
  }

  Serial.println(F("LittleFS mount result: FAIL; filesystem left untouched, no format performed."));
  Serial.println(F("Setup can start for diagnostics, but configuration cannot be saved until LittleFS mounts."));
  return false;
}

bool readConfigurationFile(StationConfig &config, bool reportErrors)
{
  config = StationConfig();
  if (!littleFsReady)
  {
    if (reportErrors) Serial.println(F("CONFIG read failed: LittleFS is not mounted."));
    return false;
  }
  if (!LittleFS.exists(CONFIG_PATH))
  {
    if (reportErrors) Serial.println(F("CONFIG read: file does not exist."));
    return false;
  }

  File file = LittleFS.open(CONFIG_PATH, "r");
  if (!file)
  {
    if (reportErrors) Serial.println(F("CONFIG read failed: cannot open existing file."));
    return false;
  }

  DynamicJsonDocument doc(1024); // heap: the stack is only 4 KB
  DeserializationError error = deserializeJson(doc, file);
  file.close();
  if (error)
  {
    if (reportErrors)
    {
      Serial.print(F("CONFIG read JSON error: "));
      Serial.println(error.c_str());
      Serial.println(F("CONFIG file retained; filesystem will not be formatted."));
    }
    return false;
  }

  config.ssid = doc["ssid"] | "";
  config.password = doc["password"] | "";
  config.city = doc["city"] | "";
  config.country = normalizedCountry(doc["country"] | "");
  config.apiKey = doc["apiKey"] | "";
  config.city.trim();
  config.apiKey.trim();
  return true;
}

bool loadConfiguration()
{
  StationConfig loaded;
  const bool fileRead = readConfigurationFile(loaded, true);
  if (!fileRead)
  {
    // Preserve an empty in-memory state after a failed boot read. The existing
    // file, if any, remains untouched for correction through Setup Mode.
    stationConfig = StationConfig();
    Serial.println(F("CONFIG loaded config valid after boot: NO"));
    return false;
  }

  stationConfig = loaded;
  const bool valid = stationConfig.isValid();
  Serial.print(F("CONFIG loaded config valid after boot: "));
  Serial.println(valid ? F("YES") : F("NO"));
  logConfigurationSummary(F("boot load"), stationConfig, valid);

  if (!valid)
  {
    Serial.println(F("CONFIG invalid; existing file retained and Setup Mode required."));
    return false;
  }
  return true;
}

// Everything measured for the previous city.
void forgetCityData()
{
  currentWeather = CurrentWeather();
  resetForecast();
  nextDay = NextDaySummary();
  outlook = PrecipitationOutlook();
  for (PressureSample &sample : pressureHistory) sample = PressureSample();
  weatherAlert = WeatherAlert();
  noDataShown = false;
}

bool saveConfigurationIfChanged(const StationConfig &candidate, bool &changed)
{
  if (!littleFsReady && !initializeFileSystem())
  {
    // Blank or damaged storage. The user is saving new settings right now, so
    // this is the one place where formatting is wanted.
    Serial.println(F("CONFIG save: formatting unreadable LittleFS."));
    littleFsReady = LittleFS.format() && LittleFS.begin();
    if (!littleFsReady) return false;
  }
  if (!candidate.isValid())
  {
    Serial.println(F("CONFIG save failed: candidate configuration is invalid."));
    return false;
  }

  const bool existedBeforeSave = LittleFS.exists(CONFIG_PATH);
  Serial.print(F("CONFIG file existed before save: "));
  Serial.println(existedBeforeSave ? F("YES") : F("NO"));

  StationConfig persistedBefore;
  const bool previousFileReadable = existedBeforeSave &&
                                    readConfigurationFile(persistedBefore, false);
  changed = !previousFileReadable ||
            !configurationsEqual(candidate, persistedBefore);
  Serial.print(F("CONFIG differs from persisted file: "));
  Serial.println(changed ? F("YES") : F("NO"));

  // POST /save always rewrites the file, even when fields match, and especially
  // when the file did not exist. RAM state can never suppress persistence.
  DynamicJsonDocument doc(1024); // heap: the stack is only 4 KB
  doc["ssid"] = candidate.ssid;
  doc["password"] = candidate.password;
  doc["city"] = candidate.city;
  doc["country"] = candidate.country;
  doc["apiKey"] = candidate.apiKey;

  File file = LittleFS.open(CONFIG_PATH, "w");
  if (!file)
  {
    Serial.println(F("CONFIG save failed: cannot open file for writing."));
    return false;
  }

  const size_t written = serializeJson(doc, file);
  file.flush();
  file.close();
  Serial.print(F("CONFIG bytes written: "));
  Serial.println(written);
  if (written == 0)
  {
    Serial.println(F("CONFIG verify FAIL: zero bytes written."));
    return false;
  }

  // Mandatory read-back: reopen, parse, validate and compare every field before
  // the portal can acknowledge success or schedule a restart.
  StationConfig verified;
  const bool verifyRead = readConfigurationFile(verified, true);
  const bool verifyValid = verifyRead && verified.isValid();
  const bool verifyEqual = verifyValid && configurationsEqual(candidate, verified);
  if (!verifyEqual)
  {
    Serial.println(F("CONFIG verify FAIL: read-back invalid or fields differ."));
    if (verifyRead) logConfigurationSummary(F("verify failure"), verified, verifyValid);
    return false;
  }

  if (verified.city != stationConfig.city || verified.country != stationConfig.country)
    forgetCityData();
  alertsUnavailable = false; // a new key may include alerts
  stationConfig = verified;
  Serial.println(F("CONFIG verify OK"));
  logConfigurationSummary(F("verified save"), stationConfig, true);
  return true;
}

String urlEncode(const String &value)
{
  static const char hex[] = "0123456789ABCDEF";
  String encoded;
  encoded.reserve(value.length() * 2);
  for (size_t i = 0; i < value.length(); ++i)
  {
    const uint8_t c = static_cast<uint8_t>(value[i]);
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
        (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~')
      encoded += static_cast<char>(c);
    else
    {
      encoded += '%';
      encoded += hex[(c >> 4) & 0x0F];
      encoded += hex[c & 0x0F];
    }
  }
  return encoded;
}

String htmlEscape(const String &value)
{
  String escaped;
  escaped.reserve(value.length() + 12);
  for (size_t i = 0; i < value.length(); ++i)
  {
    switch (value[i])
    {
      case '&': escaped += F("&amp;"); break;
      case '<': escaped += F("&lt;"); break;
      case '>': escaped += F("&gt;"); break;
      case '\"': escaped += F("&quot;"); break;
      case '\'': escaped += F("&#39;"); break;
      default: escaped += value[i]; break;
    }
  }
  return escaped;
}

String jsonEscape(const String &value)
{
  String escaped;
  escaped.reserve(value.length() + 12);
  for (size_t i = 0; i < value.length(); ++i)
  {
    const char c = value[i];
    switch (c)
    {
      case '\\': escaped += F("\\\\"); break;
      case '"':  escaped += F("\\\""); break;
      case '\b': escaped += F("\\b"); break;
      case '\f': escaped += F("\\f"); break;
      case '\n': escaped += F("\\n"); break;
      case '\r': escaped += F("\\r"); break;
      case '\t': escaped += F("\\t"); break;
      default:
        if (static_cast<uint8_t>(c) < 0x20)
        {
          char buffer[7];
          snprintf(buffer, sizeof(buffer), "\\u%04x", static_cast<uint8_t>(c));
          escaped += buffer;
        }
        else escaped += c;
    }
  }
  return escaped;
}

String scanNetworksJson()
{
  // Enable only the STA radio needed for scanning; the existing SoftAP, DHCP,
  // DNS and connected phone stay active. No configuration is read or written.
  const bool staEnabled = WiFi.enableSTA(true);
  delay(100);
  WiFi.disconnect(false);
  delay(50);

  Serial.printf("Wi-Fi rescan: STA enable=%s, AP clients=%u\n",
                staEnabled ? "OK" : "FAIL", WiFi.softAPgetStationNum());
  const int networkCount = staEnabled ? WiFi.scanNetworks(false, true) : -1;
  const int shownNetworks = networkCount > 0 ? (networkCount < 24 ? networkCount : 24) : 0;

  String json;
  json.reserve(2200);
  json += F("{\"count\":");
  json += shownNetworks;
  json += F(",\"networks\":[");
  bool first = true;
  for (int i = 0; i < shownNetworks; ++i)
  {
    const String scannedSsid = WiFi.SSID(i);
    if (scannedSsid.length() == 0) continue;
    if (!first) json += ',';
    first = false;
    json += F("{\"ssid\":\"");
    json += jsonEscape(scannedSsid);
    json += F("\",\"rssi\":");
    json += WiFi.RSSI(i);
    json += F(",\"secured\":");
    json += WiFi.encryptionType(i) != ENC_TYPE_NONE ? F("true") : F("false");
    json += '}';
  }
  json += F("]}");

  WiFi.scanDelete();
  WiFi.disconnect(false);
  WiFi.enableSTA(false); // Return to reliable AP-only captive-portal mode.
  delay(50);
  Serial.printf("Wi-Fi rescan complete: %d network(s), AP clients=%u\n",
                shownNetworks, WiFi.softAPgetStationNum());
  return json;
}

// -----------------------------------------------------------------------------
// Moon phase (calculated locally, so no additional API is needed)
// phase: 0.0 = new moon, 0.5 = full moon.
// -----------------------------------------------------------------------------
bool isPrecipitation(int weatherId)
{
  const int group = weatherId / 100;
  return group == 2 || group == 3 || group == 5 || group == 6;
}

float dewPoint(float temperature, int humidity)
{
  if (isnan(temperature) || humidity <= 0) return NAN;
  const float gamma = logf(humidity / 100.0f) + 17.62f * temperature / (243.12f + temperature);
  return 243.12f * gamma / (17.62f - gamma);
}

void rememberPressure(long utc, int hpa)
{
  if (hpa <= 0 || pressureHistory[0].utc == utc) return;
  for (uint8_t i = PRESSURE_SLOTS - 1; i > 0; --i) pressureHistory[i] = pressureHistory[i - 1];
  pressureHistory[0].utc = utc;
  pressureHistory[0].hpa = hpa;
}

// 1 rising, -1 falling, 0 steady, 2 not known yet. Compares with the newest
// value that is at least 2.5 hours old; 1 hPa per 3 hours counts as a change.
int pressureTrend()
{
  for (uint8_t i = 1; i < PRESSURE_SLOTS; ++i)
  {
    if (pressureHistory[i].utc == 0) break;
    const long age = pressureHistory[0].utc - pressureHistory[i].utc;
    if (age < 9000L) continue;
    if (age > 12L * 3600L) break;
    const float per3h = (pressureHistory[0].hpa - pressureHistory[i].hpa) * 10800.0f / age;
    return per3h >= 1.0f ? 1 : (per3h <= -1.0f ? -1 : 0);
  }
  return 2;
}

float moonPhaseFraction(long utcEpoch)
{
  constexpr double SYNODIC_MONTH_DAYS = 29.530588853;
  constexpr double KNOWN_NEW_MOON_UTC = 947182440.0; // 2000-01-06 18:14 UTC
  double days = (static_cast<double>(utcEpoch) - KNOWN_NEW_MOON_UTC) / 86400.0;
  double phase = fmod(days, SYNODIC_MONTH_DAYS) / SYNODIC_MONTH_DAYS;
  if (phase < 0.0) phase += 1.0;
  return static_cast<float>(phase);
}

int moonIlluminationPercent(float phase)
{
  float illuminated = (1.0f - cosf(2.0f * PI * phase)) * 0.5f;
  return static_cast<int>(roundf(illuminated * 100.0f));
}

String moonPhaseShortName(float phase)
{
  // Eight equal sectors, centered on the principal lunar phases. The percentage
  // beside the name already separates crescent from gibbous.
  if (phase < 0.0625f || phase >= 0.9375f) return "New moon";
  if (phase < 0.1875f) return "Waxing";
  if (phase < 0.3125f) return "1st quarter";
  if (phase < 0.4375f) return "Waxing";
  if (phase < 0.5625f) return "Full moon";
  if (phase < 0.6875f) return "Waning";
  if (phase < 0.8125f) return "Last quarter";
  return "Waning";
}

// -----------------------------------------------------------------------------
// ESP8266 memory/flash diagnostics
// These values help estimate the headroom for a future configuration portal.
// -----------------------------------------------------------------------------
void printMemoryDiagnostics(const __FlashStringHelper *stage)
{
  const uint32_t freeHeap = ESP.getFreeHeap();
  const uint32_t maxFreeBlock = ESP.getMaxFreeBlockSize();
  const uint8_t heapFragmentation = ESP.getHeapFragmentation();
  const uint32_t sketchSize = ESP.getSketchSize();
  const uint32_t freeSketchSpace = ESP.getFreeSketchSpace();
  const uint32_t configuredFlashSize = ESP.getFlashChipSize();
  const uint32_t realFlashSize = ESP.getFlashChipRealSize();

  Serial.println();
  Serial.println(F("========== ESP8266 MEMORY DIAGNOSTICS =========="));
  Serial.print(F("Stage: "));
  Serial.println(stage);
  Serial.printf("Free heap:             %lu bytes\n", static_cast<unsigned long>(freeHeap));
  Serial.printf("Max free heap block:   %lu bytes\n", static_cast<unsigned long>(maxFreeBlock));
  Serial.printf("Heap fragmentation:    %u %%\n", heapFragmentation);
  Serial.printf("Lowest free stack:     %lu bytes\n", static_cast<unsigned long>(ESP.getFreeContStack()));
  Serial.printf("Sketch size:           %lu bytes\n", static_cast<unsigned long>(sketchSize));
  Serial.printf("Free sketch space:     %lu bytes\n", static_cast<unsigned long>(freeSketchSpace));
  Serial.printf("Configured flash size: %lu bytes\n", static_cast<unsigned long>(configuredFlashSize));
  Serial.printf("Real flash size:       %lu bytes\n", static_cast<unsigned long>(realFlashSize));
  Serial.println(F("================================================"));
}

// -----------------------------------------------------------------------------
// Wi-Fi and OpenWeatherMap
// Uses Current Weather + 5 day / 3 hour Forecast and optionally One Call 3.0 alerts.
// ----------------------------------------------------------------------------
String wifiFailureText(int status)
{
  if (status == WL_NO_SSID_AVAIL) return "Network not found. The station supports 2.4 GHz only.";
  if (status == WL_WRONG_PASSWORD) return "Password rejected by the router.";
  if (status == WL_CONNECT_FAILED) return "Router refused the connection.";
  return "No answer from the router (timeout). Weak signal?";
}

void rememberAccessPoint()
{
  wifiHintSsid = WiFi.SSID();
  wifiHintChannel = WiFi.channel();
  const uint8_t *bssid = WiFi.BSSID();
  if (bssid) memcpy(wifiHintBssid, bssid, 6);
  else wifiHintChannel = 0;
}

// Pick the strongest access point with this name. Important with repeaters/mesh.
bool findStrongestAccessPoint(const String &ssid)
{
  const int count = WiFi.scanNetworks(false, true);
  int best = -1;
  for (int i = 0; i < count; ++i)
  {
    if (WiFi.SSID(i) == ssid && (best < 0 || WiFi.RSSI(i) > WiFi.RSSI(best))) best = i;
  }
  if (best >= 0)
  {
    wifiHintSsid = ssid;
    wifiHintChannel = WiFi.channel(best);
    memcpy(wifiHintBssid, WiFi.BSSID(best), 6);
    Serial.printf("Wi-Fi scan: channel %d, %d dBm\n", static_cast<int>(wifiHintChannel),
                  static_cast<int>(WiFi.RSSI(best)));
  }
  WiFi.scanDelete();
  return best >= 0;
}

bool connectWiFi()
{
  if (!stationConfig.isValid())
  {
    lastError = "No valid saved configuration";
    return false;
  }
  // The setup-page test may already have opened exactly this connection.
  if (WiFi.status() == WL_CONNECTED && WiFi.SSID() == stationConfig.ssid &&
      WiFi.psk() == stationConfig.password) return true;

  WiFi.persistent(false); // Keep credentials only in our LittleFS configuration.
  WiFi.setAutoReconnect(false);

  int status = WL_IDLE_STATUS;
  for (uint8_t attempt = 0; attempt < WIFI_ATTEMPTS; ++attempt)
  {
    // Restart the radio every time: a half-finished handshake otherwise tends to
    // make all following attempts fail as well.
    WiFi.mode(WIFI_OFF);
    delay(100);
    WiFi.mode(WIFI_STA);
    WiFi.setSleepMode(WIFI_NONE_SLEEP);
    // 802.11g first: measured with this router, 11n attempts time out while 11g
    // connects within a second. One 11n attempt remains for other routers.
    WiFi.setPhyMode(attempt == 2 ? WIFI_PHY_MODE_11N : WIFI_PHY_MODE_11G);
    delay(50);

    bool useHint = attempt == 0 && wifiHintChannel > 0 && wifiHintSsid == stationConfig.ssid;
    const uint32_t timeout = useHint ? WIFI_FAST_TIMEOUT_MS : WIFI_ATTEMPT_TIMEOUT_MS;
    if (!useHint) useHint = findStrongestAccessPoint(stationConfig.ssid);

    Serial.printf("Wi-Fi attempt %u/%u, %s\n", attempt + 1, WIFI_ATTEMPTS,
                  useHint ? "known access point" : "any access point");
    if (useHint)
      WiFi.begin(stationConfig.ssid.c_str(), stationConfig.password.c_str(),
                 wifiHintChannel, wifiHintBssid);
    else
      WiFi.begin(stationConfig.ssid.c_str(), stationConfig.password.c_str());

    const uint32_t started = millis();
    while ((status = WiFi.status()) != WL_CONNECTED && status != WL_WRONG_PASSWORD &&
           status != WL_CONNECT_FAILED && millis() - started < timeout) delay(50);

    if (status == WL_CONNECTED)
    {
      rememberAccessPoint();
      Serial.printf("Wi-Fi connected after %lu ms, %d dBm, IP: ",
                    static_cast<unsigned long>(millis() - started), static_cast<int>(WiFi.RSSI()));
      Serial.println(WiFi.localIP());
      return true;
    }
    Serial.printf("Wi-Fi attempt failed, status=%d\n", status);
    wifiHintChannel = 0;
  }

  lastError = "Wi-Fi: " + wifiFailureText(status);
  Serial.println(lastError);
  return false;
}

String makeWeatherUrl(const char *endpoint)
{
  if (stationConfig.apiKey.length() == 0) return "";
  String url = "http://api.openweathermap.org/data/2.5/";
  url += endpoint;
  url += "?q=";
  url += urlEncode(stationConfig.city);
  url += ',';
  url += urlEncode(stationConfig.country);
  url += "&appid=";
  url += urlEncode(stationConfig.apiKey);
  url += "&units=metric&lang=";
  url += OWM_LANGUAGE;
  return url;
}

bool fetchCurrentWeather()
{
  WiFiClient client;
  HTTPClient http;
  http.setTimeout(12000);

  String url = makeWeatherUrl("weather");
  if (!http.begin(client, url))
  {
    lastError = "Current: HTTP begin failed";
    return false;
  }

  int status = http.GET();
  if (status != HTTP_CODE_OK)
  {
    lastError = "Weather server HTTP " + String(status);
    if (status == 401) lastError = "API key not accepted";
    if (status == 404) lastError = "City or country not found";
    if (status == 401 || status == 404) setupNeeded = true;
    Serial.println(lastError);
    http.end();
    return false;
  }

  DynamicJsonDocument filter(512); // heap: the stack is only 4 KB
  filter["dt"] = true;
  filter["timezone"] = true;
  filter["coord"]["lat"] = true;
  filter["coord"]["lon"] = true;
  filter["sys"]["sunrise"] = true;
  filter["sys"]["sunset"] = true;
  filter["main"]["temp"] = true;
  filter["main"]["feels_like"] = true;
  filter["main"]["humidity"] = true;
  filter["main"]["pressure"] = true;
  filter["wind"]["speed"] = true;
  filter["wind"]["gust"] = true;
  filter["wind"]["deg"] = true;
  filter["weather"][0]["id"] = true;
  filter["weather"][0]["description"] = true;

  DynamicJsonDocument doc(2048); // heap: the stack is only 4 KB
  DeserializationError error = deserializeJson(
    doc, http.getStream(), DeserializationOption::Filter(filter)
  );
  http.end();

  if (error)
  {
    lastError = "Current JSON: " + String(error.c_str());
    Serial.println(lastError);
    return false;
  }

  currentWeather.timestampUtc = doc["dt"] | 0L;
  currentWeather.timezoneOffset = doc["timezone"] | 0L;
  currentWeather.sunriseUtc = doc["sys"]["sunrise"] | 0L;
  currentWeather.sunsetUtc = doc["sys"]["sunset"] | 0L;
  currentWeather.latitude = doc["coord"]["lat"] | NAN;
  currentWeather.longitude = doc["coord"]["lon"] | NAN;
  currentWeather.temperature = doc["main"]["temp"] | NAN;
  currentWeather.feelsLike = doc["main"]["feels_like"] | NAN;
  currentWeather.humidity = doc["main"]["humidity"] | 0;
  currentWeather.pressure = doc["main"]["pressure"] | 0;
  currentWeather.windSpeedMs = doc["wind"]["speed"] | 0.0f;
  currentWeather.windGustMs = doc["wind"]["gust"] | NAN;
  currentWeather.windDegrees = doc["wind"]["deg"] | 0;
  currentWeather.weatherId = doc["weather"][0]["id"] | 800;
  currentWeather.description = doc["weather"][0]["description"].as<String>();
  capitalizeFirst(currentWeather.description);
  currentWeather.valid = currentWeather.timestampUtc > 0 && !isnan(currentWeather.temperature);

  if (currentWeather.valid) rememberPressure(currentWeather.timestampUtc, currentWeather.pressure);
  if (!currentWeather.valid)
  {
    lastError = "Current response incomplete";
    return false;
  }
  return true;
}

int forecastIndexForDay(int year, int yearDay)
{
  for (uint8_t i = 0; i < FORECAST_DAYS; ++i)
  {
    if (forecast[i].valid && forecast[i].year == year && forecast[i].yearDay == yearDay)
      return i;
  }
  for (uint8_t i = 0; i < FORECAST_DAYS; ++i)
  {
    if (!forecast[i].valid)
    {
      forecast[i].valid = true;
      forecast[i].year = year;
      forecast[i].yearDay = yearDay;
      return i;
    }
  }
  return -1;
}

bool fetchForecast()
{
  WiFiClient client;
  HTTPClient http;
  http.setTimeout(15000);

  String url = makeWeatherUrl("forecast");
  url += "&cnt=40";
  if (!http.begin(client, url))
  {
    lastError = "Forecast: HTTP begin failed";
    return false;
  }

  int status = http.GET();
  if (status != HTTP_CODE_OK)
  {
    lastError = "Forecast HTTP " + String(status);
    Serial.println(lastError);
    http.end();
    return false;
  }

  // The filter keeps only fields used below and prevents the full response from
  // consuming ESP8266 memory.
  DynamicJsonDocument filter(512); // heap: the stack is only 4 KB
  filter["city"]["timezone"] = true;
  filter["list"][0]["dt"] = true;
  filter["list"][0]["main"]["temp_min"] = true;
  filter["list"][0]["main"]["temp_max"] = true;
  filter["list"][0]["weather"][0]["id"] = true;
  filter["list"][0]["pop"] = true;

  DynamicJsonDocument doc(15360);
  DeserializationError error = deserializeJson(
    doc, http.getStream(), DeserializationOption::Filter(filter)
  );
  http.end();

  if (error)
  {
    lastError = "Forecast JSON: " + String(error.c_str());
    Serial.println(lastError);
    return false;
  }

  long timezoneOffset = doc["city"]["timezone"] | currentWeather.timezoneOffset;
  tm today;
  localTm(currentWeather.timestampUtc, timezoneOffset, today);

  resetForecast();
  nextDay = NextDaySummary();
  outlook = PrecipitationOutlook();
  outlook.valid = true;
  outlook.now = isPrecipitation(currentWeather.weatherId);
  outlook.snow = currentWeather.weatherId / 100 == 6;
  uint8_t entryIndex = 0;
  JsonArray entries = doc["list"].as<JsonArray>();
  for (JsonObject entry : entries)
  {
    if (entryIndex++ < 8) // 8 x 3 hours
    {
      nextDay.valid = true;
      const int entryId = entry["weather"][0]["id"] | 800;
      if (outlook.changeUtc == 0 && isPrecipitation(entryId) != outlook.now)
      {
        outlook.changeUtc = entry["dt"] | 0L;
        if (!outlook.now) outlook.snow = entryId / 100 == 6;
      }
      nextDay.minimum = min(nextDay.minimum, entry["main"]["temp_min"] | 999.0f);
      nextDay.maximum = max(nextDay.maximum, entry["main"]["temp_max"] | -999.0f);
      nextDay.precipitationProbability = max(nextDay.precipitationProbability, entry["pop"] | 0.0f);
    }

    long epoch = entry["dt"] | 0L;
    tm when;
    localTm(epoch, timezoneOffset, when);

    // The four cards show the next four calendar days, not the remainder of today.
    if (when.tm_year == today.tm_year && when.tm_yday == today.tm_yday) continue;

    int index = forecastIndexForDay(when.tm_year, when.tm_yday);
    if (index < 0) continue;

    DailyForecast &day = forecast[index];
    float low = entry["main"]["temp_min"] | 999.0f;
    float high = entry["main"]["temp_max"] | -999.0f;
    if (low < day.minimum) day.minimum = low;
    if (high > day.maximum) day.maximum = high;

    float pop = entry["pop"] | 0.0f;
    if (pop > day.precipitationProbability) day.precipitationProbability = pop;

    int hourDistance = abs(when.tm_hour - 12);
    if (hourDistance < day.representativeHourDistance)
    {
      day.representativeHourDistance = hourDistance;
      day.representativeUtc = epoch;
      day.weatherId = entry["weather"][0]["id"] | 800;
    }
  }

  return forecast[0].valid;
}

void clearWeatherAlert()
{
  weatherAlert.active = false;
  weatherAlert.official = false;
  weatherAlert.upcoming = false;
  weatherAlert.priority = 0;
  weatherAlert.startUtc = 0;
  weatherAlert.endUtc = 0;
  weatherAlert.label = "";
  weatherAlert.secondaryLabel = "";
}

// Finds "ice" in "black ice" but not in "notice".
bool hasWordStart(const String &text, const char *word)
{
  int at = text.indexOf(word);
  while (at >= 0)
  {
    if (at == 0 || text[at - 1] < 'a' || text[at - 1] > 'z') return true;
    at = text.indexOf(word, at + 1);
  }
  return false;
}

uint8_t alertPriority(const String &eventLower,
                      const String &severityLower,
                      const String &urgencyLower)
{
  uint8_t priority = 30;
  if (eventLower.indexOf("tornado") >= 0 || eventLower.indexOf("hurricane") >= 0 ||
      eventLower.indexOf("cyclone") >= 0 || eventLower.indexOf("tsunami") >= 0 ||
      eventLower.indexOf("extreme") >= 0) priority = 100;
  else if (eventLower.indexOf("severe") >= 0) priority = 95;
  else if (eventLower.indexOf("thunder") >= 0 || hasWordStart(eventLower, "hail")) priority = 90;
  else if (eventLower.indexOf("avalanche") >= 0 || eventLower.indexOf("flood") >= 0) priority = 88;
  else if (eventLower.indexOf("heavy rain") >= 0 || eventLower.indexOf("rainstorm") >= 0 ||
           eventLower.indexOf("downpour") >= 0) priority = 84;
  else if (eventLower.indexOf("snow") >= 0 || hasWordStart(eventLower, "ice") ||
           eventLower.indexOf("freez") >= 0 || eventLower.indexOf("blizzard") >= 0 ||
           eventLower.indexOf("sleet") >= 0) priority = 80;
  else if (eventLower.indexOf("wind") >= 0 || eventLower.indexOf("gale") >= 0 ||
           eventLower.indexOf("storm") >= 0) priority = 75;
  else if (hasWordStart(eventLower, "heat") || eventLower.indexOf("cold") >= 0 ||
           eventLower.indexOf("frost") >= 0) priority = 70;
  else if (eventLower.indexOf("fog") >= 0 || eventLower.indexOf("visibility") >= 0) priority = 68;
  else if (eventLower.indexOf("dust") >= 0 || hasWordStart(eventLower, "sand") ||
           eventLower.indexOf("smoke") >= 0) priority = 65;
  else if (eventLower.indexOf("warning") >= 0) priority = 60;
  else if (eventLower.indexOf("watch") >= 0) priority = 50;
  else if (eventLower.indexOf("advisory") >= 0) priority = 40;

  // Use source-provided severity/urgency when those optional fields exist.
  // One Call alerts do not always include them, so event wording remains the fallback.
  if (severityLower == "extreme") priority = 100;
  else if (severityLower == "severe" && priority < 95) priority = 95;
  else if (severityLower == "moderate" && priority < 70) priority = 70;
  else if (severityLower == "minor" && priority < 40) priority = 40;

  if (urgencyLower == "immediate" && priority < 100)
  {
    const uint8_t room = 100 - priority;
    priority += room < 3 ? room : 3;
  }
  else if (urgencyLower == "expected" && priority < 100) ++priority;

  // Any official alert returned by the source remains eligible even when its
  // category, severity, or urgency wording is unfamiliar.
  return priority;
}

String compactOfficialAlertLabel(const String &event)
{
  String lower = event;
  lower.toLowerCase();
  if (lower.indexOf("tornado") >= 0 || lower.indexOf("hurricane") >= 0 ||
      lower.indexOf("cyclone") >= 0 || lower.indexOf("tsunami") >= 0) return "EXTREME WEATHER WARNING";
  if (lower.indexOf("thunder") >= 0 && hasWordStart(lower, "hail")) return "THUNDERSTORM/HAIL WARNING";
  if (lower.indexOf("thunder") >= 0) return "THUNDERSTORM WARNING";
  if (hasWordStart(lower, "hail")) return "HAIL WARNING";
  if (lower.indexOf("avalanche") >= 0) return "AVALANCHE WARNING";
  if (lower.indexOf("flood") >= 0) return "FLOOD WARNING";
  if (lower.indexOf("heavy rain") >= 0 || lower.indexOf("rainstorm") >= 0 ||
      lower.indexOf("downpour") >= 0) return "HEAVY RAIN WARNING";
  if (lower.indexOf("snow") >= 0 || hasWordStart(lower, "ice") ||
      lower.indexOf("freez") >= 0 || lower.indexOf("blizzard") >= 0 ||
      lower.indexOf("sleet") >= 0) return "SNOW/ICE WARNING";
  if (lower.indexOf("wind") >= 0 || lower.indexOf("gale") >= 0) return "STRONG WIND WARNING";
  if (lower.indexOf("storm") >= 0) return "STORM WARNING";
  if (hasWordStart(lower, "heat")) return "EXTREME HEAT WARNING";
  if (lower.indexOf("cold") >= 0 || lower.indexOf("frost") >= 0) return "EXTREME COLD WARNING";
  if (lower.indexOf("fog") >= 0) return "DANGEROUS FOG WARNING";
  if (lower.indexOf("visibility") >= 0) return "LOW VISIBILITY WARNING";
  if (lower.indexOf("dust") >= 0 || hasWordStart(lower, "sand")) return "DUST/SAND WARNING";
  if (lower.indexOf("smoke") >= 0) return "SMOKE WARNING";
  if (lower.indexOf("severe") >= 0 || lower.indexOf("extreme") >= 0) return "SEVERE WEATHER WARNING";

  // Preserve an unrecognized official event instead of silently dropping it.
  String label = event;
  label.toUpperCase();
  if (label.length() == 0) label = "WEATHER WARNING";
  return label;
}

bool fetchOfficialAlerts()
{
  if (isnan(currentWeather.latitude) || isnan(currentWeather.longitude))
  {
    Serial.println(F("Official alerts skipped: coordinates unavailable."));
    return false;
  }

  WiFiClient client;
  HTTPClient http;
  http.setTimeout(12000);

  String url = "http://api.openweathermap.org/data/3.0/onecall?lat=";
  url += String(currentWeather.latitude, 6);
  url += "&lon=";
  url += String(currentWeather.longitude, 6);
  url += "&exclude=current,minutely,hourly,daily&units=metric&lang=";
  url += OWM_LANGUAGE;
  url += "&appid=";
  url += urlEncode(stationConfig.apiKey);

  if (!http.begin(client, url))
  {
    Serial.println(F("Official alerts: HTTP begin failed."));
    return false;
  }

  int status = http.GET();
  if (status != HTTP_CODE_OK)
  {
    // One Call 3.0 can be unavailable for the configured API plan. Alerts are
    // optional and must never break the otherwise working weather update.
    Serial.printf("Official alerts unavailable (HTTP %d).\n", status);
    // The key has no One Call plan: do not spend battery asking every hour.
    if (status == 401 || status == 403) alertsUnavailable = true;
    http.end();
    return false;
  }

  DynamicJsonDocument filter(512); // heap: the stack is only 4 KB
  filter["alerts"][0]["event"] = true;
  filter["alerts"][0]["start"] = true;
  filter["alerts"][0]["end"] = true;
  filter["alerts"][0]["expiry"] = true;
  filter["alerts"][0]["expires"] = true;
  filter["alerts"][0]["severity"] = true;
  filter["alerts"][0]["urgency"] = true;

  DynamicJsonDocument doc(4096);
  DeserializationError error = deserializeJson(
    doc, http.getStream(), DeserializationOption::Filter(filter)
  );
  http.end();
  if (error)
  {
    Serial.print(F("Official alerts JSON: "));
    Serial.println(error.c_str());
    return false;
  }

  const long nowUtc = currentWeather.timestampUtc;
  uint8_t availableCount = 0;
  JsonArray alerts = doc["alerts"].as<JsonArray>();
  for (JsonObject alert : alerts)
  {
    String event = alert["event"].as<String>();
    long startUtc = alert["start"] | 0L;
    long endUtc = alert["end"] | 0L;
    if (endUtc == 0) endUtc = alert["expiry"] | 0L;
    if (endUtc == 0) endUtc = alert["expires"] | 0L;
    if (endUtc > 0 && endUtc < nowUtc) continue; // Never display expired alerts.
    ++availableCount;

    String eventLower = event;
    String severityLower = alert["severity"].as<String>();
    String urgencyLower = alert["urgency"].as<String>();
    eventLower.toLowerCase();
    severityLower.toLowerCase();
    urgencyLower.toLowerCase();

    const uint8_t priority = alertPriority(eventLower, severityLower, urgencyLower);
    const String label = compactOfficialAlertLabel(event);
    const bool candidateUpcoming = startUtc > 0 && startUtc > nowUtc;
    const bool samePriority = weatherAlert.active && priority == weatherAlert.priority;
    bool candidateMoreCurrent = false;

    if (samePriority)
    {
      if (weatherAlert.upcoming != candidateUpcoming)
      {
        candidateMoreCurrent = !candidateUpcoming; // Active warning beats future warning.
      }
      else if (candidateUpcoming)
      {
        candidateMoreCurrent = startUtc > 0 &&
                               (weatherAlert.startUtc == 0 || startUtc < weatherAlert.startUtc);
      }
      else
      {
        candidateMoreCurrent = endUtc > 0 &&
                               (weatherAlert.endUtc == 0 || endUtc < weatherAlert.endUtc);
      }
    }

    if (!weatherAlert.active || priority > weatherAlert.priority)
    {
      weatherAlert.active = true;
      weatherAlert.official = true;
      weatherAlert.upcoming = candidateUpcoming;
      weatherAlert.priority = priority;
      weatherAlert.startUtc = startUtc;
      weatherAlert.endUtc = endUtc;
      weatherAlert.label = label;
      weatherAlert.secondaryLabel = "";
    }
    else if (samePriority && label == weatherAlert.label)
    {
      if (candidateMoreCurrent)
      {
        weatherAlert.upcoming = candidateUpcoming;
        weatherAlert.startUtc = startUtc;
        weatherAlert.endUtc = endUtc;
      }
    }
    else if (samePriority && (candidateMoreCurrent || label != weatherAlert.secondaryLabel))
    {
      // At equal severity, active/sooner alerts are primary. Preserve one peer
      // for optional combination only when the measured banner text fits.
      if (candidateMoreCurrent)
      {
        weatherAlert.secondaryLabel = weatherAlert.label;
        weatherAlert.upcoming = candidateUpcoming;
        weatherAlert.startUtc = startUtc;
        weatherAlert.endUtc = endUtc;
        weatherAlert.label = label;
      }
      else if (weatherAlert.secondaryLabel.length() == 0)
      {
        weatherAlert.secondaryLabel = label;
      }
    }
  }

  Serial.printf("Official weather alerts: %u current/upcoming; selected=%s\n",
                availableCount, weatherAlert.active ? weatherAlert.label.c_str() : "none");
  return true;
}

void applyLocalDangerousWindFallback()
{
  if (weatherAlert.active) return; // Official active warning always wins.

  bool dangerousSustained = currentWeather.windSpeedMs >= DANGEROUS_SUSTAINED_WIND_MS;
  bool dangerousGust = !isnan(currentWeather.windGustMs) &&
                       currentWeather.windGustMs >= DANGEROUS_GUST_MS;
  if (!dangerousSustained && !dangerousGust) return;

  weatherAlert.active = true;
  weatherAlert.official = false;
  weatherAlert.upcoming = false;
  weatherAlert.priority = 55;
  weatherAlert.label = dangerousGust ? "DANGEROUS WIND GUSTS" : "DANGEROUS WIND";
  weatherAlert.secondaryLabel = "";
  Serial.print(F("Local warning fallback selected: "));
  Serial.println(weatherAlert.label);
}

String weatherAlertDisplayText()
{
  if (!weatherAlert.active) return "";
  return String(weatherAlert.official ? "ALERT: " : "LOCAL: ") + weatherAlert.label;
}

String formatAlertLocalDateTime(long utcEpoch)
{
  if (utcEpoch <= 0) return "";
  return weekdayName(utcEpoch, currentWeather.timezoneOffset) + " " +
         formatClock(utcEpoch, currentWeather.timezoneOffset);
}

String weatherAlertTimeText()
{
  if (!weatherAlert.active || !weatherAlert.official) return "";

  // Use only source-provided timestamps. Missing expiry stays missing.
  if (weatherAlert.upcoming && weatherAlert.startUtc > 0)
  {
    String timing = "from ";
    timing += formatAlertLocalDateTime(weatherAlert.startUtc);
    if (weatherAlert.endUtc > 0)
    {
      timing += " to ";
      timing += formatAlertLocalDateTime(weatherAlert.endUtc);
    }
    return timing;
  }
  if (weatherAlert.endUtc > 0)
  {
    String timing = "until ";
    timing += formatAlertLocalDateTime(weatherAlert.endUtc);
    return timing;
  }
  return "";
}

bool updateWeather()
{
  lastError = "";
  setupNeeded = false;
  if (!stationConfig.isValid())
  {
    setupNeeded = true;
    lastError = "No settings saved yet";
    Serial.println(F("Weather update skipped: no valid configuration."));
    return false;
  }
  printMemoryDiagnostics(F("before weather update"));

  if (!connectWiFi())
  {
    setupNeeded = true;
    printMemoryDiagnostics(F("weather update: Wi-Fi unavailable"));
    return false;
  }

  clearWeatherAlert();
  bool currentOk = fetchCurrentWeather();
  printMemoryDiagnostics(F("after current-weather request"));

  bool forecastOk = currentOk && (fetchForecast() || fetchForecast());
  if (currentOk && !forecastOk)
  {
    // Never show old hours as new. Day cards may stay while they are still ahead.
    nextDay = NextDaySummary();
    outlook = PrecipitationOutlook();
    tm today, first;
    localTm(currentWeather.timestampUtc, currentWeather.timezoneOffset, today);
    localTm(forecast[0].representativeUtc, currentWeather.timezoneOffset, first);
    if (forecast[0].representativeUtc < currentWeather.timestampUtc ||
        first.tm_yday == today.tm_yday) resetForecast();
  }
  printMemoryDiagnostics(F("after forecast request"));

  bool officialAlertSourceOk = currentOk && !alertsUnavailable && fetchOfficialAlerts();
  if (currentOk) applyLocalDangerousWindFallback();
  Serial.printf("Alert source: %s; display: %s\n",
                officialAlertSourceOk ? "official available" : "official unavailable",
                weatherAlert.active ? weatherAlertDisplayText().c_str() : "none");
  printMemoryDiagnostics(F("after alerts request"));

  if (!currentOk) return false;
  if (!forecastOk)
  {
    Serial.println(F("Current conditions updated, forecast unavailable."));
    return true; // Still render useful current conditions.
  }

  lastError = "";
  return true;
}

// -----------------------------------------------------------------------------
// Drawing helpers
// -----------------------------------------------------------------------------
void setFontAndColor(const GFXfont *font, uint16_t color = GxEPD_BLACK)
{
  display.setFont(font);
  display.setTextColor(color);
}

int16_t textWidth(const String &text)
{
  int16_t x1, y1;
  uint16_t width, height;
  display.getTextBounds(text, 0, 0, &x1, &y1, &width, &height);
  return static_cast<int16_t>(width);
}

void printRight(const String &text, int16_t rightX, int16_t baselineY)
{
  display.setCursor(rightX - textWidth(text), baselineY);
  display.print(text);
}

void printCentered(const String &text, int16_t centerX, int16_t baselineY)
{
  int16_t x1, y1;
  uint16_t width, height;
  display.getTextBounds(text, 0, baselineY, &x1, &y1, &width, &height);
  display.setCursor(centerX - static_cast<int16_t>(width) / 2 - x1, baselineY);
  display.print(text);
}

void drawFittedStartupTitle()
{
  const String title = "WEATHER STATION";
  const GFXfont *fonts[] = {
    &FreeSansBold24pt7b,
    &FreeSansBold12pt7b,
    &FreeSansBold9pt7b
  };
  const int16_t baselines[] = {67, 62, 59};
  constexpr uint16_t MAX_TITLE_WIDTH = 340;

  for (uint8_t i = 0; i < 3; ++i)
  {
    setFontAndColor(fonts[i]);
    int16_t x1, y1;
    uint16_t width, height;
    display.getTextBounds(title, 0, baselines[i], &x1, &y1, &width, &height);
    if (width <= MAX_TITLE_WIDTH || i == 2)
    {
      display.setCursor((400 - static_cast<int16_t>(width)) / 2 - x1, baselines[i]);
      display.print(title);
      return;
    }
  }
}

// The bundled fonts contain no degree sign. DEGREE in a string is drawn as a ring
// in a size matching the font. Returns the x position after the text; with
// draw=false it only measures.
constexpr char DEGREE = '\x01';
int16_t drawDegreeText(const GFXfont *font, const String &text, int16_t x,
                       int16_t baselineY, uint16_t color, bool draw = true)
{
  const GFXglyph *glyphs = reinterpret_cast<const GFXglyph *>(pgm_read_ptr(&font->glyph));
  const int16_t capHeight = -static_cast<int8_t>(pgm_read_byte(&glyphs['H' - ' '].yOffset));
  const int16_t radius = capHeight > 20 ? 5 : 2;
  setFontAndColor(font, color);
  for (size_t i = 0; i < text.length(); ++i)
  {
    const char c = text[i];
    if (c == DEGREE)
    {
      if (draw)
      {
        const int16_t cx = x + radius + 1;
        const int16_t cy = baselineY - capHeight + radius;
        display.drawCircle(cx, cy, radius, color);
        if (radius > 2)
        {
          display.drawCircle(cx, cy, radius - 1, color);
          display.drawCircle(cx, cy, radius - 2, color);
        }
      }
      x += 2 * radius + 4;
      continue;
    }
    if (c < ' ' || c > '~') continue;
    if (draw)
    {
      display.setCursor(x, baselineY);
      display.print(c);
    }
    x += pgm_read_byte(&glyphs[c - ' '].xAdvance);
  }
  return x;
}

int16_t degreeTextWidth(const GFXfont *font, const String &text)
{
  return drawDegreeText(font, text, 0, 0, GxEPD_BLACK, false);
}

uint16_t temperatureColor(float value)
{
  return !isnan(value) && (value <= FROST_C || value >= HEAT_C) ? GxEPD_RED : GxEPD_BLACK;
}

String wholeDegrees(float value)
{
  return String(static_cast<int>(roundf(value)));
}

String fitText(String text, int16_t maxWidth)
{
  if (textWidth(text) <= maxWidth) return text;
  while (text.length() > 3 && textWidth(text + "...") > maxWidth)
    text.remove(text.length() - 1);
  return text + "...";
}

void drawSun(int16_t x, int16_t y, int16_t radius, uint16_t color)
{
  display.drawCircle(x, y, radius, color);
  for (int angle = 0; angle < 360; angle += 45)
  {
    float rad = angle * PI / 180.0f;
    int16_t x1 = x + cosf(rad) * (radius + 2);
    int16_t y1 = y + sinf(rad) * (radius + 2);
    int16_t x2 = x + cosf(rad) * (radius + 6);
    int16_t y2 = y + sinf(rad) * (radius + 6);
    display.drawLine(x1, y1, x2, y2, color);
  }
}

void drawVerticalArrow(int16_t centerX, int16_t centerY, bool upward, uint16_t color)
{
  // Primitive-only arrow: no Unicode glyph and no bitmap dependency.
  if (upward)
  {
    display.drawFastVLine(centerX, centerY - 4, 10, color);
    display.fillTriangle(centerX, centerY - 8,
                         centerX - 4, centerY - 2,
                         centerX + 4, centerY - 2, color);
  }
  else
  {
    display.drawFastVLine(centerX, centerY - 5, 10, color);
    display.fillTriangle(centerX, centerY + 8,
                         centerX - 4, centerY + 2,
                         centerX + 4, centerY + 2, color);
  }
}

int16_t weatherCloudBottom(int16_t centerY, int16_t size)
{
  const int16_t lobeRadius = maxI16(3, size / 5);
  const int16_t lowerRadius = maxI16(3, size / 6);
  const int16_t lowerOffset = maxI16(1, lobeRadius / 3);
  return centerY + lowerOffset + lowerRadius;
}

void drawWeatherCloud(int16_t centerX, int16_t centerY,
                      int16_t size, uint16_t color)
{
  // Organic cloud silhouette made only from overlapping rounded lobes. The two
  // lower circles create a short curved/scalloped base; there is no rectangle,
  // wide bar or trapezoid anywhere in the primitive.
  const int16_t lobeRadius = maxI16(3, size / 5);
  const int16_t lowerRadius = maxI16(3, size / 6);
  const int16_t lowerOffset = maxI16(1, lobeRadius / 3);

  display.fillCircle(centerX - lobeRadius, centerY,
                     lobeRadius, color);
  display.fillCircle(centerX, centerY - lobeRadius,
                     lobeRadius + 1, color);
  display.fillCircle(centerX + lobeRadius, centerY,
                     lobeRadius, color);
  display.fillCircle(centerX - lobeRadius / 2, centerY + lowerOffset,
                     lowerRadius, color);
  display.fillCircle(centerX + lobeRadius / 2, centerY + lowerOffset,
                     lowerRadius, color);
}

void drawSnowflake(int16_t centerX, int16_t centerY,
                   int16_t radius, uint16_t color)
{
  display.drawLine(centerX - radius, centerY,
                   centerX + radius, centerY, color);
  display.drawLine(centerX, centerY - radius,
                   centerX, centerY + radius, color);
  display.drawLine(centerX - radius + 1, centerY - radius + 1,
                   centerX + radius - 1, centerY + radius - 1, color);
  display.drawLine(centerX - radius + 1, centerY + radius - 1,
                   centerX + radius - 1, centerY - radius + 1, color);
}

int16_t precipitationMarkX(int16_t centerX, uint8_t index,
                           uint8_t count, int16_t spacing)
{
  return centerX + (static_cast<int16_t>(2 * index) - (count - 1)) * spacing / 2;
}

void drawRainStrokes(int16_t centerX, int16_t topY, int16_t length,
                     int16_t size, uint8_t count, bool bold)
{
  const int16_t spacing = maxI16(5, size / 6);
  const int16_t slant = maxI16(2, size / 12);
  for (uint8_t i = 0; i < count; ++i)
  {
    const int16_t x = precipitationMarkX(centerX, i, count, spacing);
    display.drawLine(x, topY, x - slant, topY + length, GxEPD_RED);
    if (bold)
      display.drawLine(x + 1, topY, x - slant + 1, topY + length, GxEPD_RED);
  }
}

void drawDrizzleDots(int16_t centerX, int16_t centerY,
                     int16_t size, uint8_t count)
{
  const int16_t spacing = maxI16(5, size / 6);
  const int16_t radius = size >= 55 ? 2 : 1;
  for (uint8_t i = 0; i < count; ++i)
  {
    const int16_t x = precipitationMarkX(centerX, i, count, spacing);
    display.fillCircle(x, centerY, radius, GxEPD_RED);
  }
}

void drawDrizzleStrokes(int16_t centerX, int16_t topY,
                        int16_t size, uint8_t count, bool bold)
{
  const int16_t shortLength = maxI16(2, size / 12);
  drawRainStrokes(centerX, topY, shortLength, size, count, bold);
}

void drawSnowMarks(int16_t centerX, int16_t centerY,
                   int16_t size, uint8_t count, bool heavy)
{
  const int16_t spacing = maxI16(5, size / 6);
  const int16_t radius = maxI16(2, size / (heavy ? 10 : 13));
  for (uint8_t i = 0; i < count; ++i)
  {
    const int16_t x = precipitationMarkX(centerX, i, count, spacing);
    drawSnowflake(x, centerY, radius, GxEPD_RED);
    if (heavy && size >= 55)
      display.drawCircle(x, centerY, radius + 1, GxEPD_RED);
  }
}

void drawLightningBolt(int16_t centerX, int16_t topY,
                       int16_t length, bool heavy)
{
  const int16_t midY = topY + length / 2;
  const int16_t lateral = maxI16(2, length / 3);
  display.drawLine(centerX + 1, topY,
                   centerX - lateral, midY, GxEPD_BLACK);
  display.drawLine(centerX - lateral, midY,
                   centerX + lateral, midY - 1, GxEPD_BLACK);
  display.drawLine(centerX + lateral, midY - 1,
                   centerX - 1, topY + length, GxEPD_BLACK);
  if (heavy)
    display.drawLine(centerX + 2, topY,
                     centerX, topY + length, GxEPD_BLACK);
}

void drawRainAndSnow(int16_t centerX, int16_t topY,
                     int16_t length, int16_t size,
                     uint8_t rainCount, uint8_t snowCount)
{
  const int16_t spacing = maxI16(5, size / 6);
  // Keep rain on the left and snow on the right with no overlapping marks.
  const int16_t leftCenter = centerX - spacing;
  const int16_t rightCenter = centerX + spacing;
  if (rainCount > 0)
    drawRainStrokes(leftCenter, topY, length, size, rainCount, false);
  if (snowCount > 0)
    drawSnowMarks(rightCenter, topY + maxI16(2, size / 13),
                  size, snowCount, false);
}

void drawAtmosphereIcon(int weatherId, int16_t centerX,
                        int16_t centerY, int16_t size)
{
  const int16_t half = size / 2;
  if (weatherId == 781) // tornado
  {
    const int16_t funnelHalf = size * 2 / 5;
    for (uint8_t row = 0; row < 5; ++row)
    {
      const int16_t y = centerY - half + 5 + row * maxI16(3, size / 7);
      const int16_t width = funnelHalf - row * maxI16(2, size / 12);
      display.drawFastHLine(centerX - width, y, 2 * width + 1, GxEPD_BLACK);
    }
    return;
  }

  if (weatherId == 771) // squall
  {
    const int16_t windHalf = size * 2 / 5;
    for (int8_t row = -1; row <= 1; ++row)
    {
      const int16_t y = centerY + row * maxI16(5, size / 5);
      const int16_t offset = row == 0 ? 0 : size / 10;
      display.drawFastHLine(centerX - windHalf + offset, y,
                            2 * windHalf + 1 - offset, GxEPD_BLACK);
    }
    return;
  }

  // Mist, smoke, haze, fog, sand, dust and ash: a stable stack of lines.
  const int16_t lineHalf = size * 2 / 5;
  const int16_t spacing = maxI16(4, size / 7);
  for (int8_t row = -2; row <= 2; ++row)
  {
    const int16_t inset = (row & 1) ? size / 10 : 0;
    display.drawFastHLine(centerX - lineHalf + inset,
                          centerY + row * spacing,
                          2 * (lineHalf - inset) + 1, GxEPD_BLACK);
  }
}

void drawWeatherIcon(int weatherId, int16_t centerX, int16_t centerY,
                     int16_t size, int16_t precipitationShift)
{
  const int group = weatherId / 100;
  const int16_t sunRadius = maxI16(5, size / 5);

  if (weatherId == 800) // clear sky
  {
    drawSun(centerX, centerY, sunRadius, GxEPD_BLACK);
    return;
  }

  if (weatherId == 801 || weatherId == 802) // few/scattered clouds
  {
    // The Sun uses exactly the Sunny radius at this size; a proportional cloud
    // is layered over the lower-right quadrant.
    drawSun(centerX - size / 7, centerY - size / 7,
            sunRadius, GxEPD_BLACK);
    drawWeatherCloud(centerX + size / 10, centerY + size / 10,
                     size * 3 / 5, GxEPD_BLACK);
    return;
  }

  if (weatherId == 803 || weatherId == 804) // broken/overcast clouds
  {
    drawWeatherCloud(centerX - size / 20, centerY - size / 20,
                     size, GxEPD_BLACK);
    if (weatherId == 803)
      drawWeatherCloud(centerX + size / 9, centerY + size / 9,
                       size * 3 / 4, GxEPD_BLACK);
    return;
  }

  if (group == 7) // mist/fog/haze/smoke/dust/squall/tornado
  {
    drawAtmosphereIcon(weatherId, centerX, centerY, size);
    return;
  }

  // Precipitation and thunderstorm content may be shifted left in forecast
  // cards, while the requested icon slot and vertical center remain identical.
  const int16_t weatherCenterX = centerX + precipitationShift;
  const int16_t cloudCenterY = centerY - size / 6;
  drawWeatherCloud(weatherCenterX, cloudCenterY, size, GxEPD_BLACK);

  const int16_t cloudBottom = weatherCloudBottom(cloudCenterY, size);
  const int16_t precipitationTop = cloudBottom + 3; // exactly two white rows
  const int16_t normalLength = maxI16(4, size / 6);
  const int16_t longLength = normalLength + maxI16(2, size / 18);
  const int16_t shortLength = maxI16(3, normalLength - 2);

  if (group == 2) // OpenWeather 200-232: Thunderstorm
  {
    const bool lightBolt = weatherId == 210;
    const bool heavyBolt = weatherId == 202 || weatherId == 212 || weatherId == 221;
    const int16_t boltX = weatherCenterX - ((weatherId >= 200 && weatherId <= 202) ? size / 6 : 0);
    drawLightningBolt(boltX, precipitationTop,
                      lightBolt ? shortLength : (heavyBolt ? longLength : normalLength),
                      heavyBolt);

    const int16_t marksCenterX = weatherCenterX + size / 6;
    switch (weatherId)
    {
      case 200: // thunderstorm with light rain
        drawRainStrokes(marksCenterX, precipitationTop, shortLength, size, 2, false); break;
      case 201: // thunderstorm with rain
        drawRainStrokes(marksCenterX, precipitationTop, normalLength, size, 3, false); break;
      case 202: // thunderstorm with heavy rain
        drawRainStrokes(marksCenterX, precipitationTop, longLength, size, 4, true); break;
      case 230: // thunderstorm with light drizzle
        drawDrizzleDots(marksCenterX, precipitationTop + 1, size, 2); break;
      case 231: // thunderstorm with drizzle
        drawDrizzleDots(marksCenterX, precipitationTop + 1, size, 3); break;
      case 232: // thunderstorm with heavy drizzle
        drawDrizzleStrokes(marksCenterX, precipitationTop, size, 4, true); break;
      case 210: // light thunderstorm: short lightning only
      case 211: // thunderstorm: normal lightning only
      case 212: // heavy thunderstorm: bold/long lightning only
      case 221: // ragged thunderstorm: bold/long lightning only
        break;
      default: break;
    }
    return;
  }

  if (group == 3) // OpenWeather 300-321: Drizzle
  {
    switch (weatherId)
    {
      case 300: drawDrizzleDots(weatherCenterX, precipitationTop + 1, size, 2); break;
      case 301: drawDrizzleDots(weatherCenterX, precipitationTop + 1, size, 3); break;
      case 302: drawDrizzleDots(weatherCenterX, precipitationTop + 1, size, 4); break;
      case 310: drawDrizzleStrokes(weatherCenterX, precipitationTop, size, 2, false); break;
      case 311: drawDrizzleStrokes(weatherCenterX, precipitationTop, size, 3, false); break;
      case 312: drawDrizzleStrokes(weatherCenterX, precipitationTop, size, 4, true); break;
      case 313: // shower rain and drizzle: one rain stroke + two dots
        drawRainStrokes(weatherCenterX - size / 8, precipitationTop,
                        normalLength, size, 1, false);
        drawDrizzleDots(weatherCenterX + size / 8,
                        precipitationTop + 1, size, 2); break;
      case 314: // heavy shower rain and drizzle
        drawRainStrokes(weatherCenterX - size / 8, precipitationTop,
                        longLength, size, 2, true);
        drawDrizzleDots(weatherCenterX + size / 7,
                        precipitationTop + 1, size, 2); break;
      case 321: drawDrizzleStrokes(weatherCenterX, precipitationTop, size, 3, false); break;
      default:  drawDrizzleDots(weatherCenterX, precipitationTop + 1, size, 3); break;
    }
    return;
  }

  if (group == 5) // OpenWeather 500-531: Rain
  {
    switch (weatherId)
    {
      case 500: // light rain: two thin, short strokes
        drawRainStrokes(weatherCenterX, precipitationTop, shortLength, size, 2, false); break;
      case 501: // moderate rain: three ordinary strokes
        drawRainStrokes(weatherCenterX, precipitationTop, normalLength, size, 3, false); break;
      case 502:
      case 503:
      case 504: // heavy/very heavy/extreme: four long, bold strokes
        drawRainStrokes(weatherCenterX, precipitationTop, longLength, size, 4, true); break;
      case 511: // freezing rain: two rain strokes plus compact ice/snow symbol
        drawRainStrokes(weatherCenterX - size / 8, precipitationTop,
                        normalLength, size, 2, false);
        drawSnowMarks(weatherCenterX + size / 7,
                      precipitationTop + maxI16(2, size / 13), size, 1, false); break;
      case 520: // light shower rain: two separated long drops
        drawRainStrokes(weatherCenterX, precipitationTop, longLength, size, 2, false); break;
      case 521: // shower rain: three pronounced strokes
        drawRainStrokes(weatherCenterX, precipitationTop, longLength, size, 3, true); break;
      case 522:
      case 531: // heavy/ragged shower: four intense strokes
        drawRainStrokes(weatherCenterX, precipitationTop, longLength, size, 4, true); break;
      default:  drawRainStrokes(weatherCenterX, precipitationTop,
                                normalLength, size, 3, false); break;
    }
    return;
  }

  if (group == 6) // OpenWeather 600-622: Snow / sleet / rain+snow
  {
    const int16_t snowY = precipitationTop + maxI16(2, size / 13);
    switch (weatherId)
    {
      case 600: drawSnowMarks(weatherCenterX, snowY, size, 2, false); break; // light snow
      case 601: drawSnowMarks(weatherCenterX, snowY, size, 3, false); break; // snow
      case 602: drawSnowMarks(weatherCenterX, snowY, size, 4, true); break;  // heavy snow
      case 611: drawRainAndSnow(weatherCenterX, precipitationTop,
                                shortLength, size, 2, 2); break; // sleet
      case 612: drawRainAndSnow(weatherCenterX, precipitationTop,
                                shortLength, size, 1, 2); break; // light shower sleet
      case 613: drawRainAndSnow(weatherCenterX, precipitationTop,
                                normalLength, size, 2, 2); break; // shower sleet
      case 615: drawRainAndSnow(weatherCenterX, precipitationTop,
                                shortLength, size, 1, 2); break; // light rain+snow
      case 616: drawRainAndSnow(weatherCenterX, precipitationTop,
                                normalLength, size, 2, 2); break; // rain+snow
      case 620: drawSnowMarks(weatherCenterX, snowY, size, 2, false); break;
      case 621: drawSnowMarks(weatherCenterX, snowY, size, 3, false); break;
      case 622: drawSnowMarks(weatherCenterX, snowY, size, 4, true); break;
      default:  drawSnowMarks(weatherCenterX, snowY, size, 3, false); break;
    }
    return;
  }

  // Unknown OpenWeather condition: retain the organic centered cloud fallback.
}

void drawMoonIcon(int16_t centerX, int16_t centerY, int16_t radius, float phase)
{
  // Large primitive-only Moon: black shadow, white illuminated surface and a
  // smooth per-scanline terminator. No bitmap or additional RAM buffer.
  // Northern-hemisphere convention: waxing lights the right, waning the left.
  while (phase < 0.0f) phase += 1.0f;
  while (phase >= 1.0f) phase -= 1.0f;

  display.fillCircle(centerX, centerY, radius, GxEPD_BLACK);
  const int16_t innerRadius = maxI16(1, radius - 2);
  const float terminatorFactor = cosf(2.0f * PI * phase);
  const bool waxing = phase < 0.5f;

  if (phase >= 0.005f && phase <= 0.995f)
  {
    for (int16_t y = -innerRadius; y <= innerRadius; ++y)
    {
      const float yy = static_cast<float>(y * y);
      float circleTerm = innerRadius * innerRadius - yy;
      if (circleTerm < 0.0f) circleTerm = 0.0f;
      const int16_t halfWidth = static_cast<int16_t>(sqrtf(circleTerm));
      int16_t litLeft;
      int16_t litRight;

      if (waxing)
      {
        // New -> right crescent -> first quarter -> gibbous -> full.
        litLeft = static_cast<int16_t>(ceilf(terminatorFactor * halfWidth));
        litRight = halfWidth;
      }
      else
      {
        // Full -> waning gibbous -> last quarter -> left crescent -> new.
        litLeft = -halfWidth;
        litRight = static_cast<int16_t>(floorf(-terminatorFactor * halfWidth));
      }

      if (litRight >= litLeft)
      {
        display.drawFastHLine(centerX + litLeft, centerY + y,
                              litRight - litLeft + 1, GxEPD_WHITE);
      }
    }
  }

  // Crisp black limb keeps crescents and near-full phases readable on E-Ink.
  display.drawCircle(centerX, centerY, radius, GxEPD_BLACK);
  display.drawCircle(centerX, centerY, radius - 1, GxEPD_BLACK);

  // Restrained red informational accent: a tiny phase-direction marker outside
  // the disk. It never colors the Moon itself or competes with alert banners.
  const int16_t accentX = centerX + (waxing ? radius + 3 : -radius - 3);
  display.fillCircle(accentX, centerY, 1, GxEPD_RED);
}

// -----------------------------------------------------------------------------
// Grouped startup screen
// The slow three-colour panel receives one refresh while connecting and one
// after the result. We deliberately do not refresh once per text status.
// -----------------------------------------------------------------------------
// Keep the startup-state parameter a built-in integer type. Arduino's sketch
// preprocessor can emit generated function prototypes before a locally defined
// enum class, which caused: "variable or field 'drawStartupScreen' declared void".
constexpr uint8_t STARTUP_STATE_CONNECTING = 0;
constexpr uint8_t STARTUP_STATE_FAILED = 1;

void initializeDisplayController(const __FlashStringHelper *reason, bool hardReset = false)
{
  Serial.println();

  if (hardReset)
  {
    Serial.print(F("[EINK] BEFORE hardware reset pulse: "));
    Serial.println(reason);
    pinMode(RES_PIN, OUTPUT);
    digitalWrite(RES_PIN, LOW);
    delay(25);
    digitalWrite(RES_PIN, HIGH);
    delay(25);
    Serial.print(F("[EINK] AFTER hardware reset pulse:  "));
    Serial.println(reason);
  }

  Serial.print(F("[EINK] BEFORE display.init: "));
  Serial.println(reason);
  display.init(115200);
  Serial.print(F("[EINK] AFTER display.init:  "));
  Serial.println(reason);

  Serial.printf("[EINK] BUSY pin while idle: %d (0 = ready)\n", digitalRead(BUSY_PIN));
  display.setRotation(0);
  display.setTextWrap(false);
  display.setFullWindow();
  Serial.println(F("[EINK] rotation=0, textWrap=false, full window selected"));
}

void drawStartupScreen(uint8_t state)
{
  display.fillScreen(GxEPD_WHITE);

  display.setTextWrap(false);
  drawFittedStartupTitle();
  display.drawLine(48, 88, 352, 88, GxEPD_RED);
  display.drawLine(80, 91, 320, 91, GxEPD_BLACK);

  if (state == STARTUP_STATE_CONNECTING)
  {
    setFontAndColor(&FreeSansBold12pt7b);
    printCentered("Connecting to Wi-Fi...", 200, 174);
    setFontAndColor(&FreeSans9pt7b);
    printCentered(batteryMv > 0 ? "Battery " + String(batteryMv / 1000.0f, 2) + " V"
                                : String("Battery: no reading on A0"), 200, 220);
  }
  else
  {
    setFontAndColor(&FreeSansBold12pt7b, GxEPD_RED);
    printCentered("Display or setup error", 200, 174);
  }
}

void refreshStartupScreen(uint8_t state)
{
  const __FlashStringHelper *stage = F("startup FAILED");
  if (state == STARTUP_STATE_CONNECTING) stage = F("startup CONNECTING");
  Serial.println();
  Serial.print(F("[EINK] BEFORE full refresh: "));
  Serial.println(stage);

  // GDEY042Z98 is a slow three-colour panel. Explicitly select the complete
  // 400x300 window before every page loop; do not rely on partial/fast state.
  display.setFullWindow();
  uint8_t pageCount = 0;
  Serial.print(F("[EINK] BEFORE firstPage: "));
  Serial.println(stage);
  display.firstPage();
  Serial.print(F("[EINK] AFTER firstPage:  "));
  Serial.println(stage);

  bool morePages;
  do
  {
    drawStartupScreen(state);
    Serial.printf("[EINK] BEFORE nextPage: %u (%s)\n", pageCount,
                  state == STARTUP_STATE_CONNECTING ? "CONNECTING" : "FAILED");
    morePages = display.nextPage();
    Serial.printf("[EINK] AFTER nextPage:  %u; more=%s\n", pageCount,
                  morePages ? "true" : "false");
    ++pageCount;
    yield();
  }
  while (morePages);

  delay(150); // Let BUSY/power sequencing settle before the next operation.
  Serial.print(F("[EINK] AFTER full refresh:  "));
  Serial.print(stage);
  Serial.print(F("; pages="));
  Serial.println(pageCount);
  display.hibernate(); // image stays; every later draw starts with display.init()
}

void drawConfigurationModeScreen()
{
  display.fillScreen(GxEPD_WHITE);

  setFontAndColor(&FreeSansBold24pt7b, GxEPD_RED);
  printCentered("SETUP MODE", 200, 62);
  display.drawLine(50, 84, 350, 84, GxEPD_BLACK);

  // Match the actual Android flow: first join the AP in the Wi-Fi list, then
  // tap the network again or use the system Sign in / authorization message.
  setFontAndColor(&FreeSans9pt7b, GxEPD_BLACK);
  printCentered("1. Connect to Wi-Fi:", 200, 107);

  setFontAndColor(&FreeSansBold12pt7b, GxEPD_RED);
  printCentered(SETUP_AP_NAME, 200, 133);
  setFontAndColor(&FreeSansBold12pt7b, GxEPD_BLACK);
  printCentered(String("Password: ") + SETUP_AP_PASSWORD, 200, 161);

  setFontAndColor(&FreeSans9pt7b, GxEPD_BLACK);
  printCentered("2. Tap it again / Sign in, or open", 200, 194);
  setFontAndColor(&FreeSansBold12pt7b, GxEPD_BLACK);
  printCentered("http://" + SETUP_AP_IP.toString(), 200, 222);

  setFontAndColor(nullptr, GxEPD_BLACK);
  display.setTextSize(1);
  printCentered("Network not visible? It comes back within an hour (by day).", 200, 256);
  setFontAndColor(nullptr, GxEPD_RED);
  printCentered(fitText(lastError, 390), 200, 278);
}

void refreshConfigurationModeScreen()
{
  Serial.println();
  Serial.println(F("[EINK] BEFORE full refresh: configuration portal"));

  display.setFullWindow();
  uint8_t pageCount = 0;
  Serial.println(F("[EINK] BEFORE firstPage: configuration portal"));
  display.firstPage();
  Serial.println(F("[EINK] AFTER firstPage:  configuration portal"));

  bool morePages;
  do
  {
    drawConfigurationModeScreen();
    Serial.printf("[EINK] BEFORE nextPage: %u (configuration portal)\n", pageCount);
    morePages = display.nextPage();
    Serial.printf("[EINK] AFTER nextPage:  %u; more=%s\n", pageCount,
                  morePages ? "true" : "false");
    ++pageCount;
    yield();
  }
  while (morePages);

  delay(150);
  Serial.print(F("[EINK] AFTER full refresh:  configuration portal; pages="));
  Serial.println(pageCount);
  display.hibernate(); // image stays; every later draw starts with display.init()
}

bool validCountryCode(const String &country)
{
  if (country.length() != 2) return false;
  return country[0] >= 'A' && country[0] <= 'Z' &&
         country[1] >= 'A' && country[1] <= 'Z';
}

// White screen, so that no old picture stays in the panel. With lowBattery it
// carries a short note.
void refreshBlankScreen(bool lowBattery)
{
  initializeDisplayController(F("before blank screen"), true);
  display.setFullWindow();
  display.firstPage();
  do
  {
    display.fillScreen(GxEPD_WHITE);
    if (lowBattery)
    {
      setFontAndColor(&FreeSansBold12pt7b, GxEPD_BLACK);
      printCentered("Battery empty", 200, 140);
      setFontAndColor(&FreeSans9pt7b, GxEPD_BLACK);
      printCentered("Please charge (" + String(batteryMv / 1000.0f, 2) + " V)", 200, 168);
    }
    yield();
  }
  while (display.nextPage());
  delay(150);
  display.hibernate();
}

// Clears the screen and sleeps until RST is pressed or the power is reconnected.
void turnOffStation()
{
  Serial.println(F("Turning off: clearing the screen, then deep sleep"));
  WiFi.mode(WIFI_OFF);
  refreshBlankScreen(false);
  Serial.flush();
  ESP.deepSleep(0);
  while (true) delay(100); // deep sleep starts within a moment
}

String buildPortalPage()
{
  printMemoryDiagnostics(F("before Wi-Fi scan"));
  const int networkCount = WiFi.scanNetworks(false, true);
  printMemoryDiagnostics(F("after Wi-Fi scan"));

  String page;
  page.reserve(11600);
  page += F("<!doctype html><html><head><meta charset='utf-8'>");
  page += F("<meta name='viewport' content='width=device-width,initial-scale=1'>");
  page += F("<title>Weather Station Setup</title><style>");
  page += F("body{font-family:Arial,sans-serif;background:#eef1f3;margin:0;color:#222;overflow-x:hidden}");
  page += F("main{box-sizing:border-box;width:calc(100% - 24px);max-width:560px;margin:24px auto;background:#fff;padding:clamp(14px,5vw,22px);border-radius:12px;box-shadow:0 2px 14px #0002}");
  page += F("h1{max-width:100%;margin:0 0 18px;font-size:clamp(16px,6vw,28px);line-height:1.15;white-space:nowrap;overflow:hidden;text-overflow:clip}label{display:block;font-weight:700;margin-top:16px}");
  page += F("input,select,button{box-sizing:border-box;width:100%;padding:11px;margin-top:6px;font-size:16px;border:1px solid #aaa;border-radius:7px}");
  page += F("button{background:#b21f2d;color:#fff;border:0;font-weight:700;margin-top:22px}");
  page += F(".pw{display:flex;gap:7px;align-items:stretch;margin-top:6px}.pw input{margin-top:0;flex:1;min-width:0}");
  page += F(".pw button{width:48px;margin:0;padding:8px;background:#eee;color:#222;border:1px solid #aaa;font-size:21px;line-height:1}");
  page += F(".network-row{display:flex;gap:7px;align-items:stretch;margin-top:6px}.network-row select{margin-top:0;flex:1;min-width:0}");
  page += F(".network-row button{width:auto;min-width:120px;margin:0;padding:8px 10px;background:#eee;color:#222;border:1px solid #aaa;font-size:14px}");
  page += F("small{display:block;color:#555;margin-top:5px}.note{background:#f7f1df;padding:10px;border-radius:7px}");
  page += F(".danger-zone{margin-top:28px;padding-top:18px;border-top:1px solid #ccc}.danger-zone form{margin:0}");
  page += F("button.danger{background:#fff;color:#8b111e;border:2px solid #b21f2d;margin-top:0}</style></head><body><main>");
  page += F("<h1>WEATHER STATION</h1><p class='note'>Choose a network or type a hidden SSID. Use Test connection before saving.</p>");
  page += F("<form id='setup' method='post' action='/save'>");
  page += F("<label for='networkSsid'>Detected Wi-Fi network</label><div class='network-row'>");
  page += F("<select id='networkSsid' name='networkSsid'>");
  page += F("<option value=''>-- Select a network --</option>");

  const int shownNetworks = networkCount < 0 ? 0 : (networkCount < 24 ? networkCount : 24);
  for (int i = 0; i < shownNetworks; ++i)
  {
    const String scannedSsid = WiFi.SSID(i);
    if (scannedSsid.length() == 0) continue;
    const String safeSsid = htmlEscape(scannedSsid);
    page += F("<option value='");
    page += safeSsid;
    page += '\'';
    if (scannedSsid == stationConfig.ssid) page += F(" selected");
    page += '>';
    page += safeSsid;
    page += F(" (");
    page += WiFi.RSSI(i);
    page += F(" dBm");
    if (WiFi.encryptionType(i) != ENC_TYPE_NONE) page += F(", secured");
    page += F(")</option>");
  }
  page += F("</select><button type='button' id='rescanNetworks'>Rescan Wi-Fi</button></div>");
  if (shownNetworks == 0)
    page += F("<small id='networkStatus'>No networks found. Tap Rescan Wi-Fi to try again.</small>");
  else
  {
    page += F("<small id='networkStatus'>");
    page += shownNetworks;
    page += F(" network(s) found.</small>");
  }
  // One radio, one channel: start the hotspot on the channel of the saved (or
  // strongest) network, so the phone usually stays connected during a test.
  int channelSource = -1;
  for (int i = 0; i < networkCount; ++i)
  {
    const bool saved = stationConfig.ssid.length() > 0 && WiFi.SSID(i) == stationConfig.ssid;
    const bool bestSaved = channelSource >= 0 && WiFi.SSID(channelSource) == stationConfig.ssid;
    if (channelSource < 0 || (saved && !bestSaved) ||
        (saved == bestSaved && WiFi.RSSI(i) > WiFi.RSSI(channelSource))) channelSource = i;
  }
  portalApChannel = channelSource >= 0 ? WiFi.channel(channelSource) : 1;
  WiFi.scanDelete();

  page += F("<label for='manualSsid'>Hidden/manual SSID</label>");
  page += F("<input id='manualSsid' name='manualSsid' maxlength='32' placeholder='Overrides the selection above'>");
  page += F("<label for='password'>Wi-Fi password</label>");
  page += F("<div class='pw'><input id='password' name='password' type='password' maxlength='64' autocomplete='new-password'>");
  page += F("<button type='button' id='showPassword' aria-label='Show password' aria-pressed='false' title='Show password'>&#128065;</button></div>");
  if (stationConfig.password.length() > 0)
    page += F("<small>Leave blank to keep the saved password when using the same SSID.</small>");
  page += F("<label for='apiKey'>OpenWeather API key</label>");
  page += F("<div class='pw'><input id='apiKey' name='apiKey' type='password' maxlength='128' autocomplete='new-password' placeholder='Required'>");
  page += F("<button type='button' id='showApiKey' aria-label='Show API key' aria-pressed='false' title='Show API key'>&#128065;</button></div>");
  if (stationConfig.apiKey.length() > 0)
    page += F("<small>API key is saved. Leave blank to keep it; the saved key is never shown here.</small>");
  else
    page += F("<small>Required before weather requests can start.</small>");
  page += F("<label for='city'>City</label>");
  page += F("<input id='city' name='city' maxlength='64' required value='");
  page += htmlEscape(stationConfig.city);
  page += F("' placeholder='Basel'>");
  page += F("<label for='country'>Country code</label>");
  page += F("<input id='country' name='country' minlength='2' maxlength='2' required value='");
  page += htmlEscape(stationConfig.country);
  page += F("' placeholder='CH' autocapitalize='characters'>");
  page += F("<small>Two-letter ISO code, for example CH, DE, FR.</small>");
  page += F("<button type='button' id='testButton' style='background:#24527a'>Test connection</button>");
  page += F("<small id='testStatus' style='font-size:15px' aria-live='polite'>Checks Wi-Fi, city and API key without saving. Your phone may drop off WeatherStation-Setup for a moment; reconnect and the result will still be here.</small>");
  page += F("<button type='submit'>Save and start</button></form>");
  page += F("<div class='danger-zone'><form method='post' action='/turn-off' onsubmit=\"return confirm('Clear the screen and turn off? To start again, press RST or disconnect and reconnect the power.');\">");
  page += F("<button class='danger' type='submit'>Clear screen and turn off</button></form>");
  page += F("<small>For storage. Saved settings are kept. Starts again with RST or by reconnecting the power.</small></div>");
  page += F("<div class='danger-zone'><form method='post' action='/reset-config' onsubmit=\"return confirm('Delete Wi-Fi, city, country and OpenWeather API key?');\">");
  page += F("<button class='danger' type='submit'>Clear all</button></form>");
  page += F("<small>Deletes only the saved station configuration, then restarts into setup.</small></div>");
  page += F("<p><small>Setup access point: WeatherStation-Setup &middot; 192.168.4.1</small></p>");
  page += F("</main><script>function eye(fieldId,buttonId,label){const p=document.getElementById(fieldId),b=document.getElementById(buttonId);");
  page += F("b.addEventListener('click',()=>{const show=p.type==='password';p.type=show?'text':'password';");
  page += F("b.setAttribute('aria-pressed',show);b.setAttribute('aria-label',(show?'Hide ':'Show ')+label);");
  page += F("b.title=(show?'Hide ':'Show ')+label;});}eye('password','showPassword','password');eye('apiKey','showApiKey','API key');");
  page += F("const rb=document.getElementById('rescanNetworks'),ns=document.getElementById('networkSsid'),st=document.getElementById('networkStatus');");
  page += F("rb.addEventListener('click',async()=>{const prior=ns.value;rb.disabled=true;rb.textContent='Scanning...';st.textContent='Scanning for Wi-Fi networks...';");
  page += F("try{const r=await fetch('/rescan',{cache:'no-store'});if(!r.ok)throw new Error('HTTP '+r.status);const d=await r.json();");
  page += F("ns.replaceChildren(new Option('-- Select a network --',''));d.networks.forEach(n=>{const suffix=n.secured?', secured':'';ns.add(new Option(n.ssid+' ('+n.rssi+' dBm'+suffix+')',n.ssid));});");
  page += F("if(prior){if(!Array.from(ns.options).some(o=>o.value===prior))ns.add(new Option(prior+' (previous selection)',prior));ns.value=prior;}st.textContent=d.networks.length?d.networks.length+' network(s) found.':'No networks found. Tap Rescan Wi-Fi to try again.';");
  page += F("}catch(e){st.textContent='Scan failed. Tap Rescan Wi-Fi to try again.';}finally{rb.disabled=false;rb.textContent='Rescan Wi-Fi';}});");
  page += F("const tb=document.getElementById('testButton'),ts=document.getElementById('testStatus'),fm=document.getElementById('setup');");
  page += F("function say(t,c){ts.textContent=t;ts.style.color=c||'#555';}");
  page += F("async function poll(){tb.disabled=true;for(let i=0;i<60;i++){await new Promise(r=>setTimeout(r,1500));try{const d=await(await fetch('/test-status',{cache:'no-store'})).json();");
  page += F("if(d.state==='done'){say(d.message,d.ok?'#17692b':'#b21f2d');tb.disabled=false;return;}if(d.state==='idle')break;say(d.message);}");
  page += F("catch(e){say('Waiting for the station... If this stays, reconnect your phone to WeatherStation-Setup.');}}tb.disabled=false;say('No result. Please test again.','#b21f2d');}");
  page += F("tb.addEventListener('click',async()=>{if(!fm.reportValidity())return;tb.disabled=true;say('Starting test...');");
  page += F("try{const r=await fetch('/test',{method:'POST',body:new URLSearchParams(new FormData(fm))});if(!r.ok){say(await r.text(),'#b21f2d');tb.disabled=false;return;}}catch(e){}poll();});");
  page += F("(async()=>{try{const d=await(await fetch('/test-status',{cache:'no-store'})).json();if(d.state==='idle')return;");
  page += F("document.getElementById('manualSsid').value=d.ssid;document.getElementById('city').value=d.city;document.getElementById('country').value=d.country;");
  page += F("if(d.state==='done')say(d.message,d.ok?'#17692b':'#b21f2d');else poll();}catch(e){}})();</script></body></html>");
  return page;
}

StationConfig configurationFromForm(ESP8266WebServer &server, const StationConfig &tested)
{
  StationConfig candidate;
  // Spaces can be a real part of a network name, so the name is not trimmed.
  candidate.ssid = server.arg("manualSsid");
  String visible = candidate.ssid;
  visible.trim();
  if (visible.length() == 0) candidate.ssid = server.arg("networkSsid");

  // Blank secrets mean: the ones just tested successfully, otherwise the saved ones.
  candidate.password = server.arg("password");
  if (candidate.password.length() == 0)
  {
    if (tested.ssid.length() > 0 && candidate.ssid == tested.ssid) candidate.password = tested.password;
    else if (candidate.ssid == stationConfig.ssid) candidate.password = stationConfig.password;
  }
  candidate.city = server.arg("city");
  candidate.city.trim();
  candidate.country = normalizedCountry(server.arg("country"));
  candidate.apiKey = server.arg("apiKey");
  candidate.apiKey.trim();
  if (candidate.apiKey.length() == 0)
    candidate.apiKey = tested.apiKey.length() > 0 ? tested.apiKey : stationConfig.apiKey;
  return candidate;
}

// Runs one step of the setup-page test from the portal loop. The hotspot stays
// up (AP+STA), and nothing is written to flash.
void stepPortalTest(PortalTest &test)
{
  const uint32_t elapsed = millis() - test.sinceMs;
  if (test.state == TEST_REQUESTED && elapsed >= 400UL) // let the HTTP reply leave first
  {
    WiFi.persistent(false);
    WiFi.setAutoReconnect(false);
    WiFi.enableSTA(true);
    WiFi.disconnect(false);
    delay(100);
    ++test.attempt;
    WiFi.setPhyMode(test.attempt == 3 ? WIFI_PHY_MODE_11N : WIFI_PHY_MODE_11G);
    Serial.printf("[TEST] Wi-Fi attempt %u\n", test.attempt);
    test.message = "Connecting to Wi-Fi, attempt " + String(test.attempt) + " of 3...";
    WiFi.begin(test.config.ssid.c_str(), test.config.password.c_str());
    test.state = TEST_CONNECTING;
    test.sinceMs = millis();
    return;
  }
  if (test.state != TEST_CONNECTING) return;

  const int status = WiFi.status();
  if (status == WL_CONNECTED)
  {
    rememberAccessPoint();
    const String signal = String(WiFi.RSSI()) + " dBm";
    // Use the real weather request to check city and API key as well.
    // The test must not leave another city's values in the station's state.
    const StationConfig saved = stationConfig;
    const CurrentWeather savedWeather = currentWeather;
    PressureSample savedPressure[PRESSURE_SLOTS];
    memcpy(savedPressure, pressureHistory, sizeof(savedPressure));
    stationConfig = test.config;
    test.ok = fetchCurrentWeather();
    const float testedTemperature = currentWeather.temperature;
    stationConfig = saved;
    currentWeather = savedWeather;
    memcpy(pressureHistory, savedPressure, sizeof(savedPressure));
    if (test.ok)
      test.message = "Everything works. Signal " + signal + ", " + test.config.city + " " +
                     String(testedTemperature, 1) + " C. You can save now.";
    else
    {
      test.message = "Wi-Fi works (" + signal + "), but the weather request failed: ";
      test.message += lastError;
    }
    test.state = TEST_DONE;
  }
  else if (elapsed >= WIFI_ATTEMPT_TIMEOUT_MS ||
           (elapsed > 1000UL && (status == WL_WRONG_PASSWORD || status == WL_CONNECT_FAILED)))
  {
    WiFi.disconnect(false);
    test.sinceMs = millis();
    if (test.attempt < 3) test.state = TEST_REQUESTED;
    else
    {
      WiFi.enableSTA(false);
      test.message = "Wi-Fi failed after 3 attempts: " + wifiFailureText(status);
      test.state = TEST_DONE;
    }
  }
  if (test.state == TEST_DONE)
  {
    Serial.print(F("[TEST] "));
    Serial.println(test.message);
  }
}

// Returns true after settings were saved, false when nobody used the page.
bool runConfigurationPortal(const __FlashStringHelper *reason,
                            uint32_t unusedTimeoutMs = PORTAL_IDLE_TIMEOUT_MS)
{
  Serial.println();
  Serial.print(F("Starting captive configuration portal: "));
  Serial.println(reason);

  // Scan while the station interface is still available. The completed HTML is
  // cached before STA is shut down, so the captive portal itself can run in the
  // isolated WIFI_AP mode requested for reliable DHCP operation.
  const bool scanModeOk = WiFi.mode(WIFI_STA);
  const bool scanDisconnectOk = WiFi.disconnect(false);
  delay(150);
  String portalPage = buildPortalPage();
  printMemoryDiagnostics(F("configuration portal page built"));

  // Fully stop STA, then bring up a standalone SoftAP. softAPConfig() must run
  // before softAP(), otherwise some ESP8266 core/clone combinations expose the
  // SSID but do not correctly lease 192.168.4.x addresses over DHCP.
  const bool staDisconnectOk = WiFi.disconnect(true);
  delay(250);
  const bool apModeOk = WiFi.mode(WIFI_AP);
  delay(250);
  const bool apConfigOk = WiFi.softAPConfig(
    IPAddress(192, 168, 4, 1),
    IPAddress(192, 168, 4, 1),
    IPAddress(255, 255, 255, 0)
  );
  const bool apStartOk = WiFi.softAP(SETUP_AP_NAME, SETUP_AP_PASSWORD, portalApChannel);
  delay(300);

  Serial.println(F("---------- SoftAP initialization ----------"));
  Serial.printf("WIFI_STA scan mode:       %s\n", scanModeOk ? "OK" : "FAIL");
  Serial.printf("Pre-scan disconnect:      %s\n", scanDisconnectOk ? "OK" : "FAIL");
  Serial.printf("STA disconnect/off:       %s\n", staDisconnectOk ? "OK" : "FAIL");
  Serial.printf("WIFI_AP mode:             %s\n", apModeOk ? "OK" : "FAIL");
  Serial.printf("softAPConfig:             %s\n", apConfigOk ? "OK" : "FAIL");
  Serial.printf("softAP start:              %s\n", apStartOk ? "OK" : "FAIL");
  Serial.print(F("SoftAP IPv4:              "));
  Serial.println(WiFi.softAPIP());
  Serial.printf("SoftAP connected clients: %u\n", WiFi.softAPgetStationNum());
  Serial.println(F("-------------------------------------------"));

  // A false disconnect result can simply mean STA was already disconnected;
  // the AP mode/config/start results and assigned SoftAP IP are authoritative.
  if (!apModeOk || !apConfigOk || !apStartOk ||
      WiFi.softAPIP() != IPAddress(192, 168, 4, 1))
  {
    Serial.println(F("Failed to initialize the standalone setup access point."));
    WiFi.mode(WIFI_OFF);
    return false; // the caller sleeps and tries again
  }

  if (!setupScreenShown || setupScreenReason != lastError) // else the image is still there
  {
    initializeDisplayController(F("before configuration portal screen"), true);
    refreshConfigurationModeScreen();
    setupScreenShown = true;
    setupScreenReason = lastError;
  }
  printMemoryDiagnostics(F("configuration portal AP started"));

  DNSServer dnsServer;
  ESP8266WebServer webServer(WEB_PORT);
  bool restartRequested = false;
  bool settingsSaved = false;
  bool turnOffRequested = false;
  PortalTest test;
  const uint32_t openedMs = millis();
  uint32_t lastRequestMs = openedMs;
  uint32_t restartAt = 0;
  uint8_t lastStationCount = WiFi.softAPgetStationNum();

  dnsServer.setErrorReplyCode(DNSReplyCode::NoError);
  const bool dnsStarted = dnsServer.start(53, "*", WiFi.softAPIP());
  Serial.printf("DNS server port 53:       %s\n", dnsStarted ? "OK" : "FAIL");
  if (!dnsStarted)
  {
    Serial.println(F("Captive DNS failed to start; the page remains available at 192.168.4.1."));
  }

  webServer.on("/", HTTP_GET, [&webServer, &portalPage, &lastRequestMs]()
  {
    lastRequestMs = millis();
    webServer.sendHeader("Cache-Control", "no-store");
    webServer.send(200, "text/html; charset=utf-8", portalPage);
  });

  webServer.on("/test", HTTP_POST, [&webServer, &test, &lastRequestMs]()
  {
    lastRequestMs = millis();
    if (test.state == TEST_REQUESTED || test.state == TEST_CONNECTING)
    {
      webServer.send(202, "text/plain", "already running");
      return;
    }
    const StationConfig candidate = configurationFromForm(webServer, test.ok ? test.config : StationConfig());
    if (!candidate.isValid())
    {
      webServer.send(400, "text/plain", "Please fill in network, city, two-letter country code and API key.");
      return;
    }
    test = PortalTest();
    test.config = candidate;
    test.message = "Starting test...";
    test.state = TEST_REQUESTED;
    test.sinceMs = millis();
    webServer.send(202, "text/plain", "started");
  });

  webServer.on("/test-status", HTTP_GET, [&webServer, &test, &lastRequestMs]()
  {
    lastRequestMs = millis();
    String json = F("{\"state\":\"");
    json += test.state == TEST_IDLE ? F("idle") : test.state == TEST_DONE ? F("done") : F("running");
    json += F("\",\"ok\":");
    json += test.ok ? F("true") : F("false");
    json += F(",\"message\":\"");
    json += jsonEscape(test.message);
    json += F("\",\"ssid\":\"");
    json += jsonEscape(test.config.ssid);
    json += F("\",\"city\":\"");
    json += jsonEscape(test.config.city);
    json += F("\",\"country\":\"");
    json += jsonEscape(test.config.country);
    json += F("\"}");
    webServer.sendHeader("Cache-Control", "no-store");
    webServer.send(200, "application/json; charset=utf-8", json);
  });

  webServer.on("/rescan", HTTP_GET, [&webServer, &test, &lastRequestMs]()
  {
    lastRequestMs = millis();
    if (test.state == TEST_REQUESTED || test.state == TEST_CONNECTING)
    {
      webServer.send(409, "text/plain", "test running");
      return;
    }
    const String networksJson = scanNetworksJson();
    webServer.sendHeader("Cache-Control", "no-store");
    webServer.send(200, "application/json; charset=utf-8", networksJson);
  });

  // Explicit OS captive-portal probes preserve the desired Android
  // "Sign in to network / authorization required" flow. Returning a redirect
  // instead of the expected Internet-success response opens the setup page.
  webServer.on("/generate_204", HTTP_ANY, [&webServer]()
  {
    webServer.sendHeader("Location", "http://192.168.4.1/", true);
    webServer.send(302, "text/plain", "");
  });
  webServer.on("/gen_204", HTTP_ANY, [&webServer]()
  {
    webServer.sendHeader("Location", "http://192.168.4.1/", true);
    webServer.send(302, "text/plain", "");
  });
  webServer.on("/hotspot-detect.html", HTTP_ANY, [&webServer]()
  {
    webServer.sendHeader("Location", "http://192.168.4.1/", true);
    webServer.send(302, "text/plain", "");
  });
  webServer.on("/connecttest.txt", HTTP_ANY, [&webServer]()
  {
    webServer.sendHeader("Location", "http://192.168.4.1/", true);
    webServer.send(302, "text/plain", "");
  });
  webServer.on("/ncsi.txt", HTTP_ANY, [&webServer]()
  {
    webServer.sendHeader("Location", "http://192.168.4.1/", true);
    webServer.send(302, "text/plain", "");
  });

  webServer.on("/save", HTTP_POST, [&webServer, &settingsSaved, &restartAt, &test, &lastRequestMs]()
  {
    lastRequestMs = millis();
    const StationConfig candidate = configurationFromForm(webServer, test.ok ? test.config : StationConfig());

    if (!candidate.isValid() || !validCountryCode(candidate.country))
    {
      webServer.send(400, "text/html; charset=utf-8",
                     F("<h2>Invalid settings</h2><p>SSID, city, a two-letter country code and an OpenWeather API key are required. Check field lengths and try again.</p><p><a href='/'>Back to setup</a></p>"));
      return;
    }

    bool changed = false;
    if (!saveConfigurationIfChanged(candidate, changed))
    {
      webServer.send(500, "text/html; charset=utf-8",
                     F("<h2>Save verification failed</h2><p>The configuration was not verified and the station will not restart. Check Serial Monitor, then try again.</p><p><a href='/'>Back to setup</a></p>"));
      return;
    }

    // Reaching this point means write + deserialize + isValid + full field
    // comparison all succeeded. Only now acknowledge and restart.
    webServer.send(200, "text/html; charset=utf-8",
                   F("<!doctype html><meta name='viewport' content='width=device-width'><h2>Settings saved</h2><p>Configuration verified. The station now connects and shows the weather in about half a minute. If Wi-Fi fails, this setup network comes back.</p>"));
    printMemoryDiagnostics(changed ? F("portal settings changed and verified")
                                   : F("portal settings rewritten and verified"));
    settingsSaved = true;
    restartAt = millis() + 1800UL;
  });

  webServer.on("/turn-off", HTTP_POST, [&webServer, &turnOffRequested, &restartAt]()
  {
    webServer.sendHeader("Cache-Control", "no-store");
    webServer.send(200, "text/html; charset=utf-8",
                   F("<!doctype html><meta name='viewport' content='width=device-width'><h2>Turning off</h2><p>The screen turns white in about half a minute. To start again, press RST or disconnect and reconnect the power.</p>"));
    turnOffRequested = true;
    restartAt = millis() + 1200UL;
  });

  webServer.on("/reset-config", HTTP_POST,
    [&webServer, &restartRequested, &restartAt]()
  {
    const bool configAbsent = !littleFsReady || !LittleFS.exists(CONFIG_PATH);
    const bool removed = configAbsent || LittleFS.remove(CONFIG_PATH);
    if (!removed)
    {
      webServer.send(500, "text/html; charset=utf-8",
                     F("<!doctype html><meta name='viewport' content='width=device-width'><h2>Clear failed</h2><p>Could not remove the saved configuration file.</p><p><a href='/'>Back to setup</a></p>"));
      return;
    }

    // Clear secret-bearing Strings in RAM without printing their values.
    stationConfig = StationConfig();
    Serial.println(F("Station configuration file removed; restarting into setup mode."));
    webServer.sendHeader("Cache-Control", "no-store");
    webServer.send(200, "text/html; charset=utf-8",
                   F("<!doctype html><meta name='viewport' content='width=device-width'><h2>Configuration cleared.</h2><p>Restarting into setup mode</p>"));
    restartRequested = true;
    restartAt = millis() + 1200UL;
  });

  webServer.onNotFound([&webServer]()
  {
    webServer.sendHeader("Location", String("http://") + SETUP_AP_IP.toString() + '/', true);
    webServer.send(302, "text/plain", "");
  });

  webServer.begin();
  Serial.print(F("Setup AP: "));
  Serial.println(SETUP_AP_NAME);
  Serial.print(F("Portal URL: http://"));
  Serial.println(SETUP_AP_IP);
  printMemoryDiagnostics(F("configuration portal web server started"));

  while (true)
  {
    dnsServer.processNextRequest();
    webServer.handleClient();

    const uint8_t stationCount = WiFi.softAPgetStationNum();
    if (stationCount != lastStationCount)
    {
      lastStationCount = stationCount;
      Serial.printf("SoftAP connected clients: %u\n", stationCount);
    }

    if (turnOffRequested)
    {
      if (static_cast<int32_t>(millis() - restartAt) >= 0)
      {
        webServer.stop();
        dnsServer.stop();
        WiFi.softAPdisconnect(true);
        delay(150);
        turnOffStation(); // does not return
      }
      delay(2);
      continue;
    }

    stepPortalTest(test);

    const bool finished = settingsSaved && static_cast<int32_t>(millis() - restartAt) >= 0;
    const bool abandoned = !settingsSaved && !restartRequested &&
                           test.state != TEST_REQUESTED && test.state != TEST_CONNECTING &&
                           millis() - lastRequestMs >=
                             (lastRequestMs == openedMs ? unusedTimeoutMs : PORTAL_IDLE_TIMEOUT_MS);
    if (finished || abandoned)
    {
      // No restart: a tested connection stays open and is used straight away.
      webServer.stop();
      dnsServer.stop();
      WiFi.softAPdisconnect(true);
      delay(150);
      Serial.println(finished ? F("Portal closed: settings saved") : F("Portal closed: not used"));
      return finished;
    }

    if (restartRequested && static_cast<int32_t>(millis() - restartAt) >= 0)
    {
      webServer.stop();
      dnsServer.stop();
      WiFi.softAPdisconnect(true);
      delay(150);
      ESP.restart();
    }
    delay(2);
    yield();
  }
}

// -----------------------------------------------------------------------------
// Screen layout: 400 x 300 pixels
// -----------------------------------------------------------------------------
// FreeSans does not contain Cyrillic. These compact 5x7 glyphs provide the
// exact Russian weekday abbreviations: Вс, Пн, Вт, Ср, Чт, Пт, Сб.
const uint8_t GLYPH_CYR_P[7] PROGMEM = {0x1F, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11};
const uint8_t GLYPH_CYR_N[7] PROGMEM = {0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11};
const uint8_t GLYPH_CYR_V[7] PROGMEM = {0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E};
const uint8_t GLYPH_CYR_T[7] PROGMEM = {0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04};
const uint8_t GLYPH_CYR_S[7] PROGMEM = {0x0F, 0x10, 0x10, 0x10, 0x10, 0x10, 0x0F};
const uint8_t GLYPH_CYR_R[7] PROGMEM = {0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10};
const uint8_t GLYPH_CYR_CH[7] PROGMEM = {0x11, 0x11, 0x11, 0x0F, 0x01, 0x01, 0x01};
const uint8_t GLYPH_CYR_B[7] PROGMEM = {0x0F, 0x10, 0x10, 0x1E, 0x11, 0x11, 0x1E};

constexpr int16_t WEEKDAY_GLYPH_SCALE = 2;
constexpr int16_t WEEKDAY_TEXT_WIDTH = 22; // 2 x (5 px * scale) + 2 px gap

void drawBitmapGlyph5x7(const uint8_t *glyph, int16_t x, int16_t y, uint16_t color)
{
  for (uint8_t row = 0; row < 7; ++row)
  {
    uint8_t bits = pgm_read_byte(&glyph[row]);
    for (uint8_t column = 0; column < 5; ++column)
    {
      if (bits & (1 << (4 - column)))
      {
        display.fillRect(x + column * WEEKDAY_GLYPH_SCALE,
                         y + row * WEEKDAY_GLYPH_SCALE,
                         WEEKDAY_GLYPH_SCALE, WEEKDAY_GLYPH_SCALE, color);
      }
    }
  }
}

void drawRussianWeekday(int16_t x, int16_t y, int weekday)
{
  const uint8_t *first = GLYPH_CYR_V;
  const uint8_t *second = GLYPH_CYR_S;

  switch (weekday)
  {
    case 0: first = GLYPH_CYR_V;  second = GLYPH_CYR_S; break;  // Вс
    case 1: first = GLYPH_CYR_P;  second = GLYPH_CYR_N; break;  // Пн
    case 2: first = GLYPH_CYR_V;  second = GLYPH_CYR_T; break;  // Вт
    case 3: first = GLYPH_CYR_S;  second = GLYPH_CYR_R; break;  // Ср
    case 4: first = GLYPH_CYR_CH; second = GLYPH_CYR_T; break;  // Чт
    case 5: first = GLYPH_CYR_P;  second = GLYPH_CYR_T; break;  // Пт
    case 6: first = GLYPH_CYR_S;  second = GLYPH_CYR_B; break;  // Сб
  }

  drawBitmapGlyph5x7(first, x, y, GxEPD_BLACK);
  drawBitmapGlyph5x7(second, x + 12, y, GxEPD_BLACK);
}

// The bundled fonts are ASCII only: "Zürich" -> "Zuerich", "Genève" -> "Geneve".
String displayName(const String &utf8)
{
  static const char *latin[] = { // U+00C0 .. U+00FF
    "A","A","A","A","Ae","A","Ae","C","E","E","E","E","I","I","I","I",
    "D","N","O","O","O","O","Oe","x","O","U","U","U","Ue","Y","Th","ss",
    "a","a","a","a","ae","a","ae","c","e","e","e","e","i","i","i","i",
    "d","n","o","o","o","o","oe","/","o","u","u","u","ue","y","th","y"};
  String out;
  for (size_t i = 0; i < utf8.length(); ++i)
  {
    const uint8_t c = utf8[i];
    if (c < 0x80) { out += static_cast<char>(c); continue; }
    if (c == 0xC3 && i + 1 < utf8.length())
    {
      out += latin[static_cast<uint8_t>(utf8[++i]) & 0x3F];
      continue;
    }
    if (c >= 0xC0) out += '?'; // one mark per unsupported letter
  }
  return out;
}

// Battery measurement: battery plus (B+) -> BATTERY_RESISTOR_KOHM -> A0.
// NodeMCU boards already have 220k + 100k behind A0; the chip itself takes 0-1 V.
constexpr uint32_t BATTERY_RESISTOR_KOHM = 180;
constexpr uint32_t A0_DIVIDER_TOP_KOHM = 220;
constexpr uint32_t A0_DIVIDER_BOTTOM_KOHM = 100;
// Multimeter value / displayed value * 1000 (both in volts).
constexpr uint32_t BATTERY_CALIBRATION_PERMILLE = 1000;
constexpr uint8_t LOW_BATTERY_PERCENT = 15;
constexpr uint16_t BATTERY_EMPTY_MV = 3400;  // clear the screen and pause
constexpr uint16_t BATTERY_RESUME_MV = 3600; // charged again: carry on

// Converts the sum of `samples` ADC readings (0-1023 each) to the cell voltage.
// Returns 0 if no battery is connected to A0.
uint16_t batteryMvFromAdc(uint32_t sum, uint32_t samples)
{
  constexpr uint32_t TOTAL_KOHM = BATTERY_RESISTOR_KOHM + A0_DIVIDER_TOP_KOHM + A0_DIVIDER_BOTTOM_KOHM;
  const uint32_t pinMv = sum * 1000UL / (samples * 1023UL);
  const uint32_t mv = pinMv * TOTAL_KOHM / A0_DIVIDER_BOTTOM_KOHM * BATTERY_CALIBRATION_PERMILLE / 1000UL;
  return mv < 2500 || mv > 4600 ? 0 : static_cast<uint16_t>(mv);
}

// Typical resting curve of a Li-ion cell; an estimate, not a fuel gauge.
uint8_t batteryPercent(uint16_t mv)
{
  static const uint16_t curve[][2] = {
    {3300, 0}, {3500, 8}, {3600, 17}, {3680, 30}, {3740, 40}, {3800, 50},
    {3870, 60}, {3940, 70}, {4010, 80}, {4080, 90}, {4160, 100}};
  constexpr uint8_t POINTS = sizeof(curve) / sizeof(curve[0]);
  if (mv <= curve[0][0]) return 0;
  for (uint8_t i = 1; i < POINTS; ++i)
  {
    if (mv >= curve[i][0]) continue;
    const uint32_t span = curve[i][0] - curve[i - 1][0];
    return curve[i - 1][1] + (mv - curve[i - 1][0]) * (curve[i][1] - curve[i - 1][1]) / span;
  }
  return 100;
}

// No reading (no resistor, or powered over USB) never counts as empty.
bool batteryIsEmpty(uint16_t mv, bool wasEmpty)
{
  return mv > 0 && (wasEmpty ? mv < BATTERY_RESUME_MV : mv <= BATTERY_EMPTY_MV);
}

// Returns the x position right of the symbol.
int16_t drawBatterySymbol(int16_t x, int16_t y)
{
  constexpr int16_t WIDTH = 56;
  constexpr int16_t HEIGHT = 20;
  const bool known = batteryMv > 0;
  const uint8_t percent = batteryPercent(batteryMv);
  const uint16_t color = known && percent <= LOW_BATTERY_PERCENT ? GxEPD_RED : GxEPD_BLACK;
  display.drawRoundRect(x, y, WIDTH, HEIGHT, 3, color);
  display.fillRect(x + WIDTH, y + 6, 3, HEIGHT - 12, color);
  setFontAndColor(&FreeSans9pt7b, color);
  printCentered(known ? String(percent) + "%" : String("--"), x + WIDTH / 2, y + 16);
  return x + WIDTH + 3;
}

void drawHeader()
{
  const int16_t batteryRight = drawBatterySymbol(5, 5);
  setFontAndColor(&FreeSansBold9pt7b);

  const int16_t HEADER_LEFT = batteryRight + 7;
  constexpr int16_t HEADER_CENTER = 200;
  constexpr int16_t HEADER_RIGHT = 393;
  constexpr int16_t HEADER_BASELINE = 21;

  String cityLabel = stationConfig.city.length() > 0 ? displayName(stationConfig.city) : String("Weather");
  cityLabel = fitText(cityLabel, 172 - HEADER_LEFT);

  if (currentWeather.valid)
  {
    const String weekday = weekdayName(currentWeather.timestampUtc, currentWeather.timezoneOffset);
    const String date = formatHeaderDate(currentWeather.timestampUtc, currentWeather.timezoneOffset);

    int16_t x1, y1;
    uint16_t width, height;

    // Anchor the city's actual left pixel to the left margin.
    display.getTextBounds(cityLabel, 0, HEADER_BASELINE, &x1, &y1, &width, &height);
    display.setCursor(HEADER_LEFT - x1, HEADER_BASELINE);
    display.print(cityLabel);

    // Geometrically center the weekday on the 400-pixel panel.
    display.getTextBounds(weekday, 0, HEADER_BASELINE, &x1, &y1, &width, &height);
    display.setCursor(HEADER_CENTER - static_cast<int16_t>(width) / 2 - x1, HEADER_BASELINE);
    display.print(weekday);

    // Anchor the date's actual right pixel inside the right margin.
    display.getTextBounds(date, 0, HEADER_BASELINE, &x1, &y1, &width, &height);
    display.setCursor(HEADER_RIGHT - static_cast<int16_t>(width) - x1, HEADER_BASELINE);
    display.print(date);
  }
  else
  {
    display.setCursor(HEADER_LEFT, HEADER_BASELINE);
    display.print(cityLabel);
    printRight("NO DATA", HEADER_RIGHT, HEADER_BASELINE);
  }

  display.drawLine(0, 31, 399, 31, GxEPD_BLACK);
}

// Large if it fits, otherwise smaller, otherwise two lines.
void drawCurrentDescription(const String &text)
{
  constexpr int16_t LEFT = 224;
  constexpr int16_t MAX_WIDTH = 172;
  setFontAndColor(&FreeSansBold12pt7b);
  if (textWidth(text) <= MAX_WIDTH)
  {
    display.setCursor(LEFT, 58);
    display.print(text);
    return;
  }
  setFontAndColor(&FreeSansBold9pt7b);
  if (textWidth(text) <= MAX_WIDTH)
  {
    display.setCursor(LEFT, 57);
    display.print(text);
    return;
  }
  int split = text.length();
  while ((split = text.lastIndexOf(' ', split - 1)) > 0)
  {
    if (textWidth(text.substring(0, split)) <= MAX_WIDTH) break;
  }
  if (split <= 0) split = text.length();
  display.setCursor(LEFT, 47);
  display.print(fitText(text.substring(0, split), MAX_WIDTH));
  if (split < static_cast<int>(text.length()))
  {
    display.setCursor(LEFT, 65);
    display.print(fitText(text.substring(split + 1), MAX_WIDTH));
  }
}

void drawCurrentConditions()
{
  if (!currentWeather.valid)
  {
    setFontAndColor(&FreeSansBold12pt7b, GxEPD_RED);
    printCentered("Weather unavailable", 200, 82);
    setFontAndColor(&FreeSans9pt7b);
    printCentered(fitText(lastError, 360), 200, 108);
    return;
  }

  // Red marks frost and heat. Drop the C when a long value would reach the icon.
  String temperature = compactFloat(currentWeather.temperature, 1) + DEGREE;
  if (degreeTextWidth(&FreeSansBold24pt7b, temperature + "C") <= 142) temperature += "C";
  drawDegreeText(&FreeSansBold24pt7b, temperature, 5, 84,
                 temperatureColor(currentWeather.temperature));

  // Keep the established center, but use a larger 68 px icon. Its computed
  // bounds remain between the temperature block and description at x=224.
  drawWeatherIcon(currentWeather.weatherId, 187, 67, 68, 0);

  drawCurrentDescription(currentWeather.description);

  const int16_t feelsX = drawDegreeText(&FreeSans9pt7b, "Feels ", 224, 84, GxEPD_BLACK);
  drawDegreeText(&FreeSans9pt7b, compactFloat(currentWeather.feelsLike, 1) + " " + DEGREE + "C",
                 feelsX, 84, temperatureColor(currentWeather.feelsLike));
  setFontAndColor(&FreeSans9pt7b);

  if (weatherAlert.active)
  {
    // Reuse the normal Updated row only while an alert is active; no empty
    // warning area remains on the ordinary screen.
    display.drawRect(2, 89, 396, 23, GxEPD_RED);
    String alertText = weatherAlertDisplayText();
    const String timingText = weatherAlertTimeText();

    if (timingText.length() > 0)
    {
      // Two compact red rows: source event plus source-provided local expiry.
      display.setTextSize(1);
      setFontAndColor(nullptr, GxEPD_RED);
      // Keep the title tied unambiguously to the selected alert's time row.
      printCentered(fitText(alertText, 378), 200, 92);
      printCentered(fitText(timingText, 378), 200, 102);
    }
    else
    {
      // No end/expiry from the source: show no invented time.
      setFontAndColor(&FreeSansBold9pt7b, GxEPD_RED);
      if (weatherAlert.official && weatherAlert.secondaryLabel.length() > 0)
      {
        String combined = alertText + " / " + weatherAlert.secondaryLabel;
        if (textWidth(combined) <= 378) alertText = combined;
      }
      printCentered(fitText(alertText, 378), 200, 107);
    }
  }
  else
  {
    if (outlook.valid)
    {
      // The forecast has 3-hour steps, hence "~".
      const String kind = outlook.snow ? "Snow" : "Rain";
      String text = "Dry for 24 h";
      if (outlook.now) text = outlook.changeUtc ? kind + " until ~" : kind + " all day";
      else if (outlook.changeUtc) text = kind + " from ~";
      if (outlook.changeUtc) text += formatClock(outlook.changeUtc, currentWeather.timezoneOffset);
      drawDegreeText(&FreeSans9pt7b, text, 7, 106,
                     outlook.now || outlook.changeUtc ? GxEPD_RED : GxEPD_BLACK);
      setFontAndColor(&FreeSans9pt7b);
    }
    display.setCursor(224, 103);
    display.print("Updated ");
    display.print(formatClock(currentWeather.timestampUtc, currentWeather.timezoneOffset));
  }

  display.drawLine(0, 113, 399, 113, GxEPD_BLACK);
}

void drawMetrics()
{
  // The divider belongs only to Humidity/Pressure. The Wind row below spans
  // the full display width and never leaves an empty right-hand cell.
  display.drawLine(200, 113, 200, 143, GxEPD_BLACK);
  display.drawLine(0, 143, 399, 143, GxEPD_BLACK);
  display.drawLine(0, 173, 399, 173, GxEPD_BLACK);

  if (!currentWeather.valid) return;

  setFontAndColor(&FreeSans9pt7b);
  const float dew = dewPoint(currentWeather.temperature, currentWeather.humidity);
  const String dewText = isnan(dew) ? String("") : "Dew " + wholeDegrees(dew) + DEGREE;
  const int16_t dewX = 194 - degreeTextWidth(&FreeSans9pt7b, dewText);
  String humidity = String(currentWeather.humidity) + "%";
  const bool tight = 7 + degreeTextWidth(&FreeSans9pt7b, "Humidity " + humidity) > dewX - 8;
  humidity = (tight ? "Hum. " : "Humidity ") + humidity;
  drawDegreeText(&FreeSans9pt7b, humidity, 7, 134, GxEPD_BLACK);
  drawDegreeText(&FreeSans9pt7b, dewText, dewX, 134, GxEPD_BLACK);
  setFontAndColor(&FreeSans9pt7b);

  const int pressureMmHg = static_cast<int>(roundf(currentWeather.pressure * HPA_TO_MMHG));
  display.setCursor(207, 134);
  display.print("Press  ");
  display.print(pressureMmHg);
  display.print(" mmHg");
  const int trend = pressureTrend();
  if (trend == 1 || trend == -1) drawVerticalArrow(378, 128, trend == 1, GxEPD_BLACK);
  else if (trend == 0) display.fillRect(372, 127, 13, 2, GxEPD_BLACK);

  // Left: wind now, strong values in red.
  String wind = compactFloat(currentWeather.windSpeedMs, 0) + " m/s";
  int16_t x = drawDegreeText(&FreeSans9pt7b,
                             "Wind " + windDirection(currentWeather.windDegrees) + " ",
                             7, 164, GxEPD_BLACK);
  x = drawDegreeText(&FreeSans9pt7b, wind, x, 164,
                     currentWeather.windSpeedMs >= STRONG_WIND_MS ? GxEPD_RED : GxEPD_BLACK);
  if (!isnan(currentWeather.windGustMs) &&
      roundf(currentWeather.windGustMs) > roundf(currentWeather.windSpeedMs))
  {
    x = drawDegreeText(&FreeSans9pt7b, ", gust " + compactFloat(currentWeather.windGustMs, 0),
                       x, 164,
                       currentWeather.windGustMs >= STRONG_GUST_MS ? GxEPD_RED : GxEPD_BLACK);
  }

  // Right: high/low and chance of precipitation for the next 24 hours.
  if (!nextDay.valid) return;
  const int percent = constrain(
    static_cast<int>(roundf(nextDay.precipitationProbability * 100.0f)), 0, 100);
  const String high = wholeDegrees(nextDay.maximum);
  const String low = wholeDegrees(nextDay.minimum);
  String unit = String(" ") + DEGREE + "C";
  const String rain = percent > 0 ? "  " + String(percent) + "%" : String("");
  String title = "Next 24h: ";
  int16_t valueWidth = degreeTextWidth(&FreeSans9pt7b, high + "/" + low + unit + rain);
  if (393 - valueWidth - degreeTextWidth(&FreeSans9pt7b, title) < x + 10) title = "24h: ";
  if (393 - valueWidth - degreeTextWidth(&FreeSans9pt7b, title) < x + 10)
  {
    unit = String(DEGREE);
    valueWidth = degreeTextWidth(&FreeSans9pt7b, high + "/" + low + unit + rain);
  }
  int16_t rx = 393 - valueWidth - degreeTextWidth(&FreeSans9pt7b, title);
  rx = drawDegreeText(&FreeSans9pt7b, title, rx, 164, GxEPD_BLACK);
  rx = drawDegreeText(&FreeSans9pt7b, high, rx, 164, temperatureColor(nextDay.maximum));
  rx = drawDegreeText(&FreeSans9pt7b, "/", rx, 164, GxEPD_BLACK);
  rx = drawDegreeText(&FreeSans9pt7b, low, rx, 164, temperatureColor(nextDay.minimum));
  rx = drawDegreeText(&FreeSans9pt7b, unit, rx, 164, GxEPD_BLACK);
  drawDegreeText(&FreeSans9pt7b, rain, rx, 164, GxEPD_RED);
}

void drawAstronomy()
{
  if (!currentWeather.valid) return;

  float phase = moonPhaseFraction(currentWeather.timestampUtc);
  int illumination = moonIlluminationPercent(phase);

  setFontAndColor(&FreeSans9pt7b);

  // One geometric Sun establishes the block context. Up/down arrows are drawn
  // with GFX primitives so the ESP8266 does not depend on Unicode coverage.
  const String sunriseTime = formatClock(currentWeather.sunriseUtc,
                                          currentWeather.timezoneOffset);
  const String sunsetTime = formatClock(currentWeather.sunsetUtc,
                                         currentWeather.timezoneOffset);
  constexpr int16_t SUN_X = 11;
  constexpr int16_t SUN_Y = 191;
  constexpr int16_t RISE_ARROW_X = 27;
  constexpr int16_t TIME_BASELINE = 197;
  constexpr int16_t ARROW_TEXT_GAP = 8;
  constexpr int16_t BETWEEN_TIMES_GAP = 11;

  drawSun(SUN_X, SUN_Y, 4, GxEPD_BLACK);
  drawVerticalArrow(RISE_ARROW_X, SUN_Y, true, GxEPD_BLACK);

  const int16_t sunriseTextX = RISE_ARROW_X + ARROW_TEXT_GAP;
  display.setCursor(sunriseTextX, TIME_BASELINE);
  display.print(sunriseTime);

  // Derive the second group from the actual rendered sunrise width.
  const int16_t sunsetArrowX = sunriseTextX + textWidth(sunriseTime) + BETWEEN_TIMES_GAP;
  drawVerticalArrow(sunsetArrowX, SUN_Y, false, GxEPD_BLACK);
  display.setCursor(sunsetArrowX + ARROW_TEXT_GAP, TIME_BASELINE);
  display.print(sunsetTime);

  // Day length, right of the sunset time.
  const long dayMinutes = (currentWeather.sunsetUtc - currentWeather.sunriseUtc) / 60L;
  if (dayMinutes > 0 && dayMinutes < 1440)
  {
    char dayText[12];
    snprintf(dayText, sizeof(dayText), "%ldh%02ld", dayMinutes / 60L, dayMinutes % 60L);
    drawDegreeText(&FreeSans9pt7b, dayText, 154, TIME_BASELINE, GxEPD_BLACK);
    setFontAndColor(&FreeSans9pt7b);
  }

  constexpr int16_t MOON_X = 226;
  constexpr int16_t MOON_Y = 190;
  constexpr int16_t MOON_RADIUS = 15;
  constexpr int16_t MOON_TEXT_X = 248;
  constexpr int16_t MOON_BASELINE = 197;

  drawMoonIcon(MOON_X, MOON_Y, MOON_RADIUS, phase);

  // Phase name and illumination on one line, with a clear gap between them.
  const int16_t percentX = drawDegreeText(&FreeSans9pt7b, moonPhaseShortName(phase),
                                          MOON_TEXT_X, MOON_BASELINE, GxEPD_BLACK) + 8;
  drawDegreeText(&FreeSansBold9pt7b, String(illumination) + "%", percentX,
                 MOON_BASELINE, GxEPD_BLACK);

  display.drawLine(0, 207, 399, 207, GxEPD_BLACK);
}

String forecastConditionLabel(int weatherId)
{
  switch (weatherId)
  {
    case 200: return "Light T-storm";
    case 201: return "T-storm + rain";
    case 202: return "Heavy T-storm";
    case 210: return "Light T-storm";
    case 211: return "T-storm";
    case 212: return "Heavy T-storm";
    case 221: return "Ragged storm";
    case 230: return "T-storm drizzle";
    case 231: return "T-storm drizzle";
    case 232: return "Heavy T-storm";

    case 300: return "Light drizzle";
    case 301: return "Drizzle";
    case 302: return "Heavy drizzle";
    case 310: return "Drizzle rain";
    case 311: return "Drizzle rain";
    case 312: return "Heavy drizzle";
    case 313: return "Rain + drizzle";
    case 314: return "Heavy shower";
    case 321: return "Shower drizzle";

    case 500: return "Light rain";
    case 501: return "Rain";
    case 502:
    case 503:
    case 504: return "Heavy rain";
    case 511: return "Freezing rain";
    case 520: return "Light shower";
    case 521: return "Shower";
    case 522: return "Heavy shower";
    case 531: return "Ragged shower";

    case 600: return "Light snow";
    case 601: return "Snow";
    case 602: return "Heavy snow";
    case 611: return "Sleet";
    case 612: return "Light sleet";
    case 613: return "Shower sleet";
    case 615: return "Light rain+snow";
    case 616: return "Rain + snow";
    case 620: return "Light snow";
    case 621: return "Snow shower";
    case 622: return "Heavy snow";

    case 701: return "Mist";
    case 711: return "Smoke";
    case 721: return "Haze";
    case 731: return "Dust whirls";
    case 741: return "Fog";
    case 751: return "Sand";
    case 761: return "Dust";
    case 762: return "Ash";
    case 771: return "Squall";
    case 781: return "Tornado";

    case 800: return "Clear";
    case 801: return "Few clouds";
    case 802: return "Partly cloudy";
    case 803: return "Cloudy";
    case 804: return "Overcast";
    default:  return "Weather";
  }
}

String forecastConditionShortLabel(int weatherId)
{
  const int group = weatherId / 100;
  if (group == 2) return "T-storm";
  if (group == 3) return weatherId >= 313 ? "Shower" : "Drizzle";
  if (group == 5)
  {
    if (weatherId == 511) return "Ice rain";
    if (weatherId >= 520) return "Shower";
    return weatherId >= 502 ? "Heavy rain" : "Rain";
  }
  if (group == 6)
  {
    if (weatherId >= 611 && weatherId <= 616) return "Sleet";
    return "Snow";
  }
  if (group == 7) return weatherId == 741 ? "Fog" : "Mist/Fog";
  if (weatherId == 800) return "Clear";
  if (weatherId == 802) return "Part cloudy";
  if (weatherId >= 801 && weatherId <= 804) return "Cloudy";
  return "Weather";
}

String fittedForecastConditionLabel(int weatherId, int16_t maxWidth)
{
  String label = forecastConditionLabel(weatherId);
  if (textWidth(label) <= maxWidth) return label;

  // Shorten the wording instead of shrinking the text.
  label = forecastConditionShortLabel(weatherId);
  if (textWidth(label) <= maxWidth) return label;
  return "Weather";
}

void drawForecastCards()
{
  constexpr int16_t CARD_WIDTH = 100;
  constexpr int16_t CARD_MARGIN = 6;
  constexpr int16_t ICON_ROW_CENTER_Y = 245;
  constexpr int16_t ICON_SIZE = 30;
  constexpr int16_t ICON_PERCENT_GAP = 4;
  constexpr int16_t CONDITION_LABEL_BASELINE = 276;
  constexpr int16_t CONDITION_LABEL_MAX_WIDTH = 95;
  constexpr int16_t TEMPERATURE_BASELINE = 295;

  for (uint8_t i = 0; i < FORECAST_DAYS; ++i)
  {
    const int16_t left = i * CARD_WIDTH;
    const int16_t center = left + CARD_WIDTH / 2;
    if (i > 0) display.drawLine(left, 207, left, 299, GxEPD_BLACK);

    if (!forecast[i].valid)
    {
      setFontAndColor(&FreeSans9pt7b);
      printCentered("--", center, 252);
      continue;
    }

    // "Mon 28.12": weekday bold, date regular, centered together.
    const String weekday = weekdayName(forecast[i].representativeUtc,
                                       currentWeather.timezoneOffset);
    tm cardDay;
    localTm(forecast[i].representativeUtc, currentWeather.timezoneOffset, cardDay);
    char dateText[8];
    snprintf(dateText, sizeof(dateText), "%02d.%02d", cardDay.tm_mday, cardDay.tm_mon + 1);
    const int16_t titleWidth = degreeTextWidth(&FreeSansBold9pt7b, weekday) + 5 +
                               degreeTextWidth(&FreeSans9pt7b, dateText);
    const int16_t dateX = drawDegreeText(&FreeSansBold9pt7b, weekday, center - titleWidth / 2,
                                         224, GxEPD_BLACK) + 5;
    drawDegreeText(&FreeSans9pt7b, dateText, dateX, 224, GxEPD_BLACK);

    const int weatherGroup = forecast[i].weatherId / 100;
    const bool precipitationCondition = weatherGroup == 2 || weatherGroup == 3 ||
                                        weatherGroup == 5 || weatherGroup == 6;
    const int probabilityPercent = constrain(
      static_cast<int>(roundf(forecast[i].precipitationProbability * 100.0f)),
      0, 100
    );
    const bool showProbability = precipitationCondition || probabilityPercent > 0;

    int16_t iconCenterX = center;
    int16_t precipitationShift = precipitationCondition ? -12 : 0;

    if (showProbability)
    {
      // Icon and red probability share one horizontal row. Reserve the actual
      // FreeSans width of the percentage, then center the icon in the remainder.
      setFontAndColor(&FreeSans9pt7b, GxEPD_RED);
      const String probability = String(probabilityPercent) + "%";
      const int16_t probabilityWidth = textWidth(probability);
      const int16_t probabilityRight = left + CARD_WIDTH - CARD_MARGIN;
      const int16_t probabilityLeft = probabilityRight - probabilityWidth;
      const int16_t iconAreaLeft = left + CARD_MARGIN;
      const int16_t iconAreaRight = probabilityLeft - ICON_PERCENT_GAP;
      iconCenterX = (iconAreaLeft + iconAreaRight) / 2;

      // Keep the internally shifted precipitation icon inside its column and
      // at least 3 px away from the measured percentage text, including 100%.
      const int16_t iconExtent = ICON_SIZE / 2;
      const int16_t minimumCenter = left + 2 - precipitationShift + iconExtent;
      if (iconCenterX < minimumCenter) iconCenterX = minimumCenter;
      const int16_t allowedRight = probabilityLeft - 3;
      const int16_t iconRight = iconCenterX + precipitationShift + iconExtent;
      if (iconRight > allowedRight)
        precipitationShift -= iconRight - allowedRight;

      drawWeatherIcon(forecast[i].weatherId, iconCenterX,
                      ICON_ROW_CENTER_Y, ICON_SIZE, precipitationShift);
      printRight(probability, probabilityRight, 251);
    }
    else
    {
      drawWeatherIcon(forecast[i].weatherId, iconCenterX,
                      ICON_ROW_CENTER_Y, ICON_SIZE, 0);
    }

    setFontAndColor(&FreeSans9pt7b, GxEPD_BLACK);
    printCentered(fittedForecastConditionLabel(forecast[i].weatherId, CONDITION_LABEL_MAX_WIDTH),
                  center, CONDITION_LABEL_BASELINE);

    const String high = wholeDegrees(forecast[i].maximum);
    const String low = wholeDegrees(forecast[i].minimum);
    const String unit = String(" ") + DEGREE + "C";
    int16_t x = center - degreeTextWidth(&FreeSans9pt7b, high + "/" + low + unit) / 2;
    x = drawDegreeText(&FreeSans9pt7b, high, x, TEMPERATURE_BASELINE, temperatureColor(forecast[i].maximum));
    x = drawDegreeText(&FreeSans9pt7b, "/", x, TEMPERATURE_BASELINE, GxEPD_BLACK);
    x = drawDegreeText(&FreeSans9pt7b, low, x, TEMPERATURE_BASELINE, temperatureColor(forecast[i].minimum));
    drawDegreeText(&FreeSans9pt7b, unit, x, TEMPERATURE_BASELINE, GxEPD_BLACK);
  }
}

void drawScreen()
{
  display.fillScreen(GxEPD_WHITE);
  drawHeader();
  drawCurrentConditions();
  drawMetrics();
  drawAstronomy();
  drawForecastCards();
}

void refreshDisplay(const __FlashStringHelper *reason)
{
  Serial.println();
  Serial.print(F("[EINK] BEFORE full refresh: "));
  Serial.println(reason);

  display.setFullWindow();
  uint8_t pageCount = 0;
  Serial.print(F("[EINK] BEFORE firstPage: "));
  Serial.println(reason);
  display.firstPage();
  Serial.print(F("[EINK] AFTER firstPage:  "));
  Serial.println(reason);

  bool morePages;
  do
  {
    drawScreen();
    Serial.printf("[EINK] BEFORE nextPage: %u (weather)\n", pageCount);
    morePages = display.nextPage();
    Serial.printf("[EINK] AFTER nextPage:  %u; more=%s\n", pageCount,
                  morePages ? "true" : "false");
    ++pageCount;
    yield();
  }
  while (morePages);

  delay(150);
  Serial.print(F("[EINK] AFTER full refresh:  "));
  Serial.print(reason);
  Serial.print(F("; pages="));
  Serial.println(pageCount);
  display.hibernate(); // image stays; every later draw starts with display.init()
}

// -----------------------------------------------------------------------------
// Arduino entry points
// -----------------------------------------------------------------------------
// Two presses of RST within about 15 seconds (while "Connecting" is drawn) open
// the setup page. RTC memory survives a reset but not a power loss.
constexpr uint32_t RESET_MARK_OFFSET = 64;
constexpr uint32_t RESET_MARK = 0x57535232UL;

void clearResetMark()
{
  uint32_t value = 0;
  ESP.rtcUserMemoryWrite(RESET_MARK_OFFSET, &value, sizeof(value));
}

bool resetPressedTwice()
{
  uint32_t value = 0;
  ESP.rtcUserMemoryRead(RESET_MARK_OFFSET, &value, sizeof(value));
  const bool twice = value == RESET_MARK &&
                     ESP.getResetInfoPtr()->reason == REASON_EXT_SYS_RST;
  value = twice ? 0 : RESET_MARK;
  ESP.rtcUserMemoryWrite(RESET_MARK_OFFSET, &value, sizeof(value));
  return twice;
}

extern os_timer_t *timer_list;
volatile bool lightSleepWoke = false;
void onLightSleepWake()
{
  lightSleepWoke = true;
  esp_schedule(); // end the delay below now; its timer stood still during sleep
}

// Timed light sleep keeps RAM and needs no D0-RST wire. The SDK limits one sleep
// to about 268 seconds, so longer pauses are split.
void lightSleepSeconds(uint32_t seconds)
{
  WiFi.mode(WIFI_OFF);
  delay(10);
  while (seconds > 0)
  {
    const uint32_t part = seconds > 240 ? 240 : seconds;
    Serial.flush();
    // Pending SDK timers would prevent light sleep; park them meanwhile.
    os_timer_t *parked = timer_list;
    timer_list = nullptr;
    lightSleepWoke = false;
    wifi_fpm_set_sleep_type(LIGHT_SLEEP_T);
    wifi_fpm_set_wakeup_cb(onLightSleepWake);
    wifi_fpm_open();
    const int result = wifi_fpm_do_sleep(part * 1000000UL);
    esp_delay(part * 1000UL + 1UL, []() { return !lightSleepWoke; });
    wifi_fpm_close();
    timer_list = parked;
    Serial.printf("Slept %lu s (result=%d, woke=%d)\n", static_cast<unsigned long>(part),
                  result, lightSleepWoke ? 1 : 0);
    seconds -= part;
  }
}

// Approximate time without a clock chip: last weather time plus time since then.
long clockUtc = 0;
uint32_t clockSetMs = 0;

void setClock(long utc)
{
  clockUtc = utc;
  clockSetMs = millis();
}

long estimatedUtc()
{
  return clockUtc == 0 ? 0 : clockUtc + static_cast<long>((millis() - clockSetMs) / 1000UL);
}

uint32_t minutesUntilNextUpdate()
{
  if (batteryEmpty) return 60; // only a quick look at the voltage, also at night
  uint32_t minutes = UPDATE_INTERVAL_MINUTES;
  if (failedUpdates > 0) // 10, 20, 40, then 60 minutes
  {
    minutes = 10UL << min<uint8_t>(failedUpdates - 1, 3);
    if (minutes > 60) minutes = 60;
  }
  const long utc = estimatedUtc();
  if (NIGHT_PAUSE_ENABLED && utc > 0) // also for retries: do not drain the battery
  {
    tm now;
    localTm(utc, currentWeather.timezoneOffset, now);
    const uint32_t minute = now.tm_hour * 60UL + now.tm_min;
    const uint32_t next = (minute + minutes) % 1440UL;
    if (next >= NIGHT_START_MINUTE || next < NIGHT_END_MINUTE)
      return (NIGHT_END_MINUTE + 1440UL - minute) % 1440UL;
  }
  return minutes;
}

// Call with Wi-Fi off: the reading is steadier and the cell is not loaded.
void measureBattery()
{
  constexpr uint32_t SAMPLES = 32;
  uint32_t sum = 0;
  for (uint32_t i = 0; i < SAMPLES; ++i)
  {
    sum += analogRead(A0);
    delay(2);
  }
  batteryMv = batteryMvFromAdc(sum, SAMPLES);
  Serial.printf("Battery: %u mV, %u%% (A0 average %lu)\n", batteryMv,
                batteryPercent(batteryMv), static_cast<unsigned long>(sum / SAMPLES));
}

// Returns true while the battery is empty. Clears the screen once.
bool pauseForEmptyBattery()
{
  measureBattery();
  bool empty = batteryIsEmpty(batteryMv, batteryEmpty);
  if (empty && !batteryEmpty)
  {
    delay(2000); // one short dip is not an empty battery
    measureBattery();
    empty = batteryIsEmpty(batteryMv, false);
    if (empty)
    {
      refreshBlankScreen(true);
      setupScreenShown = false;
      noDataShown = false;
    }
  }
  else if (!empty && batteryEmpty) screenCleared = true;
  batteryEmpty = empty;
  return empty;
}

void updateAndDraw()
{
  const uint32_t started = millis();
  WiFi.mode(WIFI_OFF);
  if (pauseForEmptyBattery())
  {
    Serial.println(F("Battery empty: no update"));
    return;
  }
  if (!littleFsReady && initializeFileSystem()) loadConfiguration(); // failed at boot: try again
  bool ok;
  while (!(ok = updateWeather()) && setupNeeded)
  {
    // connectWiFi() has already made all its attempts: open setup.
    if (failedUpdates < 200) ++failedUpdates;
    const bool saved = runConfigurationPortal(
      F("no connection or wrong settings"),
      failedUpdates == 1 ? PORTAL_IDLE_TIMEOUT_MS : PORTAL_REPEAT_TIMEOUT_MS);
    if (!saved)
    {
      WiFi.mode(WIFI_OFF);
      return; // sleep, then try again; setup stays on the screen
    }
    failedUpdates = 0; // new settings: use them now
  }
  WiFi.mode(WIFI_OFF); // the slow E-Ink refresh does not need the radio
  if (ok) setClock(currentWeather.timestampUtc);
  failedUpdates = ok ? 0 : (failedUpdates < 200 ? failedUpdates + 1 : failedUpdates);

  // Weather server trouble only: keep the last weather (it shows its own time).
  if (ok || setupScreenShown || screenCleared || (!currentWeather.valid && !noDataShown))
  {
    initializeDisplayController(F("before weather screen"), true);
    refreshDisplay(ok ? F("weather") : F("no data"));
    noDataShown = !ok;
    setupScreenShown = false;
    screenCleared = false;
  }
  Serial.printf("Update %s, took %lu ms\n", ok ? "OK" : "FAILED",
                static_cast<unsigned long>(millis() - started));
}

void setup()
{
  const uint32_t bootStartedMs = millis();
  Serial.begin(115200);
  delay(100);
  Serial.println();
  Serial.println(F("Weather Station v2.42 starting"));
  Serial.print(F("RESET reason: "));
  Serial.println(ESP.getResetReason());
  Serial.print(F("RESET info: "));
  Serial.println(ESP.getResetInfo());

  Serial.println(F("PIN audit: E-Ink uses D8 CS, RX/GPIO3 BUSY, D1 RST, D2 DC, D5 SCK and D7 MOSI."));
  Serial.print(F("CONFIG button logic enabled: "));
  Serial.println(ENABLE_CONFIG_BUTTON ? F("YES (D0 polled only after normal startup; external pull-up required)")
                                      : F("NO (safe default; D0 button logic inactive)"));
  printMemoryDiagnostics(F("boot"));
  WiFi.persistent(false);
  const bool setupRequested = resetPressedTwice();

  initializeDisplayController(F("boot before startup splash"));
  printMemoryDiagnostics(F("after display initialization"));

  const bool littleFsMounted = initializeFileSystem();
  Serial.print(F("BOOT LittleFS mounted: "));
  Serial.println(littleFsMounted ? F("YES") : F("NO"));
  const bool configPathExists = littleFsMounted && LittleFS.exists(CONFIG_PATH);
  Serial.print(F("BOOT CONFIG_PATH exists: "));
  Serial.println(configPathExists ? F("YES") : F("NO"));

  const bool hasSavedConfiguration = littleFsMounted && loadConfiguration();
  Serial.print(F("BOOT loadConfiguration result: "));
  Serial.println(hasSavedConfiguration ? F("VALID") : F("INVALID/NOT LOADED"));
  printMemoryDiagnostics(F("after LittleFS configuration load"));

  if (setupRequested)
  {
    clearResetMark();
    runConfigurationPortal(F("RST pressed twice"));
  }
  else if (hasSavedConfiguration)
  {
    measureBattery(); // the start screen shows the voltage for calibration
    if (!batteryIsEmpty(batteryMv, false)) refreshStartupScreen(STARTUP_STATE_CONNECTING);
  }
  clearResetMark();

  // Opens setup by itself if settings are missing or the connection fails.
  updateAndDraw();
  initializeRuntimeConfigButton(bootStartedMs);
}

void loop()
{
  const uint32_t minutes = minutesUntilNextUpdate();
  Serial.printf("Next update in %lu minutes\n", static_cast<unsigned long>(minutes));

  if (ENABLE_CONFIG_BUTTON)
  {
    // The optional button must be polled, which rules out light sleep.
    const uint32_t started = millis();
    while (millis() - started < minutes * 60000UL)
    {
      if (runtimeConfigButtonLongPressDetected())
      {
        runConfigurationPortal(F("runtime setup button held"));
        break;
      }
      delay(CONFIG_BUTTON_SAMPLE_INTERVAL_MS);
    }
  }
  else
  {
    const long before = estimatedUtc();
    lightSleepSeconds(minutes * 60UL);
    if (before > 0) setClock(before + static_cast<long>(minutes) * 60L); // millis() stood still
  }

  updateAndDraw();
}
