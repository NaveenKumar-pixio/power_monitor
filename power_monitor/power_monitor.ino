/*
  ============================================================
  ESP32 Power Monitor + DHT11
  - Voltage Sensor (25V) → GPIO 34
  - ACS712 Current Sensor → GPIO 35
  - DHT11 → GPIO 33
  - 16x2 LCD via I2C (SDA=21, SCL=22)
  - Relay: Fan1=26, Fan2=27, Light1=14, Light2=12
  - Web dashboard with Temp & Humidity cards
  - LittleFS: data_log.csv
  ============================================================
*/

#include <Arduino.h>
#include <WiFi.h>
#include <ESPAsyncWebServer.h>
#include <LittleFS.h>
#include <Wire.h>
#include <LiquidCrystal_I2C.h>
#include <DHT.h>
#include <time.h>

// ─── WiFi Credentials ────────────────────────────────────────
const char* WIFI_SSID     = "Power";
const char* WIFI_PASSWORD = "12345678";

// ─── Pin Definitions ─────────────────────────────────────────
#define PIN_VOLTAGE     34
#define PIN_CURRENT     35
#define PIN_DHT         33

#define RELAY_FAN1      26
#define RELAY_FAN2      27
#define RELAY_LIGHT1    14
#define RELAY_LIGHT2    12

// ─── ADC / Sensor Calibration ────────────────────────────────
#define ADC_VREF         3.3f
#define ADC_RESOLUTION   4095.0f
#define VOLT_DIVIDER_R1  30000.0f
#define VOLT_DIVIDER_R2  7500.0f
#define ACS712_SENSITIVITY 0.185f
#define ACS712_ZERO_V    1.65f

// ─── DHT11 Setup ─────────────────────────────────────────────
#define DHTTYPE DHT11
DHT dht(PIN_DHT, DHTTYPE);

// ─── Sampling ────────────────────────────────────────────────
#define SAMPLE_COUNT     50
#define READ_INTERVAL_MS 1000
#define LOG_INTERVAL_MS  5000

// ─── Objects ─────────────────────────────────────────────────
LiquidCrystal_I2C lcd(0x27, 16, 2);
AsyncWebServer server(80);

// ─── Shared State ────────────────────────────────────────────
struct SensorData {
  float voltage;
  float current;
  float power;
  float energy_kwh;
  float temperature;
  float humidity;
  unsigned long timestamp;
};

SensorData latest = {0, 0, 0, 0, 0, 0, 0};
bool relayState[4] = {false, false, false, false};
const uint8_t relayPins[4] = {RELAY_FAN1, RELAY_FAN2, RELAY_LIGHT1, RELAY_LIGHT2};
const char* relayNames[4]  = {"Fan 1", "Fan 2", "Light 1", "Light 2"};

portMUX_TYPE dataMux = portMUX_INITIALIZER_UNLOCKED;

unsigned long lastReadMs  = 0;
unsigned long lastLogMs   = 0;
unsigned long startTimeMs = 0;
float totalEnergyWh = 0.0f;

// ─── Sensor Read Helpers ─────────────────────────────────────
float readADCAvg(uint8_t pin) {
  long sum = 0;
  for (int i = 0; i < SAMPLE_COUNT; i++) {
    sum += analogRead(pin);
    delayMicroseconds(200);
  }
  return (float)sum / SAMPLE_COUNT;
}

float readVoltage() {
  float raw = readADCAvg(PIN_VOLTAGE);
  float vADC = (raw / ADC_RESOLUTION) * ADC_VREF;
  return vADC * (VOLT_DIVIDER_R1 + VOLT_DIVIDER_R2) / VOLT_DIVIDER_R2;
}

float readCurrent() {
  float raw = readADCAvg(PIN_CURRENT);
  float vADC = (raw / ADC_RESOLUTION) * ADC_VREF;
  return (vADC - ACS712_ZERO_V) / ACS712_SENSITIVITY;
}

// ─── CSV Logging ─────────────────────────────────────────────
void initCSV() {
  if (!LittleFS.exists("/data_log.csv")) {
    File f = LittleFS.open("/data_log.csv", "w");
    if (f) {
      f.println("timestamp_ms,voltage_V,current_A,power_W,energy_kwh,temperature_C,humidity_%,fan1,fan2,light1,light2");
      f.close();
    }
  }
}

void logToCSV(SensorData& d) {
  File f = LittleFS.open("/data_log.csv", "a");
  if (!f) return;
  f.printf("%lu,%.3f,%.3f,%.3f,%.6f,%.2f,%.2f,%d,%d,%d,%d\n",
    d.timestamp,
    d.voltage, d.current, d.power, d.energy_kwh,
    d.temperature, d.humidity,
    relayState[0], relayState[1], relayState[2], relayState[3]);
  f.close();
}

// ─── LCD Update ──────────────────────────────────────────────
void updateLCD(SensorData& d) {
  lcd.clear();
  lcd.setCursor(0, 0);
  lcd.printf("V:%.1fV I:%.2fA", d.voltage, d.current);
  lcd.setCursor(0, 1);
  lcd.printf("T:%.1fC H:%.0f%%", d.temperature, d.humidity);
}

// ─── Web HTML - Updated with Temp & Humidity Cards ───────────
const char INDEX_HTML[] PROGMEM = R"rawhtml(
<!DOCTYPE html><html lang="en">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>Power Monitor</title>
<style>
  *{box-sizing:border-box;margin:0;padding:0}
  body{font-family:system-ui,sans-serif;background:#0f1117;color:#e2e8f0;min-height:100vh;padding:20px}
  h1{font-size:1.4rem;font-weight:600;margin-bottom:20px;color:#a78bfa}
  .grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(140px,1fr));gap:12px;margin-bottom:24px}
  .card{background:#1e2130;border:1px solid #2d3148;border-radius:10px;padding:16px;text-align:center}
  .card .label{font-size:0.72rem;color:#94a3b8;text-transform:uppercase;letter-spacing:.05em;margin-bottom:6px}
  .card .value{font-size:1.7rem;font-weight:700;color:#e2e8f0}
  .card .unit{font-size:0.8rem;color:#64748b;margin-left:2px}
  .relays{display:grid;grid-template-columns:1fr 1fr;gap:10px;margin-bottom:24px}
  .relay-btn{display:flex;align-items:center;justify-content:space-between;background:#1e2130;
    border:1px solid #2d3148;border-radius:10px;padding:12px 16px;cursor:pointer;transition:.15s}
  .relay-btn:hover{border-color:#a78bfa}
  .relay-btn .rname{font-size:0.9rem}
  .relay-btn .toggle{width:44px;height:24px;border-radius:12px;background:#374151;position:relative;transition:.2s}
  .relay-btn .toggle.on{background:#7c3aed}
  .relay-btn .toggle::after{content:'';position:absolute;top:2px;left:2px;width:20px;height:20px;
    border-radius:50%;background:#fff;transition:.2s}
  .relay-btn .toggle.on::after{left:22px}
  .actions{display:flex;gap:10px}
  .btn{background:#7c3aed;color:#fff;border:none;border-radius:8px;padding:10px 20px;
    font-size:0.9rem;cursor:pointer;transition:.15s}
  .btn:hover{background:#6d28d9}
  .btn.sec{background:#1e2130;border:1px solid #2d3148;color:#94a3b8}
  .btn.sec:hover{border-color:#a78bfa;color:#e2e8f0}
  #status{font-size:0.75rem;color:#64748b;margin-top:12px}
</style>
</head>
<body>
<h1>⚡ Power Monitor</h1>
<div class="grid">
  <div class="card"><div class="label">Voltage</div><div class="value" id="v">--<span class="unit">V</span></div></div>
  <div class="card"><div class="label">Current</div><div class="value" id="i">--<span class="unit">A</span></div></div>
  <div class="card"><div class="label">Power</div><div class="value" id="p">--<span class="unit">W</span></div></div>
  <div class="card"><div class="label">Energy</div><div class="value" id="e">--<span class="unit">kWh</span></div></div>
  <div class="card"><div class="label">Temperature</div><div class="value" id="t">--<span class="unit">°C</span></div></div>
  <div class="card"><div class="label">Humidity</div><div class="value" id="h">--<span class="unit">%</span></div></div>
</div>
<div class="relays" id="relays">
  <div class="relay-btn" onclick="toggleRelay(0)"><span class="rname">Fan 1</span><div class="toggle" id="r0"></div></div>
  <div class="relay-btn" onclick="toggleRelay(1)"><span class="rname">Fan 2</span><div class="toggle" id="r1"></div></div>
  <div class="relay-btn" onclick="toggleRelay(2)"><span class="rname">Light 1</span><div class="toggle" id="r2"></div></div>
  <div class="relay-btn" onclick="toggleRelay(3)"><span class="rname">Light 2</span><div class="toggle" id="r3"></div></div>
</div>
<div class="actions">
  <button class="btn" onclick="window.location='/download'">⬇ Export CSV</button>
  <button class="btn sec" onclick="clearCSV()">🗑 Clear Log</button>
</div>
<div id="status">Connecting…</div>
<script>
async function fetchStats(){
  try{
    const r=await fetch('/api/stats');
    const d=await r.json();
    document.getElementById('v').innerHTML=d.voltage.toFixed(2)+'<span class="unit">V</span>';
    document.getElementById('i').innerHTML=d.current.toFixed(3)+'<span class="unit">A</span>';
    document.getElementById('p').innerHTML=d.power.toFixed(2)+'<span class="unit">W</span>';
    document.getElementById('e').innerHTML=d.energy_kwh.toFixed(5)+'<span class="unit">kWh</span>';
    document.getElementById('t').innerHTML=d.temperature.toFixed(1)+'<span class="unit">°C</span>';
    document.getElementById('h').innerHTML=d.humidity.toFixed(0)+'<span class="unit">%</span>';
    
    [0,1,2,3].forEach(i=>{
      const el=document.getElementById('r'+i);
      el.classList.toggle('on',d.relays[i]);
    });
    document.getElementById('status').textContent='Last update: '+new Date().toLocaleTimeString();
  }catch(e){document.getElementById('status').textContent='Connection error';}
}
async function toggleRelay(i){
  await fetch('/api/relay?id='+i+'&state=toggle');
  fetchStats();
}
async function clearCSV(){
  if(confirm('Delete all logged data?')){
    await fetch('/api/clearcsv');
    alert('Log cleared.');
  }
}
fetchStats();
setInterval(fetchStats,1000);
</script>
</body></html>
)rawhtml";

// ─── Setup ───────────────────────────────────────────────────
void setup() {
  Serial.begin(115200);

  // Relay pins
  for (int i = 0; i < 4; i++) {
    pinMode(relayPins[i], OUTPUT);
    digitalWrite(relayPins[i], HIGH); // active-low relay
  }

  // DHT11
  dht.begin();

  // I2C LCD
  Wire.begin(21, 22);
  lcd.init();
  lcd.backlight();
  lcd.setCursor(0, 0);
  lcd.print("Power Monitor + DHT");
  lcd.setCursor(0, 1);
  lcd.print("Starting...");

  // LittleFS
  if (!LittleFS.begin(true)) {
    Serial.println("LittleFS mount failed");
  }
  initCSV();

  // WiFi
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  lcd.clear(); lcd.print("Connecting WiFi");
  while (WiFi.status() != WL_CONNECTED) { delay(500); Serial.print("."); }
  Serial.println("\nWiFi: " + WiFi.localIP().toString());
  lcd.clear();
  lcd.setCursor(0, 0); lcd.print("IP:");
  lcd.setCursor(0, 1); lcd.print(WiFi.localIP().toString());
  delay(10000);

  // ─── Web Routes ──────────────────────────────────────────
  server.on("/", HTTP_GET, [](AsyncWebServerRequest* req) {
    req->send_P(200, "text/html", INDEX_HTML);
  });

  // JSON stats with temperature & humidity
  server.on("/api/stats", HTTP_GET, [](AsyncWebServerRequest* req) {
    SensorData d;
    portENTER_CRITICAL(&dataMux);
    d = latest;
    bool rs[4]; for (int i=0;i<4;i++) rs[i]=relayState[i];
    portEXIT_CRITICAL(&dataMux);

    char buf[320];
    snprintf(buf, sizeof(buf),
      "{\"voltage\":%.3f,\"current\":%.3f,\"power\":%.3f,\"energy_kwh\":%.6f,"
      "\"temperature\":%.2f,\"humidity\":%.2f,"
      "\"relays\":[%d,%d,%d,%d]}",
      d.voltage, d.current, d.power, d.energy_kwh,
      d.temperature, d.humidity,
      rs[0], rs[1], rs[2], rs[3]);
    req->send(200, "application/json", buf);
  });

  // Relay control (unchanged)
  server.on("/api/relay", HTTP_GET, [](AsyncWebServerRequest* req) {
    if (!req->hasParam("id") || !req->hasParam("state")) {
      req->send(400, "text/plain", "Missing params"); return;
    }
    int id = req->getParam("id")->value().toInt();
    String st = req->getParam("state")->value();
    if (id < 0 || id > 3) { req->send(400, "text/plain", "Bad id"); return; }

    portENTER_CRITICAL(&dataMux);
    if (st == "toggle") relayState[id] = !relayState[id];
    else if (st == "on")  relayState[id] = true;
    else if (st == "off") relayState[id] = false;
    bool newState = relayState[id];
    portEXIT_CRITICAL(&dataMux);

    digitalWrite(relayPins[id], newState ? LOW : HIGH);
    req->send(200, "text/plain", newState ? "on" : "off");
  });

  server.on("/download", HTTP_GET, [](AsyncWebServerRequest* req) {
    req->send(LittleFS, "/data_log.csv", "text/csv", true);
  });

  server.on("/api/clearcsv", HTTP_GET, [](AsyncWebServerRequest* req) {
    LittleFS.remove("/data_log.csv");
    initCSV();
    req->send(200, "text/plain", "cleared");
  });

  server.begin();
  startTimeMs = millis();
}

// ─── Loop ────────────────────────────────────────────────────
void loop() {
  unsigned long now = millis();

  if (now - lastReadMs >= READ_INTERVAL_MS) {
    lastReadMs = now;

    float v = readVoltage();
    float i = readCurrent();
    float p = v * i;

    float t = dht.readTemperature();
    float h = dht.readHumidity();

    if (isnan(t)) t = 0.0;
    if (isnan(h)) h = 0.0;

    float dtHours = (float)READ_INTERVAL_MS / 3600000.0f;
    totalEnergyWh += (p > 0 ? p : 0) * dtHours;

    portENTER_CRITICAL(&dataMux);
    latest.voltage     = v;
    latest.current     = i;
    latest.power       = p;
    latest.energy_kwh  = totalEnergyWh / 1000.0f;
    latest.temperature = t;
    latest.humidity    = h;
    latest.timestamp   = now;
    portEXIT_CRITICAL(&dataMux);

    updateLCD(latest);
  }

  if (now - lastLogMs >= LOG_INTERVAL_MS) {
    lastLogMs = now;
    SensorData snap;
    portENTER_CRITICAL(&dataMux);
    snap = latest;
    portEXIT_CRITICAL(&dataMux);
    logToCSV(snap);
  }
}