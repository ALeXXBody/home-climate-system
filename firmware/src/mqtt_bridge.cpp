#include "mqtt_bridge.h"
#include "topics.h"
#include "config.h"
#include "hcs_commands.h"
#include "hcs_boiler_text.h"
#include "hcs_sensors.h"
#include "hcs_sys_log.h"
#if defined(ESP32) && defined(HCS_GW_ENABLE)
#include "ot_gateway.h"
#endif

MqttBridge* MqttBridge::instance_ = nullptr;

MqttBridge::MqttBridge(Client& net, OtMaster& ot) : mqtt_(net), ot_(ot) {
  instance_ = this;
}

void MqttBridge::thunk(char* topic, byte* payload, unsigned int length) {
  if (instance_) instance_->onMessage(topic, payload, length);
}

void MqttBridge::begin(const char* host, uint16_t port, const char* user,
                       const char* pass) {
  user_ = hcs_trim(user ? user : "");
  pass_ = pass ? pass : "";
  host_ = hcs_trim(host ? host : "");
  if (!port) port = 1883;
  port_ = port;
  // Hosts/IPs never contain whitespace. Strip it (self-heals values saved
  // dirty by portal forms) so PubSubClient cannot fail DNS silently.
  while (host_.indexOf(' ') >= 0) host_.replace(" ", "");
  while (host_.indexOf('\t') >= 0) host_.replace("\t", "");
  while (host_.indexOf('\r') >= 0) host_.replace("\r", "");
  while (host_.indexOf('\n') >= 0) host_.replace("\n", "");
  host_ok_ = false;
  if (!host_.length() || hcs_host_is_placeholder(host_)) {
    Serial.printf("[mqtt] no broker configured (%s)\n",
                  host_.length() ? "template placeholder" : "empty");
    return;
  }
  if (host_.length() > 63) {
    Serial.println("[mqtt] broker host too long (>63)");
    return;
  }
  host_ok_ = true;
  session_started_ms_ = millis();
  mqtt_.setServer(host_.c_str(), port_);
  mqtt_.setCallback(thunk);
  mqtt_.setBufferSize(1024);
  // Audit F7: default 15 s socket timeout stalled the whole loop during
  // every reconnect attempt against an unreachable broker.
  mqtt_.setSocketTimeout(4);
  // Zombie-session guard: PubSubClient's connected() only peeks the TCP
  // socket, which stays "alive" on a route that died under it (an IP or AP
  // change mid-session does exactly that). Tighten the keepalive so the
  // outbound PINGREQ cadence is honest, and rely on the loop-side max-age
  // rebinding below to never trust a session older than MQTT_MAX_SESSION_MS.
  mqtt_.setKeepAlive(30);
  Serial.printf("[mqtt] broker %s:%u user='%s'\n", host_.c_str(), port_,
                user_.length() ? user_.c_str() : "(anonymous)");
}

void MqttBridge::setDeviceInfo(const String& name, const String& ip) {
  device_name_ = name;
  ip_ = ip;
}

void MqttBridge::loop() {
  if (!host_ok_) return;  // rejected/absent config: stay silent but visible
  if (!mqtt_.connected()) {
    reconnect();
  } else {
    mqtt_.loop();
    // Session-lifetime rebinding: a quiet socket can outlive the session it
    // sits on (route died, broker restarted, NAT re-bound). Quiet nights are
    // LEGITIMATE (no commands for hours) — so no inbound-decay trigger; the
    // unconditional max-age rebind bounds a zombie's lifetime instead: the
    // session is torn down and rebuilt on a fixed clock (a ~2 s gap, and
    // LWT+retain keep the hub's picture correct through it). October 2026:
    // the hub stayed blind for 7 days under exactly this wedge.
    if (millis() - session_started_ms_ > MQTT_MAX_SESSION_MS) {
      Serial.printf("[mqtt] session age > %lu ms — rebinding\n",
                    MQTT_MAX_SESSION_MS);
      session_started_ms_ = millis();
      mqtt_.disconnect();
      reconnect();
    }
  }

  unsigned long now = millis();
  if (mqtt_.connected() && now - last_telemetry_ms_ >= TELEMETRY_INTERVAL_MS) {
    last_telemetry_ms_ = now;
    if (publishTelemetry(ot_.snap())) {
      last_publish_ok_ms_ = now;
    }
  }
  if (mqtt_.connected() && now - last_discovery_ms_ >= DISCOVERY_INTERVAL_MS) {
    last_discovery_ms_ = now;
    publishDiscovery();
  }
}

void MqttBridge::reconnect() {
  static unsigned long delay_ms = MQTT_RECONNECT_MS;
  unsigned long now = millis();
  if (now - last_reconnect_ms_ < delay_ms) return;
  last_reconnect_ms_ = now;

  String clientId = String("hcs-") + node_id_;
  String lwt = hcsTopic(node_id_, "online");
  bool ok;
  if (user_.length()) {
    ok = mqtt_.connect(clientId.c_str(), user_.c_str(), pass_.c_str(),
                       lwt.c_str(), 0, true, "offline");
  } else {
    ok = mqtt_.connect(clientId.c_str(), lwt.c_str(), 0, true, "offline");
  }
  if (!ok) {
    // PubSubClient state codes: -4 timeout, -3 lost, -2 failed(TCP/DNS),
    // -1 disconnected, 5 bad user/pass — log EVERY failure so a dead
    // broker link is never silent again.
    Serial.printf("[mqtt] connect to %s:%u failed (state=%d, retry in %lus)\n",
                  host_.c_str(), port_, mqtt_.state(),
                  (delay_ms = min(2 * delay_ms, 60000UL)) / 1000);
    return;
  }
  Serial.println("[mqtt] connected");
  delay_ms = MQTT_RECONNECT_MS;
  session_started_ms_ = millis();   // the rebind clock resets with the session
  publish(lwt, "online", true);
  subscribeAll();
  publishDiscovery();
  last_discovery_ms_ = millis();
}

void MqttBridge::subscribeAll() {
  mqtt_.subscribe(hcsSetTopic(node_id_, "ch_enable").c_str());
  mqtt_.subscribe(hcsSetTopic(node_id_, "flow_setpoint").c_str());
  mqtt_.subscribe(hcsSetTopic(node_id_, "max_modulation").c_str());
  mqtt_.subscribe(hcsSetTopic(node_id_, "dhw_enable").c_str());
  mqtt_.subscribe(hcsSetTopic(node_id_, "dhw_setpoint").c_str());
  mqtt_.subscribe(hcsSetTopic(node_id_, "weather_comp").c_str());
  mqtt_.subscribe(hcsSetTopic(node_id_, "weather_comp_cfg").c_str());
  mqtt_.subscribe(hcsSetTopic(node_id_, "failsafe_cfg").c_str());
  mqtt_.subscribe(hcsSetTopic(node_id_, "ota_url").c_str());
  mqtt_.subscribe(hcsSetTopic(node_id_, "settings").c_str());
  mqtt_.subscribe(hcsSetTopic(node_id_, "reboot").c_str());
  mqtt_.subscribe(hcsSetTopic(node_id_, "max_tset").c_str());
  mqtt_.subscribe(hcsSetTopic(node_id_, "clear_tset_cap").c_str());
  mqtt_.subscribe(hcsSetTopic(node_id_, "led").c_str());
  mqtt_.subscribe(hcsSetTopic(node_id_, "check_update").c_str());
#if defined(ESP32) && defined(HCS_GW_ENABLE)
  mqtt_.subscribe(hcsSetTopic(node_id_, "gw/set_mode").c_str());
  mqtt_.subscribe(hcsSetTopic(node_id_, "gw/override_setpoint").c_str());
#endif

  // Global discovery ping, plus the per-node one: HCC's deaf-watch
  // publishes hcs/<node>/set/discovery_ping every 5 min intending "re-
  // announce yourself" — it was silently ignored until now (audit #4).
  mqtt_.subscribe("hcs/discovery/ping");
  mqtt_.subscribe(hcsSetTopic(node_id_, "discovery_ping").c_str());
}

void MqttBridge::onMessage(char* topic, byte* payload, unsigned int length) {
  String t(topic);
  String p;
  p.reserve(length + 1);
  for (unsigned int i = 0; i < length; i++) p += (char)payload[i];
  p.trim();
  handleCommand(t, p);
}

void MqttBridge::handleCommand(const String& topic, const String& payload) {
  if (topic == "hcs/discovery/ping" ||
      topic == hcsSetTopic(node_id_, "discovery_ping")) {
    publishDiscovery();
    return;
  }

  // Single dispatch gate (rule 23): empty payloads never act. This covers
  // our own retained-clear echoes and any empty leftovers, for every
  // present and future command — see hcs_dispatch() + its matrix test.
  HcsCommandResult probe = hcs_parse_command(topic.c_str(), payload.c_str());
  if (hcs_dispatch(probe.cmd, payload.length() > 0) == HCS_DISP_IGNORE)
    return;

  HcsCommandResult r = probe;  // parsed once for the gate above
  switch (r.cmd) {
    case HCS_CMD_CH_ENABLE:
      ot_.noteHeadEndCommand();
      ot_.setChEnable(r.bool_value);
      break;
    case HCS_CMD_DHW_ENABLE:
      ot_.setDhwEnable(r.bool_value);
      break;
    case HCS_CMD_FLOW_SETPOINT:
      ot_.noteHeadEndCommand();
      if (r.ok) ot_.setFlowSetpoint(r.float_value);
      else publish(hcsTopic(node_id_, "cmd_error"),
                   "flow_setpoint out of range (20-90)");
      break;
    case HCS_CMD_DHW_SETPOINT:
      // "off"/"auto" releases control back to the boiler/thermostat
      ot_.setDhwSetpoint(hcs_ieq(payload.c_str(), "off") ||
                                 hcs_ieq(payload.c_str(), "auto")
                             ? (float)NAN
                             : (r.ok ? r.float_value : (float)NAN));
      if (!r.ok && !hcs_ieq(payload.c_str(), "off") &&
          !hcs_ieq(payload.c_str(), "auto")) {
        publish(hcsTopic(node_id_, "cmd_error"),
                "dhw_setpoint out of range (30-60)");
      }
      break;
    case HCS_CMD_MAX_MODULATION:
      if (r.ok) ot_.setMaxModulation((int)r.int_value);
      else publish(hcsTopic(node_id_, "cmd_error"),
                   "max_modulation out of range (0-100)");
      break;
    case HCS_CMD_WEATHER_COMP:
      ot_.setWeatherComp(r.bool_value);
      break;
    case HCS_CMD_WEATHER_COMP_CFG:
      if (!ot_.setWeatherCompCfg(payload.c_str())) {
        publish(hcsTopic(node_id_, "wc_error"),
                "bad weather_comp_cfg (want ref,design,fmax,fmin)");
      }
      break;
    case HCS_CMD_REBOOT:
      // Never act on empty retained leftovers; require a real payload edge.
      if (payload.length() == 0) break;
      HCS_LOG("mqtt", "reboot command received");
      clearRetained(topic);  // don't re-fire on reconnect after the restart
      delay(150);
      ESP.restart();
      break;
    case HCS_CMD_MAX_TSET: {
      // Empty payload = the board's own retained-clear echo (the broker
      // delivers our zero-length retained publish back to us). Acting on
      // it atof()s to 0 and pinned a live house in a self-triggering
      // loop (v1.5.35) — ignore. Our own publishes always carry a value.
      if (payload.length()) { ot_.setMaxTSet(r.float_value); clearRetained(topic); }
      break;
    }
    case HCS_CMD_CLEAR_TSET_CAP: {
      // Same self-echo rule as MAX_TSET: ignore our own zero-length echo.
      // Our own publishes always carry "clear". Without this guard the
      // board re-clears in a tight loop on every echo (harmless but noisy).
      if (payload.length() == 0) break;
      clearRetained(topic);
      ot_.clearTSetCap();
      HCS_LOG("mqtt", "tset cap cleared by head-end; next write unclamped");
      break;
    }
    case HCS_CMD_OTA_URL:
      if (ota_cb_ && payload.length()) {
        clearRetained(topic);  // one-shot: don't re-flash on every reconnect
        ota_cb_(payload);
      }
      break;
    case HCS_CMD_SETTINGS:
      if (settings_cb_ && payload.length()) {
        clearRetained(topic);  // one-shot: apply once, then clear
        settings_cb_(payload);
      }
      break;
    case HCS_CMD_LED:
      if (led_cb_ && payload.length()) led_cb_(payload);
      break;
    case HCS_CMD_CHECK_UPDATE:
      // hcs_dispatch already rejected the empty echo above; a real payload
      // means "the hub wants the board to look for firmware right now".
      if (check_update_cb_) check_update_cb_();
      clearRetained(topic);  // one-shot: don't re-check on every reconnect
      break;
#if defined(ESP32) && defined(HCS_GW_ENABLE)
    case HCS_CMD_GW_MODE:
      if (gw_mode_cb_) gw_mode_cb_((uint8_t)r.int_value);
      break;
    case HCS_CMD_GW_OVERRIDE_SETPOINT:
      if (gw_override_cb_) {
        float c = r.bool_value ? r.float_value : (float)NAN;
        // Clamp like the HTTP path: a stray/typo'd payload must not
        // forward an out-of-range TSet to the boiler every poll.
        if (!isnan(c)) c = constrain(c, 20.0f, 90.0f);
        gw_override_cb_(c);
      }
      break;
#endif
    case HCS_CMD_FAILSAFE_CFG:
      if (fs_cfg_cb_) fs_cfg_cb_(payload);
      break;
    default:
      break;
  }
}

bool MqttBridge::publish(const String& topic, const String& payload, bool retain) {
  if (!mqtt_.connected()) return false;
  if (mqtt_.publish(topic.c_str(), payload.c_str(), retain)) return true;
  // A full 1024-byte buffer returns false and drops the leaf. One loop()
  // drains it; retry once so flow/return are not the ones that vanish.
  mqtt_.loop();
  return mqtt_.publish(topic.c_str(), payload.c_str(), retain);
}

void MqttBridge::clearRetained(const String& topic) {
  // Empty retained publish removes the broker's retained copy, so a one-shot
  // command (reboot / ota_url / settings) is not re-delivered on the next
  // (re)subscribe and re-executed (boot loop / repeated re-flash).
  mqtt_.publish(topic.c_str(), "", true);
}

static String f2(float v) {
  if (isnan(v)) return "";
  char buf[16];
  dtostrf(v, 0, 1, buf);
  return String(buf);
}

void MqttBridge::publishCtl() {
  // Retained control-state mirror for the HA panel (change-gated).
  auto f_or_null = [](float v) {
    return isnan(v) ? String("null") : String(v, 1);
  };
  const HcsWeatherComp& wc = ot_.weatherCompCfg();
  String j = "{";
  j += "\"ch_enable\":" + String(ot_.chEnable() ? "true" : "false") + ",";
  j += "\"dhw_enable\":" + String(ot_.dhwEnable() ? "true" : "false") + ",";
  j += "\"dhw_setpoint\":" + f_or_null(ot_.dhwSetpoint()) + ",";
  j += "\"flow_setpoint\":" + f_or_null(ot_.flowSetpoint()) + ",";
  j += "\"max_modulation\":" + String(ot_.maxModulation()) + ",";
  j += "\"wc_enable\":" + String(ot_.weatherComp() ? "true" : "false") + ",";
  j += "\"wc_ref\":" + String(wc.t_out_ref, 1) + ",";
  j += "\"wc_design\":" + String(wc.t_out_design, 1) + ",";
  j += "\"wc_fmax\":" + String(wc.flow_max, 1) + ",";
  j += "\"wc_fmin\":" + String(wc.flow_min, 1) + ",";
  j += "\"wc_target\":" + f_or_null(ot_.wcTarget());
  // Learned CH ceiling in the retained mirror too: HCS-backend consumers
  // that gather control state per node (the guaranteed-consumed channel).
  j += ",\"tset_cap\":" +
       (ot_.validTSetCap() ? f_or_null(ot_.tsetCap()) : String("null"));
  if (fs_state_ptr_) {
    j += ",\"fs_state\":\"" +
         String(*fs_state_ptr_ == hcs::FsState::FAILSAFE
                    ? "FAILSAFE"
                    : *fs_state_ptr_ == hcs::FsState::HOLD ? "HOLD" : "OFF") +
         "\"";
  }
  j += "}";
  static String last;
  if (j != last) {
    last = j;
    publish(hcsTopic(node_id_, "ctl"), j, true);
  }
}

void MqttBridge::publishDiscovery() {
  // Retained discovery JSON for HA Firmware tab
  auto esc = [](const String& v) {
    String o;
    o.reserve(v.length() + 8);
    for (unsigned i = 0; i < v.length(); ++i) {
      char c = v[i];
      if (c == '"' || c == '\\') { o += '\\'; o += c; }
      else if (c == '\n') o += "\\n";
      else if (c == '\r') {}
      else o += c;
    }
    return o;
  };
  String j = "{";
  j += "\"node_id\":\"" + node_id_ + "\",";
  j += "\"name\":\"" + esc(device_name_.length() ? device_name_ : node_id_) + "\",";
  j += "\"board\":\"" + String(HCS_BOARD_NAME) + "\",";
  j += "\"version\":\"" + String(HCS_FW_VERSION) + "\",";
  j += "\"ip\":\"" + ip_ + "\",";
  j += "\"ota_http\":\"http://" + ip_ + "/api/ota\",";
  j += "\"api_status\":\"http://" + ip_ + "/api/status\",";
  j += "\"api_ota\":\"http://" + ip_ + "/api/ota\"";
#if defined(ESP32) && defined(HCS_GW_ENABLE)
  if (gw_) {
    const hcs::GwCounters& c = gw_->counters();
    j += ",\"gw\":{";
    j += "\"requests\":" + String(c.requests) + ",";
    j += "\"forwarded\":" + String(c.forwarded) + ",";
    j += "\"answered_local\":" + String(c.answered_local) + ",";
    j += "\"modified\":" + String(c.modified) + ",";
    j += "\"errors\":" + String(c.errors) + "}";
  }
#endif
  j += "}";

  publish(String("hcs/discovery/") + node_id_, j, true);
  publish(hcsTopic(node_id_, "ip"), ip_, true);
  publish(hcsTopic(node_id_, "board"), HCS_BOARD_NAME, true);
  publish(hcsTopic(node_id_, "version"), HCS_FW_VERSION, true);
}

bool MqttBridge::publishTelemetry(const OtSnapshot& s) {
  // Always heartbeat — HCC uses any leaf under hcs/<node>/ as liveness.
  // Gating temps on s.valid used to go silent whenever OT blipped, which
  // made the HA pill flip to "Boiler disconnected" even though the board
  // was up (and 1-Wire outdoor/return were still valid).
  // Critical leaves (flow/return/modulation) must actually be accepted by
  // the client. A failed write used to return true anyway, so
  // mqtt_outbound_ok stayed green while those topics never left the board.
  bool critical_ok = true;
  publish(hcsTopic(node_id_, "online"), "online", true);
  publish(hcsTopic(node_id_, "ot_valid"), s.valid ? "ON" : "OFF");
  publishCtl();

  publish(hcsTopic(node_id_, "flame"), s.flame ? "ON" : "OFF");
  publish(hcsTopic(node_id_, "ch_active"), s.ch_active ? "ON" : "OFF");
  publish(hcsTopic(node_id_, "fault"), s.fault ? "ON" : "OFF");
  // machine-readable fault signature for the hub's warning engine:
  // the Status-frame fault bit plus the ASF flags + OEM diagnostic the
  // human boiler_diag text is derived from (v2 plan #10)
  if (s.valid_asf || s.valid_oem) {
    publish(hcsTopic(node_id_, "boiler_fault_code"),
            String(s.fault ? 1 : 0, HEX) + "-" +
            String(s.asf_flags, HEX) + "-" + String(s.oem_diag, HEX));
  }
  // boiler bounds as leaves: the hub range-checks its DHW / MaxTSet
  // inputs without an HTTP round-trip (v2 plan #9)
  if (s.valid_dhw_bounds) {
    publish(hcsTopic(node_id_, "dhw_bounds"),
            String(s.dhw_lb) + "-" + String(s.dhw_ub), true);
  }
  if (s.valid_maxtset_bounds) {
    publish(hcsTopic(node_id_, "maxtset_bounds"),
            String(s.maxtset_lb) + "-" + String(s.maxtset_ub), true);
  }
  if (!isnan(s.flow_temp) &&
      !publish(hcsTopic(node_id_, "flow_temp"), f2(s.flow_temp)))
    critical_ok = false;
  if (!isnan(s.return_temp) &&
      !publish(hcsTopic(node_id_, "return_temp"), f2(s.return_temp)))
    critical_ok = false;
  if (!isnan(s.outdoor_temp))
    publish(hcsTopic(node_id_, "outdoor_temp"), f2(s.outdoor_temp));
  if (!isnan(s.modulation) &&
      !publish(hcsTopic(node_id_, "modulation"), f2(s.modulation)))
    critical_ok = false;

  // Boiler CH ceiling learned from TSet W-ACK echoes; "off" while unknown.
  // Every telemetry tick (not change-gated) so the hub sees the cap lift
  // within one heartbeat of the boiler being reconfigured.
  publish(hcsTopic(node_id_, "tset_cap"),
          ot_.validTSetCap() ? f2(ot_.tsetCap()) : String("off"));
  publishOtMap();
  if (s.valid_pressure)
    publish(hcsTopic(node_id_, "ch_pressure"), f2(s.pressure_bar));
  if (!isnan(ot_.dhwSetpoint()))
    publish(hcsTopic(node_id_, "dhw_setpoint"), f2(ot_.dhwSetpoint()), true);

  // Boiler diagnostics -> retained clean text + raw numbers.
  // Published every telemetry tick (NOT change-gated): a static-String latch
  // could leave the broker's retained copy stuck at the boot-time "no data"
  // long after ASF/OEM became valid, so the HA sensor read a stale value.
  {
    hcs::BoilerDiag bd;
    bd.valid_asf = s.valid_asf;
    bd.valid_oem = s.valid_oem;
    bd.asf = s.asf_flags;
    bd.oem = s.oem_diag;
    char txt[160];
    hcs::boiler_diag_text(bd, txt, sizeof(txt));
    publish(hcsTopic(node_id_, "boiler_diag"), txt, true);
    publish(hcsTopic(node_id_, "boiler_state"), hcs::boiler_diag_state(bd), true);
  }

  // Failsafe live state (retained)
  if (fs_state_ptr_) {
    String v =
        (*fs_state_ptr_ == hcs::FsState::FAILSAFE)
            ? "ON"
            : (*fs_state_ptr_ == hcs::FsState::HOLD ? "HOLD" : "OFF");
    publish(hcsTopic(node_id_, "failsafe"), v, true);
  }

  // Boiler identity + fault history (retained, change-gated)
  {
    static String last_ident, last_fhb;
    char fhb[64] = "";
    hcs::ot_fhb_format(s.fhb_codes, s.fhb_count, fhb, sizeof(fhb));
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
    if (s.valid_fhb && ident.length())
      ident += "; FHB size " + String(s.fhb_size);
    if (ident != last_ident) {
      publish(hcsTopic(node_id_, "boiler_identity"), ident, true);
      if (s.valid_slave_cfg)
        publish(hcsTopic(node_id_, "boiler_member"),
                String(s.slave_member_id), true);
      last_ident = ident;
    }
    if (String(fhb) != last_fhb) {
      publish(hcsTopic(node_id_, "fault_history"), fhb, true);
      last_fhb = String(fhb);
    }
  }

  publish(hcsTopic(node_id_, "cmd_ch"), ot_.chEnable() ? "on" : "off");
  publish(hcsTopic(node_id_, "cmd_flow_setpoint"), f2(ot_.flowSetpoint()));
  publish(hcsTopic(node_id_, "cmd_max_modulation"), String(ot_.maxModulation()));
  publish(hcsTopic(node_id_, "weather_comp"), ot_.weatherComp() ? "on" : "off");
  if (!isnan(ot_.wcTarget()))
    publish(hcsTopic(node_id_, "wc_target"), f2(ot_.wcTarget()));

#if defined(ESP32) && defined(HCS_GW_ENABLE)
  if (gw_) {
    publish(hcsTopic(node_id_, "gw/mode"),
            gw_mode_ ? gw_mode_ : "gateway", true);
    publish(hcsTopic(node_id_, "gw/tstat_online"),
            gw_->thermostatOnline() ? "ON" : "OFF");
    float ov = gw_->overrideSetpointC();
    publish(hcsTopic(node_id_, "gw/override_setpoint"),
            isnan(ov) ? "" : f2(ov), true);
  } else {
    // gateway compiled in but inactive: keep retained state accurate
    publish(hcsTopic(node_id_, "gw/mode"), "master_only", true);
    publish(hcsTopic(node_id_, "gw/tstat_online"), "OFF");
    publish(hcsTopic(node_id_, "gw/override_setpoint"), "", true);
  }
#endif

  // 1-Wire probes: retained snapshot + custom leaves under x/<name>
  if (sensors_ && sensors_->enabled()) {
    unsigned long now = millis();
    String j = "{\"enabled\":true,\"devices\":[";
    for (size_t i = 0; i < sensors_->count(); i++) {
      if (i) j += ',';
      const hcs::OwDevice& d = sensors_->device(i);
      hcs::OwSlot sl = sensors_->slotForDevice(i);
      char hex[17];
      hcs::ow_addr_to_hex(d.addr, hex);
      j += "{\"addr\":\"";
      j += hex;
      j += "\",\"health\":\"";
      j += hcs::ow_health_name(d.health);
      j += "\",\"role\":\"";
      j += hcs::ow_role_name((hcs::OwRole)sl.role);
      j += "\"";
      if (sl.role == hcs::OW_ROLE_CUSTOM && sl.name[0]) {
        j += ",\"name\":\"";
        j += sl.name;
        j += "\"";
      }
      if (d.valid && d.health == hcs::OW_HEALTH_OK &&
          (now - d.ts_ms) <= hcs::kOwStaleMs) {
        j += ",\"temp_c\":";
        j += f2(d.celsius);
      } else {
        j += ",\"temp_c\":null";
      }
      j += '}';
    }
    j += "]}";
    publish(hcsTopic(node_id_, "sensors"), j, true);

    char name[hcs::kOwNameMax + 1];
    float c = NAN;
    for (size_t i = 0; sensors_->customAt(i, name, &c, now); i++) {
      if (name[0] && !isnan(c)) {
        String leaf = String("x/") + name;
        publish(hcsTopic(node_id_, leaf.c_str()), f2(c), true);
      }
    }
  }
  return critical_ok;
}

void MqttBridge::publishOtMap() {
  // Retained answered-ID map, change-gated: {"57":80.0,"115":0,...}.
  // Keys are numeric ID strings; the hub resolves names from its own copy
  // of the registry. Floats for F88/U16, integer-valued for RAW pairs.
  String j = "{";
  bool first = true;
  for (uint8_t i = 0; i < ot_.otMapSize(); i++) {
    const auto& e = ot_.otMap()[i];
    if (!e.valid) continue;
    if (!first) j += ',';
    first = false;
    j += '"';
    j += String(e.id);
    j += "\":";
    char buf[16];
    dtostrf(e.value, 0, 1, buf);
    j += buf;
  }
  j += '}';
  if (first) return;  // nothing answered yet — leave any retained copy alone
  if (j != last_ot_map_) {
    publish(hcsTopic(node_id_, "ot_map"), j, true);
    last_ot_map_ = j;
  }
}