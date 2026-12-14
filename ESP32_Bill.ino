#include <Arduino.h>
#include <DHT.h>
#include <math.h>
#include <WiFi.h>
#include <WebServer.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <time.h>

// ==========================================
// PIN CONFIGURATION
// ==========================================

#define DHT_PIN 4
#define DHT_TYPE DHT11
#define LDR_PIN 32
#define ZMPT_PIN 35
#define RELAY_PIN 26

DHT dht(DHT_PIN, DHT_TYPE);

// ==========================================
// RELAY CONFIGURATION
// ==========================================

#define RELAY_ON LOW
#define RELAY_OFF HIGH

// ==========================================
// LDR CONFIGURATION
// ==========================================

#define DARK_THRESHOLD 768
#define BRIGHT_THRESHOLD 774

bool isDark = false;
bool ldrInitialized = false;

// ==========================================
// PHONE HOTSPOT CONFIGURATION
// ==========================================

const char* ssid = "Redmi";
const char* password = "12345678900";

// ==========================================
// FIREBASE CONFIGURATION
// Anonymous Authentication + Realtime Database REST API
// ==========================================

#define FIREBASE_API_KEY "AIzaSyCtj2ZQsv0u-3gfmkJ6ewuQSzVDPeZWp7E"

#define FIREBASE_DATABASE_URL \
  "https://smart-lab-monitoring-13ee2-default-rtdb.asia-southeast1.firebasedatabase.app"

String firebaseIdToken = "";
String firebaseRefreshToken = "";

unsigned long firebaseTokenExpiry = 0;
unsigned long lastFirebaseUpload = 0;
unsigned long lastFirebaseAuthAttempt = 0;
unsigned long lastHistoryUpload = 0;

const unsigned long HISTORY_UPLOAD_INTERVAL = 10000; // 10 seconds
bool ntpTimeReady = false;

const unsigned long FIREBASE_UPLOAD_INTERVAL = 5000;
const unsigned long FIREBASE_AUTH_RETRY_INTERVAL = 15000;

bool firebaseAuthenticated = false;

// ==========================================
// WIFI AND WEB SERVER
// ==========================================

WebServer server(80);

unsigned long lastWiFiAttempt = 0;
unsigned long lastIPPrint = 0;

bool webServerStarted = false;

// ==========================================
// WEBPAGE SENSOR DATA
// ==========================================

float webTemperature = NAN;
float webHumidity = NAN;

int webLightValue = 0;
int webZmptRaw = 0;

float webZmptRMS = 0;

bool webIsDark = false;
bool webBulbOn = false;

// ==========================================
// ESTIMATED BULB ENERGY (3 W Polycab, Rs 10/kWh)
// This is an estimate based on relay ON-time, not metered energy.
// ==========================================
const float BULB_POWER_W = 3.0f;
const float ELECTRICITY_RATE = 10.0f; // INR per kWh
uint64_t bulbTodaySeconds = 0;
uint64_t bulbMonthSeconds = 0;
String energyDayKey = "";
String energyMonthKey = "";
unsigned long energyLastTick = 0;
unsigned long lastEnergySave = 0;
const unsigned long ENERGY_SAVE_INTERVAL = 15000;
bool energyLoaded = false;

// Bulb control mode: AUTO follows the LDR; MANUAL modes override it.
enum BulbMode { AUTO_MODE, MANUAL_ON_MODE, MANUAL_OFF_MODE };
BulbMode bulbMode = AUTO_MODE;

// ==========================================
// FUNCTION DECLARATIONS
// ==========================================

void handleRoot();
void handleData();
void handleHistory();
void handleControl();
void connectWiFi();

bool firebaseSignIn();
bool firebaseRefreshTokenRequest();
bool ensureFirebaseAuth();
bool uploadFirebaseData();
bool uploadSensorHistory();
void syncTimeWithNTP();
void updateBulbEnergy();
bool loadBulbEnergy();
bool saveBulbEnergy();
String currentDayKey();
String currentMonthKey();

String getFirebaseJsonValue(const String& json, const String& key);

// ==========================================
// FIREBASE JSON VALUE HELPER
// Extracts a quoted string value from Firebase response JSON.
// ==========================================

String getFirebaseJsonValue(const String& json, const String& key) {

  // Find the key first. This handles JSON with or without spaces after ':'.
  String searchKey = "\"" + key + "\"";
  int start = json.indexOf(searchKey);

  if (start < 0) {
    return "";
  }

  start = json.indexOf(':', start + searchKey.length());

  if (start < 0) {
    return "";
  }

  start++;

  // Skip JSON whitespace after the colon.
  while (start < json.length() &&
         (json[start] == ' ' || json[start] == '\t' ||
          json[start] == '\r' || json[start] == '\n')) {
    start++;
  }

  // Token values are strings. Refuse unexpected value types.
  if (start >= json.length() || json[start] != '\"') {
    return "";
  }

  start++;
  int end = json.indexOf('\"', start);

  if (end < 0) {
    return "";
  }

  return json.substring(start, end);
}
// ==========================================
// FIREBASE ANONYMOUS SIGN-IN
// ==========================================

bool firebaseSignIn() {

  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("[FIREBASE] WiFi not connected. Cannot sign in.");
    return false;
  }

  Serial.println();
  Serial.println("[FIREBASE] Signing in anonymously...");

  WiFiClientSecure client;
  client.setInsecure();  // Testing convenience; see security note below.

  HTTPClient http;
  http.setTimeout(7000);

  String url =
    "https://identitytoolkit.googleapis.com/v1/accounts:signUp?key="
    FIREBASE_API_KEY;

  if (!http.begin(client, url)) {
    Serial.println("[FIREBASE] Could not start HTTPS connection.");
    return false;
  }

  http.addHeader("Content-Type", "application/json");

  String requestBody = "{\"returnSecureToken\":true}";

  int httpCode = http.POST(requestBody);
  String response = http.getString();

  http.end();

  if (httpCode != 200) {
    Serial.print("[FIREBASE] Anonymous sign-in failed. HTTP: ");
    Serial.println(httpCode);
    Serial.println(response);
    firebaseAuthenticated = false;
    return false;
  }

  firebaseIdToken = getFirebaseJsonValue(response, "idToken");
  firebaseRefreshToken = getFirebaseJsonValue(response, "refreshToken");

  String expiresInText = getFirebaseJsonValue(response, "expiresIn");
  unsigned long expiresInSeconds = expiresInText.toInt();

  if (firebaseIdToken.length() == 0 ||
      firebaseRefreshToken.length() == 0 ||
      expiresInSeconds == 0) {

    Serial.println("[FIREBASE] Could not read authentication tokens.");
    Serial.println(response);
    firebaseAuthenticated = false;
    return false;
  }

  firebaseTokenExpiry = millis() + (expiresInSeconds * 1000UL);
  firebaseAuthenticated = true;

  Serial.println("[FIREBASE] Anonymous authentication successful.");
  return true;
}

// ==========================================
// REFRESH FIREBASE ID TOKEN
// ==========================================

bool firebaseRefreshTokenRequest() {

  if (WiFi.status() != WL_CONNECTED ||
      firebaseRefreshToken.length() == 0) {
    return false;
  }

  Serial.println("[FIREBASE] Refreshing authentication token...");

  WiFiClientSecure client;
  client.setInsecure();

  HTTPClient http;
  http.setTimeout(7000);

  String url =
    "https://securetoken.googleapis.com/v1/token?key="
    FIREBASE_API_KEY;

  if (!http.begin(client, url)) {
    Serial.println("[FIREBASE] Could not start token refresh connection.");
    return false;
  }

  http.addHeader("Content-Type", "application/x-www-form-urlencoded");

  String requestBody =
    "grant_type=refresh_token&refresh_token=" + firebaseRefreshToken;

  int httpCode = http.POST(requestBody);
  String response = http.getString();

  http.end();

  if (httpCode != 200) {
    Serial.print("[FIREBASE] Token refresh failed. HTTP: ");
    Serial.println(httpCode);
    Serial.println(response);
    return false;
  }

  String newIdToken = getFirebaseJsonValue(response, "id_token");
  String newRefreshToken = getFirebaseJsonValue(response, "refresh_token");
  String expiresInText = getFirebaseJsonValue(response, "expires_in");

  unsigned long expiresInSeconds = expiresInText.toInt();

  if (newIdToken.length() == 0 ||
      newRefreshToken.length() == 0 ||
      expiresInSeconds == 0) {

    Serial.println("[FIREBASE] Invalid token refresh response.");
    return false;
  }

  firebaseIdToken = newIdToken;
  firebaseRefreshToken = newRefreshToken;
  firebaseTokenExpiry = millis() + (expiresInSeconds * 1000UL);
  firebaseAuthenticated = true;

  Serial.println("[FIREBASE] Token refreshed successfully.");
  return true;
}

// ==========================================
// CHECK / RESTORE FIREBASE AUTHENTICATION
// ==========================================

bool ensureFirebaseAuth() {

  if (WiFi.status() != WL_CONNECTED) {
    return false;
  }

  if (!firebaseAuthenticated || firebaseIdToken.length() == 0) {
    return firebaseSignIn();
  }

  // Refresh 5 minutes before the token expires.
  if ((long)(firebaseTokenExpiry - millis()) < 300000L) {

    if (firebaseRefreshTokenRequest()) {
      return true;
    }

    Serial.println("[FIREBASE] Refresh failed. Trying anonymous sign-in.");
    firebaseAuthenticated = false;
    firebaseIdToken = "";
    firebaseRefreshToken = "";

    return firebaseSignIn();
  }

  return true;
}

// ==========================================
// UPLOAD SENSOR DATA TO FIREBASE
// Database path: /SmartLab
// ==========================================

bool uploadFirebaseData() {

  if (WiFi.status() != WL_CONNECTED) {
    return false;
  }

  if (!ensureFirebaseAuth()) {
    Serial.println("[FIREBASE] Authentication unavailable. Upload skipped.");
    return false;
  }

  WiFiClientSecure client;
  client.setInsecure();

  HTTPClient http;
  http.setTimeout(7000);

  String url = String(FIREBASE_DATABASE_URL) +
               "/SmartLab.json?auth=" + firebaseIdToken;

  if (!http.begin(client, url)) {
    Serial.println("[FIREBASE] Could not start database connection.");
    return false;
  }

  http.addHeader("Content-Type", "application/json");

  String payload = "{";

  payload += "\"temperature\":";
  payload += isnan(webTemperature) ? "null" : String(webTemperature, 1);
  payload += ",";

  payload += "\"humidity\":";
  payload += isnan(webHumidity) ? "null" : String(webHumidity, 1);
  payload += ",";

  payload += "\"lightValue\":";
  payload += String(webLightValue);
  payload += ",";

  payload += "\"environment\":\"";
  payload += webIsDark ? "DARK" : "BRIGHT";
  payload += "\",";

  payload += "\"bulbStatus\":\"";
  payload += webBulbOn ? "ON" : "OFF";
  payload += "\",";

  payload += "\"bulbMode\":\"";
  if (bulbMode == AUTO_MODE) {
    payload += "AUTO";
  } else if (bulbMode == MANUAL_ON_MODE) {
    payload += "MANUAL ON";
  } else {
    payload += "MANUAL OFF";
  }
  payload += "\",";

  payload += "\"zmptRaw\":";
  payload += String(webZmptRaw);
  payload += ",";

  payload += "\"zmptRMS\":";
  payload += String(webZmptRMS, 2);
  payload += ",";

  // This is ESP32 uptime in milliseconds, not calendar time.
  payload += "\"timestampMs\":";
  payload += String(millis());

  payload += "}";

  int httpCode = http.PUT(payload);
  String response = http.getString();

  http.end();

  if (httpCode == 200) {
    Serial.println("[FIREBASE] Sensor data uploaded successfully.");
    Serial.println("[FIREBASE] Database path: /SmartLab");
    return true;
  }

  Serial.print("[FIREBASE] Upload failed. HTTP: ");
  Serial.println(httpCode);

  if (httpCode > 0) {
    Serial.println(response);
  }

  if (httpCode == 401 || httpCode == 403) {
    firebaseAuthenticated = false;
  }

  return false;
}

// ==========================================
// NTP TIME SYNCHRONIZATION (INDIA)
// ==========================================

void syncTimeWithNTP() {
  // India Standard Time: UTC +5:30 (no daylight saving time)
  configTime(19800, 0, "pool.ntp.org", "time.nist.gov", "time.google.com");

  Serial.println("[TIME] Waiting for NTP synchronization...");
  struct tm timeInfo;
  int attempts = 0;

  while (!getLocalTime(&timeInfo, 1000) && attempts < 10) {
    Serial.print(".");
    attempts++;
  }

  if (attempts < 10) {
    ntpTimeReady = true;
    Serial.println();
    Serial.println("[TIME] NTP time synchronized.");
    Serial.print("[TIME] India time: ");
    Serial.println(&timeInfo, "%d-%m-%Y %H:%M:%S");
  } else {
    ntpTimeReady = false;
    Serial.println();
    Serial.println("[TIME] NTP synchronization failed; will retry later.");
  }
}

// ==========================================
// UPLOAD HISTORICAL SENSOR DATA
// Firebase path: /SensorHistory
// Uses POST to create a unique record each time.
// ==========================================

bool uploadSensorHistory() {
  if (WiFi.status() != WL_CONNECTED) return false;

  if (!ensureFirebaseAuth()) {
    Serial.println("[HISTORY] Firebase authentication unavailable.");
    return false;
  }

  time_t now = time(nullptr);
  if (now < 1700000000) {
    Serial.println("[HISTORY] Valid system time not available yet.");
    return false;
  }

  WiFiClientSecure client;
  client.setInsecure();

  HTTPClient http;
  http.setTimeout(7000);

  String url = String(FIREBASE_DATABASE_URL) +
               "/SensorHistory.json?auth=" + firebaseIdToken;

  if (!http.begin(client, url)) {
    Serial.println("[HISTORY] Could not start database connection.");
    return false;
  }

  http.addHeader("Content-Type", "application/json");

  String payload = "{";
  payload += "\"temperature\":";
  payload += isnan(webTemperature) ? "null" : String(webTemperature, 1);
  payload += ",";
  payload += "\"humidity\":";
  payload += isnan(webHumidity) ? "null" : String(webHumidity, 1);
  payload += ",";
  payload += "\"lightValue\":" + String(webLightValue) + ",";
  payload += "\"zmptRMS\":" + String(webZmptRMS, 2) + ",";
  payload += "\"zmptRaw\":" + String(webZmptRaw) + ",";
  payload += "\"bulbStatus\":\"" + String(webBulbOn ? "ON" : "OFF") + "\",";
  payload += "\"environment\":\"" + String(webIsDark ? "DARK" : "BRIGHT") + "\",";
  payload += "\"timestamp\":" + String((long)now);
  payload += "}";

  int httpCode = http.POST(payload);
  String response = http.getString();
  http.end();

  if (httpCode == 200) {
    Serial.println("[HISTORY] Historical record saved successfully.");
    Serial.println("[HISTORY] Database path: /SensorHistory");
    Serial.print("[HISTORY] Timestamp (Unix): ");
    Serial.println((long)now);
    return true;
  }

  Serial.print("[HISTORY] Upload failed. HTTP: ");
  Serial.println(httpCode);
  if (httpCode > 0) Serial.println(response);

  if (httpCode == 401 || httpCode == 403) {
    firebaseAuthenticated = false;
  }
  return false;
}

// ==========================================
// BULB ENERGY ACCOUNTING AND FIREBASE STORAGE
// ==========================================
String currentDayKey() {
  struct tm t;
  if (!getLocalTime(&t, 10)) return "";
  char b[11];
  strftime(b, sizeof(b), "%Y-%m-%d", &t);
  return String(b);
}

String currentMonthKey() {
  struct tm t;
  if (!getLocalTime(&t, 10)) return "";
  char b[8];
  strftime(b, sizeof(b), "%Y-%m", &t);
  return String(b);
}

void updateBulbEnergy() {
  unsigned long nowMs = millis();
  if (energyLastTick == 0) {
    energyLastTick = nowMs;
    return;
  }
  unsigned long elapsedMs = nowMs - energyLastTick;
  energyLastTick = nowMs;

  String day = currentDayKey();
  String month = currentMonthKey();
  if (day.length() && energyDayKey.length() && day != energyDayKey) {
    bulbTodaySeconds = 0;
    energyDayKey = day;
  } else if (day.length() && !energyDayKey.length()) energyDayKey = day;
  if (month.length() && energyMonthKey.length() && month != energyMonthKey) {
    bulbMonthSeconds = 0;
    energyMonthKey = month;
  } else if (month.length() && !energyMonthKey.length()) energyMonthKey = month;

  // Add elapsed time only while the relay command is ON.
  if (webBulbOn) {
    uint64_t addMs = elapsedMs;
    // Round accumulated milliseconds down to whole seconds without losing fractions.
    static uint32_t fractionalMs = 0;
    fractionalMs += (uint32_t)addMs;
    uint64_t addSeconds = fractionalMs / 1000;
    fractionalMs %= 1000;
    bulbTodaySeconds += addSeconds;
    bulbMonthSeconds += addSeconds;
  }
}

bool loadBulbEnergy() {
  if (WiFi.status() != WL_CONNECTED || !ensureFirebaseAuth()) return false;
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.setTimeout(7000);
  String url = String(FIREBASE_DATABASE_URL) + "/BulbEnergy.json?auth=" + firebaseIdToken;
  if (!http.begin(client, url)) return false;
  int code = http.GET();
  String body = http.getString();
  http.end();
  if (code == 200 && body.length() && body != "null") {
    String savedDay = getFirebaseJsonValue(body, "dayKey");
    String savedMonth = getFirebaseJsonValue(body, "monthKey");
    // Numeric values are parsed from the JSON text.
    auto readNumber = [&body](const char* key) -> uint64_t {
      String k = String("\"") + key + "\"";
      int i = body.indexOf(k);
      if (i < 0) return 0;
      i = body.indexOf(':', i + k.length());
      if (i < 0) return 0;
      i++;
      while (i < (int)body.length() && body[i] == ' ') i++;
      int j = i;
      while (j < (int)body.length() && isDigit(body[j])) j++;
      return strtoull(body.substring(i, j).c_str(), nullptr, 10);
    };
    String today = currentDayKey();
    String month = currentMonthKey();
    uint64_t savedToday = readNumber("todaySeconds");
    uint64_t savedMonthly = readNumber("monthSeconds");
    energyDayKey = today.length() ? today : savedDay;
    energyMonthKey = month.length() ? month : savedMonth;
    bulbTodaySeconds = (today.length() && savedDay == today) ? savedToday : 0;
    bulbMonthSeconds = (month.length() && savedMonth == month) ? savedMonthly : 0;
  }
  energyLoaded = (code == 200);
  Serial.println(energyLoaded ? "[ENERGY] Saved bulb counters restored." : "[ENERGY] No previous counters; starting at zero.");
  return code == 200;
}

bool saveBulbEnergy() {
  if (WiFi.status() != WL_CONNECTED || !ensureFirebaseAuth()) return false;
  String day = currentDayKey();
  String month = currentMonthKey();
  if (!day.length() || !month.length()) return false;
  energyDayKey = day;
  energyMonthKey = month;
  float todayKwh = (float)bulbTodaySeconds * BULB_POWER_W / 3600000.0f;
  float monthKwh = (float)bulbMonthSeconds * BULB_POWER_W / 3600000.0f;
  float todayCost = todayKwh * ELECTRICITY_RATE;
  float monthCost = monthKwh * ELECTRICITY_RATE;

  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.setTimeout(7000);
  String url = String(FIREBASE_DATABASE_URL) + "/BulbEnergy.json?auth=" + firebaseIdToken;
  if (!http.begin(client, url)) return false;
  http.addHeader("Content-Type", "application/json");
  String payload = "{";
  payload += "\"appliance\":\"Polycab LED Bulb\",";
  payload += "\"powerW\":3,";
  payload += "\"tariffPerKWh\":10,";
  payload += "\"dayKey\":\"" + day + "\",";
  payload += "\"monthKey\":\"" + month + "\",";
  payload += "\"bulbStatus\":\"" + String(webBulbOn ? "ON" : "OFF") + "\",";
  payload += "\"todaySeconds\":" + String((unsigned long long)bulbTodaySeconds) + ",";
  payload += "\"monthSeconds\":" + String((unsigned long long)bulbMonthSeconds) + ",";
  payload += "\"todayKWh\":" + String(todayKwh, 6) + ",";
  payload += "\"monthKWh\":" + String(monthKwh, 6) + ",";
  payload += "\"todayCostINR\":" + String(todayCost, 4) + ",";
  payload += "\"monthCostINR\":" + String(monthCost, 4) + ",";
  payload += "\"timestamp\":" + String((long)time(nullptr));
  payload += "}";
  int code = http.PUT(payload);
  String response = http.getString();
  http.end();
  if (code == 200) {
    Serial.println("[ENERGY] Bulb energy and bill saved to /BulbEnergy.");
    return true;
  }
  Serial.printf("[ENERGY] Firebase save failed: HTTP %d\n", code);
  if (code == 401 || code == 403) firebaseAuthenticated = false;
  return false;
}

// ==========================================
// CONNECT TO PHONE HOTSPOT
// ==========================================

void connectWiFi() {

  if (WiFi.status() == WL_CONNECTED) {
    return;
  }

  Serial.println();
  Serial.println("Connecting to phone hotspot...");

  WiFi.mode(WIFI_STA);
  WiFi.begin(ssid, password);

  int attempts = 0;

  while (WiFi.status() != WL_CONNECTED && attempts < 30) {
    delay(500);
    Serial.print(".");
    attempts++;
  }

  if (WiFi.status() == WL_CONNECTED) {

    Serial.println();
    Serial.println("WiFi connected!");

    Serial.print("Connected WiFi: ");
    Serial.println(WiFi.SSID());

    Serial.print("ESP32 IP Address: ");
    Serial.println(WiFi.localIP());

    if (!webServerStarted) {
      server.on("/", handleRoot);
      server.on("/data", handleData);
      server.on("/history", handleHistory);
      server.on("/control", handleControl);
      server.begin();

      webServerStarted = true;

      Serial.println("Web server started!");
    }

    // Authenticate and synchronize time after WiFi connects.
    firebaseAuthenticated = false;
    firebaseSignIn();
    syncTimeWithNTP();
    if (ntpTimeReady) loadBulbEnergy();

  } else {

    Serial.println();
    Serial.println("WiFi connection FAILED!");
    Serial.println("Check hotspot name and password.");
  }

  lastWiFiAttempt = millis();
}

// ==========================================
// SETUP
// ==========================================

void setup() {

  Serial.begin(115200);

  pinMode(LDR_PIN, INPUT);

  // Initialize relay in OFF state.
  digitalWrite(RELAY_PIN, RELAY_OFF);
  pinMode(RELAY_PIN, OUTPUT);

  analogReadResolution(12);

  analogSetPinAttenuation(LDR_PIN, ADC_11db);
  analogSetPinAttenuation(ZMPT_PIN, ADC_11db);

  dht.begin();

  Serial.println();
  Serial.println("SMART LAB MONITORING SYSTEM");
  Serial.println("================================");

  connectWiFi();
  energyLastTick = millis();

  delay(1000);

  Serial.println("All sensors initialized!");
  Serial.println("Relay 1 initialized!");
  Serial.println("Firebase integration initialized!");

  Serial.println("================================");
}

// ==========================================
// READ LDR WITH AVERAGING
// ==========================================

int readLDR() {

  long total = 0;
  const int samples = 50;

  for (int i = 0; i < samples; i++) {
    total += analogRead(LDR_PIN);
    delay(5);
  }

  return total / samples;
}

// ==========================================
// CHECK LIGHT CONDITION
// ==========================================

void checkLDR(int lightValue) {

  if (!ldrInitialized) {
    isDark = (lightValue < 771);
    ldrInitialized = true;
  }

  if (lightValue < DARK_THRESHOLD) {
    isDark = true;
  }
  else if (lightValue > BRIGHT_THRESHOLD) {
    isDark = false;
  }
}

// ==========================================
// CONTROL BULB USING RELAY
// ==========================================

void controlBulb() {

  // AUTO follows the LDR. Manual modes override the sensor.
  if (bulbMode == AUTO_MODE) {
    webBulbOn = isDark;
  } else if (bulbMode == MANUAL_ON_MODE) {
    webBulbOn = true;
  } else {
    webBulbOn = false;
  }

  digitalWrite(RELAY_PIN, webBulbOn ? RELAY_ON : RELAY_OFF);

  Serial.print("Bulb Mode: ");
  if (bulbMode == AUTO_MODE) {
    Serial.println("AUTO");
  } else if (bulbMode == MANUAL_ON_MODE) {
    Serial.println("MANUAL ON");
  } else {
    Serial.println("MANUAL OFF");
  }

  Serial.print("Relay 1: ");
  Serial.println(webBulbOn ? "ON" : "OFF");
  Serial.print("Bulb Command: ");
  Serial.println(webBulbOn ? "ON" : "OFF");
}

// ==========================================
// READ ZMPT101B
// ==========================================

float readZMPT() {

  const int samples = 1000;

  double sum = 0;
  double sumSquares = 0;

  for (int i = 0; i < samples; i++) {
    int value = analogRead(ZMPT_PIN);

    sum += value;
    sumSquares += (double)value * value;

    delayMicroseconds(200);
  }

  double mean = sum / samples;

  double variance =
    (sumSquares / samples) - (mean * mean);

  if (variance < 0) {
    variance = 0;
  }

  return sqrt(variance);
}

// ==========================================
// REDESIGNED SMART LAB DASHBOARD
// ==========================================

void handleRoot() {

  String page = R"rawliteral(
<!DOCTYPE html>
<html lang="en">

<head>

<meta charset="UTF-8">

<meta name="viewport" content="width=device-width, initial-scale=1.0">

<title>Smart Lab | IoT Dashboard</title>
<script src="https://cdn.jsdelivr.net/npm/chart.js"></script>

<style>

* {
  margin: 0;
  padding: 0;
  box-sizing: border-box;
}

body {
  font-family: 'Segoe UI', Arial, sans-serif;
  background: #080e1c;
  color: #e5edf9;
  min-height: 100vh;
  padding: 25px;
}

.container {
  max-width: 1150px;
  margin: auto;
}

/* HEADER */

.header {
  display: flex;
  justify-content: space-between;
  align-items: center;
  flex-wrap: wrap;
  gap: 15px;
  margin-bottom: 30px;
}

.brand {
  display: flex;
  align-items: center;
  gap: 13px;
}

.logo {
  width: 48px;
  height: 48px;
  border-radius: 14px;
  background: linear-gradient(135deg, #06b6d4, #2563eb);
  display: flex;
  justify-content: center;
  align-items: center;
  font-size: 25px;
}

.brand h1 {
  font-size: 23px;
  font-weight: 700;
}

.brand p {
  color: #8493aa;
  font-size: 12px;
  margin-top: 4px;
}

.connection {
  padding: 10px 16px;
  background: #102a27;
  border: 1px solid #166653;
  border-radius: 30px;
  color: #4ade80;
  font-size: 13px;
}

/* WELCOME */

.welcome {
  background: linear-gradient(115deg, #142c4e, #12213d, #18244b);
  border: 1px solid #263e62;
  border-radius: 20px;
  padding: 27px;
  margin-bottom: 25px;
}

.welcome h2 {
  font-size: 25px;
  margin-bottom: 8px;
}

.welcome p {
  color: #a6b8d3;
  font-size: 14px;
}

/* SECTION TITLE */

.section-title {
  font-size: 17px;
  margin: 27px 0 15px;
  color: #dce8fa;
}

/* GRID */

.grid {
  display: grid;
  grid-template-columns: repeat(2, 1fr);
  gap: 17px;
}

.card {
  background: linear-gradient(145deg, #152238, #101a2c);
  border: 1px solid #253750;
  border-radius: 18px;
  padding: 23px;
  min-height: 155px;
  transition: 0.25s;
}

.card:hover {
  border-color: #3984b8;
  transform: translateY(-3px);
}

.card-top {
  display: flex;
  justify-content: space-between;
  align-items: center;
  margin-bottom: 22px;
}

.card-title {
  color: #9eafc8;
  font-size: 14px;
}

.card-icon {
  font-size: 24px;
}

.value {
  font-size: 34px;
  font-weight: 700;
  letter-spacing: -1px;
}

.unit {
  font-size: 15px;
  color: #93a5bd;
  font-weight: 400;
}

.description {
  color: #8293aa;
  font-size: 12px;
  margin-top: 9px;
}

/* ACCENT COLORS */

.cyan {
  color: #38d9f8;
}

.orange {
  color: #fbad55;
}

.purple {
  color: #bd9cff;
}

.green {
  color: #4ade80;
}

/* STATUS */

.status {
  display: inline-block;
  padding: 8px 15px;
  border-radius: 30px;
  font-size: 13px;
  font-weight: 700;
  margin-top: 8px;
}

.status-dark {
  color: #fbbf24;
  background: #423319;
}

.status-bright {
  color: #4ade80;
  background: #123a2c;
}

.status-on {
  color: #4ade80;
  background: #123a2c;
}

.status-off {
  color: #fca5a5;
  background: #42252b;
}

/* BULB CONTROL BUTTONS */

.bulb-controls {
  display: flex;
  flex-wrap: wrap;
  gap: 9px;
  margin-top: 16px;
}

.bulb-btn {
  border: 1px solid #3b506d;
  border-radius: 9px;
  padding: 10px 15px;
  background: #1b2b43;
  color: #dce8fa;
  font-size: 13px;
  font-weight: 600;
  cursor: pointer;
  transition: 0.2s;
}

.bulb-btn:hover {
  border-color: #38bdf8;
  background: #243b59;
}

.bulb-btn.active {
  background: #075985;
  border-color: #38bdf8;
  color: #ffffff;
}

.bulb-btn:disabled {
  opacity: 0.6;
  cursor: wait;
}

/* FULL WIDTH CARD */

.full {
  grid-column: span 2;
}

.sensor-row {
  display: flex;
  justify-content: space-between;
  flex-wrap: wrap;
  gap: 20px;
}

.sensor-info {
  flex: 1;
  min-width: 130px;
}

.sensor-info h3 {
  color: #91a4be;
  font-size: 13px;
  font-weight: 500;
  margin-bottom: 12px;
}

/* FOOTER */

.footer {
  text-align: center;
  color: #667891;
  font-size: 12px;
  padding: 30px 0 10px;
}

/* MOBILE */

@media(max-width: 650px) {

  body {
    padding: 15px;
  }

  .brand h1 {
    font-size: 18px;
  }

  .welcome {
    padding: 21px;
  }

  .welcome h2 {
    font-size: 21px;
  }

  .grid {
    grid-template-columns: 1fr;
  }

  .full {
    grid-column: span 1;
  }

  .value {
    font-size: 30px;
  }

}


/* HISTORICAL GRAPHS */
.history-panel {
  margin-top: 28px;
  background: linear-gradient(145deg, #152238, #101a2c);
  border: 1px solid #253750;
  border-radius: 18px;
  padding: 20px;
}
.history-toolbar {
  display: flex;
  align-items: center;
  justify-content: space-between;
  flex-wrap: wrap;
  gap: 12px;
  margin-bottom: 18px;
}
.filter-buttons {
  display: flex;
  flex-wrap: wrap;
  gap: 8px;
}
.filter-btn {
  border: 1px solid #3b506d;
  border-radius: 9px;
  padding: 9px 13px;
  background: #1b2b43;
  color: #dce8fa;
  cursor: pointer;
  font-weight: 600;
}
.filter-btn.active {
  background: #075985;
  border-color: #38bdf8;
}
.chart-grid {
  display: grid;
  grid-template-columns: repeat(2, minmax(0, 1fr));
  gap: 16px;
}
.chart-card {
  min-width: 0;
  background: #0d192b;
  border: 1px solid #263a56;
  border-radius: 14px;
  padding: 15px;
}
.chart-card h3 {
  color: #cbd9ed;
  font-size: 14px;
  margin-bottom: 12px;
}
.chart-wrap {
  position: relative;
  height: 240px;
}
.history-note {
  color: #91a4be;
  font-size: 12px;
  margin-top: 12px;
}
@media(max-width: 750px) {
  .chart-grid { grid-template-columns: 1fr; }
}

</style>

</head>

<body>

<div class="container">

  <header class="header">

    <div class="brand">

      <div class="logo">⚡</div>

      <div>
        <h1>SMART LAB</h1>
        <p>INTELLIGENT MONITORING SYSTEM</p>
      </div>

    </div>

    <div class="connection" id="connection">
      ● Connecting...
    </div>

  </header>

  <section class="welcome">

    <h2>Welcome to your Smart Lab 👋</h2>

    <p>
      Monitor your laboratory environment and
      electrical conditions in real time.
    </p>

  </section>

  <h2 class="section-title">
    Environmental Monitoring
  </h2>

  <div class="grid">

    <!-- TEMPERATURE -->

    <div class="card">

      <div class="card-top">

        <span class="card-title">Temperature</span>

        <span class="card-icon">🌡️</span>

      </div>

      <div class="value orange" id="temp">
        -- <span class="unit">°C</span>
      </div>

      <p class="description">
        Current room temperature
      </p>

    </div>

    <!-- HUMIDITY -->

    <div class="card">

      <div class="card-top">

        <span class="card-title">Humidity</span>

        <span class="card-icon">💧</span>

      </div>

      <div class="value cyan" id="humidity">
        -- <span class="unit">%</span>
      </div>

      <p class="description">
        Relative air humidity
      </p>

    </div>

    <!-- LIGHT -->

    <div class="card">

      <div class="card-top">

        <span class="card-title">Light Intensity</span>

        <span class="card-icon">☀️</span>

      </div>

      <div class="value purple" id="light">
        --
      </div>

      <p class="description">
        LDR analog sensor reading
      </p>

      <div id="environment" class="status status-bright">
        BRIGHT
      </div>

    </div>

    <!-- BULB -->

    <div class="card">

      <div class="card-top">

        <span class="card-title">Automatic Bulb Control</span>

        <span class="card-icon" id="bulbIcon">💡</span>

      </div>

      <div class="value green" id="bulb">
        --
      </div>

      <p class="description">
        LDR-based automatic relay control
      </p>

      <div id="bulbStatus" class="status status-off">
        WAITING
      </div>

      <p class="description" id="bulbModeLabel">Mode: AUTO</p>

      <div class="bulb-controls">
        <button class="bulb-btn active" id="autoBtn"
                onclick="setBulbMode('auto')">AUTO</button>
        <button class="bulb-btn" id="onBtn"
                onclick="setBulbMode('on')">TURN ON</button>
        <button class="bulb-btn" id="offBtn"
                onclick="setBulbMode('off')">TURN OFF</button>
      </div>

    </div>

  </div>

  <h2 class="section-title">
    Electrical Monitoring
  </h2>

  <div class="grid">

    <div class="card full">

      <div class="card-top">

        <span class="card-title">
          ZMPT101B AC Signal Monitoring
        </span>

        <span class="card-icon">⚡</span>

      </div>

      <div class="sensor-row">

        <div class="sensor-info">

          <h3>RAW ADC VALUE</h3>

          <div class="value cyan" id="raw">
            --
          </div>

        </div>

        <div class="sensor-info">

          <h3>AC SIGNAL RMS</h3>

          <div class="value purple" id="rms">
            --
          </div>

          <p class="description">
            ADC Counts
          </p>

        </div>

      </div>

    </div>

  </div>


  <h2 class="section-title">Bulb Energy & Electricity Bill (Estimated)</h2>
  <div class="grid">
    <div class="card">
      <div class="card-top"><span class="card-title">Today's Energy</span><span class="card-icon">🔋</span></div>
      <div class="value cyan" id="todayEnergy">0.000000 <span class="unit">kWh</span></div>
      <p class="description">Based on 3 W bulb relay ON-time</p>
    </div>
    <div class="card">
      <div class="card-top"><span class="card-title">Today's Estimated Bill</span><span class="card-icon">₹</span></div>
      <div class="value green" id="todayBill">₹0.00</div>
      <p class="description">Tariff: ₹10 per kWh</p>
    </div>
    <div class="card">
      <div class="card-top"><span class="card-title">This Month's Energy</span><span class="card-icon">📊</span></div>
      <div class="value purple" id="monthEnergy">0.000000 <span class="unit">kWh</span></div>
      <p class="description">Accumulated from the first day of this month</p>
    </div>
    <div class="card">
      <div class="card-top"><span class="card-title">This Month's Estimated Bill</span><span class="card-icon">🧾</span></div>
      <div class="value orange" id="monthBill">₹0.00</div>
      <p class="description">Polycab LED bulb • Rated power: 3 W</p>
    </div>
    <div class="card full">
      <div class="card-top"><span class="card-title">Bulb ON Duration</span><span class="card-icon">⏱️</span></div>
      <div class="sensor-row">
        <div class="sensor-info"><h3>TODAY</h3><div class="value cyan" id="todayRuntime">0h 0m</div></div>
        <div class="sensor-info"><h3>THIS MONTH</h3><div class="value purple" id="monthRuntime">0h 0m</div></div>
      </div>
      <p class="description">Estimated energy uses the bulb's 3 W rated power. It is not a direct electrical measurement.</p>
    </div>
  </div>

  <h2 class="section-title">Historical Sensor Graphs</h2>
  <section class="history-panel">
    <div class="history-toolbar">
      <div>
        <strong>Sensor History</strong>
        <p class="history-note" id="historyStatus">Loading historical records...</p>
      </div>
      <div class="filter-buttons">
        <button class="filter-btn" data-minutes="1" onclick="setHistoryRange(1)">1 Min</button>
        <button class="filter-btn active" data-minutes="5" onclick="setHistoryRange(5)">5 Min</button>
        <button class="filter-btn" data-minutes="10" onclick="setHistoryRange(10)">10 Min</button>
        <button class="filter-btn" data-minutes="30" onclick="setHistoryRange(30)">30 Min</button>
        <button class="filter-btn" data-minutes="60" onclick="setHistoryRange(60)">60 Min</button>
      </div>
    </div>
    <div class="chart-grid">
      <div class="chart-card"><h3>🌡️ Temperature (°C)</h3><div class="chart-wrap"><canvas id="temperatureChart"></canvas></div></div>
      <div class="chart-card"><h3>💧 Humidity (%)</h3><div class="chart-wrap"><canvas id="humidityChart"></canvas></div></div>
      <div class="chart-card"><h3>☀️ Light Intensity (LDR)</h3><div class="chart-wrap"><canvas id="lightChart"></canvas></div></div>
      <div class="chart-card"><h3>⚡ Voltage / ZMPT RMS</h3><div class="chart-wrap"><canvas id="voltageChart"></canvas></div></div>
    </div>
    <p class="history-note">History is saved to Firebase every 10 seconds. Charts refresh automatically every 15 seconds.</p>
  </section>

  <footer class="footer">

    <p>ESP32 • DHT11 • LDR • ZMPT101B • Relay</p>

    <p style="margin-top:8px;">
      Smart Lab IoT Monitoring System
    </p>

    <p style="margin-top:8px;" id="lastUpdate">
      Waiting for sensor data...
    </p>

  </footer>

</div>

<script>
let selectedHistoryMinutes = 5;
let historyCharts = {};
let historyRefreshBusy = false;

function setBulbMode(mode) {
  fetch('/control?mode=' + encodeURIComponent(mode))
    .then(response => {
      if (!response.ok) throw new Error('Could not change bulb mode');
      return response.json();
    })
    .then(result => {
      if (!result.success) throw new Error('Bulb control request was rejected');
      updateData();
    })
    .catch(error => {
      console.error(error);
      document.getElementById('connection').innerText = '● CONTROL REQUEST FAILED';
    });
}

function formatRuntime(seconds) {
  seconds = Math.max(0, Number(seconds) || 0);
  const hours = Math.floor(seconds / 3600);
  const minutes = Math.floor((seconds % 3600) / 60);
  return hours + 'h ' + minutes + 'm';
}

function updateData() {
  fetch('/data')
    .then(response => {
      if (!response.ok) throw new Error('Server error');
      return response.json();
    })
    .then(data => {
      document.getElementById('temp').innerHTML = data.temperature + ' <span class="unit">°C</span>';
      document.getElementById('humidity').innerHTML = data.humidity + ' <span class="unit">%</span>';
      document.getElementById('light').innerText = data.light;

      const environment = document.getElementById('environment');
      environment.innerText = data.environment;
      environment.className = 'status ' + (data.environment === 'DARK' ? 'status-dark' : 'status-bright');

      const bulb = document.getElementById('bulb');
      const bulbStatus = document.getElementById('bulbStatus');
      bulb.innerText = data.bulb;
      bulbStatus.innerText = data.bulb === 'ON' ? '● BULB ON' : '● BULB OFF';
      bulbStatus.className = 'status ' + (data.bulb === 'ON' ? 'status-on' : 'status-off');
      document.getElementById('bulbIcon').innerText = data.bulb === 'ON' ? '💡' : '🔅';

      document.getElementById('bulbModeLabel').innerText = 'Mode: ' + data.bulbMode;
      document.getElementById('autoBtn').classList.toggle('active', data.bulbMode === 'AUTO');
      document.getElementById('onBtn').classList.toggle('active', data.bulbMode === 'MANUAL ON');
      document.getElementById('offBtn').classList.toggle('active', data.bulbMode === 'MANUAL OFF');

      document.getElementById('todayEnergy').innerHTML = Number(data.todayKWh || 0).toFixed(6) + ' <span class="unit">kWh</span>';
      document.getElementById('todayBill').innerText = '₹' + Number(data.todayCostINR || 0).toFixed(2);
      document.getElementById('monthEnergy').innerHTML = Number(data.monthKWh || 0).toFixed(6) + ' <span class="unit">kWh</span>';
      document.getElementById('monthBill').innerText = '₹' + Number(data.monthCostINR || 0).toFixed(2);
      document.getElementById('todayRuntime').innerText = formatRuntime(data.todaySeconds);
      document.getElementById('monthRuntime').innerText = formatRuntime(data.monthSeconds);

      document.getElementById('raw').innerText = data.raw;
      document.getElementById('rms').innerText = data.rms;
      document.getElementById('connection').innerText = '● LIVE • CONNECTED';
      document.getElementById('lastUpdate').innerText = 'Last updated: ' + new Date().toLocaleTimeString();
    })
    .catch(error => {
      console.error(error);
      document.getElementById('connection').innerText = '● CONNECTION LOST';
    });
}

function setHistoryRange(minutes) {
  selectedHistoryMinutes = minutes;
  document.querySelectorAll('.filter-btn').forEach(button => {
    button.classList.toggle('active', Number(button.dataset.minutes) === minutes);
  });
  loadHistory();
}

function makeChart(canvasId, label, color, unit) {
  const canvas = document.getElementById(canvasId);
  return new Chart(canvas, {
    type: 'line',
    data: {
      labels: [],
      datasets: [{
        label: label,
        data: [],
        borderColor: color,
        backgroundColor: color + '22',
        borderWidth: 2,
        pointRadius: 2,
        pointHoverRadius: 5,
        tension: 0.25,
        fill: true,
        spanGaps: true
      }]
    },
    options: {
      responsive: true,
      maintainAspectRatio: false,
      animation: false,
      interaction: { mode: 'index', intersect: false },
      plugins: {
        legend: { labels: { color: '#cbd9ed' } }
      },
      scales: {
        x: {
          ticks: { color: '#91a4be', maxTicksLimit: 6 },
          grid: { color: '#263750' }
        },
        y: {
          ticks: {
            color: '#91a4be',
            callback: value => value + unit
          },
          grid: { color: '#263750' }
        }
      }
    }
  });
}

function initializeCharts() {
  if (typeof Chart === 'undefined') {
    document.getElementById('historyStatus').innerText =
      'Chart library could not load. Connect the dashboard device to the internet and refresh.';
    return false;
  }
  historyCharts.temperature = makeChart('temperatureChart', 'Temperature', '#fbad55', ' °C');
  historyCharts.humidity = makeChart('humidityChart', 'Humidity', '#38d9f8', ' %');
  historyCharts.light = makeChart('lightChart', 'Light intensity', '#bd9cff', '');
  historyCharts.voltage = makeChart('voltageChart', 'ZMPT RMS', '#4ade80', '');
  return true;
}

async function loadHistory() {
  if (historyRefreshBusy) return;
  if (!historyCharts.temperature) return;
  historyRefreshBusy = true;

  const status = document.getElementById('historyStatus');
  try {
    const response = await fetch('/history?minutes=' + selectedHistoryMinutes + '&_=' + Date.now());
    if (!response.ok) throw new Error('History endpoint returned HTTP ' + response.status);

    const records = await response.json();
    const nowSeconds = Math.floor(Date.now() / 1000);
    const cutoff = nowSeconds - selectedHistoryMinutes * 60;

    const rows = Object.values(records || {})
      .filter(record => record && Number(record.timestamp) >= cutoff && Number(record.timestamp) <= nowSeconds + 60)
      .sort((a, b) => Number(a.timestamp) - Number(b.timestamp));

    const labels = rows.map(record => new Date(Number(record.timestamp) * 1000).toLocaleTimeString([], {
      hour: '2-digit', minute: '2-digit', second: '2-digit'
    }));

    const update = (chart, field) => {
      chart.data.labels = labels;
      chart.data.datasets[0].data = rows.map(record => {
        const value = Number(record[field]);
        return record[field] === null || record[field] === undefined || !Number.isFinite(value)
          ? null : value;
      });
      chart.update('none');
    };

    update(historyCharts.temperature, 'temperature');
    update(historyCharts.humidity, 'humidity');
    update(historyCharts.light, 'lightValue');
    update(historyCharts.voltage, 'zmptRMS');

    status.innerText = rows.length
      ? rows.length + ' records • Last refresh: ' + new Date().toLocaleTimeString()
      : 'No records in the last ' + selectedHistoryMinutes +
        ' minute(s). Wait for ESP32 history uploads or select a longer range.';
  } catch (error) {
    console.error('History loading error:', error);
    status.innerText = 'Could not load history: ' + error.message;
  } finally {
    historyRefreshBusy = false;
  }
}

updateData();
setInterval(updateData, 5000);

if (initializeCharts()) {
  loadHistory();
  setInterval(loadHistory, 15000);
}
</script>

</body>

</html>
)rawliteral";

  server.send(200, "text/html", page);
}

// ==========================================
// HANDLE DASHBOARD BULB CONTROL REQUESTS
// ==========================================

void handleControl() {

  if (!server.hasArg("mode")) {
    server.send(400, "application/json",
                "{\"success\":false,\"error\":\"Missing mode\"}");
    return;
  }

  String requestedMode = server.arg("mode");
  requestedMode.toLowerCase();

  if (requestedMode == "auto") {
    bulbMode = AUTO_MODE;
  } else if (requestedMode == "on") {
    bulbMode = MANUAL_ON_MODE;
  } else if (requestedMode == "off") {
    bulbMode = MANUAL_OFF_MODE;
  } else {
    server.send(400, "application/json",
                "{\"success\":false,\"error\":\"Invalid mode\"}");
    return;
  }

  // Apply the requested mode immediately, without waiting for the next loop.
  controlBulb();

  server.send(200, "application/json", "{\"success\":true}");
}


// ==========================================
// SEND RECENT FIREBASE HISTORY TO DASHBOARD
// Dashboard filters the returned recent records by selected minutes.
// ==========================================

void handleHistory() {
  if (WiFi.status() != WL_CONNECTED) {
    server.send(503, "application/json", "{\"error\":\"WiFi disconnected\"}");
    return;
  }

  if (!ensureFirebaseAuth()) {
    server.send(503, "application/json", "{\"error\":\"Firebase authentication unavailable\"}");
    return;
  }

  WiFiClientSecure client;
  client.setInsecure();

  HTTPClient http;
  http.setTimeout(10000);

  String url = String(FIREBASE_DATABASE_URL) +
               "/SensorHistory.json?orderBy=%22$key%22&limitToLast=500&auth=" +
               firebaseIdToken;

  if (!http.begin(client, url)) {
    server.send(502, "application/json", "{\"error\":\"Could not connect to Firebase\"}");
    return;
  }

  int httpCode = http.GET();
  String response = http.getString();
  http.end();

  if (httpCode == 200) {
    server.send(200, "application/json", response);
  } else {
    if (httpCode == 401 || httpCode == 403) {
      firebaseAuthenticated = false;
    }
    Serial.print("[HISTORY] Read failed. HTTP: ");
    Serial.println(httpCode);
    server.send(502, "application/json", "{\"error\":\"Firebase history read failed\"}");
  }
}

// ==========================================
// SEND SENSOR DATA TO WEBPAGE
// ==========================================

void handleData() {

  String json = "{";

  json += "\"temperature\":\"";

  if (isnan(webTemperature)) {
    json += "ERROR";
  } else {
    json += String(webTemperature, 1);
  }

  json += "\",";

  json += "\"humidity\":\"";

  if (isnan(webHumidity)) {
    json += "ERROR";
  } else {
    json += String(webHumidity, 1);
  }

  json += "\",";

  json += "\"light\":";
  json += String(webLightValue);

  json += ",";

  json += "\"environment\":\"";
  json += webIsDark ? "DARK" : "BRIGHT";
  json += "\",";

  json += "\"bulb\":\"";
  json += webBulbOn ? "ON" : "OFF";
  json += "\",";

  json += "\"bulbMode\":\"";
  if (bulbMode == AUTO_MODE) {
    json += "AUTO";
  } else if (bulbMode == MANUAL_ON_MODE) {
    json += "MANUAL ON";
  } else {
    json += "MANUAL OFF";
  }
  json += "\",";

  json += "\"raw\":";
  json += String(webZmptRaw);

  json += ",";

  json += "\"rms\":";
  json += String(webZmptRMS, 2);

  float todayKwh = (float)bulbTodaySeconds * BULB_POWER_W / 3600000.0f;
  float monthKwh = (float)bulbMonthSeconds * BULB_POWER_W / 3600000.0f;
  json += ",\"todaySeconds\":" + String((unsigned long long)bulbTodaySeconds);
  json += ",\"monthSeconds\":" + String((unsigned long long)bulbMonthSeconds);
  json += ",\"todayKWh\":" + String(todayKwh, 6);
  json += ",\"monthKWh\":" + String(monthKwh, 6);
  json += ",\"todayCostINR\":" + String(todayKwh * ELECTRICITY_RATE, 4);
  json += ",\"monthCostINR\":" + String(monthKwh * ELECTRICITY_RATE, 4);
  json += ",\"bulbPowerW\":3,\"tariffPerKWh\":10";
  json += "}";

  server.send(200, "application/json", json);
}

// ==========================================
// MAIN LOOP
// ==========================================

void loop() {

  // HANDLE WEB REQUESTS

  if (webServerStarted && WiFi.status() == WL_CONNECTED) {
    server.handleClient();
  }

  // RETRY WIFI IF DISCONNECTED

  if (WiFi.status() != WL_CONNECTED &&
      millis() - lastWiFiAttempt >= 10000) {

    connectWiFi();
  }

  // READ DHT11

  float temperature = dht.readTemperature();
  float humidity = dht.readHumidity();

  // READ LDR

  int lightValue = readLDR();

  checkLDR(lightValue);

  // AUTOMATIC BULB CONTROL

  controlBulb();
  updateBulbEnergy();

  // READ ZMPT101B

  int zmptRaw = analogRead(ZMPT_PIN);

  float zmptRMS = readZMPT();

  // UPDATE WEBPAGE DATA

  webTemperature = temperature;
  webHumidity = humidity;

  webLightValue = lightValue;

  webZmptRaw = zmptRaw;
  webZmptRMS = zmptRMS;

  webIsDark = isDark;

  // ========================================
  // FIREBASE UPLOAD EVERY 5 SECONDS
  // ========================================

  if (WiFi.status() == WL_CONNECTED &&
      millis() - lastFirebaseUpload >= FIREBASE_UPLOAD_INTERVAL) {

    lastFirebaseUpload = millis();
    uploadFirebaseData();
  }

  // ========================================
  // FIREBASE HISTORY UPLOAD EVERY 60 SECONDS
  // ========================================

  if (WiFi.status() == WL_CONNECTED &&
      millis() - lastHistoryUpload >= HISTORY_UPLOAD_INTERVAL) {

    lastHistoryUpload = millis();

    // Retry NTP synchronization if time has not been acquired yet.
    if (!ntpTimeReady || time(nullptr) < 1700000000) {
      syncTimeWithNTP();
    }

    if (ntpTimeReady) {
      uploadSensorHistory();
    }
  }

  // Persist estimated energy counters every 15 seconds.
  if (WiFi.status() == WL_CONNECTED && ntpTimeReady &&
      millis() - lastEnergySave >= ENERGY_SAVE_INTERVAL) {
    lastEnergySave = millis();
    saveBulbEnergy();
  }

  // If sign-in failed during WiFi connection, retry periodically.
  if (WiFi.status() == WL_CONNECTED &&
      !firebaseAuthenticated &&
      millis() - lastFirebaseAuthAttempt >= FIREBASE_AUTH_RETRY_INTERVAL) {

    lastFirebaseAuthAttempt = millis();
    firebaseSignIn();
  }

  // ========================================
  // SERIAL MONITOR OUTPUT
  // ========================================

  Serial.println();
  Serial.println("========== SENSOR DATA ==========");

  // DHT11

  Serial.println();
  Serial.println("[DHT11 SENSOR]");

  if (isnan(temperature) || isnan(humidity)) {

    Serial.println("DHT11 ERROR: Check connections!");

  } else {

    Serial.print("Temperature: ");
    Serial.print(temperature);
    Serial.println(" C");

    Serial.print("Humidity: ");
    Serial.print(humidity);
    Serial.println(" %");
  }

  // LDR

  Serial.println();
  Serial.println("[LDR SENSOR]");

  Serial.print("Analog Light Value: ");
  Serial.println(lightValue);

  if (isDark) {
    Serial.println("Environment: DARK");
  } else {
    Serial.println("Environment: BRIGHT");
  }

  // ZMPT101B

  Serial.println();
  Serial.println("[ZMPT101B SENSOR]");

  Serial.print("Raw ADC Value: ");
  Serial.println(zmptRaw);

  Serial.print("AC Signal RMS: ");
  Serial.print(zmptRMS, 2);
  Serial.println(" ADC Counts");

  Serial.println("================================");

  // PRINT IP ADDRESS EVERY 10 SECONDS

  if (WiFi.status() == WL_CONNECTED &&
      millis() - lastIPPrint >= 10000) {

    Serial.print("ESP32 IP Address: ");
    Serial.println(WiFi.localIP());

    lastIPPrint = millis();
  }

  // HANDLE WEB REQUESTS AGAIN

  if (webServerStarted && WiFi.status() == WL_CONNECTED) {
    server.handleClient();
  }

  delay(200);
}