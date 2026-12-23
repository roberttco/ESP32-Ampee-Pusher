#include <Arduino.h>
#include <ArduinoJson.h>
#include <DNSServer.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include <WebServer.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <ESPmDNS.h>
#include <time.h>

#include "bridge_ca_certs.h"

namespace {

constexpr char kPreferencesNamespace[] = "ampee-pusher";
constexpr char kWifiNamespace[] = "wifi-config";
constexpr char kSetupSsid[] = "Ampee-Pusher-Setup";
constexpr char kMdnsName[] = "ampee-pusher";
constexpr uint8_t kPortalStatusPin = 8;
constexpr unsigned long kWifiTimeoutMs = 15000;
constexpr unsigned long kGpio9PollIntervalMs = 50;
constexpr char kDefaultAmpeePushUrl[] = "https://api.ampee.io/push/solar-data";
constexpr char kDefaultTimezone[] = "America/Denver";
constexpr unsigned long kDefaultPollIntervalMs = 60000;

Preferences settings;
Preferences wifiSettings;
DNSServer dnsServer;
WebServer server(80);
bool setupAccessPointActive = false;
bool wifiConnectRequested = false;
bool gpio9LowHandled = false;
bool mdnsStarted = false;
unsigned long lastGpio9CheckMs = 0;
String pendingWifiSsid;
String pendingWifiPassword;

struct SettingField {
  const char* name;
  const char* key;
  const char* label;
  const char* type;
  bool secret;
};

struct TimezoneOption {
  const char* name;
  const char* posixRule;
};

const TimezoneOption timezoneOptions[] = {
    {"UTC", "UTC0"},
    {"America/Los_Angeles", "PST8PDT,M3.2.0,M11.1.0"},
    {"America/Denver", "MST7MDT,M3.2.0,M11.1.0"},
    {"America/Phoenix", "MST7"},
    {"America/Chicago", "CST6CDT,M3.2.0,M11.1.0"},
    {"America/New_York", "EST5EDT,M3.2.0,M11.1.0"},
    // Add additional timezone options here.  
    // See https://en.wikipedia.org/wiki/List_of_tz_database_time_zones
};

const SettingField fields[] = {
    {"AMPEE_API_KEY", "api_key", "Ampee API key (optional)", "password", true},
    {"ENVOY_IP", "envoy_ip", "Envoy IP address *", "text", false},
    {"ENLIGHTEN_EMAIL", "enlighten_email", "Enlighten email *", "email", false},
    {"ENLIGHTEN_PASSWORD", "enl_password", "Enlighten password *", "password", true},
    {"ENVOY_SERIAL", "envoy_serial", "Envoy serial number (optional; auto-detected if blank)", "text", false},
    {"POLL_INTERVAL_S", "poll_interval", "Poll interval in seconds (blank = 60; minimum 15)", "number", false},
    {"TIMEZONE", "timezone", "Time zone (automatic daylight-saving adjustment)", "select", false},
    {"BATTERY_SIGN", "battery_sign", "Battery sign *", "select", false},
    {"AMPEE_PUSH_URL", "push_url", "Ampee push URL *", "url", false},
    {"ENVOY_TOKEN", "token_cache", "Envoy token (managed automatically)", "password", true},
};

struct BridgeConfig {
  String apiKey;
  String envoyIp;
  String enlightenEmail;
  String enlightenPassword;
  String envoySerial;
  String pollInterval;
  String timezone;
  String batterySign;
  String pushUrl;
  String tokenCache;
};

struct HttpResponse {
  int status = -1;
  String body;
};

String envoyHost(const BridgeConfig& config);
bool isHttpsUrl(const String& url);

const TimezoneOption* findTimezoneOption(const String& name) {
  for (const TimezoneOption& option : timezoneOptions) {
    if (name == option.name) return &option;
  }
  return nullptr;
}

bool applyTimezone(const String& name) {
  const TimezoneOption* option = findTimezoneOption(name);
  if (option == nullptr || setenv("TZ", option->posixRule, 1) != 0) {
    return false;
  }
  tzset();
  return true;
}

bool bridgePollPending = true;
unsigned long lastBridgePollMs = 0;
unsigned long activeBridgePollIntervalMs = kDefaultPollIntervalMs;
unsigned int consecutiveBridgeFailures = 0;
String lastEnvoyProductionJson;
String lastAmpeePushJson;
time_t lastEnvoyCaptureAt = 0;
time_t lastAmpeePushAt = 0;
time_t lastBridgeAttemptAt = 0;
bool bridgeHasAttempted = false;
String lastBridgeError;
String lastBridgeResult;

void initializePreferences(Preferences& preferences, const char* name) {
  if (!preferences.begin(name, false)) {
    Serial.print(F("Failed to initialize NVS namespace: "));
    Serial.println(name);
    return;
  }
  if (!preferences.isKey("initialized")) {
    preferences.putBool("initialized", true);
  }
  preferences.end();
}

bool migrateLegacyEnvoyToken() {
  if (!settings.begin(kPreferencesNamespace, false)) {
    Serial.println(F("Could not open NVS while migrating the Envoy token."));
    return false;
  }
  if (!settings.isKey("envoy_token")) {
    settings.end();
    return true;
  }

  const String legacyToken = settings.getString("envoy_token", "");
  const String cachedToken = settings.getString("token_cache", "");
  bool migrated = true;
  if (cachedToken.isEmpty() && !legacyToken.isEmpty()) {
    migrated = settings.putString("token_cache", legacyToken) ==
               legacyToken.length();
  }
  if (migrated && !settings.remove("envoy_token")) {
    migrated = false;
  }
  settings.end();
  if (!migrated) {
    Serial.println(F("Failed migrating the legacy Envoy token; keeping fallback access."));
  }
  return migrated;
}

bool loadBridgeConfig(BridgeConfig& config) {
  if (!settings.begin(kPreferencesNamespace, true)) {
    Serial.println(F("Cannot load bridge settings from NVS."));
    return false;
  }
  config.apiKey = settings.getString("api_key", "");
  config.envoyIp = settings.getString("envoy_ip", "");
  config.enlightenEmail = settings.getString("enlighten_email", "");
  config.enlightenPassword = settings.getString("enl_password", "");
  config.envoySerial = settings.getString("envoy_serial", "");
  config.pollInterval = settings.getString("poll_interval", "60");
  config.timezone = settings.getString("timezone", kDefaultTimezone);
  config.batterySign = settings.getString("battery_sign", "1");
  config.pushUrl = settings.getString("push_url", kDefaultAmpeePushUrl);
  config.tokenCache = settings.getString("token_cache", "");
  if (config.tokenCache.isEmpty()) {
    config.tokenCache = settings.getString("envoy_token", "");
  }
  settings.end();
  if (config.pushUrl.isEmpty()) config.pushUrl = kDefaultAmpeePushUrl;
  return true;
}

void appendIssue(String& issues, const String& issue) {
  if (!issues.isEmpty()) issues += F("; ");
  issues += issue;
}

String envoyConfigurationIssues(const BridgeConfig& config) {
  String issues;
  if (envoyHost(config).isEmpty()) appendIssue(issues, "ENVOY_IP is missing");
  if (config.enlightenEmail.isEmpty()) {
    appendIssue(issues, "ENLIGHTEN_EMAIL is required");
  }
  if (config.enlightenPassword.isEmpty()) {
    appendIssue(issues, "ENLIGHTEN_PASSWORD is required");
  }
  return issues;
}

String ampeeConfigurationIssues(const BridgeConfig& config) {
  String issues;
  if (config.apiKey.isEmpty()) {
    appendIssue(issues, "AMPEE_API_KEY is blank; readings will not be pushed to Ampee");
  } else if (!config.apiKey.startsWith("ampk_")) {
    appendIssue(issues, "AMPEE_API_KEY must start with ampk_");
  }
  if (!isHttpsUrl(config.pushUrl) && !config.pushUrl.startsWith("http://")) {
    appendIssue(issues, "AMPEE_PUSH_URL must start with http:// or https://");
  }
  if (config.batterySign != "1" && config.batterySign != "-1" &&
      config.batterySign != "discharge_positive" &&
      config.batterySign != "charge_positive") {
    appendIssue(issues, "BATTERY_SIGN must be positive (1) or negative (-1)");
  }
  return issues;
}

String bridgeConfigurationIssues(const BridgeConfig& config) {
  String issues = envoyConfigurationIssues(config);
  const String ampeeIssues = ampeeConfigurationIssues(config);
  if (!ampeeIssues.isEmpty()) appendIssue(issues, ampeeIssues);
  if (!config.pollInterval.isEmpty()) {
    char* end = nullptr;
    const long interval = strtol(config.pollInterval.c_str(), &end, 10);
    if (end == config.pollInterval.c_str() || *end != '\0' ||
        interval < 15 || interval > 86400) {
      appendIssue(issues, "POLL_INTERVAL_S must be blank or between 15 and 86400");
    }
  }
  if (findTimezoneOption(config.timezone) == nullptr) {
    appendIssue(issues, "TIMEZONE must be a supported time zone");
  }

  return issues;
}

void recordBridgeFailure(const String& error) {
  bridgeHasAttempted = true;
  lastBridgeAttemptAt = time(nullptr);
  lastBridgeError = error;
  lastBridgeResult = "Bridge operation failed.";
  ++consecutiveBridgeFailures;
  Serial.print(F("[bridge] "));
  Serial.println(error);
  if (consecutiveBridgeFailures == 5) {
    Serial.println(F("[bridge] Five consecutive failures; check Envoy, Wi-Fi, "
                     "configuration, and Ampee API key."));
  }
}

void recordBridgeSuccess() {
  bridgeHasAttempted = true;
  lastBridgeAttemptAt = time(nullptr);
  lastBridgeError = "";
  lastBridgeResult = "Envoy data captured and pushed to Ampee.";
  consecutiveBridgeFailures = 0;
}

void recordBridgePushSkipped(const String& reason) {
  bridgeHasAttempted = true;
  lastBridgeAttemptAt = time(nullptr);
  lastBridgeError = "";
  lastBridgeResult = "Envoy data captured; Ampee push skipped: " + reason;
  consecutiveBridgeFailures = 0;
  Serial.print(F("[bridge] "));
  Serial.println(lastBridgeResult);
}

bool isHttpsUrl(const String& url) {
  return url.startsWith("https://");
}

HttpResponse performHttpRequest(const String& url, const char* method,
                                const String& body, const String& contentType,
                                const String& bearerToken, bool localEnvoy) {
  HttpResponse response;
  HTTPClient http;
  http.setConnectTimeout(10000);
  http.setTimeout(15000);

  auto configureRequest = [&]() {
    if (!contentType.isEmpty()) {
      http.addHeader("Content-Type", contentType);
    }
    if (!bearerToken.isEmpty()) {
      http.addHeader("Authorization", "Bearer " + bearerToken);
    }
  };

  if (isHttpsUrl(url)) {
    WiFiClientSecure client;
    client.setTimeout(15);
    if (localEnvoy) {
      client.setInsecure();
    } else {
      client.setCACert(kBridgeRootCertificates);
    }
    if (!http.begin(client, url)) return response;
    configureRequest();
    response.status = http.sendRequest(method, body);
    if (response.status > 0) response.body = http.getString();
    http.end();
    return response;
  }

  WiFiClient client;
  client.setTimeout(15);
  if (!http.begin(client, url)) return response;
  configureRequest();
  response.status = http.sendRequest(method, body);
  if (response.status > 0) response.body = http.getString();
  http.end();
  return response;
}

String envoyHost(const BridgeConfig& config) {
  String host = config.envoyIp;
  host.trim();
  if (host.startsWith("https://")) host.remove(0, 8);
  if (host.startsWith("http://")) host.remove(0, 7);
  while (host.endsWith("/")) host.remove(host.length() - 1);
  return host;
}

bool saveDiscoveredEnvoySerial(const String& serial) {
  if (!settings.begin(kPreferencesNamespace, false)) {
    Serial.println(F("Cannot open NVS to save the discovered Envoy serial."));
    return false;
  }
  const size_t written = settings.putString("envoy_serial", serial);
  settings.end();
  if (written != serial.length()) {
    Serial.println(F("Failed to save the discovered Envoy serial."));
    return false;
  }
  return true;
}

bool readEnvoySerial(const BridgeConfig& config, String& serial, String& error) {
  if (!config.envoySerial.isEmpty()) {
    serial = config.envoySerial;
    return true;
  }

  const String host = envoyHost(config);
  for (const char* scheme : {"https://", "http://"}) {
    HttpResponse response = performHttpRequest(
        String(scheme) + host + "/info.xml", "GET", "", "", "", true);
    if (response.status < 200 || response.status >= 300) continue;

    const int start = response.body.indexOf("<sn>");
    const int end = response.body.indexOf("</sn>", start + 4);
    if (start >= 0 && end > start) {
      serial = response.body.substring(start + 4, end);
      serial.trim();
      if (!serial.isEmpty()) {
        if (!saveDiscoveredEnvoySerial(serial)) {
          error = "Envoy serial was read but could not be saved to settings.";
          return false;
        }
        return true;
      }
    }
  }
  error = "Could not read the Envoy serial from /info.xml; set ENVOY_SERIAL.";
  return false;
}

String formUrlEncode(const String& value) {
  static const char hex[] = "0123456789ABCDEF";
  String encoded;
  for (size_t i = 0; i < value.length(); ++i) {
    const uint8_t c = static_cast<uint8_t>(value[i]);
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
        (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' ||
        c == '~') {
      encoded += static_cast<char>(c);
    } else {
      encoded += '%';
      encoded += hex[c >> 4];
      encoded += hex[c & 0x0F];
    }
  }
  return encoded;
}

bool loginToEnlighten(const String& email, const String& password,
                      String& sessionId, String& error) {
  String loginForm = "user%5Bemail%5D=" + formUrlEncode(email);
  loginForm += "&user%5Bpassword%5D=" + formUrlEncode(password);
  HttpResponse login = performHttpRequest(
      "https://enlighten.enphaseenergy.com/login/login.json", "POST",
      loginForm, "application/x-www-form-urlencoded", "", false);
  if (login.status < 200 || login.status >= 300) {
    error = "Enlighten login failed; the email or password may be incorrect "
            "(HTTP " + String(login.status) + ").";
    return false;
  }

  JsonDocument loginJson;
  if (deserializeJson(loginJson, login.body)) {
    error = "Enlighten login failed; the email or password may be incorrect.";
    return false;
  }
  sessionId = loginJson["session_id"] | "";
  if (sessionId.isEmpty()) {
    error = "Enlighten login failed; the email or password may be incorrect.";
    return false;
  }
  return true;
}

bool saveCachedToken(const String& token) {
  if (!settings.begin(kPreferencesNamespace, false)) {
    Serial.println(F("Cannot open NVS to cache the Envoy token."));
    return false;
  }
  const size_t written = settings.putString("token_cache", token);
  settings.end();
  return written == token.length();
}

bool mintEnvoyToken(const BridgeConfig& config, String& token, String& error) {
  if (config.enlightenEmail.isEmpty() || config.enlightenPassword.isEmpty()) {
    error = "Envoy token is missing/expired; set Enlighten credentials to mint one.";
    return false;
  }

  String serial;
  if (!readEnvoySerial(config, serial, error)) return false;

  String sessionId;
  if (!loginToEnlighten(config.enlightenEmail, config.enlightenPassword,
                        sessionId, error)) {
    return false;
  }

  JsonDocument tokenRequest;
  tokenRequest["session_id"] = sessionId;
  tokenRequest["serial_num"] = serial;
  tokenRequest["username"] = config.enlightenEmail;
  String tokenRequestBody;
  serializeJson(tokenRequest, tokenRequestBody);

  HttpResponse minted = performHttpRequest(
      "https://entrez.enphaseenergy.com/tokens", "POST", tokenRequestBody,
      "application/json", "", false);
  if (minted.status < 200 || minted.status >= 300 || minted.body.isEmpty()) {
    error = "Could not mint an Envoy token (HTTP " + String(minted.status) + ").";
    return false;
  }

  token = minted.body;
  token.trim();
  if (token.isEmpty()) {
    error = "Enphase returned an empty Envoy token.";
    return false;
  }
  if (!saveCachedToken(token)) {
    error = "Token was minted but could not be saved to persistent storage.";
    return false;
  }
  return true;
}

bool getEnvoyToken(const BridgeConfig& config, bool forceRefresh,
                   String& token, String& error) {
  if (!forceRefresh) {
    if (!config.tokenCache.isEmpty()) {
      token = config.tokenCache;
      token.trim();
      return true;
    }
  }
  return mintEnvoyToken(config, token, error);
}

int readEnvoyProduction(const BridgeConfig& config, const String& token,
                        String& body) {
  HttpResponse response = performHttpRequest(
      "https://" + envoyHost(config) + "/production.json?details=1",
      "GET", "", "", token, true);
  body = response.body;
  return response.status;
}

JsonVariantConst findEnvoyMeasurement(JsonVariantConst section,
                                      const char* measurementType) {
  for (JsonVariantConst entry : section.as<JsonArrayConst>()) {
    if (entry["measurementType"] == measurementType) return entry;
  }
  return JsonVariantConst();
}

JsonVariantConst findEnvoyType(JsonVariantConst section, const char* type) {
  for (JsonVariantConst entry : section.as<JsonArrayConst>()) {
    if (entry["type"] == type) return entry;
  }
  return JsonVariantConst();
}

bool numericField(JsonVariantConst object, const char* field, double& value) {
  JsonVariantConst item = object[field];
  if (item.isNull()) return false;
  value = item.as<double>();
  return true;
}

bool findNumericField(JsonVariantConst value, const char* field,
                      double& result) {
  if (value.is<JsonObjectConst>()) {
    JsonObjectConst object = value.as<JsonObjectConst>();
    if (numericField(object, field, result)) return true;
    for (JsonPairConst pair : object) {
      if (findNumericField(pair.value(), field, result)) return true;
    }
  } else if (value.is<JsonArrayConst>()) {
    for (JsonVariantConst item : value.as<JsonArrayConst>()) {
      if (findNumericField(item, field, result)) return true;
    }
  }
  return false;
}

bool hasEnvoyStorage(const String& productionJson) {
  JsonDocument source;
  if (deserializeJson(source, productionJson)) return false;
  JsonArrayConst storage = source["storage"].as<JsonArrayConst>();
  return !storage.isNull() && storage.size() > 0;
}

bool readEnvoyEnsemble(const BridgeConfig& config, const String& token,
                       JsonDocument& ensemble, String& error) {
  bool hasData = false;
  String powerError;
  HttpResponse power = performHttpRequest(
      "https://" + envoyHost(config) + "/ivp/ensemble/power",
      "GET", "", "", token, true);
  if (power.status >= 200 && power.status < 300) {
    JsonDocument powerData;
    if (!deserializeJson(powerData, power.body)) {
      JsonArrayConst devices = powerData["devices"].as<JsonArrayConst>();
      if (!devices.isNull() && devices.size() > 0) {
        JsonArray targetDevices = ensemble["devices"].to<JsonArray>();
        for (JsonVariantConst device : devices) targetDevices.add(device);
        hasData = true;
      }

      double soc = 0;
      if (findNumericField(powerData.as<JsonVariantConst>(), "soc", soc) ||
          findNumericField(powerData.as<JsonVariantConst>(), "SOC", soc)) {
        ensemble["soc"] = soc;
        hasData = true;
      }
    } else {
      powerError = "Invalid JSON from /ivp/ensemble/power.";
    }
  } else {
    powerError = "Could not read /ivp/ensemble/power (HTTP " +
                 String(power.status) + ").";
  }

  String secctrlError;
  HttpResponse secctrl = performHttpRequest(
      "https://" + envoyHost(config) + "/ivp/ensemble/secctrl",
      "GET", "", "", token, true);
  if (secctrl.status >= 200 && secctrl.status < 300) {
    JsonDocument secctrlData;
    if (!deserializeJson(secctrlData, secctrl.body)) {
      double soc = 0;
      if (findNumericField(secctrlData.as<JsonVariantConst>(), "soc", soc) ||
          findNumericField(secctrlData.as<JsonVariantConst>(), "SOC", soc)) {
        ensemble["soc"] = soc;
        hasData = true;
      }
    } else {
      secctrlError = "Invalid JSON from /ivp/ensemble/secctrl.";
    }
  } else {
    secctrlError = "Could not read /ivp/ensemble/secctrl (HTTP " +
                   String(secctrl.status) + ").";
  }

  if (!hasData) {
    error = powerError;
    if (!secctrlError.isEmpty()) {
      if (!error.isEmpty()) error += " ";
      error += secctrlError;
    }
  }
  return hasData;
}

bool mapEnvoyReading(const String& productionJson, const BridgeConfig& config,
                     JsonVariantConst ensemble, JsonDocument& payload,
                     String& prettyProductionJson, String& error) {
  JsonDocument source;
  if (deserializeJson(source, productionJson)) {
    error = "Envoy production endpoint returned invalid JSON.";
    return false;
  }

  JsonVariantConst production = source["production"];
  JsonVariantConst consumption = source["consumption"];
  JsonVariantConst storage = source["storage"];
  JsonVariantConst productionMeter =
      findEnvoyMeasurement(production, "production");
  if (productionMeter.isNull()) {
    productionMeter = findEnvoyType(production, "eim");
  }
  if (productionMeter.isNull()) {
    productionMeter = findEnvoyType(production, "inverters");
  }

  double watts = 0;
  numericField(productionMeter, "wNow", watts);
  JsonObject meters = payload["siteMeters"].to<JsonObject>();
  meters["production_kw"] =
      round(max(0.0, watts / 1000.0) * 1000.0) / 1000.0;

  JsonVariantConst net = findEnvoyMeasurement(consumption, "net-consumption");
  if (numericField(net, "wNow", watts)) {
    meters["net_import_kw"] = round(watts / 1000.0 * 1000.0) / 1000.0;
  }

  JsonVariantConst total =
      findEnvoyMeasurement(consumption, "total-consumption");
  if (numericField(total, "wNow", watts)) {
    meters["consumption_kw"] =
        round(max(0.0, watts / 1000.0) * 1000.0) / 1000.0;
  }

  JsonArrayConst batteries = storage.as<JsonArrayConst>();
  if (!batteries.isNull() && batteries.size() > 0) {
    JsonVariantConst battery = batteries[0];
    if (numericField(battery, "wNow", watts)) {
      const bool dischargePositive =
          config.batterySign != "-1" && config.batterySign != "charge_positive";
      const double batteryKw =
          (dischargePositive ? watts : -watts) / 1000.0;
      meters["battery_discharge_kw"] =
          round(batteryKw * 1000.0) / 1000.0;
    }
    double percentFull = 0;
    if (numericField(battery, "percentFull", percentFull)) {
      meters["battery_soc"] =
          round(percentFull / 100.0 * 10000.0) / 10000.0;
    }
  }

  JsonArrayConst ensembleDevices = ensemble["devices"].as<JsonArrayConst>();
  double batteryPowerMw = 0;
  bool hasEnsembleBatteryPower = false;
  if (!ensembleDevices.isNull()) {
    for (JsonVariantConst device : ensembleDevices) {
      double devicePowerMw = 0;
      if (numericField(device, "real_power_mw", devicePowerMw)) {
        batteryPowerMw += devicePowerMw;
        hasEnsembleBatteryPower = true;
      }
    }
  }
  if (hasEnsembleBatteryPower) {
    const bool dischargePositive =
        config.batterySign != "-1" && config.batterySign != "charge_positive";
    const double batteryKw = batteryPowerMw / 1000000.0;
    meters["battery_discharge_kw"] =
        round((dischargePositive ? batteryKw : -batteryKw) * 1000.0) / 1000.0;
    if (!meters["net_import_kw"].isNull()) {
      const double consumptionKw =
          meters["production_kw"].as<double>() +
          meters["net_import_kw"].as<double>() +
          meters["battery_discharge_kw"].as<double>();
      meters["consumption_kw"] =
          round(max(0.0, consumptionKw) * 1000.0) / 1000.0;
    }
  }

  double ensembleSoc = 0;
  if (numericField(ensemble, "soc", ensembleSoc)) {
    meters["battery_soc"] =
        round(ensembleSoc / 100.0 * 10000.0) / 10000.0;
  }

  serializeJsonPretty(source, prettyProductionJson);
  return true;
}

bool pushAmpeeReading(const BridgeConfig& config, JsonDocument& payload,
                      String& error) {
  payload["apiKey"] = config.apiKey;
  String body;
  serializeJson(payload, body);
  HttpResponse response = performHttpRequest(
      config.pushUrl, "POST", body, "application/json", "", false);
  if (response.status < 200 || response.status >= 300) {
    error = "Ampee push failed (HTTP " + String(response.status) + ").";
    return false;
  }

  JsonDocument displayPayload;
  displayPayload["apiKey"] = "[redacted]";
  displayPayload["siteMeters"] = payload["siteMeters"];
  serializeJsonPretty(displayPayload, lastAmpeePushJson);
  return true;
}

void runBridgePoll() {
  if (setupAccessPointActive || WiFi.status() != WL_CONNECTED) return;

  const unsigned long now = millis();
  if (!bridgePollPending &&
      now - lastBridgePollMs < activeBridgePollIntervalMs) {
    return;
  }
  bridgePollPending = false;
  lastBridgePollMs = now;
  bridgeHasAttempted = true;

  BridgeConfig config;
  if (!loadBridgeConfig(config)) {
    recordBridgeFailure("Could not load configuration from NVS.");
    return;
  }
  long intervalSeconds = config.pollInterval.isEmpty()
                             ? 60
                             : config.pollInterval.toInt();
  if (intervalSeconds < 15 || intervalSeconds > 86400) intervalSeconds = 60;
  activeBridgePollIntervalMs = static_cast<unsigned long>(intervalSeconds) * 1000;

  String issues = envoyConfigurationIssues(config);
  if (!issues.isEmpty()) {
    recordBridgeFailure("Envoy configuration: " + issues);
    return;
  }

  if (config.envoySerial.isEmpty() && !config.tokenCache.isEmpty()) {
    String discoveredSerial;
    String serialError;
    if (readEnvoySerial(config, discoveredSerial, serialError)) {
      config.envoySerial = discoveredSerial;
    } else {
      Serial.print(F("[bridge] "));
      Serial.println(serialError);
    }
  }

  String error;
  String token;
  if (!getEnvoyToken(config, false, token, error)) {
    recordBridgeFailure(error);
    return;
  }

  String productionJson;
  int status = readEnvoyProduction(config, token, productionJson);
  if (status == 401 || status == 403) {
    if (!getEnvoyToken(config, true, token, error)) {
      recordBridgeFailure(error);
      return;
    }
    status = readEnvoyProduction(config, token, productionJson);
  }
  if (status < 200 || status >= 300) {
    error = "Envoy production request failed (HTTP " + String(status) + ").";
  } else {
    JsonDocument ensemble;
    if (hasEnvoyStorage(productionJson)) {
      String ensembleError;
      if (!readEnvoyEnsemble(config, token, ensemble, ensembleError)) {
        Serial.print(F("[bridge] "));
        Serial.print(ensembleError);
        Serial.println(F(" Using production.json battery values when available."));
      }
    }

    JsonDocument payload;
    String prettyProductionJson;
    if (mapEnvoyReading(productionJson, config,
                        ensemble.as<JsonVariantConst>(), payload,
                        prettyProductionJson, error)) {
      lastEnvoyProductionJson = prettyProductionJson;
      lastEnvoyCaptureAt = time(nullptr);
      const String ampeeIssues = ampeeConfigurationIssues(config);
      if (!ampeeIssues.isEmpty()) {
        recordBridgePushSkipped(ampeeIssues);
        return;
      }
      if (pushAmpeeReading(config, payload, error)) {
        lastAmpeePushAt = time(nullptr);
        String metersJson;
        serializeJson(payload["siteMeters"], metersJson);
        Serial.print(F("[bridge] pushed: "));
        Serial.println(metersJson);
        recordBridgeSuccess();
        return;
      }
    }
  }

  recordBridgeFailure(error);
}

String htmlEscape(const String& value) {
  String escaped;
  escaped.reserve(value.length());
  for (size_t i = 0; i < value.length(); ++i) {
    switch (value[i]) {
      case '&':
        escaped += F("&amp;");
        break;
      case '<':
        escaped += F("&lt;");
        break;
      case '>':
        escaped += F("&gt;");
        break;
      case '"':
        escaped += F("&quot;");
        break;
      case '\'':
        escaped += F("&#39;");
        break;
      default:
        escaped += value[i];
    }
  }
  return escaped;
}

String pageStart(const char* title) {
  String page = F("<!doctype html><html lang=\"en\"><head><meta charset=\"utf-8\">"
                  "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
                  "<title>");
  page += htmlEscape(title);
  page += F("</title><style>"
            "body{font:16px system-ui,sans-serif;background:#f3f5f7;color:#18212b;"
            "margin:0;padding:24px}.card{max-width:680px;margin:24px auto;background:#fff;"
            "padding:24px;border-radius:12px;box-shadow:0 2px 12px #0001}"
            "label{display:block;font-weight:600;margin:18px 0 6px}"
            "input,textarea,select{box-sizing:border-box;width:100%;padding:11px;"
            "border:1px solid #aeb8c2;border-radius:6px;font:inherit}"
            "fieldset{border:1px solid #aeb8c2;border-radius:6px;margin:18px 0;padding:12px}"
            ".radio{font-weight:400;margin:8px 0}.radio input[type=radio]{width:auto;"
            "margin-right:8px}.secret-toggle input{width:auto;margin-right:8px}"
            ".save-progress{display:flex;align-items:center;gap:8px;margin-top:12px;"
            "color:#536170}.save-progress[hidden]{display:none}"
            ".spinner{width:16px;height:16px;border:2px solid #c7d0d8;"
            "border-top-color:#1769aa;border-radius:50%;animation:spin .8s linear infinite}"
            "@keyframes spin{to{transform:rotate(360deg)}}button:disabled{opacity:.7;"
            "cursor:wait}"
            ".warning{color:#a33;font-weight:600}.danger{background:#a33}"
            "textarea{min-height:100px}button{margin-top:22px;padding:12px 18px;"
            "background:#1769aa;color:white;border:0;border-radius:6px;font:inherit;"
            "font-weight:600;cursor:pointer}.hint{color:#536170;font-size:.9rem}"
            "</style></head><body><main class=\"card\"><h1>");
  page += htmlEscape(title);
  page += F("</h1>");
  return page;
}

String formatLocalTimestamp(time_t timestamp, const String& timezone) {
  if (timestamp < 1700000000) return "Not recorded";
  if (!applyTimezone(timezone)) return "Invalid timezone";
  struct tm localTime;
  if (localtime_r(&timestamp, &localTime) == nullptr) return "Unavailable";
  char formatted[40];
  if (strftime(formatted, sizeof(formatted), "%Y-%m-%d %H:%M:%S %Z %z",
               &localTime) == 0) {
    return "Unavailable";
  }
  return String(formatted);
}

void handleEnvoyStatus() {
  BridgeConfig config;
  const bool configLoaded = loadBridgeConfig(config);
  const String configurationIssues =
      configLoaded ? bridgeConfigurationIssues(config)
                   : "Could not read settings from NVS";
  const String timezone =
      configLoaded ? config.timezone : kDefaultTimezone;

  String page = pageStart("Envoy production status");
  page += F("<p><a href=\"/\">Settings</a> &middot; "
            "<a href=\"/status\">Refresh</a></p>"
            "<h2>Configuration</h2>");
  if (configurationIssues.isEmpty()) {
    page += F("<p>Required bridge settings are present.</p>");
  } else {
    page += F("<p><strong>Warnings or missing settings:</strong> ");
    page += htmlEscape(configurationIssues);
    page += F("</p>");
  }
  if (time(nullptr) < 1700000000) {
    page += F("<p><strong>Warning:</strong> Device time is not synchronized; "
              "public HTTPS connections may fail.</p>");
  }

  page += F("<h2>Latest bridge result</h2>");
  if (!lastBridgeResult.isEmpty()) {
    page += F("<p>");
    page += htmlEscape(lastBridgeResult);
    page += F("</p>");
  } else {
    page += F("<p>No bridge poll has completed since startup.</p>");
  }
  if (!lastBridgeError.isEmpty()) {
    page += F("<p><strong>Latest error detail:</strong> ");
    page += htmlEscape(lastBridgeError);
    page += F("</p>");
  }
  if (bridgeHasAttempted) {
    page += F("<p><strong>Last attempt:</strong> ");
    page += htmlEscape(formatLocalTimestamp(lastBridgeAttemptAt, timezone));
    page += F("</p>");
  }

  page += F("<h2>Latest Envoy production.json</h2>"
            "<p><strong>Last captured:</strong> ");
  page += htmlEscape(formatLocalTimestamp(lastEnvoyCaptureAt, timezone));
  page += F("</p>");
  if (lastEnvoyProductionJson.isEmpty()) {
    page += F("<p>No valid Envoy production data has been captured since startup.</p>");
  } else {
    page += F("<pre style=\"white-space:pre-wrap;overflow-wrap:anywhere;"
              "background:#f3f5f7;padding:16px;border-radius:6px\">");
    page += htmlEscape(lastEnvoyProductionJson);
    page += F("</pre>");
  }
  page += F("<h2>Ampee push</h2><p><strong>Last successful push:</strong> ");
  page += htmlEscape(formatLocalTimestamp(lastAmpeePushAt, timezone));
  page += F("</p><h3>JSON payload (API key redacted)</h3>");
  if (lastAmpeePushJson.isEmpty()) {
    page += F("<p>No successful Ampee payload has been sent since startup.</p>");
  } else {
    page += F("<pre style=\"white-space:pre-wrap;overflow-wrap:anywhere;"
              "background:#f3f5f7;padding:16px;border-radius:6px\">");
    page += htmlEscape(lastAmpeePushJson);
    page += F("</pre>");
  }
  page += F("</main></body></html>");
  server.send(200, "text/html; charset=utf-8", page);
}

void handleWifiSetup() {
  wifiSettings.begin(kWifiNamespace, true);
  String savedSsid = wifiSettings.getString("ssid", "");
  String savedPassword = wifiSettings.getString("password", "");
  wifiSettings.end();

  String page = pageStart("Ampee Pusher Wi-Fi setup");
  page += F("<p>Connect this device to your Wi-Fi network. The setup access point is "
            "<strong>Ampee-Pusher-Setup</strong>. Previously saved credentials are "
            "pre-filled and remain saved unless a new network connects successfully.</p>"
            "<form method=\"post\" action=\"/wifi\">"
            "<label for=\"ssid\">Wi-Fi network name (SSID)</label>"
            "<input id=\"ssid\" name=\"ssid\" maxlength=\"32\" required autocomplete=\"off\" value=\"");
  page += htmlEscape(savedSsid);
  page += F("\"><label for=\"password\">Wi-Fi password</label>"
            "<input id=\"password\" name=\"password\" type=\"password\" maxlength=\"64\" "
            "autocomplete=\"new-password\" value=\"");
  page += htmlEscape(savedPassword);
  page += F("\"><button type=\"submit\">Save and connect</button>"
            "</form></main></body></html>");
  server.send(200, "text/html; charset=utf-8", page);
}

void handleWifiSave() {
  String ssid = server.arg("ssid");
  String password = server.arg("password");
  ssid.trim();
  if (ssid.isEmpty() || ssid.length() > 32 || password.length() > 64) {
    server.send(400, "text/plain; charset=utf-8", "Invalid Wi-Fi credentials.");
    return;
  }

  pendingWifiSsid = ssid;
  pendingWifiPassword = password;
  wifiConnectRequested = true;
  server.send(200, "text/html; charset=utf-8",
              pageStart("Connecting to Wi-Fi") +
                  F("<p>The device is trying to connect. Previously saved credentials "
                    "will be kept unless the new connection succeeds.</p>"
                    "<p>Reload this page after a few seconds.</p></main></body></html>"));
}

void renderSettingField(String& page, const SettingField& field,
                        const String& emailOverride,
                        const String& timezoneOverride) {
  String value = settings.getString(field.key, "");
  if (strcmp(field.name, "ENLIGHTEN_EMAIL") == 0 &&
      !emailOverride.isEmpty()) {
    value = emailOverride;
  }
  if (strcmp(field.name, "TIMEZONE") == 0) {
    value = timezoneOverride.isEmpty() ? value : timezoneOverride;
    if (value.isEmpty()) value = kDefaultTimezone;
  }
  if (strcmp(field.name, "AMPEE_PUSH_URL") == 0 && value.isEmpty()) {
    value = kDefaultAmpeePushUrl;
  }
  if (strcmp(field.name, "TIMEZONE") == 0) {
    page += F("<label for=\"TIMEZONE\">Time zone *</label>"
              "<select id=\"TIMEZONE\" name=\"TIMEZONE\" required>");
    for (const TimezoneOption& option : timezoneOptions) {
      page += F("<option value=\"");
      page += option.name;
      page += '"';
      if (value == option.name) page += F(" selected");
      page += '>';
      page += option.name;
      page += F("</option>");
    }
    page += F("</select><p class=\"hint\">The selected time zone applies its "
              "daylight-saving rules automatically.</p>");
    return;
  }

  if (strcmp(field.type, "select") == 0) {
    const bool positive = value.isEmpty() || value == "1" ||
                          value == "discharge_positive";
    const bool negative = value == "-1" || value == "charge_positive";
    page += F("<fieldset><legend>Battery sign *</legend>"
              "<label class=\"radio\"><input type=\"radio\" name=\"BATTERY_SIGN\" "
              "value=\"1\" required");
    if (positive) page += F(" checked");
    page += F(">Positive (1, discharge positive)</label>"
              "<label class=\"radio\"><input type=\"radio\" name=\"BATTERY_SIGN\" "
              "value=\"-1\" required");
    if (negative) page += F(" checked");
    page += F(">Negative (-1, charge positive)</label></fieldset>");
    return;
  }

  page += F("<label for=\"");
  page += field.name;
  page += F("\">");
  page += field.label;
  page += F("</label>");

  if (strcmp(field.type, "textarea") == 0) {
    page += F("<textarea id=\"");
    page += field.name;
    page += F("\" name=\"");
    page += field.name;
    page += F("\" autocomplete=\"off\"");
    if (field.secret) {
      page += F(" placeholder=\"");
      page += value.isEmpty() ? "Not set" : "Configured; blank keeps current value";
      page += F("\"></textarea>");
    } else {
      page += '>';
      page += htmlEscape(value);
      page += F("</textarea>");
    }
    return;
  }

  page += F("<input id=\"");
  page += field.name;
  page += F("\" name=\"");
  page += field.name;
  page += F("\" type=\"");
  page += field.type;
  page += F("\"");
  if (field.secret) {
    page += F(" data-secret=\"true\"");
  }
  if (strcmp(field.name, "ENLIGHTEN_EMAIL") == 0 ||
      strcmp(field.name, "ENLIGHTEN_PASSWORD") == 0) {
    page += F(" required");
  }
  if (strcmp(field.name, "ENVOY_TOKEN") == 0) {
    page += F(" readonly aria-readonly=\"true\"");
  }
  if (strcmp(field.name, "POLL_INTERVAL_S") == 0) {
    page += F(" min=\"15\" max=\"86400\" step=\"1\"");
  }
  if (!field.secret) {
    page += F(" value=\"");
    page += htmlEscape(value);
    page += '"';
  } else {
    page += F(" value=\"");
    page += htmlEscape(value);
    page += F("\" autocomplete=\"new-password\"");
    if (strcmp(field.name, "ENVOY_TOKEN") == 0) {
      page += F(" maxlength=\"4096\"");
    }
  }
  page += '>';
  if (strcmp(field.name, "AMPEE_API_KEY") == 0 && value.isEmpty()) {
    page += F("<p id=\"api-key-warning\" class=\"warning\" role=\"alert\">"
              "The Ampee API key is blank. Envoy values will still be collected, "
              "but will not be pushed to Ampee.</p>");
  }
}

void logSavedSettings() {
  settings.begin(kPreferencesNamespace, true);
  Serial.println(F("Saved parameters (including secrets):"));
  for (const SettingField& field : fields) {
    String value = settings.getString(field.key, "");
    Serial.print(field.name);
    Serial.print('=');
    Serial.println(value.isEmpty() ? "(not set)" : value);
  }
  settings.end();
  Serial.println(F("End saved parameters."));
}

void handleSettingsPage(const String& error = "",
                        const String& emailOverride = "",
                        int statusCode = 200,
                        const String& timezoneOverride = "") {
  String page = pageStart("Ampee Pusher settings");
  page += F("<p class=\"hint\">All fields are stored on the device. Secret values are "
            "masked. Blank optional fields are saved as empty. A blank poll interval uses 60 "
            "seconds; entered values must be at least 15 seconds. Enlighten email and "
            "password are required. The Envoy token can be minted and cached automatically; "
            "the serial is auto-detected if blank. The single Envoy token value is read-only "
            "and updated automatically. "
            "The Ampee API key is optional; without it, data is collected but not pushed. "
            "A blank Ampee push URL uses the default endpoint. An asterisk marks fields "
            "needed for the corresponding Envoy or Ampee operation. "
            "The token cache may be refreshed automatically. This page is not "
            "password-protected, so use it only on a trusted network. Revealing secrets "
            "makes them visible on screen. TIMEZONE defaults to America/Denver and "
            "automatically follows the selected zone's daylight-saving rules.</p>");
  if (!error.isEmpty()) {
    page += F("<p class=\"warning\" role=\"alert\">");
    page += htmlEscape(error);
    page += F("</p>");
  }
  page += F("<label class=\"secret-toggle\"><input id=\"show-secret-values\" type=\"checkbox\">"
            "Show secret values</label>"
            "<form id=\"settings-form\" method=\"post\" action=\"/settings\">");
  settings.begin(kPreferencesNamespace, true);
  for (const SettingField& field : fields) {
    renderSettingField(page, field, emailOverride, timezoneOverride);
  }
  settings.end();
  page += F("<button id=\"save-settings-button\" type=\"submit\">Save settings</button>"
            "<p id=\"save-progress\" class=\"save-progress\" role=\"status\" "
            "aria-live=\"polite\" hidden><span class=\"spinner\" aria-hidden=\"true\">"
            "</span>Validating Enlighten login and saving settings...</p></form>"
            "<p>Reset restores bridge defaults and clears bridge credentials. "
            "Saved Wi-Fi credentials are not changed.</p>"
            "<form method=\"post\" action=\"/settings/reset\" "
            "onsubmit=\"return confirm('Reset all bridge settings to defaults? "
            "Wi-Fi credentials will be kept.');\">"
            "<button class=\"danger\" type=\"submit\">Reset bridge settings</button></form>"
            "<p><a href=\"/status\">View Envoy status</a></p>"
            "<script>const apiKeyField=document.getElementById('AMPEE_API_KEY');"
            "const apiKeyWarning=document.getElementById('api-key-warning');"
            "apiKeyField.addEventListener('input',()=>{"
            "if(apiKeyWarning)apiKeyWarning.hidden=apiKeyField.value.trim().length!==0;});"
            "const revealSecrets=document.getElementById('show-secret-values');"
            "revealSecrets.addEventListener('change',()=>{"
            "document.querySelectorAll('input[data-secret=\"true\"]').forEach(input=>{"
            "input.type=revealSecrets.checked?'text':'password';});});"
            "const settingsForm=document.getElementById('settings-form');"
            "const saveButton=document.getElementById('save-settings-button');"
            "const saveProgress=document.getElementById('save-progress');"
            "settingsForm.addEventListener('submit',()=>{saveButton.disabled=true;"
            "saveButton.textContent='Saving...';saveProgress.hidden=false;});</script>"
            "</main></body></html>");
  server.send(statusCode, "text/html; charset=utf-8", page);
}

void handleSettingsSave() {
  String enlightenEmail = server.arg("ENLIGHTEN_EMAIL");
  enlightenEmail.trim();
  String enlightenPassword = server.arg("ENLIGHTEN_PASSWORD");
  String interval = server.arg("POLL_INTERVAL_S");
  String timezone = server.arg("TIMEZONE");
  String sign = server.arg("BATTERY_SIGN");
  char* end = nullptr;
  long intervalValue = 0;
  const bool invalidInterval =
      !interval.isEmpty() &&
      ((intervalValue = strtol(interval.c_str(), &end, 10)) < 15 ||
       intervalValue > 86400 || end == interval.c_str() || *end != '\0');
  const bool invalidTimezone = findTimezoneOption(timezone) == nullptr;
  if (enlightenEmail.isEmpty() || enlightenPassword.isEmpty() ||
      invalidInterval || invalidTimezone ||
      (sign != "1" && sign != "-1")) {
    server.send(400, "text/plain; charset=utf-8",
                "Enlighten email and password are required. Poll interval must be blank or 15-86400 seconds; select a supported time zone and a positive or negative battery sign.");
    return;
  }

  String sessionId;
  String loginError;
  if (!loginToEnlighten(enlightenEmail, enlightenPassword, sessionId,
                        loginError)) {
    handleSettingsPage(loginError, enlightenEmail, 400, timezone);
    return;
  }

  settings.begin(kPreferencesNamespace, false);
  for (const SettingField& field : fields) {
    if (strcmp(field.name, "ENVOY_TOKEN") == 0) continue;
    String value = server.arg(field.name);
    if (strcmp(field.name, "ENLIGHTEN_EMAIL") == 0) {
      value = enlightenEmail;
    }
    settings.putString(field.key, value);
  }
  settings.end();

  bridgePollPending = true;
  logSavedSettings();
  server.sendHeader("Location", "/status", true);
  server.send(303, "text/plain; charset=utf-8", "Settings saved.");
}

void handleSettingsReset() {
  if (!settings.begin(kPreferencesNamespace, false)) {
    server.send(500, "text/plain; charset=utf-8",
                "Could not open settings storage; nothing was reset.");
    return;
  }

  bool resetSucceeded = true;
  for (const SettingField& field : fields) {
    String value;
    if (strcmp(field.name, "POLL_INTERVAL_S") == 0) {
      value = "60";
    } else if (strcmp(field.name, "TIMEZONE") == 0) {
      value = kDefaultTimezone;
    } else if (strcmp(field.name, "BATTERY_SIGN") == 0) {
      value = "1";
    } else if (strcmp(field.name, "AMPEE_PUSH_URL") == 0) {
      value = kDefaultAmpeePushUrl;
    }

    const size_t written = settings.putString(field.key, value);
    if ((!value.isEmpty() && written != value.length()) ||
        (value.isEmpty() && !settings.isKey(field.key))) {
      resetSucceeded = false;
    }
  }
  if (settings.isKey("envoy_token") && !settings.remove("envoy_token")) {
    resetSucceeded = false;
  }
  if (settings.isKey("timezone_offset") &&
      !settings.remove("timezone_offset")) {
    resetSucceeded = false;
  }
  settings.end();

  if (!resetSucceeded) {
    server.send(500, "text/plain; charset=utf-8",
                "One or more bridge settings could not be reset.");
    return;
  }

  bridgePollPending = true;
  activeBridgePollIntervalMs = kDefaultPollIntervalMs;
  lastEnvoyProductionJson = "";
  lastAmpeePushJson = "";
  lastEnvoyCaptureAt = 0;
  lastAmpeePushAt = 0;
  lastBridgeAttemptAt = 0;
  lastBridgeError = "";
  lastBridgeResult = "";
  bridgeHasAttempted = false;
  consecutiveBridgeFailures = 0;
  logSavedSettings();

  String page = pageStart("Bridge settings reset");
  page += F("<p>Bridge settings were restored to their defaults. Wi-Fi credentials "
            "were not changed.</p><p><a href=\"/\">Return to settings</a></p>"
            "</main></body></html>");
  server.send(200, "text/html; charset=utf-8", page);
}

void handleNotFound() {
  if (setupAccessPointActive) {
    handleWifiSetup();
    return;
  }
  server.send(404, "text/plain; charset=utf-8", "Not found.");
}

void configureRoutes() {
  server.on("/", HTTP_GET, []() {
    if (setupAccessPointActive) {
      handleWifiSetup();
    } else {
      handleSettingsPage();
    }
  });
  server.on("/wifi", HTTP_POST, handleWifiSave);
  server.on("/settings", HTTP_POST, handleSettingsSave);
  server.on("/settings/reset", HTTP_POST, handleSettingsReset);
  server.on("/status", HTTP_GET, handleEnvoyStatus);
  server.on("/generate_204", HTTP_GET, handleNotFound);
  server.on("/hotspot-detect.html", HTTP_GET, handleNotFound);
  server.onNotFound(handleNotFound);
}

bool connectToWifi(const String& ssid, const String& password) {
  WiFi.begin(ssid.c_str(), password.c_str());
  const unsigned long startedAt = millis();
  Serial.print ("Connecting to WiFi ");
  while (WiFi.status() != WL_CONNECTED &&
         millis() - startedAt < kWifiTimeoutMs) {
    Serial.print (".");
    delay(250);
  }
  Serial.println();
  return WiFi.status() == WL_CONNECTED;
}

void startSetupAccessPoint() {
  WiFi.mode(WIFI_AP_STA);
  if (!WiFi.softAP(kSetupSsid)) {
    Serial.println("Failed to start Wi-Fi setup access point.");
    setupAccessPointActive = false;
    digitalWrite(kPortalStatusPin, HIGH);
    return;
  }
  dnsServer.start(53, "*", WiFi.softAPIP());
  setupAccessPointActive = true;
  digitalWrite(kPortalStatusPin, LOW);
  Serial.print("Wi-Fi setup portal: http://");
  Serial.println(WiFi.softAPIP());
}

void checkWifiSetupButton() {
  const unsigned long now = millis();
  if (now - lastGpio9CheckMs < kGpio9PollIntervalMs) return;
  lastGpio9CheckMs = now;

  if (digitalRead(9) != LOW) {
    gpio9LowHandled = false;
    return;
  }
  if (gpio9LowHandled) return;

  gpio9LowHandled = true;
  if (!setupAccessPointActive) {
    Serial.println("GPIO 9 is LOW; starting Wi-Fi reconfiguration portal.");
    startSetupAccessPoint();
  }
}

void onWifiConnected() {
  setupAccessPointActive = false;
  digitalWrite(kPortalStatusPin, HIGH);
  dnsServer.stop();
  WiFi.softAPdisconnect(true);
  WiFi.mode(WIFI_STA);
  bridgePollPending = true;
  Serial.print("Wi-Fi configured. Device IP: ");
  Serial.println(WiFi.localIP());
  Serial.print("Settings URL: http://");
  Serial.println(WiFi.localIP());
  if (time(nullptr) < 1700000000) {
    configTime(0, 0, "pool.ntp.org", "time.nist.gov");
    const unsigned long timeStartedAt = millis();
    while (time(nullptr) < 1700000000 &&
           millis() - timeStartedAt < 10000) {
      delay(250);
    }
    if (time(nullptr) < 1700000000) {
      Serial.println(F("Warning: NTP time sync failed; public HTTPS requests may fail."));
    }
  }
  if (!mdnsStarted && MDNS.begin(kMdnsName)) {
    mdnsStarted = true;
    if (MDNS.addService("http", "tcp", 80)) {
      Serial.println("HTTP service registered with mDNS.");
    } else {
      Serial.println("Failed to register HTTP service with mDNS.");
    }
    Serial.println("Also available at http://ampee-pusher.local");
  } else if (!mdnsStarted) {
    Serial.println("Failed to start mDNS.");
  }
}

void loadStoredWifi() {
  wifiSettings.begin(kWifiNamespace, true);
  String ssid = wifiSettings.getString("ssid", "");
  String password = wifiSettings.getString("password", "");
  wifiSettings.end();

  WiFi.mode(WIFI_STA);
  if (!ssid.isEmpty() && connectToWifi(ssid, password)) {
    onWifiConnected();
  } else {
    startSetupAccessPoint();
  }
}

void processWifiConnectRequest() {
  if (!wifiConnectRequested) return;
  wifiConnectRequested = false;

  if (connectToWifi(pendingWifiSsid, pendingWifiPassword)) {
    wifiSettings.begin(kWifiNamespace, false);
    wifiSettings.putString("ssid", pendingWifiSsid);
    wifiSettings.putString("password", pendingWifiPassword);
    wifiSettings.end();
    pendingWifiSsid = "";
    pendingWifiPassword = "";
    onWifiConnected();
    Serial.printf("Wi-Fi connection success; the IP address is: %s\r\n",WiFi.localIP().toString().c_str());
  } else {
    pendingWifiSsid = "";
    pendingWifiPassword = "";
    WiFi.mode(WIFI_AP_STA);
    Serial.println("Wi-Fi connection failed; setup portal remains available.");
  }
}

}  // namespace

void setup() {
  Serial.begin(115200);
  pinMode(kPortalStatusPin, OUTPUT);
  digitalWrite(kPortalStatusPin, HIGH);
  initializePreferences(settings, kPreferencesNamespace);
  initializePreferences(wifiSettings, kWifiNamespace);
  migrateLegacyEnvoyToken();
  configureRoutes();
  pinMode(9, INPUT_PULLUP);
  delay(10);
  if (digitalRead(9) == LOW) {
    gpio9LowHandled = true;
    Serial.println("GPIO 9 is LOW; starting Wi-Fi reconfiguration portal.");
    startSetupAccessPoint();
  } else {
    loadStoredWifi();
  }
  server.begin();
  lastGpio9CheckMs = millis();
  logSavedSettings();
}

void loop() {
  checkWifiSetupButton();
  if (setupAccessPointActive) {
    dnsServer.processNextRequest();
  }
  server.handleClient();
  processWifiConnectRequest();
  runBridgePoll();
  delay(2);
}