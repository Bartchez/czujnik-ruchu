#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <PubSubClient.h>
#include <ld2410.h>
#include <Preferences.h>
#include <Update.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>

// --- Wersja kompilacji ---
#define BUILD_VERSION "v8.0-bathroom-fsm"

#if __has_include("secrets.h")
#include "secrets.h"
#else
#define SECRET_WIFI_SSID "Bartki"
#define SECRET_WIFI_PASS "dlaczegofelek"
#define SECRET_MQTT_SERVER "192.168.1.21"
#define SECRET_MQTT_PORT 1883
#define SECRET_MQTT_USER "ffdevice"
#define SECRET_MQTT_PASS "ffdevice"
#define SECRET_GITHUB_REPO "Bartchez/czujnik-ruchu"
#define SECRET_GITHUB_BRANCH "main"
#define SECRET_GITHUB_TOKEN ""
#endif

#ifndef SECRET_GITHUB_REPO
#define SECRET_GITHUB_REPO "Bartchez/czujnik-ruchu"
#endif
#ifndef SECRET_GITHUB_BRANCH
#define SECRET_GITHUB_BRANCH "main"
#endif
#ifndef SECRET_GITHUB_TOKEN
#define SECRET_GITHUB_TOKEN ""
#endif

// --- Zmienne konfiguracyjne (Wi-Fi, MQTT, Nazwa) ---
String wifi_ssid = SECRET_WIFI_SSID;
String wifi_password = SECRET_WIFI_PASS;

String mqtt_server = SECRET_MQTT_SERVER; // Adres zapasowy / domyślny
int mqtt_port = SECRET_MQTT_PORT;
String mqtt_user = SECRET_MQTT_USER;
String mqtt_password = SECRET_MQTT_PASS;

String base_device_name = ""; 
String device_full_name = "";

// --- Definicje radaru i portów (UART1) ---
// Kompatybilne z ESP32-S3 (obecnie) oraz ESP32-C3 (docelowo)
// Pin TX ESP32 -> RX czujnika LD2410
// Pin RX ESP32 -> TX czujnika LD2410
ld2410 radar;
HardwareSerial radarSerial(1); 
#if defined(CONFIG_IDF_TARGET_ESP32C3)
  #define RADAR_RX_PIN 4
  #define RADAR_TX_PIN 3
#else
  #define RADAR_RX_PIN 4
  #define RADAR_TX_PIN 3
#endif

WiFiClient espClient;
PubSubClient client(espClient);
WebServer server(80);
DNSServer dnsServer;
const byte DNS_PORT = 53;
Preferences preferences;

unsigned long lastRadarTickMs = 0;
const uint32_t RADAR_TICK_INTERVAL_MS = 50; // Taktowanie filtru 20 Hz (nieblokujące)
String macId = "";

int maxMovingCm = 300;
int maxStationaryCm = 300;

// --- Konfiguracja filtru obecności (wszystkie parametry w jednym bloku) ---
struct Config {
  uint32_t enter_debounce_ms = 200;    // Filtr anty-szpilkowy na wejściu (150-250 ms)
  uint8_t  still_enter_threshold = 45; // Próg energii statycznej do wejścia (0-100)
  uint8_t  still_exit_threshold = 25;  // Próg energii statycznej podtrzymania / histereza (0-100)
  uint32_t hold_normal_ms = 15000;     // Krótsze podtrzymanie (12-20 s) po stabilnej obecności
  uint32_t hold_weak_ms = 45000;       // Dłuższe podtrzymanie (35-60 s) po słabym/granicznym sygnale (np. prysznic)
  float    ema_alpha = 0.25f;          // Współczynnik filtru EMA dla still_energy (0.05-1.0)
  uint32_t heartbeat_ms = 45000;       // Okresowy heartbeat MQTT (30-60 s)
  uint32_t signal_extend_ms = 2000;    // Czas przedłużenia sygnału po ostatnim impulsie (domyślnie 2 s)
};

Config cfg;

// --- Maszyna stanów obecności ---
enum class PresenceState {
  EMPTY,
  ACTIVE,
  PENDING_OFF
};

PresenceState presenceState = PresenceState::EMPTY;
float still_energy_ema = 0.0f;

// Osobne timery (nieblokujące, oparte o millis())
unsigned long last_motion_ms = 0;
unsigned long last_still_ms = 0;
unsigned long last_strong_signal_ms = 0;
unsigned long enter_candidate_start_ms = 0;
unsigned long pending_off_start_ms = 0;
unsigned long active_hold_ms = 15000;
unsigned long last_heartbeat_ms = 0;

bool was_weak_signal = false;
const char* last_transition_reason = "BOOT";

const char* presenceStateToStr(PresenceState st) {
  switch (st) {
    case PresenceState::EMPTY:       return "EMPTY";
    case PresenceState::ACTIVE:      return "ACTIVE";
    case PresenceState::PENDING_OFF: return "PENDING_OFF";
    default:                         return "UNKNOWN";
  }
}

// --- Konfiguracja i status OTA ---
String github_repo = SECRET_GITHUB_REPO;
String github_branch = SECRET_GITHUB_BRANCH;
String github_token = SECRET_GITHUB_TOKEN;

String otaStatusMessage = "";
String otaLatestVersion = "";
String otaLatestBinUrl = "";
String otaLatestNotes = "";
bool otaUpdateAvailable = false;
bool otaCheckPerformed = false;

bool isConfigMode = false; // Flaga trybu konfiguracyjnego AP

// Zmienne do optymalizacji MQTT on-change oraz podtrzymania
bool last_presence = false;
bool last_motion = false;
int last_moveDist = -1;
int last_statDist = -1;
String last_ip = "";

int cachedMoveDist = 0;
int cachedStatDist = 0;
unsigned long lastMqttReconnectAttemptMs = 0;
unsigned long lastWifiReconnectAttemptMs = 0;

// Pomocnicza funkcja do tworzenia czystego identyfikatora z nazwy
String getCleanDeviceKey() {
  String nameKey = base_device_name;
  nameKey.toLowerCase();
  nameKey.replace(" ", "_");
  nameKey.replace(".", "_");
  nameKey.replace("ą", "a");
  nameKey.replace("ć", "c");
  nameKey.replace("ę", "e");
  nameKey.replace("ł", "l");
  nameKey.replace("ń", "n");
  nameKey.replace("ó", "o");
  nameKey.replace("ś", "s");
  nameKey.replace("ź", "z");
  nameKey.replace("ż", "z");
  return nameKey;
}

// --- Tematy stanu oparte na unikalnym kluczu urządzenia ---
String getTopic(String property) {
  String macLower = macId;
  macLower.toLowerCase();
  return "homeassistant/sensor/fhome_" + getCleanDeviceKey() + "_" + macLower + "_" + property + "/state";
}

String getCommandTopic() {
  String macLower = macId;
  macLower.toLowerCase();
  return "fhome/" + getCleanDeviceKey() + "_" + macLower + "/test/set";
}

// --- Funkcja automatycznego wyszukiwania brokera MQTT w sieci ---
String discoverMqttBroker() {
  String localIp = WiFi.localIP().toString();
  int lastDot = localIp.lastIndexOf('.');
  if (lastDot == -1) return mqtt_server;
  String subnet = localIp.substring(0, lastDot + 1);
  
  Serial.println("Skanowanie sieci w poszukiwaniu brokera MQTT (port 1883)...");
  
  WiFiClient testClient;
  testClient.setTimeout(100);
  if (testClient.connect(mqtt_server.c_str(), mqtt_port)) {
    testClient.stop();
    Serial.println("[OK] Domyślny broker MQTT jest dostępny pod adresem: " + mqtt_server);
    return mqtt_server;
  }

  for (int i = 1; i < 255; i++) {
    String testIp = subnet + String(i);
    if (testIp == localIp) continue;
    
    testClient.setTimeout(40);
    if (testClient.connect(testIp.c_str(), mqtt_port)) {
      testClient.stop();
      Serial.println("[SUKCES] Znaleziono aktywny broker MQTT pod adresem: " + testIp);
      return testIp;
    }
  }
  
  Serial.println("[INFO] Nie znaleziono nowego brokera w podsieci, pozostaję przy: " + mqtt_server);
  return mqtt_server;
}

// --- Obsługa komend przychodzących ---
void mqttCallback(char* topic, byte* payload, unsigned int length) {
  String message = "";
  for (unsigned int i = 0; i < length; i++) {
    message += (char)payload[i];
  }
  message.trim();
}

// --- MQTT Discovery (z uwzględnieniem Availability) ---
void sendDiscoveryMessage() {
  String macLower = macId;
  macLower.toLowerCase();
  String devKey = getCleanDeviceKey() + "_" + macLower;
  String devUniqueId = "fhome_" + devKey;
  
  device_full_name = base_device_name;

  String deviceBlock = "\"device\": { \"identifiers\": [\"fhome_var_" + devKey + "\"], \"name\": \"" + device_full_name + "\", \"manufacturer\": \"F&F Filipowski Sp. k.\", \"model\": \"mh-developer\" }";

  auto publishConfig = [&](String propName, String friendlyName, String unit) {
    String entityId = devUniqueId + "_" + propName;
    String configTopic = "homeassistant/sensor/" + entityId + "/config";

    String payload = "{";
    payload += "\"name\": \"" + friendlyName + "\",";
    payload += "\"unique_id\": \"" + entityId + "\",";
    payload += "\"state_topic\": \"" + getTopic(propName) + "\",";
    payload += "\"availability_topic\": \"" + getTopic("availability") + "\"";
    if (unit != "") payload += ", \"unit_of_measurement\": \"" + unit + "\"";
    payload += ", " + deviceBlock;
    payload += "}";

    bool ok = client.publish(configTopic.c_str(), payload.c_str(), true);
    if (!ok) {
      Serial.printf("[BŁĄD MQTT] Nie udało się wysłać discovery dla %s! Rozmiar: %d\n", propName.c_str(), payload.length());
    }
    delay(50);
  };

  publishConfig("obecnosc", "Obecność", "");
  publishConfig("ip", "Adres IP", "");
  publishConfig("ruch", "Ruch", "");
  publishConfig("dystans_ruchu", "Dystans Ruchu", "cm");
  publishConfig("dystans_obecnosci", "Dystans Obecności", "cm");

  Serial.println("[OK] Wysłano Discovery dla: " + device_full_name);
}

void publishPresenceToMqtt(bool presence, bool motion, int moveDist, int statDist, const String& current_ip, const char* reason) {
  if (!client.connected()) return;

  client.publish(getTopic("obecnosc").c_str(), presence ? "true" : "false");
  client.publish(getTopic("ip").c_str(), current_ip.c_str());
  client.publish(getTopic("ruch").c_str(), motion ? "true" : "false");
  client.publish(getTopic("dystans_ruchu").c_str(), String(moveDist).c_str());
  client.publish(getTopic("dystans_obecnosci").c_str(), String(statDist).c_str());
  client.publish(getTopic("availability").c_str(), "online", true);

  Serial.printf("[MQTT] Publikacja (%s): presence=%s, state=%s, still_ema=%.1f, statDist=%dcm, moveDist=%dcm\n",
                reason,
                presence ? "true" : "false",
                presenceStateToStr(presenceState),
                still_energy_ema,
                statDist,
                moveDist);
}

// Nieblokujące łączenie z MQTT (bez while i delay)
void attemptMqttReconnect(unsigned long now) {
  if (isConfigMode || client.connected() || WiFi.status() != WL_CONNECTED) return;
  if (lastMqttReconnectAttemptMs > 0 && (now - lastMqttReconnectAttemptMs < 5000)) return;
  lastMqttReconnectAttemptMs = now;

  String macLower = macId;
  macLower.toLowerCase();
  String clientId = getCleanDeviceKey() + "-" + macLower;

  Serial.print("Łączenie z MQTT (ClientId: ");
  Serial.print(clientId);
  Serial.print(", Serwer: ");
  Serial.print(mqtt_server);
  Serial.print(")... ");
  
  if (client.connect(clientId.c_str(), mqtt_user.c_str(), mqtt_password.c_str())) {
    Serial.println("Połączono!");
    client.publish(getTopic("availability").c_str(), "online", true);
    sendDiscoveryMessage();
    
    bool currentPresence = (presenceState != PresenceState::EMPTY);
    String ip = WiFi.localIP().toString();
    publishPresenceToMqtt(currentPresence, currentPresence, currentPresence ? cachedMoveDist : 0, currentPresence ? cachedStatDist : 0, ip, "MQTT_CONNECT");
    last_presence = currentPresence;
    last_motion = currentPresence;
    last_ip = ip;
    last_heartbeat_ms = now;

    client.subscribe(getCommandTopic().c_str());
  } else {
    Serial.print("Błąd rc=");
    Serial.print(client.state());
    Serial.println(" (ponowienie za 5s - nieblokujące)");
  }
}

// --- Obsługa kalibracji tła radaru z przyciskiem powrotu ---
void handleCalibration() {
  Serial.println("Rozpoczęto autokalibrację tła radaru...");
  radar.requestRestart(); 
  
  String resp = "<!DOCTYPE html><html><head><meta charset='UTF-8'>";
  resp += "<meta http-equiv='refresh' content='4;url=/'></head>";
  resp += "<body style='font-family: -apple-system, BlinkMacSystemFont, \"Segoe UI\", Roboto, sans-serif; text-align: center; margin-top: 60px; background: #f0f2f5; color: #333;'>";
  resp += "<div style='background: white; max-width: 400px; margin: 0 auto; padding: 30px; border-radius: 12px; box-shadow: 0 4px 6px rgba(0,0,0,0.05);'>";
  resp += "<h2 style='color: #00bcd4; margin-top: 0;'>Kalibracja tła zakończona!</h2>";
  resp += "<p style='color: #666;'>Progi szumów zostały pomyślnie zaktualizowane.</p>";
  resp += "<a href='/' style='display: inline-block; background: #00bcd4; color: white; padding: 12px 24px; text-decoration: none; border-radius: 8px; font-weight: bold; margin-top: 20px;'>Wróć do panelu teraz</a>";
  resp += "</div></body></html>";
  
  server.send(200, "text/html; charset=utf-8", resp);
}

// --- Obsługa ręcznego restartu urządzenia z przyciskiem powrotu ---
void handleRestart() {
  String resp = "<!DOCTYPE html><html><head><meta charset='UTF-8'>";
  resp += "<meta http-equiv='refresh' content='4;url=/'></head>";
  resp += "<body style='font-family: -apple-system, BlinkMacSystemFont, \"Segoe UI\", Roboto, sans-serif; text-align: center; margin-top: 60px; background: #f0f2f5; color: #333;'>";
  resp += "<div style='background: white; max-width: 400px; margin: 0 auto; padding: 30px; border-radius: 12px; box-shadow: 0 4px 6px rgba(0,0,0,0.05);'>";
  resp += "<h2 style='color: #ff9800; margin-top: 0;'>Restart urządzenia...</h2>";
  resp += "<p style='color: #666;'>ESP32 uruchamia się ponownie. Za chwilę nastąpi przekierowanie.</p>";
  resp += "<a href='/' style='display: inline-block; background: #ff9800; color: white; padding: 12px 24px; text-decoration: none; border-radius: 8px; font-weight: bold; margin-top: 20px;'>Powrót do panelu</a>";
  resp += "</div></body></html>";
  
  server.send(200, "text/html; charset=utf-8", resp);
  delay(1000);
  ESP.restart();
}

// --- Sprawdzenie dostępności aktualizacji na GitHub ---
bool checkGitHubUpdate() {
  otaCheckPerformed = true;
  if (WiFi.status() != WL_CONNECTED) {
    otaStatusMessage = "Brak połączenia z siecią Wi-Fi!";
    otaUpdateAvailable = false;
    return false;
  }

  WiFiClientSecure client;
  client.setInsecure();
  client.setTimeout(10);

  HTTPClient http;
  http.setFollowRedirects(HTTPC_FORCE_FOLLOW_REDIRECTS);
  http.setTimeout(12000);

  String url = "https://raw.githubusercontent.com/" + github_repo + "/" + github_branch + "/version.json";
  Serial.println("[OTA-CHECK] Sprawdzanie wersji z: " + url);

  if (!http.begin(client, url)) {
    otaStatusMessage = "Błąd inicjalizacji połączenia z GitHub!";
    otaUpdateAvailable = false;
    return false;
  }

  http.addHeader("User-Agent", "ESP32-Czujnik-OTA");
  if (github_token.length() > 0) {
    http.addHeader("Authorization", "Bearer " + github_token);
  }

  int httpCode = http.GET();
  Serial.printf("[OTA-CHECK] Kod HTTP: %d\n", httpCode);

  if (httpCode == HTTP_CODE_OK) {
    String payload = http.getString();
    http.end();

    int vStart = payload.indexOf("\"version\"");
    if (vStart != -1) {
      int colon = payload.indexOf(":", vStart);
      int q1 = payload.indexOf("\"", colon);
      int q2 = payload.indexOf("\"", q1 + 1);
      if (q1 != -1 && q2 != -1) {
        otaLatestVersion = payload.substring(q1 + 1, q2);
        otaLatestVersion.trim();
      }
    }

    int bStart = payload.indexOf("\"bin_url\"");
    if (bStart != -1) {
      int colon = payload.indexOf(":", bStart);
      int q1 = payload.indexOf("\"", colon);
      int q2 = payload.indexOf("\"", q1 + 1);
      if (q1 != -1 && q2 != -1) {
        otaLatestBinUrl = payload.substring(q1 + 1, q2);
        otaLatestBinUrl.trim();
      }
    }
    if (otaLatestBinUrl.length() == 0) {
      otaLatestBinUrl = "https://raw.githubusercontent.com/" + github_repo + "/" + github_branch + "/firmware.bin";
    }

    int nStart = payload.indexOf("\"notes\"");
    if (nStart != -1) {
      int colon = payload.indexOf(":", nStart);
      int q1 = payload.indexOf("\"", colon);
      int q2 = payload.indexOf("\"", q1 + 1);
      if (q1 != -1 && q2 != -1) {
        otaLatestNotes = payload.substring(q1 + 1, q2);
        otaLatestNotes.trim();
      }
    }

    if (otaLatestVersion.length() > 0) {
      if (otaLatestVersion != String(BUILD_VERSION)) {
        otaUpdateAvailable = true;
        otaStatusMessage = "Dostępna nowa wersja: " + otaLatestVersion;
      } else {
        otaUpdateAvailable = false;
        otaStatusMessage = "Posiadasz aktualną wersję (" + String(BUILD_VERSION) + ").";
      }
      return true;
    } else {
      otaUpdateAvailable = false;
      otaStatusMessage = "Błąd: Brak pola 'version' w version.json.";
      return false;
    }
  } else if (httpCode == 404) {
    http.end();
    otaUpdateAvailable = false;
    otaStatusMessage = "Brak dostępnych aktualizacji na serwerze (kod 404).";
    return false;
  } else {
    http.end();
    otaUpdateAvailable = false;
    otaStatusMessage = "Błąd połączenia z serwerem aktualizacji (kod " + String(httpCode) + ").";
    return false;
  }
}

// --- Pobieranie i instalacja aktualizacji z GitHub ---
bool performGitHubOTA() {
  if (WiFi.status() != WL_CONNECTED) {
    otaStatusMessage = "Błąd: Brak połączenia z Wi-Fi!";
    return false;
  }

  String binUrl = otaLatestBinUrl;
  if (binUrl.length() == 0) {
    binUrl = "https://raw.githubusercontent.com/" + github_repo + "/" + github_branch + "/firmware.bin";
  }

  Serial.println("[OTA] Rozpoczynam pobieranie firmware z: " + binUrl);

  WiFiClientSecure client;
  client.setInsecure();
  client.setTimeout(25);

  HTTPClient http;
  http.setFollowRedirects(HTTPC_FORCE_FOLLOW_REDIRECTS);
  http.setTimeout(35000);

  if (!http.begin(client, binUrl)) {
    otaStatusMessage = "Błąd: Nie udało się zainicjować połączenia HTTP!";
    Serial.println("[OTA] " + otaStatusMessage);
    return false;
  }

  http.addHeader("User-Agent", "ESP32-Czujnik-OTA");
  if (github_token.length() > 0) {
    http.addHeader("Authorization", "Bearer " + github_token);
  }

  int httpCode = http.GET();
  Serial.printf("[OTA] Kod odpowiedzi HTTP: %d\n", httpCode);

  if (httpCode != HTTP_CODE_OK) {
    otaStatusMessage = "Błąd pobierania pliku firmware (kod " + String(httpCode) + ")!";
    Serial.println("[OTA] " + otaStatusMessage);
    http.end();
    return false;
  }

  int contentLength = http.getSize();
  Serial.printf("[OTA] Rozmiar pliku firmware: %d bajtów\n", contentLength);

  bool canBegin = (contentLength > 0) ? Update.begin(contentLength) : Update.begin(UPDATE_SIZE_UNKNOWN);
  if (!canBegin) {
    otaStatusMessage = "Błąd Update.begin: Brak miejsca na partycji OTA!";
    Serial.println("[OTA] " + otaStatusMessage);
    http.end();
    return false;
  }

  WiFiClient* stream = http.getStreamPtr();
  size_t written = Update.writeStream(*stream);
  Serial.printf("[OTA] Zapisano do Flash: %d bajtów\n", (int)written);

  if (Update.end(true)) {
    Serial.println("[OTA] Aktualizacja zakończona sukcesem! Restart urządzenia...");
    http.end();
    delay(1000);
    ESP.restart();
    return true;
  } else {
    otaStatusMessage = "Błąd zapisu Flash: " + String(Update.errorString());
    Serial.println("[OTA] " + otaStatusMessage);
    http.end();
    return false;
  }
}

void handleCheckUpdate() {
  checkGitHubUpdate();
  server.sendHeader("Location", "/#ota", true);
  server.send(302, "text/plain", "");
}

void handleDoGithubUpdate() {
  String resp = "<!DOCTYPE html><html><head><meta charset='UTF-8'>";
  resp += "<meta name='viewport' content='width=device-width, initial-scale=1'>";
  resp += "<title>Aktualizacja OTA</title>";
  resp += "<style>body{font-family:-apple-system,BlinkMacSystemFont,'Segoe UI',Roboto,sans-serif;background:#f0f2f5;text-align:center;padding-top:60px;}";
  resp += ".box{background:#fff;max-width:440px;margin:0 auto;padding:30px;border-radius:12px;box-shadow:0 4px 6px rgba(0,0,0,0.1);}</style>";
  resp += "</head><body><div class='box'>";
  resp += "<h2 style='color:#00bcd4;margin-top:0;'>Pobieranie aktualizacji...</h2>";
  resp += "<p style='color:#333;font-size:15px;'>Trwa pobieranie nowego firmware i programowanie pamięci Flash.</p>";
  resp += "<p style='color:#777;font-size:13px;'>Proszę nie wyłączać zasilania. Po zakończeniu nastąpi automatyczny restart.</p>";
  resp += "<div style='margin:25px 0;'><div style='display:inline-block;border:4px solid #f3f3f3;border-top:4px solid #00bcd4;border-radius:50%;width:40px;height:40px;animation:spin 1s linear infinite;'></div></div>";
  resp += "<style>@keyframes spin{0%{transform:rotate(0deg);}100%{transform:rotate(360deg);}}</style>";
  resp += "<script>setTimeout(function(){ window.location.href = '/'; }, 22000);</script>";
  resp += "</div></body></html>";
  server.send(200, "text/html; charset=utf-8", resp);

  performGitHubOTA();
}

// --- Obsługa wgrywania pliku aktualizacji OTA ---
void handleUpdateUpload() {
  HTTPUpload& upload = server.upload();
  if (upload.status == UPLOAD_FILE_START) {
    Serial.printf("Rozpoczęto aktualizację OTA: %s\n", upload.filename.c_str());
    if (!Update.begin(UPDATE_SIZE_UNKNOWN)) {
      Update.printError(Serial);
    }
  } else if (upload.status == UPLOAD_FILE_WRITE) {
    if (Update.write(upload.buf, upload.currentSize) != upload.currentSize) {
      Update.printError(Serial);
    }
  } else if (upload.status == UPLOAD_FILE_END) {
    if (Update.end(true)) {
      Serial.printf("Aktualizacja zakończona sukcesem: %u bajtów\nRestart urządzenia...\n", upload.totalSize);
    } else {
      Update.printError(Serial);
    }
  }
}

// --- Lokalny panel WWW do konfiguracji ---
void handleRoot() {
  if (isConfigMode && server.uri() != "/") {
    server.sendHeader("Location", String("http://") + WiFi.softAPIP().toString(), true);
    server.send(302, "text/plain", "");
    return;
  }

  String titleName = isConfigMode ? "P1T1X1 Czujnik Obecności" : base_device_name;

  Serial.println("Skanowanie sieci Wi-Fi...");
  int n = WiFi.scanNetworks();
  Serial.println("Skanowanie zakończone.");

  String html = "<!DOCTYPE html><html><head><meta charset='UTF-8'>";
  html += "<meta name='viewport' content='width=device-width, initial-scale=1'>";
  html += "<title>Konfiguracja " + titleName + "</title>";
  html += "<style>";
  html += ":root { --bg-color: #f0f2f5; --card-bg: #ffffff; --text-color: #333; --primary: #00bcd4; --accent: #ff9800; }";
  html += "body { font-family: -apple-system, BlinkMacSystemFont, 'Segoe UI', Roboto, Helvetica, Arial, sans-serif; background: var(--bg-color); color: var(--text-color); margin: 0; padding: 20px; display: flex; justify-content: center; }";
  html += ".container { width: 100%; max-width: 480px; }";
  html += ".logo-box { text-align: center; background: #111; padding: 20px; border-radius: 12px; margin-bottom: 20px; box-shadow: 0 4px 6px rgba(0,0,0,0.1); }";
  html += ".card { background: var(--card-bg); padding: 20px; margin-bottom: 15px; border-radius: 12px; box-shadow: 0 4px 6px rgba(0,0,0,0.05); }";
  html += "h3 { margin-top: 0; font-size: 16px; color: #555; border-bottom: 2px solid #f0f0f0; padding-bottom: 8px; }";
  html += ".status-box { font-size: 15px; font-weight: 600; text-align: center; padding: 12px; border-radius: 8px; margin: 8px 0; transition: all 0.3s ease; }";
  html += ".detected { background: #d1e7dd; color: #0f5132; border: 1px solid #badbcc; }";
  html += ".clear { background: #f8f9fa; color: #6c757d; border: 1px solid #dee2e6; }";
  html += ".info-text { font-size: 14px; margin: 6px 0; color: #444; }";
  html += "input[type=range] { width: 100%; margin: 15px 0 5px 0; accent-color: var(--primary); }";
  html += "input[type=text], input[type=password], input[type=number], input[type=file], select { width: 100%; padding: 10px; border: 1px solid #ccc; border-radius: 6px; box-sizing: border-box; font-size: 14px; margin-bottom: 10px; background: #fff; }";
  html += "label { font-size: 13px; color: #666; display: block; margin-bottom: 3px; }";
  html += ".val { font-weight: bold; color: var(--primary); float: right; }";
  html += "button { background: #198754; color: white; padding: 14px 20px; border: none; border-radius: 8px; font-size: 16px; font-weight: bold; width: 100%; cursor: pointer; transition: background 0.2s; box-shadow: 0 2px 4px rgba(25,135,84,0.3); }";
  html += "button:hover { background: #157347; }";
  html += ".badge-new { background: #d1e7dd; color: #0f5132; border: 1px solid #badbcc; padding: 12px; border-radius: 8px; margin: 12px 0; text-align: center; }";
  html += ".badge-info { background: #cff4fc; color: #055160; border: 1px solid #b6effb; padding: 12px; border-radius: 8px; margin: 12px 0; text-align: center; }";
  html += ".badge-err { background: #f8d7da; color: #842029; border: 1px solid #f5c2c7; padding: 12px; border-radius: 8px; margin: 12px 0; text-align: center; font-size: 13px; }";
  html += "</style>";

  if (!isConfigMode) {
    html += "<script>";
    html += "setInterval(function() {";
    html += "  fetch('/status').then(res => res.json()).then(data => {";
    html += "    let motionBox = document.getElementById('motionBox');";
    html += "    let presBox = document.getElementById('presBox');";
    html += "    if(data.motion) {";
    html += "      motionBox.className = 'status-box detected';";
    html += "      motionBox.innerHTML = '⚡ RUCH WYKRYTY (' + data.moveDist + ' cm)';";
    html += "    } else {";
    html += "      motionBox.className = 'status-box clear';";
    html += "      motionBox.innerHTML = 'Brak ruchu';";
    html += "    }";
    html += "    if(data.presence) {";
    html += "      presBox.className = 'status-box detected';";
    html += "      presBox.innerHTML = '👤 OBECNOŚĆ WYKRYTA (' + data.statDist + ' cm)';";
    html += "    } else {";
    html += "      presBox.className = 'status-box clear';";
    html += "      presBox.innerHTML = 'Brak obecności';";
    html += "    }";
    html += "    let fsmEl = document.getElementById('fsmStat');";
    html += "    if(fsmEl) fsmEl.innerText = data.fsmState + ' | EMA: ' + data.stillEma + ' | ' + data.reason;";
    html += "    document.getElementById('wifiStat').innerText = data.wifiStatus;";
    html += "    let rssiElem = document.getElementById('wifiRssi');";
    html += "    let rssi = data.wifiRssi;";
    html += "    rssiElem.innerText = rssi + ' dBm';";
    html += "    if (rssi === 0) {";
    html += "      rssiElem.style.color = '#6c757d';";
    html += "    } else if (rssi >= -65) {";
    html += "      rssiElem.style.color = '#198754';";
    html += "    } else if (rssi >= -75) {";
    html += "      rssiElem.style.color = '#fd7e14';";
    html += "    } else {";
    html += "      rssiElem.style.color = '#dc3545';";
    html += "    }";
    html += "    document.getElementById('mqttStat').innerText = data.mqttStatus;";
    html += "  });";
    html += "}, 500);";
    html += "</script>";
  }
  
  html += "</head><body>";
  html += "<div class='container'>";
  
  html += "<div class='logo-box'>";
  html += "<svg width='100' height='85' viewBox='0 0 200 170'>";
  html += "<path d='M100 10 L180 70 V155 H20 V70 Z' fill='none' stroke='#00bcd4' stroke-width='12' stroke-linejoin='round'/>";
  html += "<path d='M80 95 C80 70 120 70 120 95 C120 110 105 115 105 130 H95 C95 115 80 110 80 95 Z' fill='#ff9800'/>";
  html += "<rect x='93' y='133' width='14' height='6' fill='#ff9800'/>";
  html += "<rect x='95' y='142' width='10' height='5' fill='#ff9800'/>";
  html += "<rect x='97' y='150' width='6' height='4' fill='#ff9800'/>";
  html += "<line x1='60' y1='65' x2='45' y2='55' stroke='#ff9800' stroke-width='6' stroke-linecap='round'/>";
  html += "<line x1='140' y1='65' x2='155' y2='55' stroke='#ff9800' stroke-width='6' stroke-linecap='round'/>";
  html += "<line x1='50' y1='95' x2='30' y2='95' stroke='#ff9800' stroke-width='6' stroke-linecap='round'/>";
  html += "<line x1='150' y1='95' x2='170' y2='95' stroke='#ff9800' stroke-width='6' stroke-linecap='round'/>";
  html += "<line x1='65' y1='40' x2='55' y2='25' stroke='#ff9800' stroke-width='6' stroke-linecap='round'/>";
  html += "<line x1='135' y1='40' x2='145' y2='25' stroke='#ff9800' stroke-width='6' stroke-linecap='round'/>";
  html += "<line x1='100' y1='30' x2='100' y2='12' stroke='#ff9800' stroke-width='6' stroke-linecap='round'/>";
  html += "</svg>";
  html += "<div style='font-size: 20px; font-weight: 800; color: #ff9800; letter-spacing: 1px; margin-top: 5px;'>SMART DOM 2.0</div>";
  html += "<div style='width: 100%; height: 2px; background-color: #00bcd4; margin: 6px 0;'></div>";
  html += "<div style='font-size: 12px; color: #00bcd4; font-weight: 600;'>Smart to dobry start</div>";
  html += "</div>";

  if (isConfigMode) {
    html += "<div class='card' style='background: #fff3cd; color: #856404;'>";
    html += "<h3>Tryb Konfiguracji Awaryjnej (AP)</h3>";
    html += "<p style='font-size:13px; margin:0;'>Brak połączenia z domową siecią Wi-Fi. Wybierz sieć z listy lub skonfiguruj dane poniżej.</p>";
    html += "</div>";
  } else {
    html += "<div class='card'>";
    html += "<h3>Status i Diagnostyka (" + base_device_name + ")</h3>";
    html += "<div id='presBox' class='status-box clear'>Obecność: Łączenie...</div>";
    html += "<div id='motionBox' class='status-box clear'>Ruch: Łączenie...</div>";
    html += "<p class='info-text'><b>Maszyna stanów:</b> <span id='fsmStat'>...</span></p>";
    html += "<p class='info-text'><b>Wi-Fi:</b> <span id='wifiStat'>Sprawdzanie...</span></p>";
    html += "<p class='info-text'><b>Siła sygnału:</b> <span id='wifiRssi' style='font-weight: bold;'>...</span></p>";
    html += "<p class='info-text'><b>MQTT:</b> <span id='mqttStat'>Sprawdzanie...</span></p>";
    html += "</div>";
  }

  html += "<div class='card' style='border-left: 4px solid #00bcd4;'>";
  html += "<h3>Autokalibracja Tła Radaru</h3>";
  html += "<p style='font-size: 12px; color: #555; line-height: 1.4;'>";
  html += "<b>Jak przeprowadzić kalibrację:</b><br>";
  html += "1. Upewnij się, że w pomieszczeniu <b>nikogo nie ma</b>.<br>";
  html += "2. Kliknij przycisk poniżej.";
  html += "</p>";
  html += "<a href='/calibrate' onclick='return confirm(\"Czy na pewno chcesz rozpocząć kalibrację? Upewnij się, że pomieszczenie jest puste.\");'>";
  html += "<button type='button' style='background: #00bcd4;'>Uruchom Kalibrację Tła</button>";
  html += "</a>";
  html += "</div>";

  html += "<form action='/save' method='GET'>";
  
  html += "<div class='card'>";
  html += "<h3>Nazwa Urządzenia</h3>";
  html += "<input type='text' name='new_name' value='" + base_device_name + "'>";
  html += "</div>";

  html += "<div class='card'>";
  html += "<h3>Konfiguracja Wi-Fi</h3>";
  html += "<label>Wybierz sieć Wi-Fi:</label>";
  html += "<select name='wifi_s'>";
  if (n == 0) {
    html += "<option value='" + wifi_ssid + "'>Brak sieci w zasięgu (użyj obecnej)</option>";
  } else {
    for (int i = 0; i < n; ++i) {
      String ssidName = WiFi.SSID(i);
      long rssiVal = WiFi.RSSI(i);
      String selectedStr = (ssidName == wifi_ssid) ? " selected" : "";
      html += "<option value='" + ssidName + "'" + selectedStr + ">" + ssidName + " (" + String(rssiVal) + " dBm)</option>";
    }
  }
  html += "</select>";
  html += "<label>Lub wpisz nazwę sieci ręcznie (SSID):</label>";
  html += "<input type='text' name='wifi_s_manual' placeholder='Jeśli inna, wpisz tutaj...' value=''>";
  html += "<label>Hasło sieci:</label>";
  html += "<input type='password' name='wifi_p' value='" + wifi_password + "'>";
  html += "</div>";

  html += "<div class='card'>";
  html += "<h3>Konfiguracja MQTT</h3>";
  html += "<label>Adres IP / Host serwera:</label>";
  html += "<input type='text' name='mqtt_srv' value='" + mqtt_server + "'>";
  html += "<label>Port:</label>";
  html += "<input type='number' name='mqtt_prt' value='" + String(mqtt_port) + "'>";
  html += "<label>Użytkownik:</label>";
  html += "<input type='text' name='mqtt_usr' value='" + mqtt_user + "'>";
  html += "<label>Hasło:</label>";
  html += "<input type='password' name='mqtt_pwd' value='" + mqtt_password + "'>";
  html += "</div>";

  html += "<div class='card'>";
  html += "<h3>Zasięgi Detekcji Radaru</h3>";
  html += "<label>Maks. zasięg Ruchu: <span id='val_mg' class='val'>" + String(maxMovingCm) + " cm</span></label>";
  html += "<input type='range' min='0' max='600' step='10' name='max_mg_cm' value='" + String(maxMovingCm) + "' oninput='document.getElementById(\"val_mg\").innerText=this.value+\" cm\"'>";
  html += "<br><br>";
  html += "<label>Maks. zasięg Obecności: <span id='val_sg' class='val'>" + String(maxStationaryCm) + " cm</span></label>";
  html += "<input type='range' min='0' max='600' step='10' name='max_sg_cm' value='" + String(maxStationaryCm) + "' oninput='document.getElementById(\"val_sg\").innerText=this.value+\" cm\"'>";
  html += "</div>";

  html += "<div class='card'>";
  html += "<h3>Filtr Obecności Łazienkowej (FSM + EMA)</h3>";
  html += "<p style='font-size: 12px; color: #555; margin-top: 0;'>Maszyna stanów (EMPTY / ACTIVE / PENDING_OFF) z histerezą energii statycznej i asymetrycznym podtrzymaniem.</p>";

  html += "<label>Filtr anty-szpilkowy wejścia (ms):</label>";
  html += "<input type='number' name='enter_deb' value='" + String(cfg.enter_debounce_ms) + "' min='0' max='2000' step='10'>";
  html += "<small style='color: #666; display: block; margin-top: -6px; margin-bottom: 10px;'>Zalecane 150-250 ms — eliminuje pojedyncze szpilki bez opóźniania wejścia.</small>";

  html += "<label>Próg wejścia energii statycznej (STILL_ENTER): <span id='val_se' class='val'>" + String(cfg.still_enter_threshold) + "</span></label>";
  html += "<input type='range' min='10' max='100' step='1' name='still_enter' value='" + String(cfg.still_enter_threshold) + "' oninput='document.getElementById(\"val_se\").innerText=this.value'>";
  html += "<br><br>";

  html += "<label>Próg podtrzymania / histerezy (STILL_EXIT): <span id='val_sx' class='val'>" + String(cfg.still_exit_threshold) + "</span></label>";
  html += "<input type='range' min='5' max='95' step='1' name='still_exit' value='" + String(cfg.still_exit_threshold) + "' oninput='document.getElementById(\"val_sx\").innerText=this.value'>";
  html += "<small style='color: #666; display: block; margin-top: 2px; margin-bottom: 10px;'>Niższy niż próg wejścia — utrzymuje światło w trakcie bezruchu.</small>";

  html += "<label>Wygładzanie EMA dla energii statycznej (alpha): <span id='val_ema' class='val'>" + String(cfg.ema_alpha, 2) + "</span></label>";
  html += "<input type='range' min='0.05' max='1.00' step='0.05' name='ema_alpha' value='" + String(cfg.ema_alpha, 2) + "' oninput='document.getElementById(\"val_ema\").innerText=parseFloat(this.value).toFixed(2)'>";
  html += "<br><br>";

  html += "<label>Czas przedłużenia sygnału po impulsie (sekundy):</label>";
  html += "<input type='number' name='sig_ext' value='" + String(cfg.signal_extend_ms / 1000) + "' min='0' max='60'>";
  html += "<small style='color: #666; display: block; margin-top: -6px; margin-bottom: 10px;'>Krótkie przedłużenie stanu ACTIVE po każdym wykryciu ruchu/obecności (domyślnie 2 s).</small>";

  html += "<label>Podtrzymanie wyjścia — sygnał stabilny (sekundy):</label>";
  html += "<input type='number' name='hold_norm' value='" + String(cfg.hold_normal_ms / 1000) + "' min='1' max='300'>";
  html += "<small style='color: #666; display: block; margin-top: -6px; margin-bottom: 10px;'>Zalecane 12-20 s, gdy przed wyjściem sygnał był mocny i stabilny.</small>";

  html += "<label>Podtrzymanie wyjścia — sygnał słaby/prysznic (sekundy):</label>";
  html += "<input type='number' name='hold_weak' value='" + String(cfg.hold_weak_ms / 1000) + "' min='1' max='600'>";
  html += "<small style='color: #666; display: block; margin-top: -6px; margin-bottom: 10px;'>Zalecane 35-60 s, gdy przed spadkiem energia była graniczna (np. strefa prysznica).</small>";

  html += "<label>Heartbeat MQTT (sekundy):</label>";
  html += "<input type='number' name='hb_sec' value='" + String(cfg.heartbeat_ms / 1000) + "' min='0' max='300'>";
  html += "<small style='color: #666; display: block; margin-top: -6px;'>Okresowe odświeżanie stanu w MQTT (zalecane 30-60 s, 0 = wyłączony).</small>";
  html += "</div>";

  html += "<button type='submit'>Zapisz ustawienia</button>";
  html += "</form>";

  html += "<div class='card' id='ota' style='border-left: 4px solid #00bcd4; margin-top: 15px;'>";
  html += "<h3>Aktualizacja Oprogramowania (OTA)</h3>";
  html += "<p style='font-size: 13px; color: #333; margin-bottom: 8px;'><b>Obecna wersja:</b> <span style='color: #00bcd4; font-weight: bold;'>" + String(BUILD_VERSION) + "</span></p>";

  if (otaCheckPerformed) {
    if (otaUpdateAvailable) {
      html += "<div class='badge-new'>";
      html += "<b>Dostępna nowa wersja: " + otaLatestVersion + "!</b><br>";
      if (otaLatestNotes.length() > 0) {
        html += "<span style='font-size: 12px; display: block; margin: 5px 0; color: #155724;'>" + otaLatestNotes + "</span>";
      }
      html += "<a href='/do_github_update' onclick='return confirm(\"Czy na pewno chcesz pobrać i zainstalować wersję " + otaLatestVersion + "?\");'>";
      html += "<button type='button' style='background: #198754; margin-top: 8px; padding: 10px 16px; font-size: 14px;'>Pobierz i Zainstaluj aktualizację</button></a>";
      html += "</div>";
    } else if (otaStatusMessage.indexOf("Błąd") != -1 || otaStatusMessage.indexOf("404") != -1) {
      html += "<div class='badge-err'>" + otaStatusMessage + "</div>";
    } else {
      html += "<div class='badge-info'>" + otaStatusMessage + "</div>";
    }
  }

  html += "<a href='/check_update'>";
  html += "<button type='button' style='background: #00bcd4; margin-top: 5px;'>Sprawdź dostępność aktualizacji</button>";
  html += "</a>";

  html += "<details style='margin-top: 15px;'>";
  html += "<summary style='cursor: pointer; color: #888; font-size: 12px;'>Opcje awaryjne (ręczne wgranie pliku .bin)</summary>";
  html += "<div style='padding-top: 10px;'>";
  html += "<form method='POST' action='/update' enctype='multipart/form-data'>";
  html += "<input type='file' name='update' accept='.bin'><br>";
  html += "<button type='submit' style='background: #6c757d; margin-top: 8px; padding: 10px 16px; font-size: 14px;'>Wgraj plik z dysku</button>";
  html += "</form>";
  html += "</div>";
  html += "</details>";
  html += "</div>";

  html += "</div></body></html>";
  
  WiFi.scanDelete();
  server.send(200, "text/html; charset=utf-8", html);
}

void handleApiStatus() {
  if (isConfigMode) {
    server.send(200, "application/json", "{\"motion\":false,\"presence\":false,\"moveDist\":0,\"statDist\":0,\"wifiStatus\":\"Tryb AP (Hotspot)\",\"wifiRssi\":0,\"mqttStatus\":\"Nieaktywny\"}");
    return;
  }

  bool presenceValid = last_presence;
  bool motionValid = last_motion;

  int moveDist = motionValid ? cachedMoveDist : 0;
  int statDist = presenceValid ? cachedStatDist : 0;

  String wifiStatusStr = (WiFi.status() == WL_CONNECTED) ? "Połączony (" + WiFi.localIP().toString() + ")" : "Rozłączony";
  long rssi = (WiFi.status() == WL_CONNECTED) ? WiFi.RSSI() : 0;
  String mqttStatusStr = client.connected() ? "Połączony (" + mqtt_server + ")" : "Rozłączony";

  String json = "{";
  json += "\"motion\":" + String(motionValid ? "true" : "false") + ",";
  json += "\"presence\":" + String(presenceValid ? "true" : "false") + ",";
  json += "\"moveDist\":" + String(moveDist) + ",";
  json += "\"statDist\":" + String(statDist) + ",";
  json += "\"fsmState\":\"" + String(presenceStateToStr(presenceState)) + "\",";
  json += "\"stillEma\":" + String(still_energy_ema, 1) + ",";
  json += "\"reason\":\"" + String(last_transition_reason) + "\",";
  json += "\"wifiStatus\":\"" + wifiStatusStr + "\",";
  json += "\"wifiRssi\":" + String(rssi) + ",";
  json += "\"mqttStatus\":\"" + mqttStatusStr + "\"";
  json += "}";
  server.send(200, "application/json", json);
}

void handleSave() {
  if (server.hasArg("new_name")) base_device_name = server.arg("new_name");
  
  if (server.hasArg("wifi_s_manual") && server.arg("wifi_s_manual").length() > 0) {
    wifi_ssid = server.arg("wifi_s_manual");
  } else if (server.hasArg("wifi_s")) {
    wifi_ssid = server.arg("wifi_s");
  }

  if (server.hasArg("wifi_p")) wifi_password = server.arg("wifi_p");
  if (server.hasArg("mqtt_srv")) mqtt_server = server.arg("mqtt_srv");
  if (server.hasArg("mqtt_prt")) mqtt_port = server.arg("mqtt_prt").toInt();
  if (server.hasArg("mqtt_usr")) mqtt_user = server.arg("mqtt_usr");
  if (server.hasArg("mqtt_pwd")) mqtt_password = server.arg("mqtt_pwd");
  
  maxMovingCm = server.arg("max_mg_cm").toInt();
  maxStationaryCm = server.arg("max_sg_cm").toInt();

  if (server.hasArg("enter_deb")) cfg.enter_debounce_ms = (uint32_t)constrain(server.arg("enter_deb").toInt(), 0, 2000);
  if (server.hasArg("still_enter")) cfg.still_enter_threshold = (uint8_t)constrain(server.arg("still_enter").toInt(), 5, 100);
  if (server.hasArg("still_exit")) cfg.still_exit_threshold = (uint8_t)constrain(server.arg("still_exit").toInt(), 1, 99);
  if (cfg.still_exit_threshold >= cfg.still_enter_threshold) {
    cfg.still_exit_threshold = (cfg.still_enter_threshold > 5) ? (cfg.still_enter_threshold - 5) : 1;
  }
  if (server.hasArg("ema_alpha")) {
    float a = server.arg("ema_alpha").toFloat();
    if (a < 0.05f) a = 0.05f;
    if (a > 1.0f) a = 1.0f;
    cfg.ema_alpha = a;
  }
  if (server.hasArg("sig_ext")) cfg.signal_extend_ms = (uint32_t)constrain(server.arg("sig_ext").toInt(), 0, 60) * 1000UL;
  if (server.hasArg("hold_norm")) cfg.hold_normal_ms = (uint32_t)constrain(server.arg("hold_norm").toInt(), 1, 300) * 1000UL;
  if (server.hasArg("hold_weak")) cfg.hold_weak_ms = (uint32_t)constrain(server.arg("hold_weak").toInt(), 1, 600) * 1000UL;
  if (server.hasArg("hb_sec")) cfg.heartbeat_ms = (uint32_t)constrain(server.arg("hb_sec").toInt(), 0, 300) * 1000UL;

  if (server.hasArg("gh_repo")) github_repo = server.arg("gh_repo");
  if (server.hasArg("gh_branch")) github_branch = server.arg("gh_branch");
  if (server.hasArg("gh_tok")) github_token = server.arg("gh_tok");

  github_repo.trim();
  github_branch.trim();
  github_token.trim();

  if (maxMovingCm < 0) maxMovingCm = 0; if (maxMovingCm > 600) maxMovingCm = 600;
  if (maxStationaryCm < 0) maxStationaryCm = 0; if (maxStationaryCm > 600) maxStationaryCm = 600;

  preferences.begin("cfg", false);
  preferences.putString("dev_name", base_device_name);
  preferences.putString("wifi_s", wifi_ssid);
  preferences.putString("wifi_p", wifi_password);
  preferences.putString("mqtt_srv", mqtt_server);
  preferences.putInt("mqtt_prt", mqtt_port);
  preferences.putString("mqtt_usr", mqtt_user);
  preferences.putString("mqtt_pwd", mqtt_password);
  preferences.putInt("max_mg_cm", maxMovingCm);
  preferences.putInt("max_sg_cm", maxStationaryCm);
  preferences.putUInt("enter_deb", cfg.enter_debounce_ms);
  preferences.putUChar("still_ent", cfg.still_enter_threshold);
  preferences.putUChar("still_ext", cfg.still_exit_threshold);
  preferences.putFloat("ema_alpha", cfg.ema_alpha);
  preferences.putUInt("sig_ext_ms", cfg.signal_extend_ms);
  preferences.putUInt("hold_norm", cfg.hold_normal_ms);
  preferences.putUInt("hold_weak", cfg.hold_weak_ms);
  preferences.putUInt("hb_ms", cfg.heartbeat_ms);
  preferences.putString("gh_repo", github_repo);
  preferences.putString("gh_branch", github_branch);
  preferences.putString("gh_tok", github_token);
  preferences.end();

  String resp = "<!DOCTYPE html><html><head><meta charset='UTF-8'>";
  resp += "<meta http-equiv='refresh' content='4;url=/'></head>";
  resp += "<body style='font-family: -apple-system, BlinkMacSystemFont, \"Segoe UI\", Roboto, sans-serif; text-align: center; margin-top: 60px; background: #f0f2f5; color: #333;'>";
  resp += "<div style='background: white; max-width: 400px; margin: 0 auto; padding: 30px; border-radius: 12px; box-shadow: 0 4px 6px rgba(0,0,0,0.05);'>";
  resp += "<h2 style='color: #198754; margin-top: 0;'>Zapisano pomyślnie!</h2>";
  resp += "<p style='color: #666;'>Urządzenie zapisuje ustawienia i restartuje się...</p>";
  resp += "<a href='/' style='display: inline-block; background: #198754; color: white; padding: 12px 24px; text-decoration: none; border-radius: 8px; font-weight: bold; margin-top: 20px;'>Wróć do panelu teraz</a>";
  resp += "</div></body></html>";
  
  server.send(200, "text/html; charset=utf-8", resp);
  delay(1500);
  ESP.restart();
}

void setup_wifi() {
  delay(10);
  Serial.begin(115200);
  delay(1000);

  uint64_t chipid = ESP.getEfuseMac();
  char macStr[13];
  sprintf(macStr, "%04X%08X", (uint16_t)(chipid >> 32), (uint32_t)chipid);
  macId = String(macStr);
  
  preferences.begin("cfg", true);
  base_device_name = preferences.getString("dev_name", "");
  wifi_ssid = preferences.getString("wifi_s", "Bartki");
  wifi_password = preferences.getString("wifi_p", "dlaczegofelek");
  mqtt_server = preferences.getString("mqtt_srv", "192.168.1.21");
  mqtt_port = preferences.getInt("mqtt_prt", 1883);
  mqtt_user = preferences.getString("mqtt_usr", "ffdevice");
  mqtt_password = preferences.getString("mqtt_pwd", "ffdevice");
  maxMovingCm = preferences.getInt("max_mg_cm", 300);
  maxStationaryCm = preferences.getInt("max_sg_cm", 300);

  cfg.enter_debounce_ms = preferences.getUInt("enter_deb", 200);
  cfg.still_enter_threshold = preferences.getUChar("still_ent", 45);
  cfg.still_exit_threshold = preferences.getUChar("still_ext", 25);
  cfg.ema_alpha = preferences.getFloat("ema_alpha", 0.25f);
  cfg.signal_extend_ms = preferences.getUInt("sig_ext_ms", 2000);
  cfg.hold_normal_ms = preferences.getUInt("hold_norm", 15000);
  cfg.hold_weak_ms = preferences.getUInt("hold_weak", 45000);
  cfg.heartbeat_ms = preferences.getUInt("hb_ms", 45000);

  if (cfg.ema_alpha < 0.05f || cfg.ema_alpha > 1.0f || isnan(cfg.ema_alpha)) cfg.ema_alpha = 0.25f;
  if (cfg.still_exit_threshold >= cfg.still_enter_threshold) {
    cfg.still_exit_threshold = (cfg.still_enter_threshold > 5) ? (cfg.still_enter_threshold - 5) : 1;
  }

  github_repo = preferences.getString("gh_repo", SECRET_GITHUB_REPO);
  github_branch = preferences.getString("gh_branch", SECRET_GITHUB_BRANCH);
  github_token = preferences.getString("gh_tok", SECRET_GITHUB_TOKEN);
  preferences.end();

  Serial.println("\n--- URUCHAMIANIE URZĄDZENIA ---");
  Serial.print("Próba połączenia z Wi-Fi: ");
  Serial.println(wifi_ssid);

  WiFi.mode(WIFI_STA);
  WiFi.begin(wifi_ssid.c_str(), wifi_password.c_str());

  int attempts = 0;
  while (WiFi.status() != WL_CONNECTED && attempts < 20) {
    delay(500);
    Serial.print(".");
    attempts++;
  }

  if (WiFi.status() != WL_CONNECTED) {
    isConfigMode = true;
    Serial.println("\n[OSTRZEŻENIE] Nie udało się połączyć z Wi-Fi! Uruchamianie trybu AP i Captive Portal...");

    if (base_device_name == "") {
      base_device_name = "p1t1x6 192.168.4.1";
    }

    WiFi.mode(WIFI_AP);
    String apName = "P1T1X1 Czujnik Obecnosci";
    WiFi.softAP(apName.c_str());
    
    dnsServer.start(DNS_PORT, "*", WiFi.softAPIP());
    
    Serial.print("Nazwa sieci konfiguracyjnej: ");
    Serial.println(apName);
    Serial.print("Adres panelu WWW: http://");
    Serial.println(WiFi.softAPIP());
  } else {
    Serial.println("\nPołączono z Wi-Fi!");
    Serial.print("Adres IP urządzenia: ");
    Serial.println(WiFi.localIP());

    if (base_device_name == "") {
      base_device_name = "p1t1x6 " + WiFi.localIP().toString();
    }
    
    String macLower = macId;
    macLower.toLowerCase();
    String hostNameForRouter = getCleanDeviceKey() + "-" + macLower;
    WiFi.setHostname(hostNameForRouter.c_str());
    
    mqtt_server = discoverMqttBroker();
  }
}

void setup() {
  setup_wifi();
  
  client.setBufferSize(2048);
  client.setServer(mqtt_server.c_str(), mqtt_port);
  client.setCallback(mqttCallback);

  server.on("/", handleRoot);
  server.onNotFound(handleRoot);
  server.on("/status", handleApiStatus);
  server.on("/save", handleSave);
  server.on("/calibrate", handleCalibration);
  server.on("/restart", handleRestart);
  server.on("/check_update", handleCheckUpdate);
  server.on("/do_github_update", handleDoGithubUpdate);
  
  server.on("/update", HTTP_POST, []() {
    String resp = "<!DOCTYPE html><html><head><meta charset='UTF-8'>";
    resp += "<meta http-equiv='refresh' content='5;url=/'></head>";
    resp += "<body style='font-family: -apple-system, BlinkMacSystemFont, \"Segoe UI\", Roboto, sans-serif; text-align: center; margin-top: 60px; background: #f0f2f5; color: #333;'>";
    resp += "<div style='background: white; max-width: 400px; margin: 0 auto; padding: 30px; border-radius: 12px; box-shadow: 0 4px 6px rgba(0,0,0,0.05);'>";
    
    if (Update.hasError()) {
      resp += "<h2 style='color: #dc3545; margin-top: 0;'>Aktualizacja nie powiodła się!</h2>";
      resp += "<p style='color: #666;'>Wystąpił błąd podczas wgrywania pliku firmware.</p>";
      resp += "<a href='/' style='display: inline-block; background: #dc3545; color: white; padding: 12px 24px; text-decoration: none; border-radius: 8px; font-weight: bold; margin-top: 20px;'>Wróć do panelu</a>";
    } else {
      resp += "<h2 style='color: #198754; margin-top: 0;'>Zaktualizowano pomyślnie!</h2>";
      resp += "<p style='color: #666;'>Urządzenie restartuje się i za chwilę powróci do pracy...</p>";
      resp += "<a href='/' style='display: inline-block; background: #00bcd4; color: white; padding: 12px 24px; text-decoration: none; border-radius: 8px; font-weight: bold; margin-top: 20px;'>Przejdź do panelu teraz</a>";
    }
    
    resp += "</div></body></html>";
    server.send(200, "text/html; charset=utf-8", resp);
    delay(1000);
    ESP.restart();
  }, handleUpdateUpload);

  server.begin();

  radarSerial.begin(256000, SERIAL_8N1, RADAR_RX_PIN, RADAR_TX_PIN);
  radar.begin(radarSerial);
  delay(1000);
  if (radar.requestCurrentConfiguration()) {
    Serial.printf("[LD2410] Konfiguracja radaru: max_move_gate=%d, max_stat_gate=%d, idle_time=%ds\n",
                  radar.max_moving_gate, radar.max_stationary_gate, radar.sensor_idle_time);
    if (radar.sensor_idle_time > 3) {
      Serial.println("[LD2410] UWAGA: Radar ma ustawiony dlugi czas bezczynnosci. Zalecane 1-2s, aby glowny HOLD realizowal filtr w ESP32.");
    }
  }
}

void loop() {
  if (isConfigMode) {
    dnsServer.processNextRequest();
    server.handleClient();
    return;
  }

  unsigned long now = millis();

  server.handleClient();

  // Nieblokujące odnawianie Wi-Fi (bez delay() w loop())
  if (WiFi.status() != WL_CONNECTED) {
    if (now - lastWifiReconnectAttemptMs >= 5000) {
      lastWifiReconnectAttemptMs = now;
      Serial.println("[WiFi] Brak polaczenia - proba wznowienia...");
      WiFi.reconnect();
    }
  } else {
    // Nieblokujące odnawianie MQTT
    if (!client.connected()) {
      attemptMqttReconnect(now);
    } else {
      client.loop();
    }
  }

  // Ciągły odczyt ramek z UART radaru LD2410
  radar.read();

  // Nieblokująca ewaluacja maszyny stanów co 50 ms (20 Hz)
  if (now - lastRadarTickMs >= RADAR_TICK_INTERVAL_MS) {
    lastRadarTickMs = now;

    if (radar.isConnected()) {
      int rawMoveDist = radar.movingTargetDistance();
      int rawStatDist = radar.stationaryTargetDistance();

      // Wejścia z czujnika z uwzględnieniem limitu zasięgu (target_distance_cm)
      bool moving_detected = (maxMovingCm > 0)
        ? (radar.movingTargetDetected() && (rawMoveDist > 0) && (rawMoveDist <= maxMovingCm))
        : (radar.movingTargetDetected() && (rawMoveDist > 0));
      uint8_t moving_energy = moving_detected ? radar.movingTargetEnergy() : 0;

      bool still_detected = (maxStationaryCm > 0)
        ? (radar.stationaryTargetDetected() && (rawStatDist > 0) && (rawStatDist <= maxStationaryCm))
        : (radar.stationaryTargetDetected() && (rawStatDist > 0));
      uint8_t still_energy = still_detected ? radar.stationaryTargetEnergy() : 0;

      // 1. Filtr EMA dla still_energy (wygładza chwilowe spadki przy bezruchu, nie opóźnia moving_detected)
      still_energy_ema = cfg.ema_alpha * (float)still_energy + (1.0f - cfg.ema_alpha) * still_energy_ema;

      // 2. Aktualizacja osobnych timerów oraz bufora dystansu
      if (moving_detected) {
        last_motion_ms = now;
        if (rawMoveDist > 0) cachedMoveDist = rawMoveDist;
        if (cachedStatDist == 0 && rawMoveDist > 0) cachedStatDist = rawMoveDist;
      }
      if (still_detected && (still_energy >= cfg.still_exit_threshold || still_energy_ema >= (float)cfg.still_exit_threshold)) {
        last_still_ms = now;
        if (rawStatDist > 0) cachedStatDist = rawStatDist;
        if (cachedMoveDist == 0 && rawStatDist > 0) cachedMoveDist = rawStatDist;
      }

      // Próg rozróżniający sygnał stabilny od słabego/granicznego (np. strefa prysznica)
      const float strongStillThreshold = (float)min((int)cfg.still_enter_threshold + 10, 100);
      bool hasStrongStill = still_detected && (still_energy_ema >= strongStillThreshold);
      bool hasEnterStill  = still_detected && (still_energy >= cfg.still_enter_threshold || still_energy_ema >= (float)cfg.still_enter_threshold);
      bool hasKeepStill   = (still_energy_ema >= (float)cfg.still_exit_threshold);

      // Zachowany czas przedłużenia sygnału (chroni przed wejściem w PENDING_OFF przy 1-2s zaniku ramki)
      bool withinSignalExtend = (cfg.signal_extend_ms > 0) &&
        ((last_motion_ms > 0 && (now - last_motion_ms < cfg.signal_extend_ms)) ||
         (last_still_ms  > 0 && (now - last_still_ms  < cfg.signal_extend_ms)));

      PresenceState prevState = presenceState;
      const char* transitionReason = nullptr;

      // 3. Maszyna stanów obecności (EMPTY -> ACTIVE -> PENDING_OFF -> EMPTY)
      switch (presenceState) {
        case PresenceState::EMPTY: {
          bool enterCondition = moving_detected || hasEnterStill;
          if (enterCondition) {
            if (enter_candidate_start_ms == 0) {
              enter_candidate_start_ms = now;
            }
            if (now - enter_candidate_start_ms >= cfg.enter_debounce_ms) {
              presenceState = PresenceState::ACTIVE;
              last_strong_signal_ms = now;
              was_weak_signal = !moving_detected && !hasStrongStill;
              enter_candidate_start_ms = 0;
              transitionReason = moving_detected ? "MOTION" : "STILL_EMA";
            }
          } else {
            enter_candidate_start_ms = 0;
          }
          break;
        }

        case PresenceState::ACTIVE: {
          if (moving_detected) {
            // Priorytet ruchu: natychmiast odświeża stabilną obecność
            last_strong_signal_ms = now;
            was_weak_signal = false;
          } else if (hasStrongStill) {
            last_strong_signal_ms = now;
            was_weak_signal = false;
          } else if (hasKeepStill) {
            // Obecność utrzymana na granicznym/słabym sygnale (np. prysznic)
            was_weak_signal = true;
          } else if (!withinSignalExtend) {
            // Brak pewnego sygnału po czasie przedłużenia -> przejście do PENDING_OFF z asymetrycznym HOLD
            presenceState = PresenceState::PENDING_OFF;
            pending_off_start_ms = now;
            active_hold_ms = was_weak_signal ? cfg.hold_weak_ms : cfg.hold_normal_ms;
            Serial.printf("[FSM] ACTIVE -> PENDING_OFF (sygnal=%s, hold=%lu ms, still_ema=%.1f)\n",
                          was_weak_signal ? "SLABY/GRANICZNY" : "STABILNY",
                          (unsigned long)active_hold_ms,
                          still_energy_ema);
          }
          break;
        }

        case PresenceState::PENDING_OFF: {
          if (moving_detected) {
            // Natychmiastowy powrót do ACTIVE na ruch (omija wygładzanie EMA)
            presenceState = PresenceState::ACTIVE;
            last_strong_signal_ms = now;
            was_weak_signal = false;
            transitionReason = "MOTION";
          } else if (hasKeepStill) {
            // Histereza: powrót do ACTIVE po przekroczeniu niższego progu STILL_EXIT_KEEP
            presenceState = PresenceState::ACTIVE;
            was_weak_signal = !hasStrongStill;
            if (!was_weak_signal) last_strong_signal_ms = now;
            transitionReason = "HYSTERESIS_RECOVER";
          } else if (now - pending_off_start_ms >= active_hold_ms) {
            // Upłynął czas podtrzymania bez ponownego sygnału -> wyłączenie obecności
            presenceState = PresenceState::EMPTY;
            enter_candidate_start_ms = 0;
            cachedStatDist = 0;
            cachedMoveDist = 0;
            transitionReason = "HOLD_EXPIRED";
          }
          break;
        }
      }

      if (transitionReason != nullptr) {
        last_transition_reason = transitionReason;
        Serial.printf("[FSM] Zmiana stanu: %s -> %s | Przyczyna: %s | move=%d(E:%d) still=%d(E:%d, EMA:%.1f)\n",
                      presenceStateToStr(prevState),
                      presenceStateToStr(presenceState),
                      transitionReason,
                      moving_detected ? 1 : 0, (int)moving_energy,
                      still_detected ? 1 : 0, (int)still_energy, still_energy_ema);
      }

      // 4. Wyjście obecności (zarówno ACTIVE jak i PENDING_OFF utrzymują presence=true)
      bool presence = (presenceState != PresenceState::EMPTY);
      bool motion = presence; // Oba kanały spójne dla F&Home, aby światło nie przygasało

      int moveDist = motion ? cachedMoveDist : 0;
      int statDist = presence ? cachedStatDist : 0;

      String current_ip = (WiFi.status() == WL_CONNECTED) ? WiFi.localIP().toString() : String("0.0.0.0");

      static unsigned long lastDistancePublishMs = 0;
      bool presenceChanged = (presence != last_presence || motion != last_motion || current_ip != last_ip);
      bool distChanged = (moveDist != last_moveDist || statDist != last_statDist);
      bool heartbeatDue = (cfg.heartbeat_ms > 0) && (now - last_heartbeat_ms >= cfg.heartbeat_ms);

      if (presenceChanged) {
        lastDistancePublishMs = now;
        last_heartbeat_ms = now;
        last_presence = presence;
        last_motion = motion;
        last_moveDist = moveDist;
        last_statDist = statDist;
        last_ip = current_ip;
        publishPresenceToMqtt(presence, motion, moveDist, statDist, current_ip, last_transition_reason);
      } else if (heartbeatDue) {
        lastDistancePublishMs = now;
        last_heartbeat_ms = now;
        last_moveDist = moveDist;
        last_statDist = statDist;
        publishPresenceToMqtt(presence, motion, moveDist, statDist, current_ip, "HEARTBEAT");
      } else if (distChanged && (now - lastDistancePublishMs >= 1000)) {
        lastDistancePublishMs = now;
        last_moveDist = moveDist;
        last_statDist = statDist;
        if (client.connected()) {
          client.publish(getTopic("dystans_ruchu").c_str(), String(moveDist).c_str());
          client.publish(getTopic("dystans_obecnosci").c_str(), String(statDist).c_str());
        }
      }

      static unsigned long lastSerialPrint = 0;
      if (now - lastSerialPrint >= 1000) {
        lastSerialPrint = now;
        unsigned long holdRemMs = 0;
        if (presenceState == PresenceState::PENDING_OFF && now - pending_off_start_ms < active_hold_ms) {
          holdRemMs = active_hold_ms - (now - pending_off_start_ms);
        }
        Serial.printf("[RS] Stan: %s (presence=%s, holdRem=%lus) | EMA=%.1f (rawS=%d, detS=%d, distS=%dcm) | rawM=%d (detM=%d, distM=%dcm) | Reason=%s | RSSI=%d dBm\n",
                      presenceStateToStr(presenceState),
                      presence ? "TRUE" : "FALSE",
                      (unsigned long)(holdRemMs / 1000),
                      still_energy_ema, (int)still_energy, still_detected ? 1 : 0, rawStatDist,
                      (int)moving_energy, moving_detected ? 1 : 0, rawMoveDist,
                      last_transition_reason,
                      WiFi.status() == WL_CONNECTED ? (int)WiFi.RSSI() : 0);
      }
    }
  }
}