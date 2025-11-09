#include <Arduino.h>
#include <ESP8266WiFi.h>
#include <ESP8266WebServer.h>
#include <ESP8266mDNS.h>
#include <LittleFS.h>
#include <time.h>
#include <sys/time.h>
#include "config.h" //wifi id dan password

//config.h example
// #pragma once
// const char* WIFI_SSID = "your_wifi_name";
// const char* WIFI_PASS = "your_wifi_password";
// const char* AP_SSID = "your_ap_name";
// const char* AP_PASS = "your_ap_password";

// ==== Web ====
ESP8266WebServer server(80);
WiFiEventHandler onConnected, onGotIP, onDisconnected;

// ==== GPIO ====
const uint8_t PIN_D1 = D1; // GPIO5

// ==== Clock/Alarms (UTC+7) ====
static const long GMT_OFFSET_SEC = 7 * 3600; // UTC+7
static const long DST_OFFSET_SEC = 0;
bool timeSynced = false; // true after NTP OR manual set via /setTime

// store minutes from midnight, -1 = unused
int onMin[3]  = {-1,-1,-1};
int offMin[3] = {-1,-1,-1};
bool onEn [3] = {false,false,false};
bool offEn[3] = {false,false,false};

int  lastProcessedMinute = -1; // minute we last evaluated

// ===== Helpers =====
static String jsonEscape(const String &s){
  String out; out.reserve(s.length()+8);
  for (size_t i=0;i<s.length();++i){
    char c=s[i];
    if (c=='\\') out+="\\\\";
    else if (c=='"') out+="\\\"";
    else if ((uint8_t)c < 0x20){ char b[7]; snprintf(b,sizeof(b),"\\u%04x",(uint8_t)c); out+=b; }
    else out+=c;
  }
  return out;
}

static int parseHHMM(const String& hhmm){
  if (hhmm.length() != 5 || hhmm[2] != ':') return -1;
  int hh = hhmm.substring(0,2).toInt();
  int mm = hhmm.substring(3,5).toInt();
  if (hh<0||hh>23||mm<0||mm>59) return -1;
  return hh*60 + mm;
}

static String fmtHHMM(int minutes){
  if (minutes < 0) return "";
  int hh = minutes/60, mm = minutes%60;
  char buf[6]; snprintf(buf,sizeof(buf),"%02d:%02d",hh,mm);
  return String(buf);
}

static bool timeValid(){
  // any epoch after 2023-01-01 is "valid"
  return time(nullptr) > 1672531200UL;
}

// ===== Schedule persistence (LittleFS) =====
void saveSchedule(){
  File f = LittleFS.open("/schedules.txt", "w");
  if (!f) return;
  f.printf("ON=%d,%d,%d\n", onMin[0],onMin[1],onMin[2]);
  f.printf("ON_EN=%d,%d,%d\n", onEn[0],onEn[1],onEn[2]);
  f.printf("OFF=%d,%d,%d\n", offMin[0],offMin[1],offMin[2]);
  f.printf("OFF_EN=%d,%d,%d\n", offEn[0],offEn[1],offEn[2]);
  f.close();
}

static void parseLineTriplet(const String& line, const char* key, int* a){
  if (!line.startsWith(key)) return;
  int eq = line.indexOf('=');
  if (eq<0) return;
  String vals = line.substring(eq+1);
  int c1 = vals.indexOf(','), c2 = vals.indexOf(',', c1+1);
  if (c1<0 || c2<0) return;
  a[0] = vals.substring(0,c1).toInt();
  a[1] = vals.substring(c1+1,c2).toInt();
  a[2] = vals.substring(c2+1).toInt();
}
static void parseLineTripletBool(const String& line, const char* key, bool* a){
  int tmp[3] = { (int)a[0], (int)a[1], (int)a[2] };
  parseLineTriplet(line, key, tmp);
  a[0] = tmp[0] != 0; a[1] = tmp[1] != 0; a[2] = tmp[2] != 0;
}

void loadSchedule(){
  onMin[0]=onMin[1]=onMin[2]=-1;
  offMin[0]=offMin[1]=offMin[2]=-1;
  onEn[0]=onEn[1]=onEn[2]=false;
  offEn[0]=offEn[1]=offEn[2]=false;

  File f = LittleFS.open("/schedules.txt", "r");
  if (!f) return;
  while (f.available()){
    String line = f.readStringUntil('\n'); line.trim();
    parseLineTriplet(line,       "ON",      onMin);
    parseLineTripletBool(line,   "ON_EN",   onEn);
    parseLineTriplet(line,       "OFF",     offMin);
    parseLineTripletBool(line,   "OFF_EN",  offEn);
  }
  f.close();
}

// ===== NTP sync on Wi-Fi connect (uses *IPs* to avoid DNS) =====
void startTimeSync(){
  // Google time anycast IPs (UDP/123). If your carrier blocks 123, browser fallback will still set time.
  configTime(GMT_OFFSET_SEC, DST_OFFSET_SEC,
             "216.239.35.0", "216.239.35.4", "216.239.35.8");
  // We'll mark timeSynced once timeValid() becomes true in loop()
}

// ===== Special pulse for ON #3 =====
void pulseOn_1s_off_1s_on() {
  digitalWrite(PIN_D1, HIGH); delay(100);
  digitalWrite(PIN_D1, LOW ); delay(100);
  digitalWrite(PIN_D1, HIGH);
}

// ===== Alarm engine =====
void applyOnOffForMinute(int minuteNow){
  // Handle ON schedules (index 0..2). Index 2 (Waktu 3) does the special pattern.
  for (int i=0;i<3;i++) {
    if (onEn[i] && onMin[i] == minuteNow) {
      if (i == 2) { // Waktu 3
        pulseOn_1s_off_1s_on();
      } else {
        digitalWrite(PIN_D1, HIGH);
      }
    }
  }

  // Handle OFF schedules. OFF still wins if coinciding with ON.
  for (int i=0;i<3;i++) {
    if (offEn[i] && offMin[i] == minuteNow) {
      digitalWrite(PIN_D1, LOW);
    }
  }
}

// ===== HTTP Handlers =====
void sendStaticFile(const String& path, const String& fallbackType="text/plain"){
  if (!LittleFS.exists(path)) { server.send(404, "text/plain", "Not found"); return; }
  String contentType = fallbackType;
  if      (path.endsWith(".html")) contentType="text/html";
  else if (path.endsWith(".css"))  contentType="text/css";
  else if (path.endsWith(".js"))   contentType="application/javascript";
  else if (path.endsWith(".json")) contentType="application/json";
  else if (path.endsWith(".png"))  contentType="image/png";
  else if (path.endsWith(".jpg"))  contentType="image/jpeg";
  else if (path.endsWith(".ico"))  contentType="image/x-icon";
  File f=LittleFS.open(path,"r"); server.streamFile(f,contentType); f.close();
}

void handleRoot(){ sendStaticFile("/index.html","text/html"); }

void handleScan(){
  int n = WiFi.scanNetworks();
  String json = "{\"networks\":[";
  for (int i=0;i<n;i++){
    if (i) json+=',';
    json += "{\"ssid\":\""+ jsonEscape(WiFi.SSID(i)) +"\",\"rssi\":"+ String(WiFi.RSSI(i)) +"}";
  }
  json += "]}";
  WiFi.scanDelete();
  server.send(200, "application/json", json);
}

// GET /gpio           -> {"pin":"D1","gpio":5,"level":0|1}
// GET /gpio?level=high|low
void handleGpio(){
  if (server.hasArg("level")){
    String lvl = server.arg("level");
    bool hi = (lvl=="high"||lvl=="HIGH"||lvl=="1"||lvl=="on"||lvl=="true");
    digitalWrite(PIN_D1, hi?HIGH:LOW);
  }
  int lv = digitalRead(PIN_D1);
  String json = String("{\"pin\":\"D1\",\"gpio\":5,\"level\":") + (lv==HIGH?1:0) + "}";
  server.send(200, "application/json", json);
}

// GET /time -> {"epoch":..., "hhmmss":"HH:MM:SS", "synced":true/false}
void handleTime(){
  time_t now = time(nullptr);
  struct tm t; localtime_r(&now, &t); // UTC+7 by configTime offset
  char buf[9]; snprintf(buf,sizeof(buf),"%02d:%02d:%02d", t.tm_hour, t.tm_min, t.tm_sec);
  String json = String("{\"epoch\":") + String((uint32_t)now) +
                ",\"hhmmss\":\"" + buf + "\"" +
                ",\"synced\":" + (timeSynced?"true":"false") + "}";
  server.send(200, "application/json", json);
}

// GET /setTime?epoch=...  (seconds OR milliseconds) -> sets device clock from browser
void handleSetTime(){
  if (!server.hasArg("epoch")) { server.send(400, "text/plain", "missing epoch"); return; }
  String e = server.arg("epoch");
  // Accept seconds or milliseconds: take first 10 digits as seconds
  String secsStr = e.length() >= 10 ? e.substring(0,10) : e;
  uint32_t secs = (uint32_t) secsStr.toInt();
  if (secs < 946684800UL) { // < 2000-01-01 likely invalid
    server.send(400, "text/plain", "bad epoch");
    return;
  }
  struct timeval tv;
  tv.tv_sec = secs;
  tv.tv_usec = 0;
  settimeofday(&tv, nullptr);
  timeSynced = true;
  handleTime();
}

// GET /schedule -> JSON
void handleGetSchedule(){
  String json = "{\"on\":[";
  for (int i=0;i<3;i++){
    if (i) json += ',';
    json += "{\"time\":\""+ fmtHHMM(onMin[i]) +"\",\"en\":"+(onEn[i]?"true":"false")+"}";
  }
  json += "],\"off\":[";
  for (int i=0;i<3;i++){
    if (i) json += ',';
    json += "{\"time\":\""+ fmtHHMM(offMin[i]) +"\",\"en\":"+(offEn[i]?"true":"false")+"}";
  }
  json += "]}";
  server.send(200, "application/json", json);
}

// POST /schedule (x-www-form-urlencoded)
void handlePostSchedule(){
  const char* keys[] = {"on1","on2","on3","off1","off2","off3"};
  const char* ens [] = {"on1_en","on2_en","on3_en","off1_en","off2_en","off3_en"};

  for (int i=0;i<3;i++){
    if (server.hasArg(keys[i]))   onMin[i] = parseHHMM(server.arg(keys[i]));
    if (server.hasArg(ens[i]))    onEn[i]  = (server.arg(ens[i])=="1");
  }
  for (int i=0;i<3;i++){
    if (server.hasArg(keys[i+3])) offMin[i] = parseHHMM(server.arg(keys[i+3]));
    if (server.hasArg(ens[i+3]))  offEn[i]  = (server.arg(ens[i+3])=="1");
  }
  saveSchedule();
  handleGetSchedule();
}

// Simple health check
void handlePing(){ server.send(200, "text/plain", "pong"); }

// GET /ip -> {"sta":"x.x.x.x","ap":"192.168.4.1"}
void handleIP(){
  String json = String("{\"sta\":\"") + WiFi.localIP().toString() +
                "\",\"ap\":\"" + WiFi.softAPIP().toString() + "\"}";
  server.send(200, "application/json", json);
}

void handleNotFound(){
  String path = server.uri();
  if (path.endsWith("/")) path += "index.html";
  sendStaticFile(path);
}

// ===== SoftAP bring-up (fixed 192.168.4.1) =====
void startSoftAP() {
  // Default SoftAP subnet 192.168.4.0/24; gateway is 192.168.4.1
  WiFi.softAPConfig(IPAddress(192,168,4,1), IPAddress(192,168,4,1),
                    IPAddress(255,255,255,0));
  bool ok = WiFi.softAP(AP_SSID, AP_PASS);
  Serial.printf("SoftAP %s %s  IP: %s\n",
                AP_SSID, ok ? "started" : "FAILED",
                WiFi.softAPIP().toString().c_str());
}

// ===== Arduino =====
void setup(){
  Serial.begin(115200); delay(50);

  if (!LittleFS.begin()) Serial.println("LittleFS.begin() failed");
  else Serial.println("LittleFS mounted");

  pinMode(PIN_D1, OUTPUT);
  digitalWrite(PIN_D1, LOW); // default

  loadSchedule();

  WiFi.persistent(false);
  WiFi.setSleep(false);
  WiFi.setAutoConnect(true);
  WiFi.setAutoReconnect(true);
  Serial.setDebugOutput(false);

  // ---- Run AP+STA simultaneously ----
  WiFi.mode(WIFI_AP_STA);

  // STA via DHCP (robust for Android hotspots)
  WiFi.hostname("esp8266-timer");
  WiFi.config(0U, 0U, 0U); // DHCP on STA

  // Start AP immediately so it's always reachable (192.168.4.1)
  startSoftAP();

  // Station events
  onConnected = WiFi.onStationModeConnected([](const WiFiEventStationModeConnected&){
    Serial.println("Connected to WiFi (STA)");
  });

  onGotIP = WiFi.onStationModeGotIP([](const WiFiEventStationModeGotIP& e){
    Serial.printf("STA IP: %s  GW: %s  MASK: %s\n",
      e.ip.toString().c_str(), e.gw.toString().c_str(), e.mask.toString().c_str());

    startTimeSync();   // NTP
    // Optional mDNS (works on many OS/browsers): http://esp8266-timer.local/
    if (MDNS.begin("esp8266-timer")) {
      MDNS.addService("http", "tcp", 80);
      Serial.println("mDNS started: http://esp8266-timer.local/");
    } else {
      Serial.println("mDNS start failed");
    }
  });

  onDisconnected = WiFi.onStationModeDisconnected([](const WiFiEventStationModeDisconnected&){
    Serial.println("Disconnected from WiFi (STA)");
  });

  Serial.printf("Connecting to %s\n", WIFI_SSID);
  WiFi.begin(WIFI_SSID, WIFI_PASS);

  // HTTP routes
  server.on("/",           HTTP_GET,  handleRoot);
  server.on("/scan",       HTTP_GET,  handleScan);
  server.on("/gpio",       HTTP_GET,  handleGpio);
  server.on("/time",       HTTP_GET,  handleTime);
  server.on("/setTime",    HTTP_GET,  handleSetTime);   // browser fallback time set
  server.on("/schedule",   HTTP_GET,  handleGetSchedule);
  server.on("/schedule",   HTTP_POST, handlePostSchedule);
  server.on("/ping",       HTTP_GET,  handlePing);
  server.on("/ip",         HTTP_GET,  handleIP);
  server.onNotFound(handleNotFound);
  server.begin();
}

void loop(){
  server.handleClient();

  // Mark synced once SNTP succeeded
  if (!timeSynced && timeValid()) timeSynced = true;

  // Alarm engine: evaluate at minute change
  if (timeValid()){
    time_t now = time(nullptr);
    struct tm t; localtime_r(&now, &t);   // UTC+7
    int minuteNow = t.tm_hour*60 + t.tm_min;
    if (minuteNow != lastProcessedMinute){
      applyOnOffForMinute(minuteNow);
      lastProcessedMinute = minuteNow;
    }
  }

  yield();
}
