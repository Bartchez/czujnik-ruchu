#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <PubSubClient.h>
#include <ld2410.h>
#include <Preferences.h>
#include <Update.h>

// --- Wersja kompilacji ---
#define BUILD_VERSION "v7.2-ip-name"

#if __has_include("secrets.h")
#include "secrets.h"
#else
#define SECRET_WIFI_SSID "Bartki"
#define SECRET_WIFI_PASS "dlaczegofelek"
#define SECRET_MQTT_SERVER "192.168.1.21"
#define SECRET_MQTT_PORT 1883
#define SECRET_MQTT_USER "ffdevice"
#define SECRET_MQTT_PASS "ffdevice"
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
// Pin 3 ESP32 -> RX czujnika (TX z perspektywy ESP32)
// Pin 4 ESP32 -> TX czujnika (RX z perspektywy ESP32)
ld2410 radar;
HardwareSerial radarSerial(1); 
#define RADAR_RX_PIN 4 
#define RADAR_TX_PIN 3 

WiFiClient espClient;
PubSubClient client(espClient);
WebServer server(80);
DNSServer dnsServer;
const byte DNS_PORT = 53;
Preferences preferences;

unsigned long lastMsg = 0;
String macId = "";

int maxMovingCm = 300;
int maxStationaryCm = 300;
int presenceHoldTimeSec = 5; // Czas podtrzymania obecności w sekundach

bool isConfigMode = false; // Flaga trybu konfiguracyjnego AP

// Zmienne do optymalizacji MQTT on-change oraz podtrzymania
bool last_presence = false;
bool last_motion = false;
int last_moveDist = -1;
int last_statDist = -1;
String last_ip = "";

unsigned long presenceLostTimestamp = 0;
unsigned long motionLostTimestamp = 0;
int cachedMoveDist = 0;
int cachedStatDist = 0;

// --- Bufor historii (okno przesuwne) dla filtrowania zakłóceń ---
const int FILTER_WINDOW_SIZE = 5;
bool presenceHistory[FILTER_WINDOW_SIZE] = {false};
bool motionHistory[FILTER_WINDOW_SIZE] = {false};
int historyIndex = 0;

// Pomocnicza funkcja do tworzenia czystego identyfikatora z nazwy
String getCleanDeviceKey() {
  String nameKey = base_device_name;
  nameKey.toLowerCase();
  nameKey.replace(" ", "_");
  nameKey.replace(".", "_");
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

  auto publishConfig = [&](String propName, String friendlyName, String unit, String devClass) {
    String entityId = devUniqueId + "_" + propName;
    String configTopic = "homeassistant/sensor/" + entityId + "/config";
    
    client.publish(configTopic.c_str(), "", true);
    delay(20);

    String payload = "{";
    payload += "\"name\": \"" + friendlyName + "\",";
    payload += "\"unique_id\": \"" + entityId + "\",";
    payload += "\"state_topic\": \"" + getTopic(propName) + "\",";
    payload += "\"availability_topic\": \"" + getTopic("availability") + "\"";
    if (unit != "") payload += ", \"unit_of_measurement\": \"" + unit + "\"";
    if (devClass != "") payload += ", \"device_class\": \"" + devClass + "\"";
    payload += ", " + deviceBlock;
    payload += "}";

    client.publish(configTopic.c_str(), payload.c_str(), true);
    delay(50);
  };

  publishConfig("obecnosc", "1. Obecność", "", "occupancy");
  publishConfig("ip", "2. Adres IP", "", "");
  publishConfig("ruch", "3. Ruch", "", "motion");
  publishConfig("dystans_ruchu", "4. Dystans Ruchu", "cm", "");
  publishConfig("dystans_obecnosci", "5. Dystans Obecności", "cm", "");

  Serial.println("[OK] Wysłano Discovery dla: " + device_full_name);
}

void reconnect() {
  while (!client.connected() && !isConfigMode) {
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
      
      // Natychmiastowe wysłanie aktualnego stanu po połączeniu
      client.publish(getTopic("obecnosc").c_str(), last_presence ? "true" : "false");
      client.publish(getTopic("ip").c_str(), WiFi.localIP().toString().c_str());
      client.publish(getTopic("ruch").c_str(), last_motion ? "true" : "false");
      client.publish(getTopic("dystans_ruchu").c_str(), String(cachedMoveDist).c_str());
      client.publish(getTopic("dystans_obecnosci").c_str(), String(cachedStatDist).c_str());

      client.subscribe(getCommandTopic().c_str());
      last_presence = !last_presence;
    } else {
      Serial.print("Błąd rc=");
      Serial.print(client.state());
      Serial.println(" (ponowienie za 5s)");
      delay(5000);
    }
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
  html += "<h3>Zasięgi Detekcji i Logika</h3>";
  html += "<label>Maks. zasięg Ruchu: <span id='val_mg' class='val'>" + String(maxMovingCm) + " cm</span></label>";
  html += "<input type='range' min='0' max='600' step='10' name='max_mg_cm' value='" + String(maxMovingCm) + "' oninput='document.getElementById(\"val_mg\").innerText=this.value+\" cm\"'>";
  html += "<br><br>";
  html += "<label>Maks. zasięg Obecności: <span id='val_sg' class='val'>" + String(maxStationaryCm) + " cm</span></label>";
  html += "<input type='range' min='0' max='600' step='10' name='max_sg_cm' value='" + String(maxStationaryCm) + "' oninput='document.getElementById(\"val_sg\").innerText=this.value+\" cm\"'>";
  html += "<br><br>";
  html += "<label>Czas podtrzymania obecności w MQTT (sekundy):</label>";
  html += "<input type='number' name='hold_time' value='" + String(presenceHoldTimeSec) + "' min='0' max='300'>";
  html += "</div>";

  html += "<button type='submit'>Zapisz ustawienia</button>";
  html += "</form>";

  html += "<div class='card' style='border-left: 4px solid #ff9800; margin-top: 15px;'>";
  html += "<h3>Aktualizacja OTA (Firmware)</h3>";
  html += "<p style='font-size: 13px; color: #333; margin-bottom: 8px;'><b>Obecna wersja oprogramowania:</b> <span style='color: #ff9800; font-weight: bold;'>" + String(BUILD_VERSION) + "</span></p>";
  html += "<p style='font-size: 12px; color: #555; margin-bottom: 10px;'>Wskaż plik skompilowanego oprogramowania (z rozszerzeniem <b>.bin</b>):</p>";
  html += "<form method='POST' action='/update' enctype='multipart/form-data'>";
  html += "<input type='file' name='update' accept='.bin'><br>";
  html += "<button type='submit' style='background: #ff9800; margin-top: 10px;'>Wgraj Aktualizację</button>";
  html += "</form>";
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

  int rawMoveDist = radar.movingTargetDistance();
  int rawStatDist = radar.stationaryTargetDistance();

  int idx1 = (historyIndex - 1 + FILTER_WINDOW_SIZE) % FILTER_WINDOW_SIZE;
  int idx2 = (historyIndex - 2 + FILTER_WINDOW_SIZE) % FILTER_WINDOW_SIZE;
  bool lastTwoPresence = presenceHistory[idx1] || presenceHistory[idx2];
  bool lastTwoMotion = motionHistory[idx1] || motionHistory[idx2];

  bool presenceValid = last_presence ? lastTwoPresence : false;
  bool motionValid = last_motion ? lastTwoMotion : false;

  int moveDist = motionValid ? rawMoveDist : 0;
  int statDist = presenceValid ? rawStatDist : 0;

  String wifiStatusStr = (WiFi.status() == WL_CONNECTED) ? "Połączony (" + WiFi.localIP().toString() + ")" : "Rozłączony";
  long rssi = (WiFi.status() == WL_CONNECTED) ? WiFi.RSSI() : 0;
  String mqttStatusStr = client.connected() ? "Połączony (" + mqtt_server + ")" : "Rozłączony";

  String json = "{";
  json += "\"motion\":" + String(motionValid ? "true" : "false") + ",";
  json += "\"presence\":" + String(presenceValid ? "true" : "false") + ",";
  json += "\"moveDist\":" + String(moveDist) + ",";
  json += "\"statDist\":" + String(statDist) + ",";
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
  if (server.hasArg("hold_time")) presenceHoldTimeSec = server.arg("hold_time").toInt();

  if (maxMovingCm < 0) maxMovingCm = 0; if (maxMovingCm > 600) maxMovingCm = 600;
  if (maxStationaryCm < 0) maxStationaryCm = 0; if (maxStationaryCm > 600) maxStationaryCm = 600;
  if (presenceHoldTimeSec < 0) presenceHoldTimeSec = 0;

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
  preferences.putInt("hold_time", presenceHoldTimeSec);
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
  presenceHoldTimeSec = preferences.getInt("hold_time", 5);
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
  
  client.setBufferSize(512);
  client.setServer(mqtt_server.c_str(), mqtt_port);
  client.setCallback(mqttCallback);

  server.on("/", handleRoot);
  server.onNotFound(handleRoot);
  server.on("/status", handleApiStatus);
  server.on("/save", handleSave);
  server.on("/calibrate", handleCalibration);
  server.on("/restart", handleRestart);
  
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
  radar.requestCurrentConfiguration();
}

void loop() {
  if (isConfigMode) {
    dnsServer.processNextRequest();
    server.handleClient();
    return;
  }

  server.handleClient();

  if (WiFi.status() != WL_CONNECTED) {
    WiFi.reconnect();
    delay(2000);
    return;
  }

  if (!client.connected()) {
    reconnect();
  }
  client.loop();

  radar.read();

  unsigned long now = millis();
  if (now - lastMsg > 100) {
    lastMsg = now;
    if (radar.isConnected()) {
      int rawMoveDist = radar.movingTargetDistance();
      int rawStatDist = radar.stationaryTargetDistance();

      bool hardwarePresenceRaw = (maxStationaryCm > 0) && radar.stationaryTargetDetected() && (rawStatDist <= maxStationaryCm) && (rawStatDist > 0);
      bool hardwareMotionRaw   = (maxMovingCm > 0) && radar.movingTargetDetected() && (rawMoveDist <= maxMovingCm) && (rawMoveDist > 0);
      
      presenceHistory[historyIndex] = hardwarePresenceRaw;
      motionHistory[historyIndex] = hardwareMotionRaw;
      historyIndex = (historyIndex + 1) % FILTER_WINDOW_SIZE;

      int presenceHits = 0;
      int motionHits = 0;
      for (int i = 0; i < FILTER_WINDOW_SIZE; i++) {
        if (presenceHistory[i]) presenceHits++;
        if (motionHistory[i]) motionHits++;
      }

      int idx1 = (historyIndex - 1 + FILTER_WINDOW_SIZE) % FILTER_WINDOW_SIZE;
      int idx2 = (historyIndex - 2 + FILTER_WINDOW_SIZE) % FILTER_WINDOW_SIZE;
      bool lastTwoPresence = presenceHistory[idx1] || presenceHistory[idx2];
      bool lastTwoMotion = motionHistory[idx1] || motionHistory[idx2];

      bool hardwarePresence = last_presence ? lastTwoPresence : (presenceHits >= 3);
      bool hardwareMotion   = last_motion   ? lastTwoMotion   : (motionHits >= 3);

      unsigned long holdTimeMillis = (unsigned long)presenceHoldTimeSec * 1000;

      bool presence = false;
      if (hardwarePresence) {
        presenceLostTimestamp = now;
        presence = true;
        cachedStatDist = rawStatDist;
      } else {
        if (presenceHoldTimeSec > 0 && (now - presenceLostTimestamp < holdTimeMillis)) {
          presence = true; 
        } else {
          presence = false;
          cachedStatDist = 0;
        }
      }

      bool motion = false;
      if (hardwareMotion) {
        motionLostTimestamp = now;
        motion = true;
        cachedMoveDist = rawMoveDist;
      } else {
        if (presenceHoldTimeSec > 0 && (now - motionLostTimestamp < holdTimeMillis)) {
          motion = true; 
        } else {
          motion = false;
          cachedMoveDist = 0;
        }
      }

      int moveDist = motion ? cachedMoveDist : 0;
      int statDist = presence ? cachedStatDist : 0;

      String current_ip = WiFi.localIP().toString();

      if (presence != last_presence || motion != last_motion || moveDist != last_moveDist || statDist != last_statDist || current_ip != last_ip) {
        
        last_presence = presence;
        last_motion = motion;
        last_moveDist = moveDist;
        last_statDist = statDist;
        last_ip = current_ip;

        client.publish(getTopic("obecnosc").c_str(), presence ? "true" : "false");
        client.publish(getTopic("ip").c_str(), current_ip.c_str());
        client.publish(getTopic("ruch").c_str(), motion ? "true" : "false");
        client.publish(getTopic("dystans_ruchu").c_str(), String(moveDist).c_str());
        client.publish(getTopic("dystans_obecnosci").c_str(), String(statDist).c_str());
        
        // Okresowe potwierdzenie dostępności online
        client.publish(getTopic("availability").c_str(), "online", true);
      }
    }
  }
}