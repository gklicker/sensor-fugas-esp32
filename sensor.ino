// ============================================================================
//  SENSOR DE FUGAS DE AGUA IoT — ESP32-C3 SuperMini
// ============================================================================
//  Proyecto final — Integración Tecnológica, Escuela Da Vinci, 2026
//  Autores: Iushkov, Kobyshev
//
//  Qué hace este firmware:
//  Es un sensor de fugas de agua con ESP32-C3 SuperMini. Lee la batería
//  y un sensor de agua con el ADC. Detecta la fuga con un algoritmo de
//  umbral dinámico (está en leak_detect.h). Después manda las métricas
//  por HTTP a un servidor Home Assistant.
//
//  Funciones principales:
//   - Portal de configuración web (softAP "SensorConfig"). Con esto el
//     usuario pone la red WiFi, la contraseña, la URL del servidor y el
//     intervalo desde el celular. No hace falta compilar de nuevo.
//   - Guarda la configuracion en la EEPROM (memoria flash), para que no
//     se pierde cuando el equipo se apaga.
//   - Detección dinámica de la fuga (con mediana móvil y umbrales), que
//     funciona bien aunque el nivel seco/mojado cambia entre sesiones.
//   - Manda métricas por HTTP a Home Assistant. Si el enlace WiFi queda
//     "zombie" (dice conectado pero no manda nada), se repara solo. Si
//     el WiFi queda trabado del todo, el equipo se reinicia.
//   - Watchdog de tarea (esp_task_wdt): si el firmware se cuelga, esto
//     reinicia el equipo, para que no se queda colgado sin avisar.
// ============================================================================
#include <WiFi.h>          // para conexión STA/AP y el softAP del portal
#include <WebServer.h>     // servidor HTTP chiquito, para el portal web
#include <EEPROM.h>        // para guardar la configuración entre reinicios
#include <HTTPClient.h>    // cliente HTTP, para mandar métricas a Home Assistant
#include <esp_task_wdt.h>  // watchdog: reinicia si loop() se cuelga
#include "leak_detect.h"   // algoritmo que detecta la fuga

// ===== PINES =====
#define PIN_LED      8   // LED del ESP32-C3 SuperMini, viene con la placa (activo en LOW)
#define PIN_BOOT     9   // boton BOOT: con un click prende o apaga el portal de configuración
#define PIN_BATTERY  0   // ADC: tensión de batería, medida con un divisor 100k:100k (hasta 5V)
#define PIN_SENSOR   1   // ADC: sensor de fuga, divisor resistivo (~10k). El agua entre los
                         // contactos baja la resistencia y la lectura SUBE cuando hay fuga
                         // (seco está en ~1900-2500, mojado en 3500 o más; ver leak_detect.h)

#define LED_ON   LOW    // el LED es activo en LOW: prendido = pin en bajo
#define LED_OFF  HIGH

// ===== ESTRUCTURAS =====
// Estructuras chiquitas, solo para devolver los dos valores de cada
// sensor (el valor crudo y el valor ya procesado) juntos, sin usar
// variables globales de más.
struct BatData  { int adc; float voltage; int percent; };  // batería: ADC crudo, voltios, porcentaje
struct SensData { int adc; bool leak; };                    // sensor: ADC crudo y si hay fuga o no

// ===== CONFIGURACIÓN =====
#define EEPROM_SIZE            512              // tamaño de la EEPROM emulada (bytes en flash)
#define POLL_INTERVAL_DEFAULT  60               // cada cuánto se manda métrica, por defecto (segundos)
#define AP_SSID                "SensorConfig"   // nombre de la red WiFi del portal de configuración

// Configuración del equipo. Se lee y se escribe toda junta en la EEPROM.
typedef struct {
  char api_endpoint[128];      // URL del webhook de Home Assistant
  char wifi_ssid[32];          // nombre de la red WiFi de la casa
  char wifi_password[64];      // contraseña de la red WiFi de la casa
  uint32_t poll_interval_sec;  // cada cuánto se manda métrica (segundos)
  uint8_t config_flag;         // 0x42 = ya está configurado (para no usar EEPROM vacía)
} Config;

Config config;            // configuración activa, se carga de la EEPROM en setup()
WebServer server(80);     // servidor HTTP del portal de configuración (puerto 80)

bool ap_active = false;                    // true mientras el portal (softAP) esta prendido
unsigned long last_metric_ms = 0;          // millis() de la última vez que se mandó métrica
unsigned long last_serial_ms = 0;          // millis() del último mensaje por Serial
unsigned long last_led_ms    = 0;          // millis() del último cambio del LED (parpadeo)
bool led_state = false;                    // estado del LED mientras parpadea en modo AP
volatile bool boot_pressed = false;        // bandera que pone la ISR del botón BOOT
volatile unsigned long boot_isr_ms = 0;    // millis() del último click aceptado (anti-rebote)
bool reconnecting = false;                 // guardado para el futuro, todavía no se usa mucho
unsigned long last_reconnect_ms = 0;       // millis() del último intento de reconexión WiFi
int http_fail_count = 0;                   // cuántos POST HTTP fallaron seguidos (dispara la auto-reparación)
int reconnect_attempts = 0;                // reconexiones fallidas seguidas (con 5 seguidas, se reinicia todo el equipo)

// ===== EEPROM =====

// Función: loadConfig. Lee la configuración guardada de la EEPROM.
// Parámetros: ninguno. Retorno: ninguno (escribe en la variable global config).
// Si config_flag no es 0x42, quiere decir que la EEPROM nunca fue usada
// (equipo nuevo, o memoria rota). En ese caso se tira lo leído y se pone
// una configuracion en blanco con el intervalo por defecto, para no
// confiar en bytes de flash que no fueron inicializados nunca.
void loadConfig() {
  EEPROM.begin(EEPROM_SIZE);
  EEPROM.get(0, config);
  if (config.config_flag != 0x42) {
    memset(&config, 0, sizeof(config));
    config.poll_interval_sec = POLL_INTERVAL_DEFAULT;
  }
  EEPROM.end();
}

// Función: saveConfig. Guarda la configuración actual en la EEPROM.
// Parámetros: ninguno. Retorno: ninguno.
// Pone config_flag = 0x42 para que la próxima vez el equipo sepa que la
// EEPROM tiene datos buenos, y no bytes vacíos.
void saveConfig() {
  EEPROM.begin(EEPROM_SIZE);
  config.config_flag = 0x42;
  EEPROM.put(0, config);
  EEPROM.commit();
  EEPROM.end();
}

// ===== PARSER JSON (chiquito) =====
// Este parser es muy simple, no lee JSON completo. Solo busca el patrón
// "key":"value" adentro del texto. Alcanza porque el body que llega a
// /config siempre viene con esa forma (lo genera el HTML del portal), y
// así no hace falta poner una librería JSON grande en un firmware con
// poca memoria.

// Función: jsonField (versión char*). Copia el valor del campo `key` en
// `out`, cortado a `max_len` caracteres si es necesario.
// Parámetros: json (texto de entrada), key (nombre del campo a buscar),
// out (buffer de salida), max_len (tamaño de out).
// Retorno: ninguno. Si el campo `key` no está en `json`, out no se toca
// (así se guarda el valor viejo si el POST no manda ese campo).
void jsonField(String& json, const char* key, char* out, int max_len) {
  String s = "\"" + String(key) + "\":\"";
  int i = json.indexOf(s);
  if (i == -1) return;
  i += s.length();
  int e = json.indexOf('"', i);
  if (e != -1) json.substring(i, e).toCharArray(out, max_len);
}

// Función: jsonField (versión String&). Es igual que la de arriba, pero
// el valor de salida es un String y no un char*.
// Parámetros: json, key — igual que la versión de arriba. out (String de
// salida, por referencia). Retorno: ninguno.
void jsonField(String& json, const char* key, String& out) {
  String s = "\"" + String(key) + "\":\"";
  int i = json.indexOf(s);
  if (i == -1) return;
  i += s.length();
  int e = json.indexOf('"', i);
  if (e != -1) out = json.substring(i, e);
}

// ===== SENSORES =====

// Función: readBattery. Lee la tensión de batería con el divisor 100k:100k.
// Parámetros: ninguno.
// Retorno: BatData, con el ADC crudo, la tensión en voltios y el
// porcentaje de carga (0-100%).
// El divisor corta la tensión a la mitad, por eso se multiplica x2 para
// tener la tensión real de la batería. El porcentaje asume una línea
// recta entre 3.3V (0%) y 5.0V (100%): no es exacto, pero alcanza para
// este proyecto, sin modelar la curva real de descarga.
BatData readBattery() {
  int adc = analogRead(PIN_BATTERY);
  float v_pin = adc * 3.3f / 4095.0f;
  float v_bat = v_pin * 2.0f;   // divisor 100k:100k
  int pct = constrain((int)((v_bat - 3.3f) / (5.0f - 3.3f) * 100.0f), 0, 100);
  return { adc, v_bat, pct };
}

LeakDetector leak_detector;              // el objeto que detecta la fuga (mirar leak_detect.h)
SensData sens_now = {0, false};          // última lectura del sensor, guardada para no leer cada vez
unsigned long last_sense_ms = 0;         // millis() de la última vez que se leyó el sensor

// Función: readSensor. Aquí nosotros leemos el sensor de fuga varias
// veces y devolvemos el promedio, ya pasado por el detector dinámico.
// Parámetros: ninguno.
// Retorno: SensData, con el ADC promedio y el estado de fuga que da
// leak_detector.update().
// Se toman 16 muestras con 2 ms de pausa entre cada una, para sacar el
// ruido de la lectura (el pin del sensor tiene mucho ruido, por el
// contacto físico agua-electrodos). Esto cuesta unos 32 ms por lectura.
SensData readSensor() {
  long sum = 0;
  for (int i = 0; i < 16; i++) { sum += analogRead(PIN_SENSOR); delay(2); }
  int adc = sum / 16;
  return { adc, leak_detector.update(adc) };
}

// Función: printSerial. Manda por Serial el estado de batería, sensor y
// WiFi. Solo sirve para depurar mientras se desarrolla el proyecto.
// Parámetros: ninguno. Retorno: ninguno.
void printSerial() {
  BatData  b = readBattery();
  SensData s = sens_now;
  Serial.printf("[0] BAT   ADC=%-4d  V=%.3fV  PCT=%3d%%\n", b.adc, b.voltage, b.percent);
  Serial.printf("[1] SENS  ADC=%-4d  %s\n", s.adc, s.leak ? "LEAK/WET" : "DRY/OK");
  if (WiFi.status() == WL_CONNECTED) {
    Serial.printf("[W] WiFi OK  RSSI=%ddBm  IP=%s\n", WiFi.RSSI(), WiFi.localIP().toString().c_str());
  } else {
    Serial.println("[W] WiFi disconnected");
  }
}

// ===== LED =====

// Función: tickLed. Hace parpadear el LED mientras el portal de
// configuración (softAP) está prendido, y lo apaga en operación normal.
// Parámetros: ninguno. Retorno: ninguno.
// Se llama en cada vuelta de loop(); el parpadeo se hace comparando
// millis(), sin usar delay(), para no bloquear el resto del loop (el
// servidor web, la lectura del sensor, el envío de métricas, el watchdog).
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

// Función: buildHTML. Arma toda la página del portal de configuración
// (HTML + CSS + JS, todo junto en un string) que se manda en "/".
// Parámetros: ninguno. Retorno: String, con el documento HTML completo.
// Tiene un botón para cambiar idioma ES/RU en el cliente (solo cambia
// el texto, no toca el firmware), pide "/status" cada 3 s para
// actualizar los números en pantalla, y un botón de escaneo que llama a
// "/scan" y llena la lista de redes WiFi disponibles.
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
      <option value="5" id="o5">5 segundos (demo)</option>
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
      o5:'5 segundos (demo)',o30:'30 segundos',o60:'1 minuto',o300:'5 minutos',o600:'10 minutos',o1800:'30 minutos',
      leak:'FUGA',dry:'SECO',ok:'OK',no:'NO',scanning:'Buscando...', saved:'Guardado! Reiniciando...'},
  ru:{t_state:'&#128268; СОСТОЯНИЕ',t_bat:'Батарея',t_sens:'Датчик',t_net:'Сеть',t_cfg:'&#9881; НАСТРОЙКИ',
      t_ssid_l:'Сеть WiFi (SSID)',t_scan:'&#128246; Найти',t_pw_l:'Пароль',t_ep_l:'URL API',
      t_iv_l:'Интервал',t_save:'Сохранить и перезагрузить',
      o5:'5 секунд (демо)',o30:'30 секунд',o60:'1 минута',o300:'5 минут',o600:'10 минут',o1800:'30 минут',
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
let prefilled=false;
function prefill(d){
  if(prefilled)return;
  prefilled=true;
  const f=(id,v)=>{const el=document.getElementById(id);if(!el.value&&v)el.value=v;};
  f('ssid',d.ssid);f('ep',d.ep);
  if(d.iv)document.getElementById('iv').value=d.iv;
}
function upd(){
  fetch('/status').then(r=>r.json()).then(d=>{
    const t=L[lang];
    prefill(d);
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

// ===== JSON DE ESTADO =====

// Función: buildStatus. Arma el JSON que usa el portal web en "/status",
// con el estado de batería, sensor, WiFi y configuración.
// Parámetros: ninguno. Retorno: String, con el JSON.
// El JS del cliente pide esto cada 3 s (polling), para actualizar la
// pantalla.
String buildStatus() {
  BatData  b = readBattery();
  SensData s = sens_now;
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
  j += "\"ep\":\"" + String(config.api_endpoint) + "\",";
  j += "\"iv\":" + String(config.poll_interval_sec) + ",";
  j += "\"ip\":\"" + (ok ? WiFi.localIP().toString() : String("")) + "\"";
  j += "}";
  return j;
}

// ===== RUTAS DEL SERVIDOR WEB =====

// Función: setupRoutes. Registra los handlers HTTP del portal.
// Parámetros: ninguno. Retorno: ninguno. Se llama una sola vez en setup().
//  GET  /        -> página HTML del portal (buildHTML)
//  GET  /status  -> estado actual en JSON (buildStatus), lo pide el cliente cada 3 s
//  GET  /scan    -> lista de redes WiFi que se ven, en JSON
//  POST /config  -> guarda la configuración nueva y reinicia el equipo
void setupRoutes() {
  server.on("/", HTTP_GET, []() {
    server.send(200, "text/html", buildHTML());
  });

  server.on("/status", HTTP_GET, []() {
    server.send(200, "application/json", buildStatus());
  });

  // /scan: si el STA no está conectado, primero se desconecta a
  // propósito, porque WiFi.scanNetworks() puede devolver -2 (error) si
  // hay una conexión STA todavía en curso.
  server.on("/scan", HTTP_GET, []() {
    if (WiFi.status() != WL_CONNECTED) {
      WiFi.disconnect();
      delay(100);
    }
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

  // /config: recibe la configuración nueva del portal, la guarda en la
  // EEPROM y reinicia el equipo, para que arranque ya con esta config.
  // El intervalo mínimo aceptado es 5 s: esto protege contra un valor
  // vacío o mal puesto que dejaría al equipo mandando métricas sin parar.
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
      if (v >= 5) config.poll_interval_sec = v;
    }
    saveConfig();
    server.send(200, "application/json", "{\"ok\":true}");
    delay(500);
    ESP.restart();
  });
}

// ===== PRENDER/APAGAR EL PORTAL (AP) =====

// Función: startAP. Prende el portal de configuración (softAP + servidor
// HTTP).
// Parámetros: ninguno. Retorno: ninguno.
// Usa WIFI_AP_STA (AP y STA los dos al mismo tiempo), para poder seguir
// escaneando redes desde el portal. Si había una conexión STA en curso,
// se corta con WiFi.disconnect() en vez de dejarla seguir: el softAP
// cambia de canal para seguir visible, y si el STA intenta reconectar al
// mismo tiempo, compiten por el mismo conexion de radio. Esto hace
// fallar el escaneo (-2) y desconecta a los clientes que ya están en el
// portal.
void startAP() {
  if (ap_active) return;
  WiFi.mode(WIFI_AP_STA);
  WiFi.setSleep(false);                  // esto es para que WiFi no duerme, sino AP+STA tiene más latencia y se pierden paquetes
  // El escaneo del ESP32 falla y el softAP cambia de canal mientras el
  // STA sigue reintentando la conexión, por eso en modo configuración
  // hay que cortar la conexión pendiente y no dejarla reintentar.
  if (WiFi.status() != WL_CONNECTED) WiFi.disconnect();
  WiFi.softAP(AP_SSID, "");
  server.begin();
  ap_active = true;
  Serial.printf("[AP] ON  IP: %s\n", WiFi.softAPIP().toString().c_str());
}

// Función: stopAP. Apaga el portal de configuración y vuelve a modo STA
// solo.
// Parámetros: ninguno. Retorno: ninguno.
void stopAP() {
  if (!ap_active) return;
  WiFi.softAPdisconnect(false);
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  ap_active = false;
  digitalWrite(PIN_LED, LED_OFF);
  Serial.println("[AP] OFF");
}

// ===== ENVÍO DE MÉTRICAS =====

// Función: sendMetric. Arma el payload JSON con las métricas de ahora y
// lo manda por HTTP POST al endpoint configurado (webhook de Home
// Assistant).
// Parámetros: ninguno. Retorno: ninguno.
// No hace nada si no hay endpoint configurado o si no hay WiFi.
// Actualiza http_fail_count: vuelve a 0 si el POST devuelve un código
// HTTP válido (mayor que 0), o sube de a uno si falla. Ese contador es
// el que dispara la auto-reparación del enlace en loop(), después de 3
// fallas seguidas.
void sendMetric() {
  if (strlen(config.api_endpoint) == 0 || WiFi.status() != WL_CONNECTED) return;
  BatData  b = readBattery();
  SensData s = sens_now;
  String payload = "{";
  payload += "\"battery\":"  + String(b.percent) + ",";
  payload += "\"voltage\":"  + String(b.voltage, 3) + ",";
  payload += "\"bat_adc\":"  + String(b.adc) + ",";
  payload += "\"leak\":"     + String(s.leak ? "true" : "false") + ",";
  payload += "\"sen_adc\":"  + String(s.adc) + ",";
  payload += "\"rssi\":"     + String(WiFi.RSSI()) + ",";
  payload += "\"ssid\":\""   + String(config.wifi_ssid) + "\",";
  payload += "\"ip\":\""     + WiFi.localIP().toString() + "\",";
  payload += "\"uptime\":"   + String(millis() / 1000);
  payload += "}";
  HTTPClient http;
  http.setConnectTimeout(3000);
  http.setTimeout(3000);
  http.begin(config.api_endpoint);
  http.addHeader("Content-Type", "application/json");
  int code = http.POST(payload);
  Serial.printf("[HTTP] %d | %s\n", code, payload.c_str());
  http.end();
  http_fail_count = code > 0 ? 0 : http_fail_count + 1;
}

// ===== BOTÓN BOOT =====

// Función: bootISR. Es la interrupción, se dispara con el flanco de
// bajada (FALLING) del botón BOOT.
// Parámetros: ninguno (la firma de la ISR es fija). Retorno: ninguno.
// Se usa una ISR y no un sondeo del pin adentro de loop(), porque loop()
// puede quedar bloqueado varios segundos en un POST HTTP (o esperando la
// conexión WiFi al arrancar). Sondeando el pin directo se perdía como
// 90% de los clicks reales. El lockout de 200 ms filtra el rebote
// mecánico del botón (un click físico genera varios flancos falsos).
void IRAM_ATTR bootISR() {
  unsigned long now = millis();
  if (now - boot_isr_ms > 200) {
    boot_isr_ms = now;
    boot_pressed = true;
  }
}

// Función: tickBoot. Procesa la bandera que dejó bootISR y prende o
// apaga el portal de configuración.
// Parámetros: ninguno. Retorno: ninguno.
// Se ejecuta en loop() y no en la ISR, porque abre y cierra WiFi y el
// servidor HTTP: esto no es seguro hacer adentro de una interrupción.
void tickBoot() {
  if (!boot_pressed) return;
  boot_pressed = false;
  Serial.println("[BTN] BOOT -> toggle AP");
  ap_active ? stopAP() : startAP();
}

// ===== SETUP / LOOP =====

// Función: setup. Inicializa el equipo. Se ejecuta una sola vez cuando
// arranca.
// Parámetros: ninguno. Retorno: ninguno.
void setup() {
  Serial.begin(115200);
  for (int i = 0; i < 30 && !Serial; i++) delay(100);  // espera hasta 3 s a que el monitor Serial esté listo (solo importa si hay USB conectado)
  delay(300);
  Serial.println("\n=== SENSOR BOOT ===");

  // --- Pines y periféricos ---
  pinMode(PIN_LED,     OUTPUT);
  pinMode(PIN_BOOT,    INPUT_PULLUP);
  attachInterrupt(digitalPinToInterrupt(PIN_BOOT), bootISR, FALLING);
  pinMode(PIN_BATTERY, INPUT);
  pinMode(PIN_SENSOR,  INPUT);
  digitalWrite(PIN_LED, LED_OFF);

  // --- Configuración guardada ---
  loadConfig();
  Serial.printf("[CFG] ssid=%s  interval=%us  flag=0x%02X\n",
    config.wifi_ssid, config.poll_interval_sec, config.config_flag);

  // Primera lectura del sensor antes de prender WiFi y el servidor, para
  // que "/status" y la primera métrica ya tengan un valor bueno.
  sens_now = readSensor();

  setupRoutes();

  // --- Conexión WiFi al arrancar ---
  // Solo intenta conectar si ya hay una configuración guardada válida
  // (flag 0x42) con un SSID puesto; si no, el equipo arranca sin STA y
  // el usuario tiene que usar el botón BOOT para abrir el portal y
  // cargar una red.
  if (config.config_flag == 0x42 && strlen(config.wifi_ssid) > 0) {
    WiFi.mode(WIFI_STA);
    WiFi.setSleep(false);
    WiFi.begin(config.wifi_ssid, config.wifi_password);
    // Ojo: no tocar la potencia de TX (setTxPower). Se probó bajarla para
    // ahorrar batería y trajo dos problemas: llamada durante begin() rompe
    // el handshake de asociación, y con menos de la potencia por defecto
    // los POST HTTP empiezan a fallar con este nivel de señal (~-67 dBm).
    Serial.print("[WiFi] Connecting");
    // espera hasta 10 s (20 x 500 ms); se corta antes si se aprieta
    // BOOT, para no demorar la apertura del portal de configuración
    for (int i = 0; i < 20 && WiFi.status() != WL_CONNECTED && !boot_pressed; i++) {
      delay(500); Serial.print(".");
    }
    if (WiFi.status() == WL_CONNECTED) {
      Serial.printf("\n[WiFi] OK  IP=%s  RSSI=%ddBm\n",
        WiFi.localIP().toString().c_str(), WiFi.RSSI());
      sendMetric();          // manda la primera métrica apenas hay conexión, no espera el intervalo
      last_metric_ms = millis();
    } else {
      Serial.println("\n[WiFi] Failed");
    }
  }

  // --- Watchdog de tarea ---
  // Si loop() se cuelga (por ejemplo un HTTPClient.POST que no vuelve
  // nunca) el watchdog reinicia el equipo a los 15 s, en vez de dejarlo
  // colgado para siempre sin mandar métricas.
  esp_task_wdt_config_t wdt_cfg = {
    .timeout_ms = 15000, .idle_core_mask = 0, .trigger_panic = true,
  };
  if (esp_task_wdt_init(&wdt_cfg) != ESP_OK) esp_task_wdt_reconfigure(&wdt_cfg);
  esp_task_wdt_add(NULL);

  printSerial();
}

// Función: loop. Es el ciclo principal, se ejecuta todo el tiempo
// mientras el equipo está prendido.
// Parámetros: ninguno. Retorno: ninguno.
void loop() {
  esp_task_wdt_reset();   // avisa al watchdog que el firmware sigue vivo
  tickBoot();
  tickLed();

  if (ap_active) server.handleClient();

  // Lectura del sensor cada 2 s: un ritmo fijo le da al detector
  // dinámico (leak_detect.h) una serie de tiempo pareja, para calcular
  // la mediana y evaluar los umbrales de subida. Si el estado de fuga
  // cambia, se manda una métrica al toque (sin esperar el intervalo
  // normal), para que la alerta de Telegram llegue rápido.
  if (millis() - last_sense_ms >= 2000) {
    bool was_leak = sens_now.leak;
    sens_now = readSensor();
    last_sense_ms = millis();
    if (sens_now.leak != was_leak) {
      sendMetric();
      last_metric_ms = millis();
    }
  }

  // Mensaje de estado por Serial cada 10 s, solo para depurar.
  if (millis() - last_serial_ms >= 10000) {
    printSerial();
    last_serial_ms = millis();
  }

  // Envío periódico de métricas, según el intervalo configurado (con un
  // piso de 5 s aunque config.poll_interval_sec sea menor o esté en 0).
  uint32_t iv_ms = max(config.poll_interval_sec, (uint32_t)5) * 1000UL;
  if (millis() - last_metric_ms >= iv_ms) {
    sendMetric();
    last_metric_ms = millis();
  }

  // Reconexión WiFi: se para mientras el portal está prendido
  // (ap_active), porque un intento de reconexión STA rompe el escaneo y
  // hace saltar de canal al softAP (ver startAP). También reconstruye el
  // enlace cuando queda "zombie": WiFi.status() sigue diciendo conectado
  // pero los POST HTTP vienen fallando hace rato (http_fail_count >= 3).
  bool link_dead = WiFi.status() == WL_CONNECTED && http_fail_count >= 3;
  if (WiFi.status() == WL_CONNECTED && !link_dead) reconnect_attempts = 0;
  if (!ap_active
      && config.config_flag == 0x42 && strlen(config.wifi_ssid) > 0
      && (WiFi.status() != WL_CONNECTED || link_dead)
      && millis() - last_reconnect_ms > 30000) {
    // A veces el driver se queda trabado en "conectando" (el mensaje es
    // algo como "sta is connecting, cannot set config") y ahí
    // WiFi.begin() no funciona nunca más. Esta es la problema típico de
    // WiFi en ESP32: después de 5 intentos fallidos seguidos, la única
    // salida segura es reiniciar todo el equipo.
    if (++reconnect_attempts >= 5) {
      Serial.println("[WiFi] Stuck, restarting");
      ESP.restart();
    }
    // En este caso se usa WiFi.begin() y no WiFi.reconnect(), porque
    // después de WiFi.disconnect() el driver se olvida del SSID
    // guardado, y reconnect() ya no tiene con qué reconectar.
    Serial.println(link_dead ? "[WiFi] Link dead, rebuilding..." : "[WiFi] Reconnecting...");
    http_fail_count = 0;
    WiFi.disconnect();
    WiFi.begin(config.wifi_ssid, config.wifi_password);
    last_reconnect_ms = millis();
  }
}
