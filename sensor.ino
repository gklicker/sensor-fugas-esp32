#include <WiFi.h>
#include <WebServer.h>
#include <EEPROM.h>
#include <HTTPClient.h>

// ===== PINS =====
#define PIN_LED      8   // LED integrado del ESP32-C3 mini (activo en LOW)
#define PIN_BOOT     9   // botón BOOT
#define PIN_BATTERY  0   // ADC: batería vía divisor de voltaje 100k:100k (hasta 5V)
#define PIN_SENSOR   1   // ADC: sensor, pull-up 10k desde 3.3V (LOW = fuga)

#define LED_ON   LOW
#define LED_OFF  HIGH

// ===== STRUCTS =====
struct BatData  { int adc; float voltage; int percent; };
struct SensData { int adc; bool leak; };

// ===== CONFIG =====
#define EEPROM_SIZE            512
#define POLL_INTERVAL_DEFAULT  60
#define AP_SSID                "SensorConfig"

typedef struct {
  char api_endpoint[128];
  char wifi_ssid[32];
  char wifi_password[64];
  uint32_t poll_interval_sec;
  uint8_t config_flag;  // 0x42 = configurado
} Config;

Config config;
WebServer server(80);

bool ap_active = false;
unsigned long last_metric_ms = 0;
unsigned long last_serial_ms = 0;
unsigned long last_led_ms    = 0;
bool led_state = false;
bool last_boot_btn = HIGH;
unsigned long boot_press_ms  = 0;
bool reconnecting = false;
unsigned long last_reconnect_ms = 0;

// ===== EEPROM =====
void loadConfig() {
  EEPROM.begin(EEPROM_SIZE);
  EEPROM.get(0, config);
  if (config.config_flag != 0x42) {
    memset(&config, 0, sizeof(config));
    config.poll_interval_sec = POLL_INTERVAL_DEFAULT;
  }
  EEPROM.end();
}

void saveConfig() {
  EEPROM.begin(EEPROM_SIZE);
  config.config_flag = 0x42;
  EEPROM.put(0, config);
  EEPROM.commit();
  EEPROM.end();
}

// ===== JSON PARSER =====
void jsonField(String& json, const char* key, char* out, int max_len) {
  String s = "\"" + String(key) + "\":\"";
  int i = json.indexOf(s);
  if (i == -1) return;
  i += s.length();
  int e = json.indexOf('"', i);
  if (e != -1) json.substring(i, e).toCharArray(out, max_len);
}

void jsonField(String& json, const char* key, String& out) {
  String s = "\"" + String(key) + "\":\"";
  int i = json.indexOf(s);
  if (i == -1) return;
  i += s.length();
  int e = json.indexOf('"', i);
  if (e != -1) out = json.substring(i, e);
}

// ===== SENSORS =====

BatData readBattery() {
  int adc = analogRead(PIN_BATTERY);
  float v_pin = adc * 3.3f / 4095.0f;
  float v_bat = v_pin * 2.0f;   // divisor 100k:100k
  int pct = constrain((int)((v_bat - 3.3f) / (5.0f - 3.3f) * 100.0f), 0, 100);
  return { adc, v_bat, pct };
}

SensData readSensor() {
  long sum = 0;
  for (int i = 0; i < 4; i++) { sum += analogRead(PIN_SENSOR); delay(5); }
  int adc = sum / 4;
  bool leak = adc > 3000;  // promedio mayor a 3000 = fuga
  return { adc, leak };
}

void printSerial() {
  BatData  b = readBattery();
  SensData s = readSensor();
  Serial.printf("[0] BAT   ADC=%-4d  V=%.3fV  PCT=%3d%%\n", b.adc, b.voltage, b.percent);
  Serial.printf("[1] SENS  ADC=%-4d  %s\n", s.adc, s.leak ? "LEAK/WET" : "DRY/OK");
  if (WiFi.status() == WL_CONNECTED) {
    Serial.printf("[W] WiFi OK  RSSI=%ddBm  IP=%s\n", WiFi.RSSI(), WiFi.localIP().toString().c_str());
  } else {
    Serial.println("[W] WiFi disconnected");
  }
}

// ===== LED =====
void tickLed() {
  if (!ap_active) {
    digitalWrite(PIN_LED, LED_OFF);
    return;
  }
  if (millis() - last_led_ms >= 150) {
    led_state = !led_state;
    digitalWrite(PIN_LED, led_state ? LED_ON : LED_OFF);
    last_led_ms = millis();
  }
}

// ===== HTML =====
String buildHTML() {
  return R"HTML(<!DOCTYPE html>
<html>
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>Sensor</title>
<style>
*{box-sizing:border-box;margin:0;padding:0}
body{font-family:Arial,sans-serif;background:#1a1a2e;color:#eee;padding:16px}
h2{color:#00d4ff;margin-bottom:12px;font-size:16px;letter-spacing:1px}
.card{background:#16213e;border-radius:10px;padding:16px;margin-bottom:12px}
.grid{display:grid;grid-template-columns:1fr 1fr;gap:10px}
.stat{background:#0f3460;border-radius:8px;padding:14px;text-align:center}
.lbl{font-size:10px;color:#666;text-transform:uppercase;letter-spacing:1px;margin-bottom:4px}
.val{font-size:26px;font-weight:bold}
.sub{font-size:11px;color:#555;margin-top:3px}
.g{color:#00e676}.r{color:#ff5252}.y{color:#ffd740}
.lang{display:flex;gap:8px;margin-bottom:14px}
.lang button{flex:1;padding:7px;background:#0f3460;border:1px solid #2a2a4a;border-radius:6px;color:#888;cursor:pointer;font-size:13px}
.lang button.on{background:#00d4ff;color:#000;border-color:#00d4ff;font-weight:bold}
label{display:block;font-size:12px;color:#777;margin:12px 0 4px}
input,select{width:100%;padding:10px;background:#0f3460;border:1px solid #2a2a4a;border-radius:6px;color:#eee;font-size:14px}
.row{display:flex;gap:8px}
.row input{flex:1}
.scan-btn{padding:10px 14px;background:#0f3460;border:1px solid #00d4ff;border-radius:6px;color:#00d4ff;cursor:pointer;white-space:nowrap;font-size:13px}
.scan-btn:active{background:#00d4ff;color:#000}
#nets{margin-top:6px;display:none}
.btn{width:100%;padding:12px;margin-top:16px;background:#00d4ff;color:#000;border:none;border-radius:6px;font-size:15px;font-weight:bold;cursor:pointer}
.btn:active{background:#009ab5}
#ts{font-size:10px;color:#333;text-align:right;margin-top:8px}
</style>
</head>
<body>
<div class="lang">
  <button class="on" onclick="setLang('es',this)">🇪🇸 ES</button>
  <button onclick="setLang('ru',this)">🇷🇺 RU</button>
</div>

<div class="card">
  <h2 id="t_state">&#128268; ESTADO</h2>
  <div class="grid">
    <div class="stat">
      <div class="lbl" id="t_bat">Batería</div>
      <div class="val g" id="bp">--%</div>
      <div class="sub" id="bv">--V / ADC --</div>
    </div>
    <div class="stat">
      <div class="lbl" id="t_sens">Sensor</div>
      <div class="val" id="ss">--</div>
      <div class="sub" id="sa">ADC: --</div>
    </div>
    <div class="stat">
      <div class="lbl">WiFi</div>
      <div class="val" id="ws">--</div>
      <div class="sub" id="wr">--</div>
    </div>
    <div class="stat">
      <div class="lbl" id="t_net">Red</div>
      <div class="val" style="font-size:13px;padding-top:6px" id="wn">--</div>
      <div class="sub" id="wi">--</div>
    </div>
  </div>
  <div id="ts"></div>
</div>

<div class="card">
  <h2 id="t_cfg">&#9881; AJUSTES</h2>
  <form onsubmit="save(event)">
    <label id="t_ssid_l">Red WiFi (SSID)</label>
    <div class="row">
      <input id="ssid" placeholder="MyWiFi" required>
      <button type="button" class="scan-btn" id="t_scan" onclick="scan()">&#128246; Buscar</button>
    </div>
    <select id="nets" onchange="document.getElementById('ssid').value=this.value"></select>
    <label id="t_pw_l">Contraseña</label>
    <input id="pw" type="password" placeholder="password">
    <label id="t_ep_l">URL API</label>
    <input id="ep" placeholder="http://server/api/metrics">
    <label id="t_iv_l">Intervalo</label>
    <select id="iv">
      <option value="30" id="o30">30 segundos</option>
      <option value="60" selected id="o60">1 minuto</option>
      <option value="300" id="o300">5 minutos</option>
      <option value="600" id="o600">10 minutos</option>
      <option value="1800" id="o1800">30 minutos</option>
    </select>
    <button class="btn" type="submit" id="t_save">Guardar y reiniciar</button>
  </form>
</div>

<script>
const L={
  es:{t_state:'&#128268; ESTADO',t_bat:'Batería',t_sens:'Sensor',t_net:'Red',t_cfg:'&#9881; AJUSTES',
      t_ssid_l:'Red WiFi (SSID)',t_scan:'&#128246; Buscar',t_pw_l:'Contraseña',t_ep_l:'URL API',
      t_iv_l:'Intervalo',t_save:'Guardar y reiniciar',
      o30:'30 segundos',o60:'1 minuto',o300:'5 minutos',o600:'10 minutos',o1800:'30 minutos',
      leak:'FUGA',dry:'SECO',ok:'OK',no:'NO',scanning:'Buscando...', saved:'Guardado! Reiniciando...'},
  ru:{t_state:'&#128268; СОСТОЯНИЕ',t_bat:'Батарея',t_sens:'Датчик',t_net:'Сеть',t_cfg:'&#9881; НАСТРОЙКИ',
      t_ssid_l:'Сеть WiFi (SSID)',t_scan:'&#128246; Найти',t_pw_l:'Пароль',t_ep_l:'URL API',
      t_iv_l:'Интервал',t_save:'Сохранить и перезагрузить',
      o30:'30 секунд',o60:'1 минута',o300:'5 минут',o600:'10 минут',o1800:'30 минут',
      leak:'ТЕЧЬ',dry:'СУХО',ok:'OK',no:'НЕТ',scanning:'Поиск...', saved:'Сохранено! Перезагрузка...'}
};
let lang='es';
function setLang(l,btn){
  lang=l;
  document.querySelectorAll('.lang button').forEach(b=>b.classList.remove('on'));
  btn.classList.add('on');
  const t=L[l];
  Object.keys(t).forEach(k=>{const el=document.getElementById(k);if(el)el.innerHTML=t[k];});
}
function scan(){
  const btn=document.getElementById('t_scan');
  btn.textContent=L[lang].scanning;
  btn.disabled=true;
  fetch('/scan').then(r=>r.json()).then(nets=>{
    const sel=document.getElementById('nets');
    sel.innerHTML='<option value="">-- '+L[lang].t_ssid_l+' --</option>';
    nets.sort((a,b)=>b.rssi-a.rssi).forEach(n=>{
      const o=document.createElement('option');
      o.value=n.ssid;
      o.textContent=n.ssid+' ('+n.rssi+'dBm)'+(n.enc?'  🔒':'');
      sel.appendChild(o);
    });
    sel.style.display='block';
    btn.innerHTML=L[lang].t_scan;
    btn.disabled=false;
  }).catch(()=>{btn.innerHTML=L[lang].t_scan;btn.disabled=false;});
}
function upd(){
  fetch('/status').then(r=>r.json()).then(d=>{
    const t=L[lang];
    const bp=d.bat_pct,bc=bp>50?'g':bp>20?'y':'r';
    document.getElementById('bp').textContent=bp+'%';
    document.getElementById('bp').className='val '+bc;
    document.getElementById('bv').textContent=d.bat_v.toFixed(3)+'V / ADC '+d.bat_adc;
    const lk=d.leak;
    document.getElementById('ss').textContent=lk?t.leak:t.dry;
    document.getElementById('ss').className='val '+(lk?'r':'g');
    document.getElementById('sa').textContent='ADC: '+d.sen_adc;
    const ok=d.wifi_ok;
    document.getElementById('ws').textContent=ok?t.ok:t.no;
    document.getElementById('ws').className='val '+(ok?'g':'r');
    document.getElementById('wr').textContent=ok?d.rssi+' dBm':'—';
    document.getElementById('wn').textContent=d.ssid||'—';
    document.getElementById('wi').textContent=d.ip||'—';
    document.getElementById('ts').textContent=new Date().toLocaleTimeString();
  }).catch(()=>{});
}
function save(e){
  e.preventDefault();
  fetch('/config',{method:'POST',headers:{'Content-Type':'application/json'},
    body:JSON.stringify({ssid:ssid.value,password:pw.value,endpoint:ep.value,interval:iv.value})
  }).then(()=>alert(L[lang].saved));
}
upd(); setInterval(upd,3000);
</script>
</body>
</html>)HTML";
}

// ===== STATUS JSON =====
String buildStatus() {
  BatData  b = readBattery();
  SensData s = readSensor();
  bool ok = WiFi.status() == WL_CONNECTED;
  String j = "{";
  j += "\"bat_adc\":"  + String(b.adc) + ",";
  j += "\"bat_v\":"    + String(b.voltage, 3) + ",";
  j += "\"bat_pct\":"  + String(b.percent) + ",";
  j += "\"sen_adc\":"  + String(s.adc) + ",";
  j += "\"leak\":"     + String(s.leak ? "true" : "false") + ",";
  j += "\"wifi_ok\":"  + String(ok ? "true" : "false") + ",";
  j += "\"rssi\":"     + String(ok ? WiFi.RSSI() : 0) + ",";
  j += "\"ssid\":\"" + String(config.wifi_ssid) + "\",";
  j += "\"ip\":\"" + (ok ? WiFi.localIP().toString() : String("")) + "\"";
  j += "}";
  return j;
}

// ===== WEB SERVER ROUTES =====
void setupRoutes() {
  server.on("/", HTTP_GET, []() {
    server.send(200, "text/html", buildHTML());
  });

  server.on("/status", HTTP_GET, []() {
    server.send(200, "application/json", buildStatus());
  });

  server.on("/scan", HTTP_GET, []() {
    int n = WiFi.scanNetworks();
    String json = "[";
    for (int i = 0; i < n; i++) {
      if (i > 0) json += ",";
      json += "{\"ssid\":\"" + WiFi.SSID(i) + "\",\"rssi\":" + WiFi.RSSI(i)
           + ",\"enc\":" + (WiFi.encryptionType(i) != WIFI_AUTH_OPEN ? 1 : 0) + "}";
    }
    json += "]";
    WiFi.scanDelete();
    server.send(200, "application/json", json);
  });

  server.on("/config", HTTP_POST, []() {
    if (!server.hasArg("plain")) return;
    String json = server.arg("plain");
    jsonField(json, "ssid",     config.wifi_ssid,      sizeof(config.wifi_ssid));
    jsonField(json, "password", config.wifi_password,   sizeof(config.wifi_password));
    jsonField(json, "endpoint", config.api_endpoint,    sizeof(config.api_endpoint));
    String iv;
    jsonField(json, "interval", iv);
    if (iv.length() > 0) {
      uint32_t v = iv.toInt();
      if (v >= 10) config.poll_interval_sec = v;
    }
    saveConfig();
    server.send(200, "application/json", "{\"ok\":true}");
    delay(500);
    ESP.restart();
  });
}

// ===== AP ON/OFF =====
void startAP() {
  if (ap_active) return;
  WiFi.mode(WIFI_AP_STA);
  WiFi.softAP(AP_SSID, "");
  if (config.config_flag == 0x42 && strlen(config.wifi_ssid) > 0)
    WiFi.begin(config.wifi_ssid, config.wifi_password);
  server.begin();
  ap_active = true;
  Serial.printf("[AP] ON  IP: %s\n", WiFi.softAPIP().toString().c_str());
}

void stopAP() {
  if (!ap_active) return;
  WiFi.softAPdisconnect(false);
  WiFi.mode(WIFI_STA);
  ap_active = false;
  digitalWrite(PIN_LED, LED_OFF);
  Serial.println("[AP] OFF");
}

// ===== METRIC =====
void sendMetric() {
  if (strlen(config.api_endpoint) == 0 || WiFi.status() != WL_CONNECTED) return;
  BatData  b = readBattery();
  SensData s = readSensor();
  String payload = "{";
  payload += "\"battery\":"  + String(b.percent) + ",";
  payload += "\"voltage\":"  + String(b.voltage, 3) + ",";
  payload += "\"leak\":"     + String(s.leak ? "true" : "false") + ",";
  payload += "\"rssi\":"     + String(WiFi.RSSI()) + ",";
  payload += "\"uptime\":"   + String(millis() / 1000);
  payload += "}";
  HTTPClient http;
  http.begin(config.api_endpoint);
  http.addHeader("Content-Type", "application/json");
  int code = http.POST(payload);
  Serial.printf("[HTTP] %d | %s\n", code, payload.c_str());
  http.end();
}

// ===== BOOT BUTTON =====
void tickBoot() {
  bool btn = digitalRead(PIN_BOOT);
  if (last_boot_btn == HIGH && btn == LOW)
    boot_press_ms = millis();
  if (last_boot_btn == LOW && btn == HIGH && millis() - boot_press_ms > 50) {
    Serial.println("[BTN] BOOT -> toggle AP");
    ap_active ? stopAP() : startAP();
  }
  last_boot_btn = btn;
}

// ===== SETUP / LOOP =====
void setup() {
  Serial.begin(115200);
  for (int i = 0; i < 30 && !Serial; i++) delay(100);
  delay(300);
  Serial.println("\n=== SENSOR BOOT ===");

  pinMode(PIN_LED,     OUTPUT);
  pinMode(PIN_BOOT,    INPUT_PULLUP);
  pinMode(PIN_BATTERY, INPUT);
  pinMode(PIN_SENSOR,  INPUT);
  digitalWrite(PIN_LED, LED_OFF);

  loadConfig();
  Serial.printf("[CFG] ssid=%s  interval=%us  flag=0x%02X\n",
    config.wifi_ssid, config.poll_interval_sec, config.config_flag);

  setupRoutes();

  if (config.config_flag == 0x42 && strlen(config.wifi_ssid) > 0) {
    WiFi.mode(WIFI_STA);
    WiFi.begin(config.wifi_ssid, config.wifi_password);
    Serial.print("[WiFi] Connecting");
    for (int i = 0; i < 20 && WiFi.status() != WL_CONNECTED; i++) {
      delay(500); Serial.print(".");
    }
    if (WiFi.status() == WL_CONNECTED) {
      Serial.printf("\n[WiFi] OK  IP=%s  RSSI=%ddBm\n",
        WiFi.localIP().toString().c_str(), WiFi.RSSI());
    } else {
      Serial.println("\n[WiFi] Failed");
    }
  }

  printSerial();
}

void loop() {
  tickBoot();
  tickLed();

  if (ap_active) server.handleClient();

  // Log en serial cada 10 segundos
  if (millis() - last_serial_ms >= 10000) {
    printSerial();
    last_serial_ms = millis();
  }

  // Envío de métricas al servidor
  uint32_t iv_ms = max(config.poll_interval_sec, (uint32_t)10) * 1000UL;
  if (millis() - last_metric_ms >= iv_ms) {
    sendMetric();
    last_metric_ms = millis();
  }

  // Reconexión WiFi automática
  if (config.config_flag == 0x42 && strlen(config.wifi_ssid) > 0
      && WiFi.status() != WL_CONNECTED
      && millis() - last_reconnect_ms > 30000) {
    Serial.println("[WiFi] Reconnecting...");
    WiFi.reconnect();
    last_reconnect_ms = millis();
  }
}
