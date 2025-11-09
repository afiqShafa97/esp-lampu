#include <Arduino.h>
#include <ESP8266WiFi.h>
#include <ESP8266WebServer.h>

// ==== WIFI (use your hotspot SSID/PASS here if needed) ====
//  const char* WIFI_SSID = "afiqwifi";           //hotspot ssid
//  const char* WIFI_PASS = "ayamgeprek";     //hotspot pass
const char* WIFI_SSID = "Kirei";         //router ssid
const char* WIFI_PASS = "02122484443"; //router pass

ESP8266WebServer server(80);

// Built-in LED (D1 mini = D4 = GPIO2, active LOW)
const int LED_PIN = 2;

// ---------- headers helper ----------
static inline void closeNoCache() {
  server.sendHeader("Cache-Control","no-cache, no-store, must-revalidate");
  server.sendHeader("Pragma","no-cache");
  server.sendHeader("Expires","0");
  server.sendHeader("Connection","close");
}

// ---------- Simple HTML (inline, small) ----------
static const char INDEX_HTML[] PROGMEM = R"HTML(
<!doctype html><html lang="en"><head>
<meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>ESP8266 Web UI</title>
<style>
  body{font-family:system-ui,Segoe UI,Roboto,Helvetica,Arial,sans-serif;margin:0;padding:2rem;background:#f6f7f9;color:#111}
  .card{max-width:720px;margin:auto;background:#fff;border-radius:12px;box-shadow:0 6px 24px rgba(0,0,0,.08);padding:1.25rem}
  h1{margin:0 0 .75rem} code{background:#eef2ff;padding:.2rem .45rem;border-radius:6px}
  .row{display:flex;gap:.6rem;flex-wrap:wrap;margin:.6rem 0}
  .pill{padding:.35rem .6rem;border-radius:999px;background:#eef2ff}
  button{border:0;border-radius:10px;padding:.6rem 1rem;cursor:pointer}
  .muted{opacity:.7}
</style></head><body>
<div class="card">
  <h1>ESP8266 Web UI</h1>
  <div class="row">
    <div class="pill">IP: <code id="ip">—</code></div>
    <div class="pill">Uptime: <code id="up">—</code></div>
    <div class="pill">Heap: <code id="heap">—</code></div>
  </div>
  <p class="muted">Click Refresh or Blink LED to talk to the ESP.</p>
  <p>
    <button id="refresh">Refresh</button>
    <button id="blink">Blink LED</button>
  </p>
</div>
<script>
async function refresh(){
  try{
    const r = await fetch('/status', {cache:'no-store'});
    const j = await r.json();
    ip.textContent   = j.ip;
    up.textContent   = j.uptime_s + ' s';
    heap.textContent = j.heap + ' B';
  }catch(e){}
}
async function blink(){
  try{
    await fetch('/blink', {cache:'no-store'});
    await refresh();
  }catch(e){}
}
refresh();
document.getElementById('refresh').addEventListener('click', refresh);
document.getElementById('blink').addEventListener('click', blink);
</script></body></html>
)HTML";

// ---------- Handlers ----------
void handleRoot()   { closeNoCache(); server.send_P(200,"text/html",INDEX_HTML); }

void handleHealth() { closeNoCache(); server.send(200,"text/plain","ok"); }

void handleStatus(){
  IPAddress ip = WiFi.localIP();
  char ipStr[16]; snprintf(ipStr,sizeof(ipStr),"%u.%u.%u.%u",ip[0],ip[1],ip[2],ip[3]);
  char buf[160];
  snprintf(buf,sizeof(buf),
           "{\"ip\":\"%s\",\"uptime_s\":%lu,\"heap\":%u}",
           ipStr, (unsigned long)(millis()/1000), ESP.getFreeHeap());
  closeNoCache(); server.send(200,"application/json",buf);
}

void handleBlink(){
  // quick blink (active LOW)
  digitalWrite(LED_PIN, LOW); delay(150); digitalWrite(LED_PIN, HIGH);
  closeNoCache(); server.send(200,"text/plain","blink");
}

void handleFavicon(){ server.send(204); }
void handleNotFound(){ closeNoCache(); server.send(404,"text/plain","not found"); }

// ---------- Wi-Fi (DHCP only; stable) ----------
void connectWiFiDhcp() {
  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.setAutoConnect(true);
  WiFi.setAutoReconnect(true);

  // all zeros = DHCP
  WiFi.config(IPAddress(0,0,0,0), IPAddress(0,0,0,0), IPAddress(0,0,0,0),
              IPAddress(0,0,0,0), IPAddress(0,0,0,0));

  Serial.printf("Connecting (DHCP) to %s", WIFI_SSID);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  for (int i=0;i<60 && WiFi.status()!=WL_CONNECTED; ++i){ delay(500); Serial.print('.'); }
  Serial.println();

  if (WiFi.status()==WL_CONNECTED) {
    Serial.printf("✅ Connected. IP: %s (use this in your browser)\n",
                  WiFi.localIP().toString().c_str());
  } else {
    Serial.println("❌ Failed to connect (check SSID/PASS or hotspot band: must be 2.4 GHz).");
  }
}

// ---------- Arduino ----------
void setup(){
  pinMode(LED_PIN, OUTPUT); digitalWrite(LED_PIN, HIGH); // LED off (active LOW)
  Serial.begin(115200);
  delay(100);

  connectWiFiDhcp();

  server.on("/",            HTTP_GET, handleRoot);
  server.on("/health",      HTTP_GET, handleHealth);
  server.on("/status",      HTTP_GET, handleStatus);
  server.on("/blink",       HTTP_GET, handleBlink);
  server.on("/favicon.ico", HTTP_GET, handleFavicon);
  server.onNotFound(handleNotFound);

  server.begin();
  Serial.println("HTTP server started on :80");
}

void loop(){
  server.handleClient();
  delay(1); // yield to WiFi/TCP
}
