#include <Arduino.h>
#include <ESP8266WiFi.h>
#include <ESP8266WebServer.h>
#include <ESP8266mDNS.h>

extern "C" {
  #include <user_interface.h>            // wifi_station_get_connect_status, dhcpc control
}

// ========= USER CONFIG =========
// Your Wi-Fi
const char* WIFI_SSID = "Kirei";
const char* WIFI_PASS = "02122484443";

#define USE_STATIC_FALLBACK true
IPAddress STATIC_IP(192,168,1,222);
IPAddress STATIC_GW(192,168,1,1);
IPAddress STATIC_SN(255,255,255,0);
IPAddress STATIC_DNS1(8,8,8,8);
IPAddress STATIC_DNS2(1,1,1,1);

// ===============================

ESP8266WebServer server(80);
bool mdnsStarted = false;
bool l2Connected = false;

// ---------------- Small UI ----------------
static const char INDEX_HTML[] PROGMEM = R"HTML(
<!doctype html><html lang="en"><head>
<meta charset="utf-8"/><meta name="viewport" content="width=device-width,initial-scale=1"/>
<title>ESP8266 Web Server</title>
<style>
body{font-family:system-ui,Segoe UI,Roboto,Helvetica,Arial,sans-serif;margin:0;padding:2rem;background:#f6f7f9;color:#111}
.card{max-width:720px;margin:0 auto;background:#fff;border-radius:14px;box-shadow:0 6px 24px rgba(0,0,0,.08);padding:1.5rem}
h1{margin:.2rem 0 1rem}code{background:#f0f2f4;padding:.25rem .4rem;border-radius:6px}
.row{display:flex;gap:1rem;flex-wrap:wrap;margin-top:1rem}
.pill{padding:.35rem .6rem;border-radius:999px;background:#eef2ff}.muted{opacity:.7}
button{border:0;border-radius:10px;padding:.6rem 1rem;cursor:pointer}
</style></head><body>
<div class="card">
  <h1>ESP8266 Web Server</h1>
  <div class="muted">This page is served directly from your ESP8266 on your LAN.</div>
  <div class="row">
    <div class="pill">IP: <code id="ip">—</code></div>
    <div class="pill">Uptime: <code id="uptime">—</code></div>
    <div class="pill">Heap: <code id="heap">—</code></div>
  </div>
  <p style="margin-top:1rem"><button id="refresh">Refresh status</button></p>
  <p class="muted">Tip: try <code>http://esp8266.local</code>.</p>
</div>
<script>
async function load(){try{const r=await fetch('/status');const j=await r.json();
ip.textContent=j.ip;uptime.textContent=j.uptime_s+' s';heap.textContent=j.free_heap+' bytes';}catch(e){}}
refresh.addEventListener('click',load);load();
</script></body></html>
)HTML";

// ---------------- HTTP handlers ----------------
void handleRoot(){ server.send_P(200,"text/html",INDEX_HTML); }

void handleStatus(){
  IPAddress ip = WiFi.isConnected()? WiFi.localIP() : WiFi.softAPIP();
  char ipStr[16]; snprintf(ipStr,sizeof(ipStr),"%u.%u.%u.%u",ip[0],ip[1],ip[2],ip[3]);
  String j=F("{\"ip\":\""); j+=ipStr; j+=F("\",\"uptime_s\":"); j+=String(millis()/1000);
  j+=F(",\"free_heap\":"); j+=String(ESP.getFreeHeap()); j+=F("}");
  server.send(200,"application/json",j);
}

void handleNotFound(){
  String m=F("Not Found\n\nURI: "); m+=server.uri();
  m+=F("\nMethod: "); m+=(server.method()==HTTP_GET)?"GET":"POST";
  m+=F("\nArguments: "); m+=server.args(); m+='\n';
  for(uint8_t i=0;i<server.args();i++){ m+=" "+server.argName(i)+": "+server.arg(i)+"\n"; }
  server.send(404,"text/plain",m);
}

// ---------------- Helpers ----------------
const char* encToStr(uint8_t e){
  switch(e){
    case ENC_TYPE_NONE: return "OPEN";
    case ENC_TYPE_WEP:  return "WEP";
    case ENC_TYPE_TKIP: return "WPA/TKIP";
    case ENC_TYPE_CCMP: return "WPA2/CCMP(AES)";
    case ENC_TYPE_AUTO: return "AUTO(WPA/WPA2)";
    default:            return "UNKNOWN";
  }
}
const char* discReasonToStr(uint8_t r){
  switch(r){
    case 201: return "NO_AP_FOUND";
    case 202: return "AUTH_FAIL (pass/WPA mode)";
    case 203: return "ASSOC_FAIL";
    case 204: return "4-way HANDSHAKE TIMEOUT (PMF/WPA3?)";
    case 205: return "BEACON_TIMEOUT";
    case 2:   return "AUTH_EXPIRE";
    case 4:   return "ASSOC_EXPIRE";
    default:  return "OTHER";
  }
}
void printSdkConnectStatus(){
  int s = (int)wifi_station_get_connect_status();
  const char* txt = "UNKNOWN";
  switch(s){
    case 0: txt="IDLE"; break;
    case 1: txt="CONNECTING"; break;
    case 2: txt="WRONG_PASSWORD"; break;
    case 3: txt="NO_AP_FOUND"; break;
    case 4: txt="CONNECT_FAIL"; break;
    case 5: txt="GOT_IP"; break;
  }
  Serial.printf("SDK connect status: %d (%s)\n", s, txt);
}

// --------- DHCP wait / retry / static fallback ----------
bool waitForIP(uint32_t ms){
  uint32_t t0 = millis();
  while(millis()-t0 < ms){
    if (WiFi.status() == WL_CONNECTED) return true;
    delay(250);
  }
  return false;
}

bool tryDhcpRenew(uint32_t ms){
  Serial.println(F("↻ DHCP renew..."));
  wifi_station_dhcpc_stop();
  delay(100);
  wifi_station_dhcpc_start();
  return waitForIP(ms);
}

bool tryStaticFallback(){
#if USE_STATIC_FALLBACK
  Serial.printf("⚙️  Applying static IP fallback %s\n", STATIC_IP.toString().c_str());
  WiFi.config(STATIC_IP, STATIC_GW, STATIC_SN, STATIC_DNS1, STATIC_DNS2);
  delay(50);
  return (WiFi.status() == WL_CONNECTED) || (WiFi.localIP() == STATIC_IP);
#else
  return false;
#endif
}

// ---------------- Wi-Fi join with BSSID lock + DHCP recovery ----------------
uint8_t targetBSSID[6] = {0};
int32_t targetChannel = 0;
bool haveBSSID = false;

void connectWiFi(){
  Serial.setDebugOutput(true);   // show SDK Wi-Fi logs

  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.setAutoConnect(true);
  WiFi.setAutoReconnect(true);
  WiFi.setPhyMode(WIFI_PHY_MODE_11G);
  WiFi.hostname("esp8266");

  // Events
  WiFi.onStationModeConnected([](const WiFiEventStationModeConnected& e){
    l2Connected = true;
    Serial.printf("✔ L2 connected: %s  ch%d  BSSID %02X:%02X:%02X:%02X:%02X:%02X\n",
      e.ssid.c_str(), e.channel, e.bssid[0],e.bssid[1],e.bssid[2],e.bssid[3],e.bssid[4],e.bssid[5]);
  });
  WiFi.onStationModeGotIP([](const WiFiEventStationModeGotIP& e){
    Serial.printf("✔ Got IP: %s  GW: %s\n", e.ip.toString().c_str(), e.gw.toString().c_str());
  });
  WiFi.onStationModeDisconnected([](const WiFiEventStationModeDisconnected& e){
    Serial.printf("✖ Disconnected. reason=%u (%s)\n", e.reason, discReasonToStr(e.reason));
  });

  // Clean start
  WiFi.disconnect(true);
  delay(300);

  // Scan once & capture BSSID/channel
  Serial.printf("\nScanning for SSID \"%s\"...\n", WIFI_SSID);
  int n = WiFi.scanNetworks(false, true);
  for(int i=0;i<n;i++){
    if(WiFi.SSID(i)==WIFI_SSID){
      targetChannel = WiFi.channel(i);
      const uint8_t* b = WiFi.BSSID(i); memcpy(targetBSSID,b,6); haveBSSID = true;
      Serial.printf("Found \"%s\" (RSSI %d dBm, ch %d, enc %s, BSSID %02X:%02X:%02X:%02X:%02X:%02X)\n",
        WIFI_SSID, WiFi.RSSI(i), targetChannel, encToStr(WiFi.encryptionType(i)),
        b[0],b[1],b[2],b[3],b[4],b[5]);
      break;
    }
  }

  // Join (lock to BSSID if known)
  Serial.printf("Connecting to %s", WIFI_SSID);
  if(haveBSSID){
    WiFi.begin(WIFI_SSID, WIFI_PASS, targetChannel, targetBSSID, true);
  }else{
    WiFi.begin(WIFI_SSID, WIFI_PASS);
  }

  // Wait up to 25s for DHCP IP
  if (waitForIP(25000)) {
    Serial.printf("✅ Connected. IP: %s\n", WiFi.localIP().toString().c_str());
    return;
  }

  // If L2 connected but no IP, try a DHCP renew
  if (l2Connected) {
    if (tryDhcpRenew(15000)) {
      Serial.printf("✅ Connected after renew. IP: %s\n", WiFi.localIP().toString().c_str());
      return;
    }
    // As a last resort, static IP (if enabled)
    if (tryStaticFallback()) {
      Serial.printf("✅ Using static IP. IP: %s\n", WiFi.localIP().toString().c_str());
      return;
    }
  }

  // Give up -> fallback AP so the server is reachable
  Serial.printf("❌ Failed. wl_status=%d (WL_DISCONNECTED=%d)\n", (int)WiFi.status(), (int)WL_DISCONNECTED);
  WiFi.printDiag(Serial);
  printSdkConnectStatus();

  WiFi.mode(WIFI_AP);
  WiFi.softAP("ESP8266_Setup");
  Serial.printf("Started fallback AP: ESP8266_Setup  |  IP: %s\n", WiFi.softAPIP().toString().c_str());
}

// ---------------- Arduino lifecycle ----------------
void setup(){
  Serial.begin(115200);
  delay(100);

  connectWiFi();

  if(WiFi.isConnected()){
    if(MDNS.begin("esp8266")){
      mdnsStarted = true;
      MDNS.addService("http","tcp",80);
      Serial.println(F("mDNS started: http://esp8266.local"));
    }
  }

  server.on("/", handleRoot);
  server.on("/status", HTTP_GET, handleStatus);
  server.onNotFound(handleNotFound);
  server.begin();
  Serial.println(F("HTTP server started."));
}

void loop(){
  server.handleClient();
  if(mdnsStarted) MDNS.update();
}
