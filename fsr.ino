#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>

// --- Wi-Fi & Supabase Config (Board 1: esp32-devkit-1) ---
const char* WIFI_SSID     = "wheels";
const char* WIFI_PASS     = "wheels123456789";
const char* SUPABASE_URL  = "https://vqbeomcxzjhpclekaahh.supabase.co/rest/v1/esp32_device?id=eq.esp32-devkit-1";
const char* SUPABASE_KEY  = "eyJhbGciOiJIUzI1NiIsInR5cCI6IkpXVCJ9.eyJpc3MiOiJzdXBhYmFzZSIsInJlZiI6InZxYmVvbWN4empocGNsZWthYWhoIiwicm9sZSI6ImFub24iLCJpYXQiOjE3OTU1ODc1MzAsImV4cCI6MjExMTE2MzUzMH0.mW21dDySIhQW3U9Hv0rWBE4Ibad6ZNnw8oXmolXax-k";

// --- Pins (ADC1: Zone 1 = D32 ... Zone 5 = D36/VP) ---
const int FSR_PINS[5] = {32, 33, 34, 35, 36};
const int BUZZER_PIN  = 25;

// --- Calibration & Timing ---
const int THRESHOLD                  = 500;   // Itaas kung masyadong sensitibo
const int RELEASE_THRESHOLD          = 250;
const int REQUIRED_HIT_SCANS         = 2;
const unsigned long HIT_DEBOUNCE_MS  = 350;
const unsigned long MIN_ZONE_HOLD_MS = 1000;  // Pinapanatili ang active_zone nang 1s para mabasa ng Board 2/Web
const unsigned long HEARTBEAT_MS     = 4000;
const bool BEEP_ON_HIT               = true;

int baseline[5]              = {0, 0, 0, 0, 0};
int fsrValues[5]             = {0, 0, 0, 0, 0};
int activeZone               = 0;
int candidateZone            = 0;
int candidateScans           = 0;
unsigned long hitSeq         = 0;
unsigned long lastHitMs      = 0;
unsigned long lastSyncMs     = 0;
unsigned long lastWifiRetry  = 0;

int readFsrRaw(int index) {
  analogRead(FSR_PINS[index]);
  delayMicroseconds(200);
  long sum = 0;
  for (int k = 0; k < 4; k++) {
    sum += analogRead(FSR_PINS[index]);
  }
  return (int)(sum / 4);
}

void beep(int ms) {
  unsigned long endMs = millis() + ms;
  while (millis() < endMs) {
    digitalWrite(BUZZER_PIN, HIGH);
    delayMicroseconds(500);
    digitalWrite(BUZZER_PIN, LOW);
    delayMicroseconds(500);
  }
}

void syncInitialHitSeq() {
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;

  String getUrl = String(SUPABASE_URL) + "&select=hit_seq";
  if (!http.begin(client, getUrl)) return;
  http.setTimeout(3000);
  http.addHeader("apikey", SUPABASE_KEY);
  http.addHeader("Authorization", String("Bearer ") + SUPABASE_KEY);

  if (http.GET() == 200) {
    JsonDocument doc;
    if (!deserializeJson(doc, http.getString()) && doc.size() > 0) {
      hitSeq = doc[0]["hit_seq"] | 0;
      Serial.printf("[Board 1] Synced hit_seq: %lu\n", hitSeq);
    }
  }
  http.end();
}

bool sendSensorPatch(int zoneToSend) {
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;

  if (!http.begin(client, SUPABASE_URL)) return false;
  http.setTimeout(2500);
  http.addHeader("apikey", SUPABASE_KEY);
  http.addHeader("Authorization", String("Bearer ") + SUPABASE_KEY);
  http.addHeader("Content-Type", "application/json");
  http.addHeader("Prefer", "return=minimal");

  JsonDocument doc;
  JsonArray arr = doc["fsr_values"].to<JsonArray>();
  for (int i = 0; i < 5; i++) arr.add(fsrValues[i]);
  doc["active_zone"] = zoneToSend;
  doc["hit_seq"] = hitSeq;
  doc["esp32_uptime_ms"] = millis();

  String payload;
  serializeJson(doc, payload);
  int code = http.PATCH(payload);
  http.end();

  if (code == 404 && zoneToSend > 0) {
    return sendSensorPatch(0);
  }
  return (code >= 200 && code < 300);
}

void setup() {
  Serial.begin(115200);
  pinMode(BUZZER_PIN, OUTPUT);
  digitalWrite(BUZZER_PIN, LOW);

  analogReadResolution(12);
  analogSetAttenuation(ADC_11db);
  for (int i = 0; i < 5; i++) pinMode(FSR_PINS[i], INPUT);

  // Huwag hawakan ang FSR pads habang nagka-calibrate (unang 1 segundo)
  delay(500);
  for (int i = 0; i < 5; i++) {
    long sum = 0;
    for (int k = 0; k < 20; k++) {
      sum += readFsrRaw(i);
      delay(5);
    }
    baseline[i] = (int)(sum / 20);
  }
  Serial.printf("[Board 1] Baseline: %d %d %d %d %d\n",
                baseline[0], baseline[1], baseline[2], baseline[3], baseline[4]);

  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  while (WiFi.status() != WL_CONNECTED) {
    delay(300);
    Serial.print(".");
  }
  Serial.println("\n[Board 1] WiFi Connected!");

  syncInitialHitSeq();
  sendSensorPatch(0);
  lastSyncMs = millis();
  beep(300);
}

void loop() {
  unsigned long now = millis();

  if (WiFi.status() != WL_CONNECTED) {
    if (now - lastWifiRetry >= 5000) {
      lastWifiRetry = now;
      WiFi.reconnect();
    }
    return;
  }

  int maxVal = 0;
  int detectedZone = 0;
  for (int i = 0; i < 5; i++) {
    fsrValues[i] = max(0, readFsrRaw(i) - baseline[i]);
    if (fsrValues[i] > maxVal) {
      maxVal = fsrValues[i];
      if (fsrValues[i] >= THRESHOLD) {
        detectedZone = i + 1;
      }
    }
  }

  if (detectedZone > 0 && detectedZone == candidateZone) {
    candidateScans++;
  } else if (detectedZone > 0) {
    candidateZone = detectedZone;
    candidateScans = 1;
  } else {
    candidateZone = 0;
    candidateScans = 0;
  }

  // Confirmed dart hit
  if (candidateScans >= REQUIRED_HIT_SCANS && (now - lastHitMs >= HIT_DEBOUNCE_MS)) {
    for (int s = 0; s < 4; s++) {
      delay(2);
      int v = max(0, readFsrRaw(candidateZone - 1) - baseline[candidateZone - 1]);
      if (v > fsrValues[candidateZone - 1]) fsrValues[candidateZone - 1] = v;
    }

    activeZone = candidateZone;
    candidateScans = 0;
    hitSeq++;
    lastHitMs = millis();

    if (BEEP_ON_HIT) beep(80);
    Serial.printf("[Board 1] Hit Zone %d -> PATCH hit_seq #%lu\n", activeZone, hitSeq);
    sendSensorPatch(activeZone);
    lastSyncMs = millis();
  }

  // I-reset lang ang active_zone sa 0 pagkatapos ng MIN_ZONE_HOLD_MS at nabitawan na ang pad
  if (activeZone != 0 && (now - lastHitMs >= MIN_ZONE_HOLD_MS) && maxVal < RELEASE_THRESHOLD) {
    activeZone = 0;
    sendSensorPatch(0);
    lastSyncMs = millis();
  }

  // Idle heartbeat
  if (activeZone == 0 && (millis() - lastSyncMs >= HEARTBEAT_MS)) {
    lastSyncMs = millis();
    sendSensorPatch(0);
  }
}
