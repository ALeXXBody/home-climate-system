#include "net_services.h"
#include "config.h"
#include "hcs_sensors.h"
#include "mqtt_bridge.h"
#include "hcs_boiler_text.h"
#include "hcs_sys_log.h"
#include "hcs_panic.h"
#include "hcs_wifi_heal.h"
#if defined(ESP32)
#include <esp_task_wdt.h>
#include <esp_wifi.h>
#include <Preferences.h>
#endif
#if defined(ESP32) && defined(HCS_GW_ENABLE)
#include "ot_gateway.h"
#endif

#include <WiFiManager.h>
#include <ArduinoOTA.h>
#include <LittleFS.h>
#if defined(ESP32)
#include <HTTPClient.h>
#include <Update.h>
#include "ota_verify.h"
#elif defined(ESP8266)
#include <ESP8266HTTPClient.h>
#include <Updater.h>
#include "ota_verify.h"
#include <bearssl/bearssl.h>
#endif

namespace hcs {
SysLog g_log;
}

/** Unpredictable per-boot session token (single admin session). */
static String randomSessionToken() {
  uint32_t a = 0;
#if defined(ESP32)
  a = (uint32_t)esp_random();
#else
  a = (uint32_t)random(RAND_MAX) ^ ((uint32_t)micros());
#endif
  uint32_t b = (uint32_t)micros();
  char buf[24];
  snprintf(buf, sizeof(buf), "%08lx%08lx", (unsigned long)a, (unsigned long)b);
  return String(buf);
}

#if defined(ESP8266)
#include <ESP8266WiFi.h>
#include <ESP8266WebServer.h>
#include <ESP8266httpUpdate.h>
static ESP8266WebServer server(HTTP_PORT);
#elif defined(ESP32)
#include <WiFi.h>
#include <WebServer.h>
#include <HTTPUpdate.h>
static WebServer server(HTTP_PORT);
#endif

#include <ArduinoJson.h>

NetServices::NetServices(OtMaster& ot) : ot_(ot) {}

#if defined(ESP32)
// Apply after association. Order matters on C3: TX power BEFORE begin is a
// no-op (STA not started); AFTER begin is what Wemos documents.
static void hcsApplyStaRadio(bool full) {
  esp_wifi_set_ps(WIFI_PS_NONE);
#if defined(HCS_BOARD_LOLIN_C3_MINI)
  // Official Wemos LOLIN C3 Mini v1.0: "You need set WIFI Tx Power to
  // 8.5dBm to use WIFI" after WiFi.begin() — otherwise the antenna
  // circuit oscillates and the PHY wedges.
  // https://www.wemos.cc/en/latest/c3/c3_mini_1_0_0.html
  // v2.1 has a ceramic antenna but stacked DIYLess still detunes it;
  // 11 dBm A/B cut ping 50→12 ms, 19.5 dBm hung this board.
  WiFi.setTxPower(WIFI_POWER_8_5dBm);
#endif
  if (!full) return;
  esp_wifi_set_protocol(WIFI_IF_STA, WIFI_PROTOCOL_11B | WIFI_PROTOCOL_11G |
                                         WIFI_PROTOCOL_11N);
  esp_wifi_set_bandwidth(WIFI_IF_STA, WIFI_BW_HT20);
  wifi_config_t cfg{};
  if (esp_wifi_get_config(WIFI_IF_STA, &cfg) == ESP_OK) {
    cfg.sta.pmf_cfg.capable = true;
    cfg.sta.pmf_cfg.required = false;
    esp_wifi_set_config(WIFI_IF_STA, &cfg);
  }
}
#endif

bool NetServices::wifiConnected() const {
  return WiFi.status() == WL_CONNECTED;
}

String NetServices::localIp() const {
  if (WiFi.status() != WL_CONNECTED) return "";
  return WiFi.localIP().toString();
}

bool NetServices::beginWifi(HcsSettings& settings) {
  settings_ = settings;
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);

  // WiFi event logging — the 5.5-day silent WiFi drop on .195 was
  // undiagnosable because disconnects/reconnects never reached the Log.
  // Event APIs differ per platform (ESP32 vs ESP8266 core).
#if defined(ESP32)
  WiFi.onEvent([](WiFiEvent_t event, WiFiEventInfo_t info) {
    switch (event) {
      case ARDUINO_EVENT_WIFI_STA_DISCONNECTED:
        HCS_LOG("wifi", "DISCONNECTED reason=%u — reconnecting",
                info.wifi_sta_disconnected.reason);
        break;
      case ARDUINO_EVENT_WIFI_STA_CONNECTED:
        HCS_LOG("wifi", "associated");
        break;
      case ARDUINO_EVENT_WIFI_STA_GOT_IP:
        hcsApplyStaRadio(false);
        HCS_LOG("wifi", "up ip=%s rssi=%d tx=%.1f",
                WiFi.localIP().toString().c_str(), WiFi.RSSI(),
                (float)WiFi.getTxPower() / 4.0f);
        break;
      default:
        break;  // scan/start/stop noise stays out of the log
    }
  });
#elif defined(ESP8266)
  static WiFiEventHandler s_disc = WiFi.onStationModeDisconnected(
      [](const WiFiEventStationModeDisconnected& e) {
        HCS_LOG("wifi", "DISCONNECTED reason=%u — reconnecting", e.reason);
      });
  static WiFiEventHandler s_got = WiFi.onStationModeGotIP(
      [](const WiFiEventStationModeGotIP& e) {
        HCS_LOG("wifi", "up ip=%s rssi=%d", e.ip.toString().c_str(),
                WiFi.RSSI());
      });
  static WiFiEventHandler s_conn = WiFi.onStationModeConnected(
      [](const WiFiEventStationModeConnected&) {
        HCS_LOG("wifi", "associated");
      });
#endif

  // Unique identity: two devices with the same name/hostname confuse DHCP
  // displays and mDNS (audit follow-up). Suffix = last 4 MAC hex chars.
  String mac = WiFi.macAddress();
  mac.replace(":", "");
  String suffix = mac.substring(mac.length() - 4);
  suffix.toUpperCase();
#if defined(ESP32)
  WiFi.setHostname(("hcs-" + suffix).c_str());
#else
  WiFi.hostname("hcs-" + suffix);
#endif

  WiFiManager wm;
  wm.setConfigPortalTimeout(CONFIG_PORTAL_TIMEOUT_S);
  wm.setConnectTimeout(WIFI_CONNECT_TIMEOUT_S);
  wm.setTitle("Home Climate System");

  WiFiManagerParameter p_mqtt_host("mqtt_host", "MQTT broker host",
                                   settings.mqtt_host.c_str(), 64);
  char portbuf[8];
  snprintf(portbuf, sizeof(portbuf), "%u", settings.mqtt_port);
  WiFiManagerParameter p_mqtt_port("mqtt_port", "MQTT port", portbuf, 6);
  WiFiManagerParameter p_mqtt_user("mqtt_user", "MQTT user",
                                   settings.mqtt_user.c_str(), 32);
  // Password fields render as <input ... type='password'> — WiFiManager's
  // {c} token lands inside the input tag (see HTTP_FORM_PARAM template).
  // Without it the settings snapshot / portal form showed all secrets in
  // the clear — a security issue reported in production.
  // Default value intentionally empty — stored secrets are never echoed
  // back into the portal HTML; blank on save = keep existing.
  WiFiManagerParameter p_mqtt_pass("mqtt_pass", "MQTT password", "", 32,
                                   "type='password' autocomplete='off'");
  WiFiManagerParameter p_prefix("mqtt_prefix", "MQTT prefix",
                                settings.mqtt_prefix.c_str(), 16);
  WiFiManagerParameter p_name("dev_name", "Device name",
                              settings.device_name.c_str(), 32);
  WiFiManagerParameter p_ota("ota_pass", "OTA password (optional)", "", 32,
                             "type='password' autocomplete='off'");

  wm.addParameter(&p_mqtt_host);
  wm.addParameter(&p_mqtt_port);
  wm.addParameter(&p_mqtt_user);
  wm.addParameter(&p_mqtt_pass);
  wm.addParameter(&p_prefix);
  wm.addParameter(&p_name);
  wm.addParameter(&p_ota);

  // autoConnect(apName, apPassword) — AP name is NOT the home SSID.
  // Saved STA creds live in WiFiManager's own NVS; optional seed below.
  if (settings.configured && settings.wifi_ssid.length()) {
    WiFi.begin(settings.wifi_ssid.c_str(), settings.wifi_pass.c_str());
#if defined(ESP32)
    hcsApplyStaRadio(false);
#endif
  }
  // Per-device AP name so simultaneous portals never collide
  ap_name_ = String(PORTAL_AP_NAME) + "-" + suffix;
  Serial.printf("[wifi] portal AP fallback: %s\n", ap_name_.c_str());
  bool ok = wm.autoConnect(ap_name_.c_str(), PORTAL_AP_PASS);

  if (!ok) {
    Serial.println(F("[wifi] failed / portal timeout — retrying portal"));
    ok = wm.startConfigPortal(ap_name_.c_str(), PORTAL_AP_PASS);
  }

  if (!ok) {
    Serial.println(F("[wifi] giving up"));
    return false;
  }

#if defined(ESP32)
  hcsApplyStaRadio(true);
  HCS_LOG("wifi", "radio: ps=none ht20 tx=%.1f dBm rssi=%d",
          (float)WiFi.getTxPower() / 4.0f, WiFi.RSSI());
#endif

  // Persist whatever we have after successful association
  settings.wifi_ssid = WiFi.SSID();
  settings.wifi_pass = WiFi.psk();
  if (strlen(p_mqtt_host.getValue())) {
    // trim every portal field — phone-typed forms love stray spaces/CRs
    settings.mqtt_host = hcs_trim(p_mqtt_host.getValue());
    settings.mqtt_port = (uint16_t)atoi(p_mqtt_port.getValue());
    if (!settings.mqtt_port) settings.mqtt_port = 1883;
    settings.mqtt_user = hcs_trim(p_mqtt_user.getValue());
    // Secrets are never echoed into the portal HTML (masked inputs alone
    // would still leak via the page source). Blank field = keep stored.
    if (strlen(p_mqtt_pass.getValue()))
      settings.mqtt_pass = p_mqtt_pass.getValue();
    String pref = hcs_trim(p_prefix.getValue());
    if (pref.length()) settings.mqtt_prefix = pref;
  }
  // Device name + admin/OTA password are independent of the MQTT broker: a
  // standalone OT-only device must still be able to set its name and secure
  // itself (previously these were silently dropped when MQTT host was empty,
  // leaving a user who set a password actually unauthenticated).
  {
    String nm = hcs_trim(p_name.getValue());
    if (nm.length()) settings.device_name = nm;
    if (strlen(p_ota.getValue())) settings.ota_password = p_ota.getValue();
  }
  // Compile-time fallback if portal left MQTT empty — but never accept a
  // secrets-template placeholder as "configured".
  if ((!settings.mqtt_host.length() ||
       hcs_host_is_placeholder(settings.mqtt_host)) &&
      strlen(MQTT_HOST) && !hcs_host_is_placeholder(MQTT_HOST)) {
    settings.mqtt_host = MQTT_HOST;
    settings.mqtt_port = MQTT_PORT;
    settings.mqtt_user = MQTT_USER;
    settings.mqtt_pass = MQTT_PASS;
  }
  settings.configured = settings.wifi_ssid.length() > 0;
  SettingsStore store;
  store.begin();
  store.save(settings);
  settings_ = settings;

  // Modem sleep makes some chips (esp. ESP32-C3) drop inbound TCP SYNs —
  // web UI dies while MQTT survives. Not worth 20 µA on a mains device.
#if defined(ESP8266)
  WiFi.setSleepMode(WIFI_NONE_SLEEP);
#else
  WiFi.setSleep(false);
#endif

  Serial.printf("[wifi] ok %s  MQTT %s:%u\n", WiFi.localIP().toString().c_str(),
                settings.mqtt_host.c_str(), settings.mqtt_port);
  return true;
}

// ---------------------------------------------------------------------------
// Device web UI — original single-page app served from PROGMEM.
// Written from scratch for Home Climate System (MIT). Functional inspiration
// only from other OT web UIs; no third-party code or assets are embedded.
// ---------------------------------------------------------------------------
static const char INDEX_HTML[] PROGMEM = R"HTML(<!DOCTYPE html>
<html><head><meta charset=utf-8>
<meta name=viewport content="width=device-width,initial-scale=1">
<title>Home Climate</title>
<style>
body{font-family:system-ui,sans-serif;margin:0 auto;max-width:560px;padding:0 12px 32px;
background:#111;color:#e8e8e8}
header{display:flex;align-items:center;gap:10px;padding:16px 0 8px}
h1{font-size:1.2rem;font-weight:600;margin:0;flex:1}
.badge{padding:2px 10px;border-radius:999px;font-size:.72rem;font-weight:700;text-transform:uppercase}
.b-on{background:#1b5e20;color:#c8e6c9}.b-off{background:#333;color:#aaa}.b-warn{background:#7a3b00;color:#ffe0b2}
nav{display:flex;gap:4px;border-bottom:1px solid #333;padding-bottom:8px;margin-bottom:14px}
nav button{flex:1;background:none;border:none;color:#999;padding:8px 1px;cursor:pointer;font-size:.78rem;border-radius:8px 8px 0 0}
nav button.act{color:#03a9f4;background:#1c1c1c;font-weight:600}
.grid{display:grid;grid-template-columns:repeat(auto-fill,minmax(150px,1fr));gap:10px}
.card{background:#1c1c1c;border:1px solid #2c2c2c;border-radius:12px;padding:12px}
.card h3{margin:0 0 6px;font-size:.7rem;font-weight:600;color:#999;text-transform:uppercase;letter-spacing:.05em}
.v{font-size:1.35rem}.u{font-size:.85rem;color:#999}
section{display:none}section.act{display:block}
button.a{background:#03a9f4;color:#fff;border:none;padding:9px 14px;border-radius:8px;font-weight:600;cursor:pointer;margin:4px 4px 4px 0}
button.g{background:none;color:#03a9f4;border:1px solid #03a9f4;padding:9px 14px;border-radius:8px;cursor:pointer;margin:4px}
input,select{font:inherit;background:#111;color:#eee;border:1px solid #444;border-radius:8px;padding:8px;width:100%;box-sizing:border-box;margin:3px 0 10px}
.row{display:flex;gap:8px;align-items:center}.row input{margin:0}
label{font-size:.78rem;color:#999;display:block;margin-top:8px}
#msg{margin-top:10px;padding:10px;border-radius:8px;display:none;background:#1b5e2033;border:1px solid #66bb6a;color:#c8e6c9}
table{width:100%;border-collapse:collapse;font-size:.88rem}td{padding:6px 2px;border-bottom:1px solid #262626}td:first-child{color:#999}
input[type=range]{padding:0;height:34px}
footer{text-align:center;color:#666;font-size:.75rem;margin-top:24px}
a{color:#03a9f4;text-decoration:none}
</style></head><body>
<div id=login_overlay style="position:fixed;inset:0;background:rgba(0,0,0,.72);display:none;align-items:center;justify-content:center;z-index:99">
<div style="background:#1a1d23;padding:1.5rem;border-radius:8px;width:20rem;max-width:90vw">
<h3 style="margin:0 0 .75rem">Log in</h3>
<input id=login_pass type=password placeholder="Admin password" autocomplete=current-password style="width:100%;box-sizing:border-box;margin-bottom:.75rem">
<div style="display:flex;gap:.5rem">
<button class=a onclick="doLogin()">Log in</button>
<button class=g onclick="hideLogin()">Cancel</button>
</div>
<div id=login_err style="color:#ef5350;font-size:.85rem;margin-top:.5rem"></div>
</div></div>
<header><h1 id=devname>Home Climate</h1><span class="badge b-off" id=fsb style="display:none">FAILSAFE</span><span class="badge b-off" id=otb>OT ?</span></header>
<nav>
<button data-t=status class=act>Status</button>
<button data-t=controls>Controls</button>
<button data-t=gateway>Gateway</button>
<button data-t=sensors>Sensors</button>
<button data-t=settings>Settings</button>
<button data-t=system>System</button>
<button data-t=log>Log</button>
<button style="margin-left:auto" onclick="doLogout()">Log out</button>
</nav>
<section id=t-status class=act>
<div class=grid>
<div class=card><h3>Flame</h3><div class=v id=flame>&mdash;</div></div>
<div class=card><h3>CH active</h3><div class=v id=cha>&mdash;</div></div>
<div class=card><h3>Fault</h3><div class=v id=fault>&mdash;</div></div>
<div class=card><h3>Flow temp</h3><div class=v><span id=ftemp>&mdash;</span><span class=u> &deg;C</span></div></div>
<div class=card><h3>Return temp</h3><div class=v><span id=rtemp>&mdash;</span><span class=u> &deg;C</span></div></div>
<div class=card><h3>Outdoor</h3><div class=v><span id=otemp>&mdash;</span><span class=u> &deg;C</span></div></div>
<div class=card><h3>Modulation</h3><div class=v><span id=mod>&mdash;</span><span class=u> %</span></div></div>
<div class=card><h3>Setpoint</h3><div class=v><span id=fsp>&mdash;</span><span class=u> &deg;C</span></div></div>
<div class=card><h3>CH pressure</h3><div class=v><span id=prbar>&mdash;</span><span class=u> bar</span></div></div>
<div class=card style="grid-column:1/-1"><h3>Boiler diagnostics</h3><div class=v id=bdiag style="font-size:1rem">&mdash;</div>
<div style="color:#999;font-size:.8rem;margin-top:6px" id=bident></div></div>
</div></section>
<section id=t-controls>
<div class=card>
<label>Central heating</label>
<div class=row><button class=a onclick="ctl({ch_enable:true})">CH on</button>
<button class=g onclick="ctl({ch_enable:false})">CH off</button>
<span style="margin-left:auto">now: <b id=cch>&mdash;</b></span></div>
<label>DHW enable</label>
<div class=row><button class=a onclick="ctl({dhw_enable:true})">DHW on</button>
<button class=g onclick="ctl({dhw_enable:false})">DHW off</button>
<span style="margin-left:auto">now: <b id=cdhw>&mdash;</b></span></div>
<label>DHW setpoint (&deg;C) <span style="color:#999" id=dhwbounds></span></label>
<div class=row><input type=number id=idsp min=30 max=60 step=1 value=50>
<button class=a onclick="ctl({dhw_setpoint:+idsp.value})">Apply</button>
<button class=g onclick="ctl({dhw_setpoint:'auto'})">Auto (thermostat)</button></div>
<label>Flow setpoint (&deg;C)</label>
<div class=row><input type=number id=isfp min=20 max=90 step=0.5 value=45>
<button class=a onclick="ctl({flow_setpoint:+isfp.value})">Apply</button></div>
<input type=range id=rsfp min=20 max=90 step=0.5 value=45 oninput="isfp.value=this.value">
<label>Max modulation (%) <b id=mmlbl></b></label>
<input type=range id=mm min=0 max=100 step=5 oninput="mmlbl.textContent=' '+this.value+'%'"
 onchange="ctl({max_modulation:+this.value})">
</div>
<div class=card style=margin-top:10px>
<label>Weather compensation <b id=wclbl></b></label>
<div class=row><button class=a onclick="ctl({weather_comp:true})">WC on</button>
<button class=g onclick="ctl({weather_comp:false})">WC off</button>
<span style="margin-left:auto">target: <b id=wct>&mdash;</b> &deg;C</span></div>
<div class=row><span style=flex:1><label>Ref &deg;C</label><input id=wc_ref type=number step=1></span>
<span style=flex:1><label>Design &deg;C</label><input id=wc_design type=number step=1></span></div>
<div class=row><span style=flex:1><label>Flow max</label><input id=wc_fmax type=number step=1 min=20 max=90></span>
<span style=flex:1><label>Flow min</label><input id=wc_fmin type=number step=1 min=10 max=80></span></div>
<button class=a onclick="applyWc()">Apply curve</button>
</div>
<div class=card style=margin-top:10px>
<label>Connection-loss failsafe <b id=fslbl></b></label>
<div style="color:#999;font-size:.8rem;margin-bottom:6px">If WiFi/MQTT stays
down longer than the grace period, CH is forced on at the setpoint below so
the house keeps warm unattended. Weather compensation is bypassed while
active.</div>
<div class=row><button class=a onclick="fsCfg(true)">Enable</button>
<button class=g onclick="fsCfg(false)">Disable</button></div>
<div class=row><span style=flex:1><label>Flow &deg;C</label><input id=fs_flow type=number step=1 min=20 max=90></span>
<span style=flex:1><label>Grace min</label><input id=fs_grace type=number step=1 min=1 max=120></span></div>
<button class=a onclick="applyFs()">Save failsafe values</button>
</div></section>
<section id=t-gateway>
<div id=gw_na class=card style="display:none;color:#999">Gateway not active on this device
(requires an ESP32 <code>*_gw</code> firmware build and gateway mode enabled).</div>
<div id=gw_ui style=display:none>
<div class=card><table>
<tr><td>Mode</td><td><b id=g_mode></b></td></tr>
<tr><td>Thermostat bus</td><td id=g_tstat>&mdash;</td></tr>
<tr><td>Override setpoint</td><td id=g_ov>&mdash;</td></tr>
<tr><td>Frames forwarded</td><td id=g_fwd></td></tr>
<tr><td>Answered locally</td><td id=g_loc></td></tr>
<tr><td>Modified</td><td id=g_mod></td></tr>
<tr><td>Errors</td><td id=g_err></td></tr>
</table></div>
<div class=card style=margin-top:10px>
<label>Mode switch (saves &amp; reboots)</label>
<button class=a onclick="setGwMode('gateway')">Enter gateway</button>
<button onclick="setGwMode('auto')">Auto-detect at boot</button>
<button class=g onclick="setGwMode('master_only')">Back to master-only</button>
<label>Force CH flow setpoint sent to boiler (&deg;C)</label>
<div class=row><input type=number id=g_ov_in min=20 max=90 step=0.5 placeholder=(thermostat value passes through)>
<button class=a onclick="applyGwOv()">Override</button>
<button class=g onclick="releaseGwOv()">Release</button></div>
</div>
</div>
</section>
<section id=t-sensors>
<div class=card>
<label>1-Wire DS18B20 probes (GPIO <b id=sn_pin>&mdash;</b>)</label>
<div class=row><button class=a onclick="senCfg(true)">Enable</button>
<button class=g onclick="senCfg(false)">Disable</button>
<button class=a onclick="senTest()">Test sensors</button>
<span style="margin-left:auto">now: <b id=sn_en>&mdash;</b></span></div>
<table><thead><tr><th>Probe</th><th>Temp</th><th>Health</th><th>Use</th></tr></thead>
<tbody id=sen_rows></tbody></table>
<div style="color:#999;font-size:.8rem;margin-top:6px">
Probes auto-detected on the bus. Assign a use: <b>outdoor</b> (Tout) or
<b>return</b> (Tret) — used only when the boiler does <b>not</b> report that
value over OpenTherm (boiler always wins when present). <b>custom</b>
publishes a named sensor to Home Assistant. Health is re-checked every poll
(presence, stuck +85 °C trap, implausible jumps).</div>
</div>
<div class=card style=margin-top:10px>
<label>Effective channels</label>
<table>
<tr><td>Outdoor</td><td id=sn_out>&mdash;</td></tr>
<tr><td>Return</td><td id=sn_ret>&mdash;</td></tr>
</table>
</div></section>
<section id=t-settings>
<div class=card>
<label>Device name</label><input id=s_name maxlength=31>
<label>MQTT broker host</label><input id=s_host maxlength=63 placeholder=e.g. homeassistant.local>
<label>MQTT port</label><input id=s_port type=number value=1883 min=1 max=65535>
<label>MQTT user</label><input id=s_user maxlength=31 autocomplete=off>
<label>MQTT password</label><input id=s_pass maxlength=31 type=password autocomplete=new-password placeholder=(unchanged)>
<label>Topic prefix</label><input id=s_prefix maxlength=15 value=hcs>
<div id=auth_banner style="display:none;background:#3a2a1a;border:1px solid #8a6a3a;color:#f0d9a0;padding:8px;border-radius:6px;margin:8px 0">
<b>No admin password set.</b> Create one below to protect this device.
</div>
<label><input type=checkbox id=s_auth style="width:auto;margin-right:6px" onchange="toggleAuth()">Enable authentication</label>
<label>Admin password</label><input id=s_otapass maxlength=31 type=password autocomplete=new-password placeholder=(set password)>
<button class=g onclick="setPass()">Set password</button>
<button class=a onclick="saveSettings()">Save &amp; reboot</button>
<div id=msg></div>
</div>
<div class=card style=margin-top:10px>
<label>Status LED</label>
<div class=row>
<button class=a onclick="ledSet('on')">On</button>
<button class=g onclick="ledSet('off')">Off</button>
<span style="margin-left:auto">state: <b id=s_led>&mdash;</b></span></div>
<label style="margin-top:8px">Brightness <span id=s_led_b_label>&mdash;</span></label>
<div class=row>
<input id=s_led_b type=range min=1 max=255 value=64 style="flex:1"
 onchange="ledSet(String(this.value))" oninput="document.getElementById('s_led_b_label').textContent=''+this.value">
<span>(applies on release)</span></div>
<p style="color:#999;font-size:.8rem;margin-top:4px">
Onboard LED patterns: green OK &middot; amber no OT link &middot; blue Wi-Fi
&middot; red failsafe. Off = completely dark.</p>
</div>
</div></section>
<section id=t-system>
<div class=card><table>
<tr><td>Board</td><td id=i_board></td></tr>
<tr><td>Firmware</td><td id=i_ver></td></tr>
<tr><td>Node ID</td><td id=i_node></td></tr>
<tr><td>IP address</td><td id=i_ip></td></tr>
<tr><td>WiFi RSSI</td><td id=i_rssi></td></tr>
<tr><td>Uptime</td><td id=i_up></td></tr>
<tr><td>MQTT</td><td id=i_mqtt></td></tr>
</table></div>
<div class=card style=margin-top:10px>
<label>OpenTherm console (last 64 exchanges)</label>
<button class=a onclick="otLog()">Refresh OT log</button>
<button onclick="fetch('/api/otlog?clear').then(()=>otLog())">Clear</button>
<pre id=otlog style="max-height:220px;overflow:auto;background:#111;color:#9f9;padding:8px;font-size:11px;white-space:pre-wrap"></pre>
</div>
<div class=card style=margin-top:10px>
<label>Last reboot</label>
<div class=v style="font-size:.95rem" id=i_rr>&mdash;</div>
<div style="color:#999;font-size:.8rem;margin-top:4px">Unclean boots: <b id=i_uc>0</b> · Last scheduled reboot reason in Log tab</div>
</div>
<div class=card style=margin-top:10px>
<label>Firmware update over the air</label>

<label>Flash from URL (.bin)</label>
<div class=row><input id=ourl placeholder=https://&#46;&#46;&#46;/firmware.bin>
<button class=a onclick="otaFromUrl()">Flash</button></div>
<label>Maintenance</label>
<button class=g onclick="doReboot()">Reboot device</button>
</div></section>
<section id=t-log>
<div class=card>
<label>System log (newest at bottom · also on Serial 115200)</label>
<div class=row style=margin:6px 0>
<button class=a onclick="sysLog()">Refresh</button>
<button onclick="fetch('/api/log?clear=1').then(()=>sysLog())">Clear</button>
<label style="margin:0;display:flex;align-items:center;gap:6px;color:#ccc">
<input type=checkbox id=log_auto checked style="width:auto;margin:0"> auto 3s</label>
</div>
<pre id=syslog style="max-height:420px;overflow:auto;background:#0a0a0a;color:#cde;padding:10px;font-size:11px;line-height:1.35;white-space:pre-wrap;font-family:ui-monospace,monospace"></pre>
</div>
<div class=card style=margin-top:10px;color:#999;font-size:.8rem>
Boot reason and every scheduled reboot are logged here. If uptime never
passes ~1–2 minutes, look for <code>http-probe</code> or <code>reboot</code> lines —
those were the old self-heal path (disabled from v1.4.4; probe only logs).
</div>
</section>
<footer>Home Climate System &middot; MIT &middot; <a href=/api/status target=_blank>API</a></footer>
<script>
const $=id=>document.getElementById(id);
async function jget(u){const r=await fetch(u);if(!r.ok)throw r.status;return r.json()}
async function jpost(u,b){const r=await fetch(u,{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify(b||{})});if(r.status===401){showLogin();throw 401}try{return await r.json()}catch(e){return{ok:r.ok}}}
function showLogin(){login_err.textContent='';login_overlay.style.display='flex';login_pass.focus()}
function hideLogin(){login_overlay.style.display='none';login_pass.value=''}
async function doLogin(){
 const r=await fetch('/api/login',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({password:login_pass.value})});
 const j=await r.json().catch(()=>({}));
 if(r.ok){hideLogin();location.reload();}
 else login_err.textContent=j.error||'Login failed';
}
async function doLogout(){await fetch('/api/logout',{method:'POST'});location.reload();}
function yn(v){return v?'ON':'OFF'}
let last=null;
function paint(s){
 last=s;
 $('devname').textContent=s.name||'Home Climate';
 const ob=$('otb');ob.textContent=s.ot_valid?'OT linked':'OT no link';
 ob.className='badge '+(s.ot_valid?'b-on':'b-off');
 $('flame').textContent=s.flame?'ON':'OFF';$('flame').style.color=s.flame?'#ff7043':'inherit';
 $('cha').textContent=s.ch_active?'YES':'NO';
 $('fault').textContent=s.fault?'FAULT':'OK';$('fault').style.color=s.fault?'#ef5350':'#81c784';
 $('ftemp').textContent=s.flow_temp??'—';$('rtemp').textContent=s.return_temp??'—';
  $('otemp').textContent=s.outdoor_temp??'—';$('mod').textContent=s.modulation??'—';
  const bd=s.boiler_diag;
  if(bd){$('bdiag').textContent=bd.text;$('bdiag').style.color=
    bd.state==='fault'?'#ef5350':bd.state==='ok'?'#81c784':'inherit';}
  $('prbar').textContent=s.pressure_bar??'—';
  let ident=[];
  if(s.boiler){if(s.boiler.identity)ident.push(s.boiler.identity);
   if(s.boiler.fault_history)ident.push('Fault history: '+s.boiler.fault_history);}
  $('bident').textContent=ident.join(' · ');
  if(s.dhw_setpoint!=null&&!['idsp'].includes(document.activeElement?.id)){
   idsp.value=s.dhw_setpoint;
   dhwbounds.textContent=s.boiler?.dhw_bounds?('boiler allows '+s.boiler.dhw_bounds):'';}
 $('fsp').textContent=s.flow_setpoint;$('cch').textContent=yn(s.ch_enable);
 $('cdhw').textContent=yn(s.dhw_enable);
  $('i_board').textContent=s.board+' · '+s.ip;
  $('i_ver').textContent=s.version;$('i_node').textContent=s.node_id;
  $('i_ip').textContent=s.ip;$('i_rssi').textContent=(s.rssi??'—')+' dBm';
  $('i_up').textContent=Math.floor((s.uptime||0)/3600)+'h '+Math.floor(((s.uptime||0)%3600)/60)+'m';
  $('i_mqtt').textContent=(s.mqtt_host||'not set')+':'+(s.mqtt_port||1883);
  if($('i_rr'))$('i_rr').textContent=(s.reset_reason||'?')
    +(s.panic_last?(' · mark: '+s.panic_last):'')
    +(s.last_reboot_reason?(' · last schedule: '+s.last_reboot_reason):'');
  if($('i_uc'))$('i_uc').textContent=s.unclean_boots??0;
 if(document.activeElement&&document.activeElement.id!=='isfp'&&document.activeElement.id!=='rsfp'){
   isfp.value=s.flow_setpoint;if(+rsfp.value!==+s.flow_setpoint)rsfp.value=s.flow_setpoint;}
 mm.value=s.max_modulation;mmlbl.textContent=' '+s.max_modulation+'%';
  wclbl.textContent=s.wc_enable?' ON':' OFF';wct.textContent=s.wc_target??'—';
  const fs=s.failsafe;
  if(fs){
   const f=$('fsb');f.style.display=fs.active?'inline-block':'none';
   f.className='badge '+(fs.active?'b-on':'b-off');
   fslbl.textContent=fs.enable?' ARMED':' OFF';
   if(!['fs_flow','fs_grace'].includes(document.activeElement?.id)){
    fs_flow.value=fs.flow;fs_grace.value=fs.grace_min;}
  }
 if(!['wc_ref','wc_design','wc_fmax','wc_fmin'].includes(document.activeElement?.id)){
  wc_ref.value=s.wc_ref;wc_design.value=s.wc_design;wc_fmax.value=s.wc_fmax;wc_fmin.value=s.wc_fmin;}
 const g=s.gw;
 $('gw_ui').style.display=g?'block':'none';
 $('gw_na').style.display=g?'none':'block';
 if(g){
  g_mode.textContent=g.mode+(g.cfg&&g.cfg!=='gateway'?' ('+g.cfg+')':'');g_tstat.textContent=g.tstat_online?'ONLINE':'silent';
  g_ov.textContent=g.override_setpoint!=null?g.override_setpoint+' °C':'pass-through';
  g_fwd.textContent=g.forwarded;g_loc.textContent=g.answered_local;
  g_mod.textContent=g.modified;g_err.textContent=g.errors;}
}
function applyWc(){ctl({wc_ref:+wc_ref.value,wc_design:+wc_design.value,
 wc_fmax:+wc_fmax.value,wc_fmin:+wc_fmin.value})}
function applyFs(){jpost('/api/failsafe',{enable:fslbl.textContent.includes('ARMED'),
 flow:+fs_flow.value,grace_min:+fs_grace.value}).then(refresh)}
function fsCfg(on){jpost('/api/failsafe',{enable:on,flow:+fs_flow.value,grace_min:+fs_grace.value}).then(refresh)}
let api_fail=0;
async function refresh(){try{paint(await jget('/api/status'));api_fail=0}catch(e){api_fail++;if(api_fail>=3)$('otb').textContent='API err'}}
function ctl(b){jpost('/api/control',b).then(refresh)}
 async function sysLog(){try{const d=await jget('/api/log');const el=$('syslog');
 el.textContent=(d.lines||[]).join('\n');el.scrollTop=el.scrollHeight}catch(e){}}
async function loadSensors(){
 try{const s=await jget('/api/sensors');
  sn_pin.textContent=s.pin>=0?s.pin:'n/a';
  sn_en.textContent=yn(s.enabled);
  const rows=$('sen_rows');rows.innerHTML='';
  (s.devices||[]).forEach(d=>{
   const tr=document.createElement('tr');
   const role=d.role||'none';
   const short=d.addr?d.addr.slice(-8):'—';
   tr.innerHTML=`<td title="${d.addr||''}" style="font-family:monospace">${short}</td>`+
    `<td>${d.temp_c!=null?d.temp_c+' °C':'—'}</td>`+
    `<td style="color:${d.health==='ok'?'#6c6':(d.health==='unknown'?'#999':'#c66')}">${d.health||'—'}${d.name?' · '+d.name:''}</td>`;
   const td=document.createElement('td');
   const sel=document.createElement('select');
   sel.style.cssText='padding:4px;background:#1a1a1a;color:#eee;border:1px solid #333';
   ['none','outdoor','return','custom'].forEach(r=>{const o=document.createElement('option');
     o.value=r;o.textContent=r;if(r===role)o.selected=true;sel.appendChild(o);});
   sel.onchange=async()=>{
     let name='';
     if(sel.value==='custom'){
       name=prompt('Custom sensor name (letters/digits/_ , becomes HA entity)',d.name||'');
       if(name===null){loadSensors();return;}
     }
     const r=await jpost('/api/sensors/assign',{addr:d.addr,role:sel.value,name:name||''});
     if(r&&r.ok===false)alert(r.error||'assign failed');
     loadSensors();
   };
   td.appendChild(sel);tr.appendChild(td);rows.appendChild(tr);
  });
  if(!(s.devices||[]).length){rows.innerHTML='<tr><td colspan=4 style="color:#777">No probes found'+(s.pin<0?' — pin not configured for this board':'')+'</td></tr>';}
  const f=(c)=>c&&c.c!=null?c.c+' °C ('+c.src+')':'—';
  sn_out.textContent=f(s.effective?.outdoor);sn_ret.textContent=f(s.effective?.return);
 }catch(e){}
}
function senCfg(on){jpost('/api/sensors/config',{enabled:on}).then(loadSensors)}
async function senTest(){
 try{const r=await jpost('/api/sensors/test',{});
  if(r&&r.ok===false)alert(r.error||'test failed');
  loadSensors();
 }catch(e){alert('test failed');}
}
function setGwMode(m){if(!confirm('Switch gateway mode to '+m+'?\nDevice will save and reboot.'))return;
 jpost('/api/gw/mode',{mode:m}).then(()=>{const x=$('msg')||document.body;
  alert('Saved. Rebooting…');setTimeout(()=>location.reload(),4000)})}
function applyGwOv(){jpost('/api/gw/override',{setpoint:+g_ov_in.value}).then(refresh)}
function releaseGwOv(){jpost('/api/gw/override',{release:true}).then(refresh)}
function show(t){
 document.querySelectorAll('nav button').forEach(b=>b.classList.toggle('act',b.dataset.t===t));
 document.querySelectorAll('section').forEach(s=>s.classList.toggle('act',s.id==='t-'+t));
 if(t==='settings')loadSettings();
 if(t==='sensors')loadSensors();
 if(t==='log')sysLog();
 if(t==='system')otLog();
}
setInterval(()=>{if(document.getElementById('t-sensors').classList.contains('act'))loadSensors();},5000);
document.querySelectorAll('nav button').forEach(b=>b.onclick=()=>show(b.dataset.t));
async function loadSettings(){
 try{const c=await jget('/api/settings');
 s_name.value=c.device_name||'';s_host.value=c.mqtt_host||'';s_port.value=c.mqtt_port||1883;
 s_user.value=c.mqtt_user||'';s_prefix.value=c.mqtt_prefix||'hcs';
 s_led.textContent=c.led_enable?'on':'off';
 s_led_b.value=c.led_brightness||64;
 s_led_b_label.textContent=s_led_b.value;
 s_auth.checked=c.auth_enabled!==false;
 auth_banner.style.display=(c.auth_enabled!==false&&!c.ota_password_set)?'block':'none';
 }catch(e){}
 s_pass.value='';s_otapass.value='';
}
async function setPass(){
 const p=s_otapass.value;
 if(!p||p.length<4){$('msg').textContent='Password must be at least 4 characters';$('msg').style.display='block';return;}
 try{const r=await fetch('/api/auth',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({password:p})});
  if(r.status===401){showLogin();return;}
  const j=await r.json().catch(()=>({}));
  $('msg').textContent=j.ok?'Password set.':'Error: '+(j.error||'failed');
  $('msg').style.display='block';s_otapass.value='';loadSettings();
 }catch(e){$('msg').textContent='Error: '+e;$('msg').style.display='block';}
}
async function toggleAuth(){
 const want=s_auth.checked;
 try{const r=await fetch('/api/auth',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({enabled:want})});
  if(r.status===401){showLogin();s_auth.checked=!want;return;}
  const j=await r.json().catch(()=>({}));
  const m=$('msg');m.style.display='block';
  m.textContent=j.ok?(want?'Authentication enabled.':'Authentication disabled — password no longer required.'):('Error: '+(j.error||'failed'));
  loadSettings();
 }catch(e){$('msg').textContent='Error: '+e;$('msg').style.display='block';s_auth.checked=!want;}
}
function ledSet(v){jpost('/api/control',{led:v}).then(async()=>{
 try{const c=await jget('/api/settings');
  s_led.textContent=v==='off'?'off':(c.led_enable?'on':'on');
  if(v!=='off'){s_led_b.value=c.led_brightness||64;s_led_b_label.textContent=s_led_b.value;}
 }catch(e){}
})}
async function otLog(){try{const r=await fetch('/api/otlog');const j=await r.json();$('otlog').textContent=(j.lines||[]).join('\n')||'(empty — waiting for frames)';}catch(e){$('otlog').textContent='error: '+e;}}
async function saveSettings(){
 const b={device_name:s_name.value,mqtt_host:s_host.value,mqtt_port:+s_port.value,
 mqtt_user:s_user.value,mqtt_prefix:s_prefix.value||'hcs'};
 if(s_pass.value)b.mqtt_pass=s_pass.value;
 await jpost('/api/settings',b);
 const m=$('msg');m.style.display='block';m.textContent='Saved. Rebooting…';
 setTimeout(()=>location.reload(),9000);
}
async function otaFromUrl(){const u=ourl.value.trim();if(!u)return;
 if(!confirm('Flash firmware from\n'+u+'\n\nDevice will download and reboot.'))return;
 await jpost('/api/ota',{url:u});alert('Update started.');}
async function doReboot(){if(confirm('Reboot device?')){await jpost('/api/reboot');}}
setInterval(refresh,3000);refresh();
setInterval(()=>{if($('log_auto')&&$('log_auto').checked&&document.getElementById('t-log').classList.contains('act'))sysLog()},3000);
</script></body></html>)HTML";

void NetServices::beginHttp(const HcsSettings& settings, const String& nodeId) {
  node_id_ = nodeId;
  settings_ = settings;

#if defined(ESP32)
  // Restore the persisted reason for the previous (outgoing) reboot —
  // RAM copy is lost on every restart; the NVS note is the only record.
  Preferences pp;
  if (pp.begin("hcsrst", true)) {
    last_reboot_reason_ = pp.getString("last", "");
    last_reboot_reason_ += " (prev boot)";
    pp.end();
  }
#endif

  // OTA rollback state lives on LittleFS; mount once.
#if defined(ESP32)
  if (!LittleFS.begin(true)) {
#else
  if (!LittleFS.begin()) {
#endif
    Serial.println(F("[fs] LittleFS mount failed — OTA rollback disabled"));
  } else {
    otaRollLoad_();
    if (roll_pending_) {
      HCS_LOG("roll", "pending target after boot (attempts=%u)", roll_attempts_);
    }
  }
  HCS_LOG("http", "server start node=%s", node_id_.c_str());

  server.on("/", HTTP_GET, [this]() {
    server.send_P(200, "text/html", INDEX_HTML);
  });

  server.on("/api/otlog", HTTP_GET, [this]() {
    HCS_LOG("http", "GET /api/otlog");
    bool clear = server.hasArg("clear");
    if (clear) ot_.ot_log.clear();
    JsonDocument doc;
    JsonArray arr = doc["lines"].to<JsonArray>();
    char line[112];
    uint8_t n = ot_.ot_log.count();
    for (uint8_t i = 0; i < n; i++) {
      hcs::OtLog::format(*ot_.ot_log.entry(i), line, sizeof(line));
      arr.add(line);
    }
    String out;
    serializeJson(doc, out);
    server.sendHeader("Cache-Control", "no-store");
    server.send(200, "application/json", out);
  });

  server.on("/api/log", HTTP_GET, [this]() {
    HCS_LOG("http", "GET /api/log");
    if (server.hasArg("clear")) hcs::g_log.clear();
    JsonDocument doc;
    JsonArray arr = doc["lines"].to<JsonArray>();
    uint8_t n = hcs::g_log.count();
    for (uint8_t i = 0; i < n; i++) arr.add(hcs::g_log.line(i));
    doc["reset_reason"] = reset_reason_;
    doc["last_reboot_reason"] = last_reboot_reason_;
    doc["unclean_boots"] = unclean_boots_;
    doc["uptime"] = millis() / 1000UL;
    String out;
    serializeJson(doc, out);
    server.sendHeader("Cache-Control", "no-store");
    server.send(200, "application/json", out);
  });

  server.on("/api/status", HTTP_GET, [this]() {
    HCS_LOG("http", "GET /api/status");
    const OtSnapshot& s = ot_.snap();
    JsonDocument doc;
    doc["node_id"] = node_id_;
    doc["board"] = HCS_BOARD_NAME;
    doc["version"] = HCS_FW_VERSION;
    doc["ip"] = WiFi.localIP().toString();
    doc["name"] = liveCfg().device_name;
    doc["mqtt_host"] = liveCfg().mqtt_host;
    if (MqttBridge* mb = MqttBridge::active()) {
      doc["mqtt_connected"] = mb->mqtt_connected();
      doc["mqtt_outbound_ok"] = mb->mqtt_outbound_ok();
    } else {
      doc["mqtt_connected"] = false;
      doc["mqtt_outbound_ok"] = false;
    }
    doc["mqtt_port"] = liveCfg().mqtt_port;
    doc["rssi"] = WiFi.RSSI();
    doc["uptime"] = millis() / 1000UL;
    doc["reset_reason"] = reset_reason_;
    doc["last_reboot_reason"] = last_reboot_reason_;
    doc["unclean_boots"] = unclean_boots_;
    {
      const char* pt = hcs::panic_last_tag();
      if (pt && pt[0]) doc["panic_last"] = pt;
    }
    doc["ot_valid"] = s.valid;
    doc["ch_enable"] = ot_.chEnable();
    doc["dhw_enable"] = ot_.dhwEnable();
    doc["ch_active"] = s.ch_active;
    doc["fault"] = s.fault;
    doc["flame"] = s.flame;
    doc["flow_setpoint"] = ot_.flowSetpoint();
    doc["tset_cap"] = ot_.validTSetCap()
                          ? String(ot_.tsetCap(), 1)
                          : String((const char*)nullptr);
    {
      JsonObject m = doc["ot_map"].to<JsonObject>();
      for (uint8_t i = 0; i < ot_.otMapSize(); i++) {
        const auto& e = ot_.otMap()[i];
        if (!e.valid) continue;
        m[String(e.id)] = roundf(e.value * 10) / 10.0f;
      }
    }
    doc["max_modulation"] = ot_.maxModulation();

    doc["wc_enable"] = ot_.weatherComp();
    doc["wc_ref"] = ot_.weatherCompCfg().t_out_ref;
    doc["wc_design"] = ot_.weatherCompCfg().t_out_design;
    doc["wc_fmax"] = ot_.weatherCompCfg().flow_max;
    doc["wc_fmin"] = ot_.weatherCompCfg().flow_min;
    if (!isnan(ot_.wcTarget()))
      doc["wc_target"] = roundf(ot_.wcTarget() * 10) / 10.0f;

#if defined(ESP32) && defined(HCS_GW_ENABLE)
    if (gw_) {
      const hcs::GwCounters& c = gw_->counters();
      JsonObject g = doc["gw"].to<JsonObject>();
      g["mode"] = "gateway";
      g["cfg"] = hcs_gw_cfg_name(liveCfg().gw_cfg);
      g["tstat_online"] = gw_->thermostatOnline();
      float ov = gw_->overrideSetpointC();
      if (!isnan(ov)) g["override_setpoint"] = ov;
      g["requests"] = c.requests;
      g["forwarded"] = c.forwarded;
      g["answered_local"] = c.answered_local;
      g["modified"] = c.modified;
      g["errors"] = c.errors;
    } else {
      JsonObject g = doc["gw"].to<JsonObject>();
      g["mode"] = "master_only";
      g["cfg"] = hcs_gw_cfg_name(liveCfg().gw_cfg);
    }
#endif
    // Boiler diagnostics
    {
      hcs::BoilerDiag bd;
      bd.valid_asf = s.valid_asf;
      bd.valid_oem = s.valid_oem;
      bd.asf = s.asf_flags;
      bd.oem = s.oem_diag;
      char txt[160];
      hcs::boiler_diag_text(bd, txt, sizeof(txt));
      JsonObject bdd = doc["boiler_diag"].to<JsonObject>();
      bdd["state"] = hcs::boiler_diag_state(bd);
      bdd["text"] = txt;
      if (bd.valid_asf) bdd["asf"] = bd.asf;
      if (bd.valid_oem) bdd["oem"] = bd.oem;
    }
    // Boiler identity / capability summary
    {
      JsonObject bid = doc["boiler"].to<JsonObject>();
      String ident = "";
      if (s.valid_slave_cfg)
        ident += "slave member " + String(s.slave_member_id) + " config 0x" +
                 String(s.slave_config, HEX);
      if (s.valid_master_cfg) {
        if (ident.length()) ident += "; ";
        ident += "master member " + String(s.master_member_id) + " config 0x" +
                 String(s.master_config, HEX);
      }
      if (s.valid_capacity && ident.length())
        ident += "; " + String(s.capacity_kw) + " kW min-mod " +
                 String(s.min_mod_pct) + "%";
      if (ident.length()) bid["identity"] = ident;
      if (s.valid_fhb && s.fhb_count) {
        char fhb[64];
        hcs::ot_fhb_format(s.fhb_codes, s.fhb_count, fhb, sizeof(fhb));
        bid["fault_history"] = fhb;
      }
      if (s.valid_dhw_bounds)
        bid["dhw_bounds"] =
            String((int)s.dhw_lb) + ".." + String((int)s.dhw_ub);
    }
    // Temperatures present on the snapshot
    auto putc = [&](const char* k, float v) {
      if (!isnan(v)) doc[k] = roundf(v * 10) / 10.0f;
    };
    putc("flow_temp", s.flow_temp);
    putc("return_temp", s.return_temp);
    putc("outdoor_temp", s.outdoor_temp);
    putc("modulation", s.modulation);
    putc("pressure_bar", s.valid_pressure ? s.pressure_bar : NAN);
    if (!isnan(ot_.dhwSetpoint())) doc["dhw_setpoint"] = ot_.dhwSetpoint();

    // Connection-loss failsafe
    {
      HcsSettings& cfg = shared_ ? *shared_ : settings_;
      hcs::FsState st =
          fs_state_ptr_ ? *fs_state_ptr_ : hcs::FsState::CONNECTED;
      const char* names[3] = {"connected", "hold", "failsafe"};
      JsonObject f = doc["failsafe"].to<JsonObject>();
      f["state"] = names[(int)st];
      f["active"] = (st == hcs::FsState::FAILSAFE);
      f["enable"] = cfg.fs_enable;
      f["flow"] = cfg.fs_flow_c;
      f["grace_min"] = cfg.fs_grace_min;
    }
    // MQTT link visibility (host shown post-sanitisation)
    if (MqttBridge* mb = MqttBridge::active()) {
      JsonObject m = doc["mqtt_link"].to<JsonObject>();
      m["connected"] = mb->connectedOrNever();
      m["host"] = mb->host();
      m["port"] = mb->port();
    }

    String j;
    j.reserve(measureJson(doc) + 16);
    serializeJson(doc, j);
    server.send(200, "application/json", j);
  });

  // ── /api/wifi — radio diagnostics (read-only) ────────────────────────
  // Purpose: A/B the Wi-Fi link from the board side without SSH to APs.
  server.on("/api/wifi", HTTP_GET, [this]() {
    JsonDocument d;
    const bool connected = WiFi.status() == WL_CONNECTED;
    d["connected"] = connected;
    d["rssi"] = WiFi.RSSI();
    d["bssid"] = WiFi.BSSIDstr();
    d["channel"] = WiFi.channel();
#if defined(ESP32)
    d["txpower_dbm"] =
        WiFi.getTxPower() > 0 ? String((float)WiFi.getTxPower() / 4.0f, 1)
                              : "n/a";  // enum codes are quarter-dBm units
#endif
    d["down_since_s"] =
        wifi_down_since_ms_ ? (millis() - wifi_down_since_ms_) / 1000UL : 0;
    d["fail_count"] = wifi_fail_count_;
    d["force_count"] = wifi_force_count_;
    d["uptime"] = millis() / 1000UL;
    String j;
    j.reserve(measureJson(d) + 16);
    serializeJson(d, j);
    server.send(200, "application/json", j);
  });


  // Exact-origin CSRF guard: reject browser requests whose Origin authority
  // does not match this device's Host exactly. (A substring match — the old
  // indexOf — let an attacker use "http://<ip>.attacker.com" as Origin and
  // slip past the drive-by check.)
  static auto originMatches = [](const String& origin,
                                 const String& hostHeader) -> bool {
    if (!origin.length() || !hostHeader.length()) return true;  // non-browser
    String o = origin;
    o.toLowerCase();
    int scheme = o.indexOf("://");
    if (scheme >= 0) o = o.substring(scheme + 3);
    int slash = o.indexOf('/');
    if (slash >= 0) o = o.substring(0, slash);
    if (o.endsWith(":80")) o = o.substring(0, o.length() - 3);  // default port
    String h = hostHeader;
    h.toLowerCase();
    if (h.endsWith(":80")) h = h.substring(0, h.length() - 3);
    return o == h;
  };

  // Control-plane auth. When enabled, mutating endpoints require the admin
  // password. While no password is set they challenge, so the only unblocked
  // action is the portal's first-run "create password" flow (/api/auth).
  auto authOk = [this]() -> bool {
    if (server.hasHeader("Origin") &&
        !originMatches(server.header("Origin"), server.hostHeader())) {
      server.send(403, "application/json",
                  "{\"ok\":false,\"error\":\"cross-origin rejected\"}");
      return false;
    }
    if (!liveCfg().auth_enabled) return true;
    if (liveCfg().ota_password.length() == 0) {
      server.requestAuthentication();
      return false;
    }
    // In-page session cookie first, then HTTP Basic (curl -u ...).
    if (session_token_.length()) {
      String c = server.header("Cookie");
      int i = c.indexOf("hcs_session=");
      if (i >= 0) {
        String tok = c.substring(i + 12);
        int semi = tok.indexOf(';');
        if (semi >= 0) tok = tok.substring(0, semi);
        if (tok == session_token_) return true;
      }
    }
    if (server.authenticate("admin", liveCfg().ota_password.c_str())) return true;
    server.send(401, "application/json", "{\"ok\":false,\"error\":\"unauthorized\"}");
    return false;
  };

  // Web login: exchange the admin password for a session cookie.
  server.on("/api/login", HTTP_POST, [this]() {
    if (server.hasHeader("Origin") &&
        !originMatches(server.header("Origin"), server.hostHeader())) {
      server.send(403, "application/json",
                  "{\"ok\":false,\"error\":\"cross-origin rejected\"}");
      return;
    }
    const HcsSettings& cfg = liveCfg();
    if (!cfg.auth_enabled) {
      server.send(200, "application/json", "{\"ok\":true}");
      return;
    }
    JsonDocument d;
    if (deserializeJson(d, server.arg("plain"))) {
      server.send(400, "application/json", "{\"ok\":false,\"error\":\"bad json\"}");
      return;
    }
    if (login_lockout_until_ &&
        (long)(millis() - login_lockout_until_) < 0) {
      server.send(429, "application/json",
                  "{\"ok\":false,\"error\":\"locked out\"}");
      return;
    }
    String pw = d["password"] | "";
    if (pw.length() == 0 || pw != cfg.ota_password) {
      login_failures_++;
      if (login_failures_ >= 5) {
        login_lockout_until_ = millis() + 60000UL;  // 60 s lockout
        login_failures_ = 0;
      }
      server.send(401, "application/json", "{\"ok\":false,\"error\":\"wrong password\"}");
      return;
    }
    login_failures_ = 0;
    login_lockout_until_ = 0;
    session_token_ = randomSessionToken();
    server.sendHeader("Set-Cookie",
                      "hcs_session=" + session_token_ +
                          "; HttpOnly; SameSite=Strict; Path=/");
    server.send(200, "application/json", "{\"ok\":true}");
  });

  server.on("/api/logout", HTTP_POST, [this]() {
    session_token_ = "";
    server.sendHeader("Set-Cookie",
                      "hcs_session=; HttpOnly; SameSite=Strict; Path=/; Max-Age=0");
    server.send(200, "application/json", "{\"ok\":true}");
  });

  // First-run / change admin password. Open while no password is set (or auth
  // is disabled); requires the current credentials once a password exists.
  server.on("/api/auth", HTTP_POST, [this, authOk]() {
    if (server.hasHeader("Origin") &&
        !originMatches(server.header("Origin"), server.hostHeader())) {
      server.send(403, "application/json",
                  "{\"ok\":false,\"error\":\"cross-origin rejected\"}");
      return;
    }
    HcsSettings& cfg = shared_ ? *shared_ : settings_;
    JsonDocument d;
    if (deserializeJson(d, server.arg("plain"))) {
      server.send(400, "application/json", "{\"ok\":false,\"error\":\"bad json\"}");
      return;
    }

    const bool has_enabled = d["enabled"].is<bool>();

    // Disabling auth is a control-plane change. When a password is set it
    // requires that password — an unauthenticated LAN client must not be
    // able to turn the lock off and then command the boiler. No password
    // set means there is nothing to protect.
    if (cfg.auth_enabled && cfg.ota_password.length() && !authOk()) {
      return;
    }

    if (has_enabled) cfg.auth_enabled = d["enabled"].as<bool>();

    if (d["password"].is<const char*>()) {
      String pw = d["password"] | "";
      pw = hcs_trim(pw);
      if (pw.length() < 4) {
        server.send(400, "application/json",
                    "{\"ok\":false,\"error\":\"password too short (min 4)\"}");
        return;
      }
      cfg.ota_password = pw;
      // Rotating the password must kill any stolen active session.
      session_token_ = "";
      login_failures_ = 0;
      login_lockout_until_ = 0;
    }

    SettingsStore store;
    store.begin();
    store.save(cfg);
    if (cfg_report_) cfg_report_(settingsSnapshotJson());
    server.send(200, "application/json", "{\"ok\":true}");
  });

  server.on("/api/control", HTTP_POST, [this, authOk]() {
    if (!authOk()) return;
    JsonDocument d;
    DeserializationError e = deserializeJson(d, server.arg("plain"));
    if (e) {
      server.send(400, "application/json",
                  "{\"ok\":false,\"error\":\"bad json\"}");
      return;
    }
    if (!d["ch_enable"].isNull()) {
      ot_.noteHeadEndCommand();
      ot_.setChEnable(d["ch_enable"].as<bool>());
    }
#if defined(ESP32)
    if (!d["txpower"].isNull()) {
      const float want = d["txpower"].as<float>();
      float best = 8.5f;
      const float steps[] = {19.5, 19, 18.5, 17, 15, 13, 11, 8.5, 7, 5};
      for (float s : steps)
        if (abs(want - s) < abs(want - best)) best = s;
      wifi_power_t e = WIFI_POWER_8_5dBm;
      if (best == 19.5f) e = WIFI_POWER_19_5dBm;
      else if (best == 19) e = WIFI_POWER_19dBm;
      else if (best == 18.5f) e = WIFI_POWER_18_5dBm;
      else if (best == 17) e = WIFI_POWER_17dBm;
      else if (best == 15) e = WIFI_POWER_15dBm;
      else if (best == 13) e = WIFI_POWER_13dBm;
      else if (best == 11) e = WIFI_POWER_11dBm;
      else if (best == 8.5f) e = WIFI_POWER_8_5dBm;
      else if (best == 7) e = WIFI_POWER_7dBm;
      else e = WIFI_POWER_5dBm;
      WiFi.setTxPower(e);
      HCS_LOG("wifi", "TX power set to %.1f dBm", best);
    }
#endif
    if (!d["led"].isNull() && led_fn_) {
      if (d["led"].is<const char*>()) {
        led_fn_(String(d["led"].as<const char*>()));
      } else if (d["led"].is<float>() || d["led"].is<int>()) {
        led_fn_(String(d["led"].as<int>(), 10));
      }
    }
    if (!d["dhw_enable"].isNull()) ot_.setDhwEnable(d["dhw_enable"].as<bool>());
    if (!d["flow_setpoint"].isNull()) {
      ot_.noteHeadEndCommand();
      ot_.setFlowSetpoint(constrain(d["flow_setpoint"].as<float>(), 20.0f, 90.0f));
    }
    if (!d["dhw_setpoint"].isNull()) {
      // "auto" / "off" → thermostat controls DHW (NaN); numeric °C otherwise
      if (d["dhw_setpoint"].is<const char*>()) {
        const char* s = d["dhw_setpoint"].as<const char*>();
        if (!s || !s[0] || strcasecmp(s, "auto") == 0 || strcasecmp(s, "off") == 0) {
          ot_.setDhwSetpoint(NAN);
        } else {
          ot_.setDhwSetpoint(constrain(strtof(s, nullptr), 30.0f, 70.0f));
        }
      } else {
        ot_.setDhwSetpoint(constrain(d["dhw_setpoint"].as<float>(), 30.0f, 70.0f));
      }
    }
    if (!d["max_modulation"].isNull())
      ot_.setMaxModulation(constrain(d["max_modulation"].as<int>(), 0, 100));
    if (!d["weather_comp"].isNull()) ot_.setWeatherComp(d["weather_comp"].as<bool>());
    if (!(d["wc_ref"].isNull() && d["wc_design"].isNull() &&
          d["wc_fmax"].isNull() && d["wc_fmin"].isNull())) {
      HcsWeatherComp wc = ot_.weatherCompCfg();
      if (!d["wc_ref"].isNull()) wc.t_out_ref = d["wc_ref"].as<float>();
      if (!d["wc_design"].isNull()) wc.t_out_design = d["wc_design"].as<float>();
      if (!d["wc_fmax"].isNull()) wc.flow_max = d["wc_fmax"].as<float>();
      if (!d["wc_fmin"].isNull()) wc.flow_min = d["wc_fmin"].as<float>();
      char csv[48];
      snprintf(csv, sizeof(csv), "%.1f,%.1f,%.1f,%.1f", wc.t_out_ref,
               wc.t_out_design, wc.flow_max, wc.flow_min);
      ot_.setWeatherCompCfg(csv);  // invalid combos are rejected atomically
    }
    server.send(200, "application/json", "{\"ok\":true}");
  });

  server.on("/api/settings", HTTP_GET, [this]() {
    // Read the live settings (LED toggles via /api/control mutate the
    // shared instance in main.cpp; our member copy is taken at boot only).
    const HcsSettings& live = shared_ ? *shared_ : settings_;
    auto esc = [](const String& v) {
      String o;
      o.reserve(v.length() + 8);
      for (unsigned i = 0; i < v.length(); ++i) {
        char c = v[i];
        if (c == '"' || c == '\\') o += '\\', o += c;
        else if (c == '\n') o += "\\n";
        else if (c == '\r') {}
        else o += c;
      }
      return o;
    };
    auto isSet = [](const String& v) { return v.length() > 0; };
    String j = "{";
    j += "\"device_name\":\"" + esc(live.device_name) + "\",";
    j += "\"mqtt_host\":\"" + esc(live.mqtt_host) + "\",";
    j += "\"mqtt_port\":" + String(live.mqtt_port) + ",";
    j += "\"mqtt_user\":\"" + esc(live.mqtt_user) + "\",";
    j += "\"mqtt_user_set\":" + String(isSet(live.mqtt_user) ? "true" : "false") + ",";
    j += "\"mqtt_prefix\":\"" + esc(live.mqtt_prefix) + "\",";
    j += "\"led_enable\":" + String(live.led_enable ? "true" : "false") + ",";
    j += "\"led_brightness\":" + String(live.led_brightness) + ",";
    j += "\"ota_password_set\":" +
         String(live.ota_password.length() ? "true" : "false") + ",";
    j += "\"auth_enabled\":" + String(live.auth_enabled ? "true" : "false");
    j += "}";
    server.send(200, "application/json", j);
  });

  server.on("/api/settings", HTTP_POST, [this, authOk]() {
    if (!authOk()) return;
    if (!applySettingsJson(server.arg("plain"))) {
      server.send(400, "application/json",
                  "{\"ok\":false,\"error\":\"bad json\"}");
      return;
    }
    server.send(200, "application/json",
                "{\"ok\":true,\"message\":\"saved, rebooting\"}");
  });

  server.on("/api/ota", HTTP_POST, [this, authOk]() {
    if (!authOk()) return;
    String body = server.arg("plain");
    String url;
    if (server.hasArg("url")) url = server.arg("url");
    if (!url.length()) {
      int i = body.indexOf("\"url\"");
      if (i >= 0) {
        int q1 = body.indexOf('"', body.indexOf(':', i) + 1);
        int q2 = body.indexOf('"', q1 + 1);
        if (q1 >= 0 && q2 > q1) url = body.substring(q1 + 1, q2);
      }
    }
    if (!url.length()) {
      server.send(400, "application/json",
                  "{\"ok\":false,\"error\":\"missing url\"}");
      return;
    }
    server.send(200, "application/json",
                "{\"ok\":true,\"message\":\"OTA starting\"}");
    server.client().flush();
    delay(300);
    startHttpUpdate(url);
  });

  server.on("/api/reboot", HTTP_POST, [this, authOk]() {
    if (!authOk()) return;
    server.send(200, "application/json", "{\"ok\":true}");
    scheduleReboot(500, "api/reboot");
  });

  // ---- 1-Wire sensors -------------------------------------------------
  // Failsafe configuration (web UI path; MQTT path lands via onFailsafeCfg)
  server.on("/api/failsafe", HTTP_POST, [this, authOk]() {
    if (!authOk()) return;
    JsonDocument d;
    DeserializationError e = deserializeJson(d, server.arg("plain"));
    if (e) {
      server.send(400, "application/json", "{\"ok\":false,\"error\":\"bad json\"}");
      return;
    }
    HcsSettings& cfg = shared_ ? *shared_ : settings_;
    if (d["enable"].is<bool>()) cfg.fs_enable = d["enable"].as<bool>();
    if (d["flow"].is<float>()) {
      float f = d["flow"].as<float>();
      cfg.fs_flow_c = f < 20 ? 20 : (f > 90 ? 90 : f);
    }
    if (d["grace_min"].is<int>()) {
      int g = d["grace_min"].as<int>();
      cfg.fs_grace_min = (uint8_t)constrain(g, 1, 120);
    }
    SettingsStore store;
    store.begin();
    store.save(cfg);
    if (fs_state_ptr_ && *fs_state_ptr_ == hcs::FsState::FAILSAFE &&
        cfg.fs_enable) {
      ot_.setChEnable(true);
      ot_.setFlowSetpoint(cfg.fs_flow_c);
    }
    server.send(200, "application/json", "{\"ok\":true}");
  });

  server.on("/api/sensors", HTTP_GET, [this]() {
    HCS_LOG("http", "GET /api/sensors");
    HcsSettings& cfgR = shared_ ? *shared_ : settings_;
    JsonDocument d;
    d["enabled"] = sensors_ ? sensors_->enabled() : false;
    d["pin"] = HCS_ONEWIRE_PIN;
    size_t n = sensors_ ? sensors_->count() : 0;
    d["count"] = (int)n;
    JsonArray arr = d["devices"].to<JsonArray>();
    unsigned long now = millis();
    for (size_t i = 0; i < n; i++) {
      const hcs::OwDevice& dev = sensors_->device(i);
      hcs::OwSlot sl = sensors_->slotForDevice(i);
      JsonObject o = arr.add<JsonObject>();
      char hex[17];
      hcs::ow_addr_to_hex(dev.addr, hex);
      o["addr"] = hex;
      o["health"] = hcs::ow_health_name(dev.health);
      o["family"] = dev.family;
      o["role"] = hcs::ow_role_name((hcs::OwRole)sl.role);
      if (sl.role == hcs::OW_ROLE_CUSTOM && sl.name[0]) o["name"] = sl.name;
      if (dev.valid && dev.health == hcs::OW_HEALTH_OK &&
          now - dev.ts_ms <= hcs::kOwStaleMs)
        o["temp_c"] = roundf(dev.celsius * 10) / 10.0f;
      else
        o["temp_c"] = nullptr;
    }
    JsonObject roles = d["roles"].to<JsonObject>();
    roles["outdoor"] = cfgR.ow_addr_outdoor();
    roles["return"] = cfgR.ow_addr_return();
    JsonObject eff = d["effective"].to<JsonObject>();
    auto chan = [&](const char* key, bool assigned, bool from_ot, float snap_c) {
      hcs::TempValue s = sensors_
            ? sensors_->roleValue(
                  strcmp(key, "outdoor") == 0 ? hcs::OW_ROLE_OUTDOOR
                                              : hcs::OW_ROLE_RETURN,
                  now)
            : hcs::TempValue();
      bool ot_valid = from_ot && !isnan(snap_c);
      float ot_c = ot_valid ? snap_c : NAN;
      hcs::TempValue v = hcs::resolve_temp(assigned, s.valid, s.celsius,
                                           ot_valid, ot_c);
      if (!v.valid && !isnan(snap_c)) {
        v.valid = true;
        v.celsius = snap_c;
      }
      JsonObject c = eff[key].to<JsonObject>();
      if (v.valid) c["c"] = roundf(v.celsius * 10) / 10.0f; else c["c"] = nullptr;
      c["src"] = hcs::resolve_temp_src(assigned, s.valid, ot_valid, ot_c);
      if (c["src"] == "none" && !isnan(snap_c))
        c["src"] = from_ot ? "opentherm" : (assigned && s.valid ? "sensor" : "none");
    };
    const auto& sn = ot_.snap();
    chan("outdoor", sensors_ && sensors_->outdoorAssigned(),
         sn.outdoor_from_ot, sn.outdoor_temp);
    chan("return", sensors_ && sensors_->returnAssigned(),
         sn.return_from_ot, sn.return_temp);
    String j;
    serializeJson(d, j);
    server.send(200, "application/json", j);
  });

  server.on("/api/sensors/config", HTTP_POST, [this, authOk]() {
    if (!authOk()) return;
    JsonDocument d;
    DeserializationError e = deserializeJson(d, server.arg("plain"));
    if (e || d["enabled"].is<bool>() == false) {
      server.send(400, "application/json",
                  "{\"ok\":false,\"error\":\"enabled:boolean required\"}");
      return;
    }
    HcsSettings& cfg = shared_ ? *shared_ : settings_;
    cfg.ow_enable = d["enabled"].as<bool>();
    SettingsStore store;
    store.begin();
    store.save(cfg);
    if (sensors_) {
      sensors_->configure(cfg.ow_enable, cfg.ow_slots, hcs::kOwMaxSlots);
    }
    server.send(200, "application/json", "{\"ok\":true}");
  });

  server.on("/api/sensors/assign", HTTP_POST, [this, authOk]() {
    if (!authOk()) return;
    JsonDocument d;
    DeserializationError e = deserializeJson(d, server.arg("plain"));
    const char* addr = e ? "" : (const char*)(d["addr"] | "");
    const char* role = e ? "" : (const char*)(d["role"] | "");
    const char* name = e ? "" : (const char*)(d["name"] | "");
    hcs::OwRole r;
    if (!hcs::ow_role_from_name(role, &r)) {
      server.send(400, "application/json",
                  "{\"ok\":false,\"error\":\"role must be "
                  "none|outdoor|return|custom\"}");
      return;
    }
    HcsSettings& cfg = shared_ ? *shared_ : settings_;
    if (!hcs::ow_assign(cfg.ow_slots, hcs::kOwMaxSlots, addr, r, name)) {
      server.send(400, "application/json",
                  "{\"ok\":false,\"error\":\"bad addr, full table, or "
                  "invalid/duplicate custom name\"}");
      return;
    }
    cfg.ow_slot_count = hcs::kOwMaxSlots;
    SettingsStore store;
    store.begin();
    store.save(cfg);
    if (sensors_) {
      sensors_->configure(cfg.ow_enable, cfg.ow_slots, hcs::kOwMaxSlots);
    }
    server.send(200, "application/json", "{\"ok\":true}");
  });

  server.on("/api/sensors/test", HTTP_POST, [this, authOk]() {
    if (!authOk()) return;
    if (!sensors_) {
      server.send(400, "application/json",
                  "{\"ok\":false,\"error\":\"no sensors\"}");
      return;
    }
    sensors_->selftestAll();
    JsonDocument d;
    d["ok"] = true;
    d["enabled"] = sensors_->enabled();
    d["pin"] = HCS_ONEWIRE_PIN;
    size_t n = sensors_->count();
    d["count"] = (int)n;
    JsonArray arr = d["devices"].to<JsonArray>();
    for (size_t i = 0; i < n; i++) {
      const hcs::OwDevice& dev = sensors_->device(i);
      hcs::OwSlot sl = sensors_->slotForDevice(i);
      JsonObject o = arr.add<JsonObject>();
      char hex[17];
      hcs::ow_addr_to_hex(dev.addr, hex);
      o["addr"] = hex;
      o["health"] = hcs::ow_health_name(dev.health);
      o["role"] = hcs::ow_role_name((hcs::OwRole)sl.role);
      if (sl.role == hcs::OW_ROLE_CUSTOM && sl.name[0]) o["name"] = sl.name;
      if (dev.valid && dev.health == hcs::OW_HEALTH_OK)
        o["temp_c"] = roundf(dev.celsius * 10) / 10.0f;
      else
        o["temp_c"] = nullptr;
    }
    String j;
    serializeJson(d, j);
    server.send(200, "application/json", j);
  });

#if defined(ESP32) && defined(HCS_GW_ENABLE)
  server.on("/api/gw/mode", HTTP_POST, [this, authOk]() {
    if (!authOk()) return;
    JsonDocument d;
    DeserializationError e = deserializeJson(d, server.arg("plain"));
    const char* m = e ? "" : (const char*)(d["mode"] | "");
    if (!strlen(m) || (strcmp(m, "gateway") && strcmp(m, "master_only") &&
                       strcmp(m, "auto"))) {
      server.send(400, "application/json",
                  "{\"ok\":false,\"error\":\"mode must be auto|gateway|master_only\"}");
      return;
    }
    uint8_t cfg = strcmp(m, "gateway") == 0   ? HCS_GW_GATEWAY
                  : strcmp(m, "master_only") == 0 ? HCS_GW_MASTER_ONLY
                                                  : HCS_GW_AUTO;
    liveCfg().gw_cfg = cfg;
    SettingsStore store;
    store.begin();
    store.save(liveCfg());
    if (shared_) settings_ = *shared_;
    server.send(200, "application/json",
                "{\"ok\":true,\"message\":\"saved, rebooting\"}");
    scheduleReboot(800, "gw mode change");
  });

  server.on("/api/gw/override", HTTP_POST, [this, authOk]() {
    if (!authOk()) return;
    if (!gw_) {
      server.send(409, "application/json",
                  "{\"ok\":false,\"error\":\"gateway not active\"}");
      return;
    }
    JsonDocument d;
    DeserializationError e = deserializeJson(d, server.arg("plain"));
    if (e) {
      server.send(400, "application/json",
                  "{\"ok\":false,\"error\":\"bad json\"}");
      return;
    }
    if (!d["release"].isNull() && d["release"].as<bool>()) {
      gw_->setOverrideSetpointC((float)NAN);
    } else if (!d["setpoint"].isNull()) {
      gw_->setOverrideSetpointC(
          constrain(d["setpoint"].as<float>(), 20.0f, 90.0f));
    }
    server.send(200, "application/json", "{\"ok\":true}");
  });
#endif

  // Audit F14: collect Origin so mutating handlers can reject cross-site
  // form posts (drive-by CSRF) even when no password is configured.
  // Cookie must be collected or the session set by /api/login is invisible
  // to authOk() and every later control call 401s.
  // ESP8266's two-argument form is the variadic template, not (array, count).
#ifdef ESP8266
  server.collectHeaders("Origin", "Cookie");
#else
  static const char* kCorsHeaders[] = {"Origin", "Cookie"};
  server.collectHeaders(kCorsHeaders, 2);
#endif

  server.begin();
  http_started_ = true;
  Serial.printf("[http] http://%s/  OTA POST /api/ota\n",
                WiFi.localIP().toString().c_str());
}

void NetServices::beginArduinoOta(const HcsSettings& settings,
                                  const String& hostname) {
  ArduinoOTA.setHostname(hostname.c_str());
  // No password means an open unsigned network flash. HTTP OTA stays
  // available and still checks the signature. ArduinoOTA does not.
  if (!settings.ota_password.length()) {
    Serial.println(F("[ota] ArduinoOTA disabled — no admin password set"));
    return;
  }
  ArduinoOTA.setPassword(settings.ota_password.c_str());
  ArduinoOTA.onStart([]() { Serial.println(F("[ota] ArduinoOTA start")); });
  ArduinoOTA.onEnd([]() { Serial.println(F("[ota] ArduinoOTA end")); });
  ArduinoOTA.onError([](ota_error_t e) {
    Serial.printf("[ota] error %u\n", (unsigned)e);
  });
  ArduinoOTA.begin();
}

// ── Bulletproof Wi-Fi: active re-association with escalation ─────────
// The original main.cpp does a passive WiFi.reconnect() every 15 s, but
// the ESP32 Wi-Fi stack can stop trying after repeated dips. This tick
// escalates via reconnect() once a minute (decision host-tested in
// hcs_wifi_heal.h); a full dissociate+begin was deliberately retired —
// it wedged C3 stacks. A 10-minute solid outage with reconnects already
// failing schedules a clean restart (self-heal).
constexpr unsigned long WIFI_RECON_SOFT_MS = 10000;    // 10 s between attempts

void NetServices::bulletproofWifiTick() {
  const bool connected = WiFi.status() == WL_CONNECTED;
  if (connected) {
    if (wifi_down_since_ms_ != 0) {
      HCS_LOG("wifi", "recovered after %lu s",
              (millis() - wifi_down_since_ms_) / 1000);
    }
    wifi_down_since_ms_ = 0;
    wifi_fail_count_ = 0;
    wifi_force_count_ = 0;
    return;  // healthy
  }
  if (wifi_down_since_ms_ == 0) wifi_down_since_ms_ = millis();

  // Self-heal: if the Wi-Fi stack stays dead for 10+ minutes while full
  // re-associations also failed, the driver is wedged in a state that no
  // in-loop call can clear — saw 11 h of this after the 1.5.5 OTA window.
  // A clean restart needs ~90 s and self-heals the stack.
  if (hcs::wifi_heal_decide(false, millis() - wifi_down_since_ms_,
                            wifi_force_count_, reboot_pending_) ==
      hcs::WifiHealAction::RESTART) {
    wifi_down_since_ms_ = 0;
    wifi_fail_count_ = 0;
    wifi_force_count_ = 0;
    HCS_LOG("wifi", "wedged long outage, forced re-associations failed — restart");
    scheduleReboot(500, "wifi wedged");
    return;
  }

  // Debounce tick (max once per second to not thrash the Wi-Fi stack).
  static unsigned long last_tick = 0;
  if (millis() - last_tick < 1000) return;
  last_tick = millis();

  wifi_fail_count_++;
  // C3 AUTH_EXPIRE / stack wedge: never WiFi.disconnect()+begin() from
  // the loop. AutoReconnect + reconnect() is the documented path — the
  // decision lives in the host-tested hcs_wifi_heal.h now.
  if (hcs::wifi_recon_decide(wifi_fail_count_) == hcs::WifiReconAction::SOFT_RECONNECT) {
    if (wifi_fail_count_ != 1) wifi_force_count_++;
    HCS_LOG("wifi", "offline %u s — reconnect()", wifi_fail_count_);
    WiFi.reconnect();
  }
}

void NetServices::loop() {
  HCS_MARK("net.rb");
  otaRollbackTick();
  bulletproofWifiTick();  // active re-association + wedge self-heal (was orphaned)
  if (reboot_pending_ && millis() > reboot_at_ms_) {
    HCS_LOG("reboot", "executing now (%s)", last_reboot_reason_.c_str());
    delay(80);
    ESP.restart();
  }
  HCS_MARK("net.http");
  if (http_started_) {
    server.handleClient();
  }
  HCS_MARK("net.aota");
  ArduinoOTA.handle();
}

void NetServices::otaReport(const String& state, int progress,
                            const String& error) {
  if (!ota_report_) return;
  String j = "{\"state\":\"" + state + "\"";
  if (progress >= 0) j += ",\"progress\":" + String(progress);
  if (error.length()) {
    String e = error;
    e.replace("\\", "\\\\");
    e.replace("\"", "\\\"");
    j += ",\"error\":\"" + e + "\"";
  }
  j += "}";
  ota_last_report_ms_ = millis();
  ota_report_(j);
}

String NetServices::settingsSnapshotJson() const {
  auto esc = [](const String& v) {
    String o;
    o.reserve(v.length() + 8);
    for (unsigned i = 0; i < v.length(); ++i) {
      char c = v[i];
      if (c == '"' || c == '\\') o += '\\', o += c;
      else if (c == '\n') o += "\\n";
      else if (c == '\r') {}
      else o += c;
    }
    return o;
  };
  auto isSet = [](const String& v) { return v.length() > 0; };
  String j = "{";
  const HcsSettings& s = liveCfg();
  j += "\"device_name\":\"" + esc(s.device_name) + "\",";
  j += "\"mqtt_host\":\"" + esc(s.mqtt_host) + "\",";
  j += "\"mqtt_port\":" + String(s.mqtt_port) + ",";
  j += "\"mqtt_user\":\"" + esc(s.mqtt_user) + "\",";
  j += "\"mqtt_user_set\":" + String(isSet(s.mqtt_user) ? "true" : "false") + ",";
  j += "\"mqtt_prefix\":\"" + esc(s.mqtt_prefix) + "\",";
  j += "\"ota_password_set\":" +
       String(s.ota_password.length() ? "true" : "false") + ",";
  j += "\"auth_enabled\":" + String(s.auth_enabled ? "true" : "false");
  j += "}";
  return j;
}

bool NetServices::applySettingsJson(const String& json) {
  JsonDocument d;
  if (deserializeJson(d, json)) return false;

  HcsSettings& cfg = liveCfg();
  const char* v;
  if ((v = d["device_name"] | (const char*)nullptr))
    cfg.device_name = hcs_trim(v).substring(0, 31);
  if ((v = d["mqtt_host"] | (const char*)nullptr))
    cfg.mqtt_host = hcs_trim(v).substring(0, 63);
  int p = d["mqtt_port"] | -1;
  if (p > 0 && p < 65536) cfg.mqtt_port = (uint16_t)p;
  if ((v = d["mqtt_user"] | (const char*)nullptr))
    cfg.mqtt_user = hcs_trim(v).substring(0, 31);
  if ((v = d["mqtt_pass"] | (const char*)nullptr))
    cfg.mqtt_pass = String(v).substring(0, 31);
  if ((v = d["mqtt_prefix"] | (const char*)nullptr))
    cfg.mqtt_prefix = hcs_trim(v).substring(0, 15);
  if (d["led_enable"].is<bool>()) cfg.led_enable = d["led_enable"].as<bool>();
  if (d["led_brightness"].is<int>()) {
    int b = d["led_brightness"].as<int>();
    cfg.led_brightness = (uint8_t)constrain(b, 1, 255);
  }
  if ((v = d["ota_password"] | (const char*)nullptr))
    cfg.ota_password = String(v).substring(0, 31);
  if (d["auth_enabled"].is<bool>()) cfg.auth_enabled = d["auth_enabled"].as<bool>();

  SettingsStore store;
  store.begin();
  store.save(cfg);
  if (shared_) settings_ = *shared_;

  // Echo the new state before the reboot pulls the MQTT link down.
  if (cfg_report_) cfg_report_(settingsSnapshotJson());
  scheduleReboot(1500, "settings saved");
  return true;
}

void NetServices::checkForAutoUpdate() {
#if HCS_AUTO_UPDATE
  static unsigned long last_check_ms_ = 0;
  static bool first_check_done_ = false;
  unsigned long now = millis();
  // Never interrupt a burn or an update. The deferral must NOT consume the
  // cadence slot: a check that lands while the burner fires (most of winter)
  // was postponed a full 6 h, silently stretching update latency to 12–24 h+
  // (first audit #1). The due time is carried instead — the next pass where
  // the guard clears runs the check immediately.
  if (ota_busy_ || reboot_pending_ || ot_.snap().flame) return;
  bool due = false;
  if (auto_update_now_) {
    auto_update_now_ = false;  // explicit hub request: skip the cadence
    due = true;
    HCS_LOG("ota", "update check requested by head-end");
  } else if (!first_check_done_) {
    if (now < AUTO_CHECK_FIRST_DELAY_MS) return;   // boot grace
    first_check_done_ = true;
    due = true;
  } else if (now - last_check_ms_ >= AUTO_CHECK_EVERY_MS) {
    due = true;
  }
  if (!due) return;
  last_check_ms_ = now;

  String url = String("http://") + hub_host_ + ":" + AUTO_HUB_HTTP_PORT
             + "/home_climate_control_static/firmware/latest.json";
  HTTPClient cli;
  cli.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  WiFiClient client;
  cli.begin(client, url);
  int code = cli.GET();
  if (code != HTTP_CODE_OK) {
    Serial.printf("[ota] auto-check: manifest fetch failed (HTTP %d)\n", code);
    cli.end();
    return;
  }
  String body = cli.getString();
  cli.end();

  JsonDocument d;
  if (deserializeJson(d, body)) {
    Serial.println("[ota] auto-check: manifest parse failed");
    return;
  }
  const char* remote_ver = d[HCS_BOARD_NAME]["version"] | "";
  const char* remote_url = d[HCS_BOARD_NAME]["url"] | "";
  if (!remote_ver[0] || !remote_url[0]) {
    Serial.println("[ota] auto-check: no entry for this board");
    return;
  }
  // version compare: numeric tuple, newest wins
  auto parts = [](const char* v, int out[3]) {
    int i = 0; const char* p = v;
    while (i < 3 && *p) {
      long n = 0;
      while (*p && *p != '.') n = n * 10 + (*p++ - '0');
      out[i++] = (int)n;
      if (*p == '.') p++;
    }
  };
  int mine[3] = {0,0,0}, theirs[3] = {0,0,0};
  parts(HCS_FW_VERSION, mine);
  parts(remote_ver, theirs);
  bool newer = theirs[0] > mine[0]
            || (theirs[0] == mine[0] && theirs[1] > mine[1])
            || (theirs[0] == mine[0] && theirs[1] == mine[1] && theirs[2] > mine[2]);
  if (!newer) {
    Serial.printf("[ota] auto-check: up to date (mine %s, hub %s)\n",
                  HCS_FW_VERSION, remote_ver);
    return;
  }
  Serial.printf("[ota] auto-check: hub offers %s (mine %s) — updating\n",
                remote_ver, HCS_FW_VERSION);
  startHttpUpdate(String(remote_url));   // the signed, verified flow
#else
  return;
#endif
}

bool NetServices::startHttpUpdate(const String& url) {
  // Reentrancy guard: MQTT + HTTP fallback can both deliver the command.
  if (ota_busy_) return false;
  // Reject non-http(s) schemes and loopback/link-local hosts (SSRF to cloud
  // metadata / internal services). LAN mirrors (private IPs, .local names)
  // are unchanged.
  if (!url.startsWith("http://") && !url.startsWith("https://")) {
    HCS_LOG("ota", "rejected — scheme not http/https");
    return false;
  }
  {
    String host = url.substring(url.indexOf("://") + 3);
    int cut = 0;
    while (cut < (int)host.length() && host[cut] != '/' && host[cut] != ':' &&
           host[cut] != '?')
      cut++;
    host = host.substring(0, cut);
    host.toLowerCase();
    if (host.length() == 0 || host == "localhost" ||
        host.startsWith("127.") || host.startsWith("169.254.") ||
        host == "[::1]" || host == "::1") {
      HCS_LOG("ota", "rejected — unsafe host");
      return false;
    }
  }
  // Reboot-race guard: a settings save / gw change / api/reboot that is
  // already scheduled must win — an OTA racing it writes a fresh image
  // mid-reboot and has wedged boards in the past (see 1.5.4→1.5.5 window).
  if (reboot_pending_) {
    HCS_LOG("ota", "rejected — reboot pending (%s)",
            last_reboot_reason_.c_str());
    return false;
  }
#if defined(ESP32) && defined(HCS_LOOP_WDT)
  // OTA download can block the loop for minutes on a slow mirror — take
  // the loop task off the watchdog for the duration so it can't fire.
  esp_task_wdt_delete(nullptr);
#endif
  ota_busy_ = true;
  ota_last_progress_ = -1;

  Serial.printf("[ota] pulling %s\n", url.c_str());
  otaReport("starting", 0, "");

#if defined(ESP8266)
  auto progress = [this](int cur, int total) {
    if (total <= 0) return;
    int pct = (int)((long long)cur * 100 / total);
    unsigned long now = millis();
    if (pct != ota_last_progress_ &&
        (pct - ota_last_progress_ >= 4 ||
         now - ota_last_report_ms_ >= 500 || pct >= 100)) {
      ota_last_progress_ = pct;
      otaReport("downloading", pct, "");
    }
  };
#endif

#if defined(ESP32) || defined(ESP8266)
  // Signed + streamed update (ECDSA P-256 over SHA-256 — mbedtls on ESP32,
  // BearSSL on ESP8266). Keeps the OpenTherm loop fed during the download
  // and refuses to boot an image whose signature does not match the
  // baked-in public key.
  bool ok = signedHttpUpdate(url);
#if defined(ESP32) && defined(HCS_LOOP_WDT)
  esp_task_wdt_add(nullptr);  // re-arm the loop watchdog after OTA
#endif
  ota_busy_ = false;
  return ok;
#else
  ota_busy_ = false;
  return false;
#endif
}

#if defined(ESP32) || defined(ESP8266)
bool NetServices::signedHttpUpdate(const String& url) {
  // 1) Fetch the 64-byte signature (sibling of the image).
  HTTPClient sigCli;
  sigCli.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
#if defined(ESP8266)
  WiFiClient clientPlain;
  WiFiClientSecure clientSecure;
  WiFiClient& sigClient = url.startsWith("https") ? clientSecure : clientPlain;
  sigCli.begin(sigClient, url + ".sig");  // ESP8266 requires the client arg
#else
  sigCli.begin(url + ".sig");
#endif
  int sig_code = sigCli.GET();
  uint8_t sig[64];
  bool have_sig = false;
  if (sig_code == HTTP_CODE_OK && sigCli.getSize() == 64) {
    int got = 0;
    WiFiClient* s = sigCli.getStreamPtr();
    while (got < 64 && s && s->available()) {
      int n = s->read(sig + got, 64 - got);
      if (n <= 0) break;
      got += n;
    }
    have_sig = (got == 64);
  }
  sigCli.end();
  if (!have_sig) {
    Serial.println(F("[ota] no .sig alongside image — refusing unsigned update"));
    roll_target_url_ = ""; roll_pending_ = false;
    otaReport("failed", -1, "signature (.sig) missing");
    return false;
  }

  // 2) Stream the image into the OTA slot, hashing as we go.
  HTTPClient cli;
  cli.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
#if defined(ESP8266)
  cli.begin(url.startsWith("https") ? clientSecure : clientPlain, url);
#else
  cli.begin(url);
#endif
  int code = cli.GET();
  if (code != HTTP_CODE_OK) {
    Serial.printf("[ota] download failed (HTTP %d)\n", code);
    cli.end();
    roll_target_url_ = ""; roll_pending_ = false;
    otaReport("failed", -1, "download failed");
    return false;
  }
  int total = cli.getSize();
  if (total <= 0) {
    Serial.println(F("[ota] unknown content length — refusing"));
    cli.end();
    otaReport("failed", -1, "unknown content length");
    return false;
  }

#if defined(ESP32)
  mbedtls_sha256_context sha;
  mbedtls_sha256_init(&sha);
#if (MBEDTLS_VERSION_MAJOR < 3)
#define MB_SHA_starts mbedtls_sha256_starts_ret
#define MB_SHA_update mbedtls_sha256_update_ret
#define MB_SHA_finish mbedtls_sha256_finish_ret
#else
#define MB_SHA_starts mbedtls_sha256_starts
#define MB_SHA_update mbedtls_sha256_update
#define MB_SHA_finish mbedtls_sha256_finish
#endif
  MB_SHA_starts(&sha, 0);
  #define MB_SHA_free(cx) mbedtls_sha256_free(cx)
#elif defined(ESP8266)
  // BearSSL hash engine — interface differs from mbedtls, mapped onto the
  // same MB_SHA_* macros so the streaming code is platform-neutral.
  br_sha256_context sha;
  br_sha256_init(&sha);
  br_sha256_update(&sha, nullptr, 0);
  #define MB_SHA_starts(cx, zero) ((void)(cx), (void)(zero))
  #define MB_SHA_update(cx, data, len) br_sha256_update((cx), (data), (len))
  #define MB_SHA_finish(cx, out) br_sha256_out((cx), (out))
  #define MB_SHA_free(cx) ((void)0)
#endif

  if (!Update.begin(total)) {
    cli.end();
    MB_SHA_free(&sha);
    // Not enough OTA space for this image size — the running partition
    // table is smaller than the image. OTA can never rewrite the table;
    // a size failure here is the board telling the hub the truth.
    otaReport("failed", -1,
              "no OTA slot for " + String(total) +
                  " B (partition table too small — needs a USB flash)");
    return false;
  }

  WiFiClient* stream = cli.getStreamPtr();
  uint8_t buf[1024];
  int written = 0;
  bool ok = true;
  unsigned long last_progress_ms = millis();
  ota_last_progress_ = -1;
  while (cli.connected() && written < total) {
    // Stall watchdog: a mirror that stops mid-body (proxy blip, hung
    // remote) used to freeze the device for good — the loop only escaped
    // on FIN/EOF. Abort when no bytes arrive for 15 s.
    if (millis() - last_progress_ms > 15000UL) {
      Serial.println(F("[ota] stream stalled >15 s — aborting"));
#if defined(ESP8266)
      Update.end(false);  // partial write → Updater clears, boot unchanged
#else
      Update.abort();
#endif
      cli.end();
      MB_SHA_free(&sha);
      roll_target_url_ = ""; roll_pending_ = false;
      otaReport("failed", -1, "download stalled");
      return false;
    }
    if (stream && stream->available()) {
      int n = stream->read(buf, sizeof(buf));
      if (n > 0) {
        last_progress_ms = millis();
        MB_SHA_update(&sha, buf, n);
        if (Update.write(buf, n) != (size_t)n) {
          ok = false;
          break;
        }
        written += n;
        int pct = (int)((long long)written * 100 / total);
        unsigned long now = millis();
        if (pct != ota_last_progress_ &&
            (pct - ota_last_progress_ >= 4 ||
             now - ota_last_report_ms_ >= 500 || pct >= 100)) {
          ota_last_progress_ = pct;
          otaReport("downloading", pct, "");
        }
        // Keep OpenTherm alive while the download blocks the loop.
        ot_.poll();
      }
    } else {
      delay(2);
    }
    yield();
  }
  cli.end();

  if (!ok || written != total) {
#if defined(ESP8266)
    Update.end(false);  // partial write → Updater clears, boot unchanged
#else
    Update.abort();
#endif
    MB_SHA_free(&sha);
    otaReport("failed", -1, "download interrupted");
    return false;
  }

  uint8_t digest[32];
  MB_SHA_finish(&sha, digest);
  MB_SHA_free(&sha);

  // 3) Verify the ECDSA signature over the digest before booting.
  if (!hcs_ota_verify_signature(digest, sig)) {
#if defined(ESP8266)
    // Full image already written — do NOT call end() here: on ESP8266
    // end() with the expected size COMMITs to eboot. Leaving the updater
    // open never commits, so the old firmware keeps booting.
    Serial.println(F("[ota] rejected before commit"));
#else
    Update.abort();
#endif
    Serial.println(F("[ota] SIGNATURE VERIFICATION FAILED — image rejected"));
    otaReport("failed", -1, "signature verification failed");
    return false;
  }

  // 4) Finalize (sets the boot partition) and reboot.
  if (!Update.end(true)) {
    Serial.println(F("[ota] Update.end failed"));
    otaReport("failed", -1, "Update.end failed");
    return false;
  }
  Serial.println(F("[ota] signature verified — rebooting"));
  // The image is flashed AND verified — NOW it earns a rollback target.
  otaMarkTarget(url);
  otaReport("done", 100, "");
  scheduleReboot(1200, "ota complete");
  return true;
}
#endif

void NetServices::scheduleReboot(unsigned long delayMs, const char* reason) {
  reboot_pending_ = true;
  reboot_at_ms_ = millis() + delayMs;
  last_reboot_reason_ = reason ? reason : "unspecified";
  HCS_LOG("reboot", "scheduled in %lums — %s",
          (unsigned long)delayMs, last_reboot_reason_.c_str());
#if defined(ESP32)
  // Persist why: lost on restart otherwise, and boot forensics (the 1.5.5
  // F.95 outage) depend on knowing whether the heal path or a panic won.
  Preferences pp;
  if (pp.begin("hcsrst", false)) {
    pp.putString("last", last_reboot_reason_);
    pp.end();
  }
#endif
}


// ── OTA rollback watchdog ────────────────────────────────────────────────
// Before every remote flash we persist the target URL. After boot we wait
// OTA_ROLL_CONFIRM_MS for MQTT to prove the image works; a healthy boot
// promotes target→known-good. If MQTT never comes up within
// OTA_ROVERT_MS and we still know a good image, we pull that one back.
// Attempts are capped so a genuinely broken pair of images can't loop.

static const char* ROLL_PATH = "/otaroll.json";
constexpr unsigned long OTA_CONFIRM_AFTER_MS = 90000;
constexpr unsigned long OTA_REVERT_AFTER_MS  = 180000;
constexpr uint8_t      OTA_MAX_ATTEMPTS      = 3;

void NetServices::otaRollLoad_() {
  if (roll_loaded_) return;
  roll_loaded_ = true;
  File f = LittleFS.open(ROLL_PATH, "r");
  if (!f) return;
  JsonDocument d;
  if (!deserializeJson(d, f)) {
    roll_target_url_ = d["t"] | "";
    roll_good_url_   = d["g"] | "";
    roll_attempts_   = d["a"] | 0;
    roll_pending_    = roll_target_url_.length() > 0;
  }
  f.close();
}

void NetServices::otaRollSave_() {
  JsonDocument d;
  d["t"] = roll_target_url_;
  d["g"] = roll_good_url_;
  d["a"] = roll_attempts_;
  File f = LittleFS.open(ROLL_PATH, "w");
  if (!f) return;
  serializeJson(d, f);
  f.close();
}

void NetServices::otaMarkTarget(const String& url) {
  otaRollLoad_();
  roll_target_url_ = url;
  roll_pending_    = true;
  roll_saw_health_ = false;  // re-arm health latch for the new image
  otaRollSave_();
  HCS_LOG("roll", "target marked attempt=%u", roll_attempts_ + 1);
}

void NetServices::otaRollbackTick() {
  otaRollLoad_();  // restore pending flag from LittleFS after reboot
  if (!roll_pending_) return;
  const unsigned long up = millis();
  const bool mqtt_ok = mqtt_ok_fn_ ? mqtt_ok_fn_() : false;
  // A board that is exchanging OpenTherm frames with the boiler is
  // demonstrably alive, even if MQTT is momentarily down — a broker/network
  // blip must not cause a healthy image to be reverted.
  const bool ot_ok = ot_.snap().valid;

  if (mqtt_ok || ot_ok) roll_saw_health_ = true;

  if (up >= OTA_CONFIRM_AFTER_MS && roll_saw_health_) {
    HCS_LOG("roll", "image confirmed healthy (mqtt=%d ot=%d)", mqtt_ok, ot_ok);
    roll_good_url_    = roll_target_url_;
    roll_target_url_  = "";
    roll_attempts_    = 0;
    roll_pending_     = false;
    otaRollSave_();
    return;
  }

  if (up >= OTA_REVERT_AFTER_MS && !roll_saw_health_) {
    if (roll_attempts_ + 1 >= OTA_MAX_ATTEMPTS || roll_good_url_.length() == 0) {
      HCS_LOG("roll", "give up revert attempts=%u", roll_attempts_);
      roll_pending_ = false;
      roll_target_url_ = "";
      otaRollSave_();
      return;
    }
    roll_attempts_++;
    otaRollSave_();
    HCS_LOG("roll", "reverting to known-good attempt=%u", roll_attempts_);
    roll_pending_ = false;          // otaMarkTarget will re-mark with prev URL
    startHttpUpdate(roll_good_url_);
  }
}


