#include <string.h>
#include <math.h>
#include <initializer_list>
#include <unity.h>
#include "hcs_commands.h"
#include "hcs_gateway.h"
#include "hcs_weather_comp.h"
#include "hcs_sensor_logic.h"
#include "hcs_boiler_text.h"
#include "hcs_ot_caps.h"
#include "hcs_ot_ids.h"
#include "hcs_failsafe.h"
#include "hcs_wifi_heal.h"

void setUp(void) {}
void tearDown(void) {}

// ── Bulletproof Wi-Fi re-association decision logic (pure, testable) ──────
// Factored from bulletproofWifiTick() so escalation/counter logic runs on-host.
// ---------- wifi reconnect escalation (the REAL decision, hcs_wifi_heal.h) ----------
// The old copy modelled FORCE_N=6 with "forced full re-association" — a
// design that no longer exists (the C3 wedge lesson retired dissociate+begin).
void test_wifi_recon_first_fail_soft(void) {
  TEST_ASSERT_EQUAL(hcs::WifiReconAction::SOFT_RECONNECT,
                    hcs::wifi_recon_decide(1));
}

void test_wifi_recon_intermediate_passive(void) {
  for (unsigned int i = 2; i < 60; i++) {
    TEST_ASSERT_EQUAL(hcs::WifiReconAction::NONE, hcs::wifi_recon_decide(i));
  }
}

void test_wifi_recon_minute_cadence(void) {
  for (unsigned int i = 60; i <= 600; i += 60) {
    TEST_ASSERT_EQUAL(hcs::WifiReconAction::SOFT_RECONNECT,
                      hcs::wifi_recon_decide(i));
  }
}

void test_wifi_recon_reset_after_reconnect(void) {
  TEST_ASSERT_EQUAL(hcs::WifiReconAction::NONE, hcs::wifi_recon_decide(0));
}

void test_wifi_recon_never_forces_full(void) {
  // the core regression guard: the ONLY escalation is reconnect() —
  // every fail-count maps to SOFT_RECONNECT or NONE, nothing else
  for (unsigned int i = 1; i <= 720; i++) {
    auto d = hcs::wifi_recon_decide(i);
    TEST_ASSERT_TRUE(d == hcs::WifiReconAction::SOFT_RECONNECT ||
                     d == hcs::WifiReconAction::NONE);
  }
}

// ==================== Wi-Fi wedge self-heal (v1.5.6) ====================
// 10 min solid outage + 2+ failed forced re-associations → clean restart.

static inline bool heal_restart(bool connected, uint32_t down_ms,
                                unsigned int force_count,
                                bool reboot_pending) {
  return hcs::wifi_heal_decide(connected, down_ms, force_count,
                               reboot_pending) == hcs::WifiHealAction::RESTART;
}

void test_wifi_heal_connected_no_restart(void) {
  TEST_ASSERT_FALSE(heal_restart(true, 9e5, 99, false));
}

void test_wifi_heal_reboot_pending_blocks_restart(void) {
  TEST_ASSERT_FALSE(heal_restart(false, 9e5, 99, true));
}

void test_wifi_heal_short_outage_no_restart(void) {
  // Just under the 10-minute threshold, with every escalation already tried
  TEST_ASSERT_FALSE(heal_restart(false, 599999, 50, false));
}

void test_wifi_heal_needs_forced_attempts(void) {
  // 10+ min down, but fewer than 2 full re-associations tried → keep trying
  TEST_ASSERT_FALSE(heal_restart(false, 9e5, 0, false));
  TEST_ASSERT_FALSE(heal_restart(false, 9e5, 1, false));
}

void test_wifi_heal_wedged_triggers_restart(void) {
  TEST_ASSERT_TRUE(heal_restart(false, 600000, 2, false));
  TEST_ASSERT_TRUE(heal_restart(false, 7200000, 50, false));
}


static HcsCommandResult parse(const char* topic, const char* payload) {
  return hcs_parse_command(topic, payload);
}

// ==================== MQTT command parser ====================
// ---------- ch_enable ----------
void test_ch_enable_on_variants(void) {
  const char* payloads[] = {"on", "ON", "On", "1", "true", "TRUE"};
  for (auto p : payloads) {
    HcsCommandResult r = parse("hcs/node/set/ch_enable", p);
    TEST_ASSERT_EQUAL_MESSAGE(HCS_CMD_CH_ENABLE, r.cmd, p);
    TEST_ASSERT_TRUE_MESSAGE(r.bool_value, p);
  }
}

void test_ch_enable_off_variants(void) {
  const char* payloads[] = {"off", "OFF", "0", "false", ""};
  for (auto p : payloads) {
    HcsCommandResult r = parse("hcs/node/set/ch_enable", p);
    TEST_ASSERT_EQUAL_MESSAGE(HCS_CMD_CH_ENABLE, r.cmd, p);
    TEST_ASSERT_FALSE_MESSAGE(r.bool_value, p);
  }
}

// ---------- dhw_enable ----------
void test_dhw_enable_roundtrip(void) {
  HcsCommandResult on = parse("hcs/n/set/dhw_enable", "1");
  TEST_ASSERT_EQUAL(HCS_CMD_DHW_ENABLE, on.cmd);
  TEST_ASSERT_TRUE(on.bool_value);

  HcsCommandResult off = parse("hcs/n/set/dhw_enable", "false");
  TEST_ASSERT_EQUAL(HCS_CMD_DHW_ENABLE, off.cmd);
  TEST_ASSERT_FALSE(off.bool_value);
}

// ---------- flow_setpoint ----------
void test_flow_setpoint_floats(void) {
  HcsCommandResult a = parse("hcs/n/set/flow_setpoint", "42.5");
  TEST_ASSERT_EQUAL(HCS_CMD_FLOW_SETPOINT, a.cmd);
  TEST_ASSERT_FLOAT_WITHIN(0.01, 42.5, a.float_value);

}

void test_flow_setpoint_garbage_is_zero(void) {
  HcsCommandResult r = parse("hcs/n/set/flow_setpoint", "abc");
  TEST_ASSERT_EQUAL(HCS_CMD_FLOW_SETPOINT, r.cmd);
  TEST_ASSERT_FLOAT_WITHIN(0.01, 0.0, r.float_value);
}

// ---------- max_modulation: in-range accepted, garbage/out-of-range REJECTED ----------
// The old clamp (150→100, −3→0) was the v1.5.35 bug class: garbage must
// never act, it must be refused outright (first HCS audit #6).
void test_max_modulation_rejects_out_of_range(void) {
  HcsCommandResult ok = parse("hcs/n/set/max_modulation", "80");
  TEST_ASSERT_EQUAL(HCS_CMD_MAX_MODULATION, ok.cmd);
  TEST_ASSERT_TRUE(ok.ok);
  TEST_ASSERT_EQUAL(80, ok.int_value);

  HcsCommandResult hi = parse("hcs/n/set/max_modulation", "150");
  TEST_ASSERT_EQUAL(HCS_CMD_MAX_MODULATION, hi.cmd);
  TEST_ASSERT_FALSE(hi.ok);

  HcsCommandResult lo = parse("hcs/n/set/max_modulation", "-3");
  TEST_ASSERT_FALSE(lo.ok);

  HcsCommandResult junk = parse("hcs/n/set/max_modulation", "abc");
  TEST_ASSERT_FALSE(junk.ok);

  HcsCommandResult empty = parse("hcs/n/set/max_modulation", "");
  TEST_ASSERT_FALSE(empty.ok);
}

// ---------- flow_setpoint: garbage/out-of-range REJECTED ----------
void test_flow_setpoint_garbage_is_rejected(void) {
  HcsCommandResult r = parse("hcs/n/set/flow_setpoint", "abc");
  TEST_ASSERT_EQUAL(HCS_CMD_FLOW_SETPOINT, r.cmd);
  TEST_ASSERT_FALSE(r.ok);

  HcsCommandResult hi = parse("hcs/n/set/flow_setpoint", "150");
  TEST_ASSERT_EQUAL(HCS_CMD_FLOW_SETPOINT, hi.cmd);
  TEST_ASSERT_FALSE(hi.ok);

  HcsCommandResult lo = parse("hcs/n/set/flow_setpoint", "5");
  TEST_ASSERT_FALSE(lo.ok);
}

// ---------- reboot / ota_url / clear_tset_cap ----------
void test_reboot_and_ota_url(void) {
  HcsCommandResult rb = parse("hcs/n/set/reboot", "");
  TEST_ASSERT_EQUAL(HCS_CMD_REBOOT, rb.cmd);

  HcsCommandResult ota = parse("hcs/n/set/ota_url", "http://x/fw.bin");
  TEST_ASSERT_EQUAL(HCS_CMD_OTA_URL, ota.cmd);
}

void test_clear_tset_cap_parses_with_any_payload(void) {
  // Forgetting the ceiling is idempotent: empty, "clear" and "1" all work,
  // so a retained leftover can never wedge the parser — and the dispatch
  // clears the retained copy so it cannot re-fire weeks later.
  for (auto p : {"", "clear", "1"}) {
    HcsCommandResult r = parse("hcs/n/set/clear_tset_cap", p);
    TEST_ASSERT_EQUAL_MESSAGE(HCS_CMD_CLEAR_TSET_CAP, r.cmd, p);
  }
  // Suffix match only: must not leak into flow_setpoint or vice versa.
  HcsCommandResult other = parse("hcs/n/set/clear_tset_cap/extra", "1");
  TEST_ASSERT_EQUAL(HCS_CMD_NONE, other.cmd);
}

void test_max_tset_sanitize_accepts_and_clamps(void) {
  float v = 0;
  // Normal value passes through on the 0.5 grid.
  v = hcs::ot_max_tset_sanitize(75.0f, true, 80);
  TEST_ASSERT_FLOAT_WITHIN(0.01, 75.0, v);
  // Above the boiler's stated bound clamps down to it.
  v = hcs::ot_max_tset_sanitize(85.0f, true, 80);
  TEST_ASSERT_FLOAT_WITHIN(0.01, 80.0, v);
  // Unknown bounds: hard ceiling only.
  v = hcs::ot_max_tset_sanitize(95.0f, false, 0);
  TEST_ASSERT_FLOAT_WITHIN(0.01, 90.0, v);
}

void test_max_tset_sanitize_rejects_garbage(void) {
  // Empty/garbage MQTT payloads atof() to 0 — the v1.5.35 loop that pinned
  // a live house at 20 C. All of these must be ignored, never written.
  float v = hcs::ot_max_tset_sanitize(0.0f, true, 80);
  TEST_ASSERT_TRUE(v != v);
  v = hcs::ot_max_tset_sanitize(19.5f, true, 80);
  TEST_ASSERT_TRUE(v != v);
  v = hcs::ot_max_tset_sanitize(91.0f, true, 80);
  TEST_ASSERT_FLOAT_WITHIN(0.01, 80.0, v);  // over-range clamps, not rejects
  v = hcs::ot_max_tset_sanitize((0.0f / 0.0f), true, 80);
  TEST_ASSERT_TRUE(v != v);
}

void test_check_update_parses(void) {
  HcsCommandResult r = parse("hcs/n/set/check_update", "1");
  TEST_ASSERT_EQUAL(HCS_CMD_CHECK_UPDATE, r.cmd);
}

// Rule 23, the v1.5.35 class, locked in: NO command acts on an empty
// payload (our own retained-clear echoes). Matrix over every command.
void test_dispatch_matrix_empty_never_acts(void) {
  for (int c = 0; c <= (int)HCS_CMD_COUNT; c++) {
    HcsCommand cmd = (HcsCommand)c;
    TEST_ASSERT_EQUAL(HCS_DISP_IGNORE, hcs_dispatch(cmd, false));
    if (cmd == HCS_CMD_NONE) {
      TEST_ASSERT_EQUAL(HCS_DISP_IGNORE, hcs_dispatch(cmd, true));
    } else if (cmd < HCS_CMD_COUNT) {
      TEST_ASSERT_EQUAL(HCS_DISP_APPLY, hcs_dispatch(cmd, true));
    } else {
      TEST_ASSERT_EQUAL(HCS_DISP_IGNORE, hcs_dispatch(cmd, true));
    }
  }
}

void test_max_tset_parses_float(void) {
  HcsCommandResult r = parse("hcs/n/set/max_tset", "75");
  TEST_ASSERT_EQUAL(HCS_CMD_MAX_TSET, r.cmd);
  TEST_ASSERT_FLOAT_WITHIN(0.01, 75.0, r.float_value);
  HcsCommandResult garbage = parse("hcs/n/set/max_tset", "hot");
  TEST_ASSERT_EQUAL(HCS_CMD_MAX_TSET, garbage.cmd);
  TEST_ASSERT_FLOAT_WITHIN(0.01, 0.0, garbage.float_value);
  // Must not collide with its neighbours.
  TEST_ASSERT_EQUAL(HCS_CMD_NONE,
                    parse("hcs/n/set/max_tset/extra", "75").cmd);
}

// ---------- unknown topics & safety ----------
void test_unknown_topic_ignored(void) {
  HcsCommandResult r = parse("hcs/n/set/not_a_command", "1");
  TEST_ASSERT_EQUAL(HCS_CMD_NONE, r.cmd);
}

void test_prefix_must_not_leak_into_other_commands(void) {
  // A topic that merely CONTAINS "/ch_enable" but doesn't end with it
  HcsCommandResult r = parse("hcs/n/set/ch_enable/extra", "on");
  TEST_ASSERT_EQUAL(HCS_CMD_NONE, r.cmd);
}

void test_null_inputs_safe(void) {
  HcsCommandResult r = hcs_parse_command(nullptr, nullptr);
  TEST_ASSERT_EQUAL(HCS_CMD_NONE, r.cmd);
}

// ==================== weather compensation ====================
static HcsWeatherComp wcDef() {
  HcsWeatherComp wc;
  wc.enable = true;
  return wc;  // ref 18, design -10, max 65, min 25
}

// ---------- target computation ----------
void test_wc_disabled_is_nan(void) {
  HcsWeatherComp wc = wcDef();
  wc.enable = false;
  TEST_ASSERT(isnan(hcs_weather_comp_target(wc, 5.0f)));
}

void test_wc_nan_outdoor_is_nan(void) {
  HcsWeatherComp wc = wcDef();
  TEST_ASSERT(isnan(hcs_weather_comp_target(wc, NAN)));
}

void test_wc_at_reference_returns_flow_min(void) {
  HcsWeatherComp wc = wcDef();
  TEST_ASSERT_FLOAT_WITHIN(0.01, 25.0, hcs_weather_comp_target(wc, 18.0f));
}

void test_wc_above_reference_clamps_to_flow_min(void) {
  HcsWeatherComp wc = wcDef();
  TEST_ASSERT_FLOAT_WITHIN(0.01, 25.0, hcs_weather_comp_target(wc, 21.5f));
}

void test_wc_at_design_returns_flow_max(void) {
  HcsWeatherComp wc = wcDef();
  TEST_ASSERT_FLOAT_WITHIN(0.01, 65.0, hcs_weather_comp_target(wc, -10.0f));
}

void test_wc_below_design_clamps_to_flow_max(void) {
  HcsWeatherComp wc = wcDef();
  TEST_ASSERT_FLOAT_WITHIN(0.01, 65.0, hcs_weather_comp_target(wc, -22.0f));
}

void test_wc_midpoint_interpolates(void) {
  // halfway between design(-10) and ref(18) -> midpoint of 25..65 = 45
  HcsWeatherComp wc = wcDef();
  TEST_ASSERT_FLOAT_WITHIN(0.05, 45.0, hcs_weather_comp_target(wc, 4.0f));
}

void test_wc_quarter_point_interpolates(void) {
  // t_out = -4 -> frac=(18-(-4))/28=0.7857 -> 25+0.7857*40=56.43
  HcsWeatherComp wc = wcDef();
  TEST_ASSERT_FLOAT_WITHIN(0.05, 56.43, hcs_weather_comp_target(wc, -4.0f));
}

// ---------- config parsing ----------
void test_wc_cfg_parse_valid(void) {
  HcsWeatherComp wc;
  TEST_ASSERT_TRUE(hcs_weather_comp_parse_cfg("20,-15,70,30", wc));
  TEST_ASSERT_FLOAT_WITHIN(0.01, 20.0, wc.t_out_ref);
  TEST_ASSERT_FLOAT_WITHIN(0.01, -15.0, wc.t_out_design);
  TEST_ASSERT_FLOAT_WITHIN(0.01, 70.0, wc.flow_max);
  TEST_ASSERT_FLOAT_WITHIN(0.01, 30.0, wc.flow_min);
}

void test_wc_cfg_parse_rejects_garbage(void) {
  HcsWeatherComp wc;
  TEST_ASSERT_FALSE(hcs_weather_comp_parse_cfg("abc", wc));
  TEST_ASSERT_FALSE(hcs_weather_comp_parse_cfg("18,-10,65", wc));   // short
  TEST_ASSERT_FALSE(hcs_weather_comp_parse_cfg(nullptr, wc));
  TEST_ASSERT_FALSE(hcs_weather_comp_parse_cfg("18,-10,,25", wc));  // hole
}

void test_wc_cfg_parse_rejects_contradictory(void) {
  HcsWeatherComp wc;
  TEST_ASSERT_FALSE(hcs_weather_comp_parse_cfg("18,-10,20,50", wc));  // max<min
  TEST_ASSERT_FALSE(hcs_weather_comp_parse_cfg("18,18,65,25", wc));   // design==ref
  TEST_ASSERT_FALSE(hcs_weather_comp_parse_cfg("-5,5,65,25", wc));    // design>ref
  TEST_ASSERT_FALSE(hcs_weather_comp_parse_cfg("18,-10,95,25", wc));  // unsafe max
  TEST_ASSERT_FALSE(hcs_weather_comp_parse_cfg("18,-10,65,5", wc));   // unsafe min
}

void test_wc_cfg_design_below_reference_is_valid(void) {
  HcsWeatherComp wc;
  TEST_ASSERT_TRUE(hcs_weather_comp_parse_cfg("10,-10,65,25", wc));  // cold climate
}

void test_wc_cfg_failure_leaves_struct_untouched(void) {
  HcsWeatherComp wc;
  HcsWeatherComp before = wc;
  TEST_ASSERT_FALSE(hcs_weather_comp_parse_cfg("bad,input", wc));
  TEST_ASSERT_FLOAT_WITHIN(0.01, before.t_out_ref, wc.t_out_ref);
  TEST_ASSERT_FLOAT_WITHIN(0.01, before.flow_max, wc.flow_max);
}

// ==================== gateway router ====================
static const uint16_t kSet45 = 45 * 256;  // f8.8

void test_gw_forward_passthrough_by_default(void) {
  hcs::GatewayRouter r;
  uint16_t out = 0;
  TEST_ASSERT_EQUAL(hcs::GwPolicy::Forward,
                    r.route(hcs::kTypeReadData, hcs::kIdStatus, 0x0100, &out));
  TEST_ASSERT_EQUAL_HEX16(0x0100, out);
  TEST_ASSERT_EQUAL(1, r.counters().requests);
  TEST_ASSERT_EQUAL(1, r.counters().forwarded);
  TEST_ASSERT_EQUAL(0, r.counters().modified);
}

void test_gw_setpoint_override_rewrites_tset(void) {
  hcs::GatewayRouter r;
  r.setOverrideSetpointC(50.0f);
  uint16_t out = 0;
  TEST_ASSERT_EQUAL(hcs::GwPolicy::Forward,
                    r.route(hcs::kTypeWriteData, hcs::kIdTSet, kSet45, &out));
  TEST_ASSERT_EQUAL_HEX16(50 * 256, out);
  TEST_ASSERT_EQUAL(1, r.counters().modified);
  // same payload again -> no double count
  r.route(hcs::kTypeWriteData, hcs::kIdTSet, 50 * 256, &out);
  TEST_ASSERT_EQUAL(1, r.counters().modified);
}

void test_gw_override_ignores_other_ids_and_reads(void) {
  hcs::GatewayRouter r;
  r.setOverrideSetpointC(60.0f);
  uint16_t out = 0xFFFF;
  r.route(hcs::kTypeWriteData, hcs::kIdStatus, kSet45, &out);   // wrong id
  TEST_ASSERT_EQUAL_HEX16(kSet45, out);
  r.route(hcs::kTypeReadData, hcs::kIdTSet, kSet45, &out);      // read, not write
  TEST_ASSERT_EQUAL_HEX16(kSet45, out);
  TEST_ASSERT_EQUAL(0, r.counters().modified);
}

void test_gw_override_disable_with_nan(void) {
  hcs::GatewayRouter r;
  r.setOverrideSetpointC(55.0f);
  r.setOverrideSetpointC((float)NAN);
  uint16_t out = 0;
  r.route(hcs::kTypeWriteData, hcs::kIdTSet, kSet45, &out);
  TEST_ASSERT_EQUAL_HEX16(kSet45, out);
}

void test_gw_link_down_answers_local_from_cache(void) {
  hcs::GatewayRouter r;
  r.noteBoilerResponse(hcs::kTypeReadAck, hcs::kIdTSet, kSet45);
  r.setBoilerLinkUp(false);
  uint16_t out = 0;
  TEST_ASSERT_EQUAL(hcs::GwPolicy::AnswerLocal,
                    r.route(hcs::kTypeReadData, hcs::kIdTSet, 0, &out));
  TEST_ASSERT_TRUE(r.local_answer_known());
  TEST_ASSERT_EQUAL_HEX16(kSet45, out);
  TEST_ASSERT_EQUAL(1, r.counters().answered_local);
  TEST_ASSERT_EQUAL(0, r.counters().forwarded);
}

void test_gw_link_down_unknown_id_is_unsupported_local(void) {
  hcs::GatewayRouter r;
  r.setBoilerLinkUp(false);
  uint16_t out = 1234;
  TEST_ASSERT_EQUAL(hcs::GwPolicy::AnswerLocal,
                    r.route(hcs::kTypeWriteData, 42, 7, &out));
  TEST_ASSERT_FALSE(r.local_answer_known());
  TEST_ASSERT_EQUAL(0, r.counters().forwarded);
}

void test_gw_cache_skips_invalid_responses(void) {
  hcs::GatewayRouter r;
  r.noteBoilerResponse(hcs::kTypeDataInvalid, hcs::kIdTSet, kSet45);
  r.noteBoilerResponse(hcs::kTypeUnknownDataId, hcs::kIdStatus, 0x11);
  r.setBoilerLinkUp(false);
  uint16_t out = 0;
  r.route(hcs::kTypeReadData, hcs::kIdTSet, 0, &out);
  TEST_ASSERT_FALSE(r.local_answer_known());
}

void test_gw_link_up_always_forwards_even_if_cached(void) {
  hcs::GatewayRouter r;
  r.noteBoilerResponse(hcs::kTypeReadAck, hcs::kIdTSet, kSet45);
  uint16_t out = 0;
  TEST_ASSERT_EQUAL(hcs::GwPolicy::Forward,
                    r.route(hcs::kTypeWriteData, hcs::kIdTSet, 40 * 256, &out));
  TEST_ASSERT_EQUAL_HEX16(40 * 256, out);
}

void test_gw_f88_roundtrip(void) {
  TEST_ASSERT_FLOAT_WITHIN(0.01f, 45.0f, hcs::f88_decode(hcs::f88_encode(45.0f)));
  TEST_ASSERT_FLOAT_WITHIN(0.01f, -0.5f + 0.5f, hcs::f88_decode(hcs::f88_encode(-3.0f)));  // clamped to 0
  TEST_ASSERT_EQUAL_HEX16(0xFFFF, hcs::f88_encode(999.0f));                                 // clamp high
}

// ---------- gateway commands ----------
void test_gw_set_mode_parse(void) {
  HcsCommandResult gw = parse("hcs/n/set/gw/set_mode", "gateway");
  TEST_ASSERT_EQUAL(HCS_CMD_GW_MODE, gw.cmd);
  TEST_ASSERT_EQUAL_INT(hcs::HCS_GW_GATEWAY, gw.int_value);

  HcsCommandResult mo = parse("hcs/n/set/gw/set_mode", "master_only");
  TEST_ASSERT_EQUAL(HCS_CMD_GW_MODE, mo.cmd);
  TEST_ASSERT_EQUAL_INT(hcs::HCS_GW_MASTER_ONLY, mo.int_value);

  HcsCommandResult au = parse("hcs/n/set/gw/set_mode", "auto");
  TEST_ASSERT_EQUAL(HCS_CMD_GW_MODE, au.cmd);
  TEST_ASSERT_EQUAL_INT(hcs::HCS_GW_AUTO, au.int_value);

  HcsCommandResult legacy = parse("hcs/n/set/gw/set_mode", "1");
  TEST_ASSERT_EQUAL(HCS_CMD_GW_MODE, legacy.cmd);
  TEST_ASSERT_EQUAL_INT(hcs::HCS_GW_GATEWAY, legacy.int_value);

  HcsCommandResult junk = parse("hcs/n/set/gw/set_mode", "banana");
  TEST_ASSERT_EQUAL(HCS_CMD_GW_MODE, junk.cmd);
  // anything unknown falls back to the legacy bool mapping -> master_only
  TEST_ASSERT_EQUAL_INT(hcs::HCS_GW_MASTER_ONLY, junk.int_value);
}

// ---------- gateway role auto-detect ----------
void test_gw_autodetect_undecided_before_window(void) {
  // even many valid frames mean nothing until the window elapses
  TEST_ASSERT_EQUAL_INT(0, hcs::gw_autodetect_decide(50, 0));
  TEST_ASSERT_EQUAL_INT(0, hcs::gw_autodetect_decide(50, 14999));
}

void test_gw_autodetect_master_when_silent(void) {
  TEST_ASSERT_EQUAL_INT((int)hcs::HCS_GW_MASTER_ONLY,
                        hcs::gw_autodetect_decide(0, hcs::kGwAutoWindowMs));
  TEST_ASSERT_EQUAL_INT((int)hcs::HCS_GW_MASTER_ONLY,
                        hcs::gw_autodetect_decide(1, hcs::kGwAutoWindowMs + 1));
}

void test_gw_autodetect_gateway_with_two_frames(void) {
  TEST_ASSERT_EQUAL_INT(
      (int)hcs::HCS_GW_GATEWAY, hcs::gw_autodetect_decide(2, hcs::kGwAutoWindowMs));
  TEST_ASSERT_EQUAL_INT(
      (int)hcs::HCS_GW_GATEWAY,
      hcs::gw_autodetect_decide(100, hcs::kGwAutoWindowMs * 3));
}

void test_gw_autodetect_custom_window(void) {
  TEST_ASSERT_EQUAL_INT(0, hcs::gw_autodetect_decide(5, 4999, 5000));
  TEST_ASSERT_EQUAL_INT((int)hcs::HCS_GW_GATEWAY,
                        hcs::gw_autodetect_decide(5, 5000, 5000));
}


void test_gw_override_parse(void) {
  HcsCommandResult set = parse("hcs/n/set/gw/override_setpoint", "48.5");
  TEST_ASSERT_EQUAL(HCS_CMD_GW_OVERRIDE_SETPOINT, set.cmd);
  TEST_ASSERT_TRUE(set.bool_value);
  TEST_ASSERT_FLOAT_WITHIN(0.01, 48.5, set.float_value);

  for (const char* rel : {"off", "auto", "release"}) {
    HcsCommandResult r = parse("hcs/n/set/gw/override_setpoint", rel);
    TEST_ASSERT_EQUAL_MESSAGE(HCS_CMD_GW_OVERRIDE_SETPOINT, r.cmd, rel);
    TEST_ASSERT_FALSE_MESSAGE(r.bool_value, rel);
  }
}

void test_gw_topics_do_not_shadow_flow_setpoint(void) {
  HcsCommandResult r = parse("hcs/n/set/flow_setpoint", "42");
  TEST_ASSERT_EQUAL(HCS_CMD_FLOW_SETPOINT, r.cmd);
}

// ---------- 1-Wire sensor logic ----------
void test_ow_addr_hex_roundtrip(void) {
  uint8_t a[8] = {0x28, 0xFF, 0x64, 0x1E, 0x0B, 0x00, 0x00, 0xAB};
  char hex[17];
  hcs::ow_addr_to_hex(a, hex);
  TEST_ASSERT_EQUAL_STRING("28FF641E0B0000AB", hex);
  uint8_t b[8];
  TEST_ASSERT_TRUE(hcs::ow_hex_to_addr(hex, b));
  TEST_ASSERT_EQUAL_UINT8_ARRAY(a, b, 8);
}

void test_ow_hex_rejects_bad_input(void) {
  uint8_t out[8];
  TEST_ASSERT_FALSE(hcs::ow_hex_to_addr(nullptr, out));
  TEST_ASSERT_FALSE(hcs::ow_hex_to_addr("28FF", out));              // too short
  TEST_ASSERT_FALSE(hcs::ow_hex_to_addr("28FF641E0B0000ABX", out)); // too long
  TEST_ASSERT_FALSE(hcs::ow_hex_to_addr("28FF641E0B0000Ag", out));  // bad nibble
}

void test_ow_role_parse(void) {
  hcs::OwRole r;
  TEST_ASSERT_TRUE(hcs::ow_role_from_name("none", &r));
  TEST_ASSERT_EQUAL_INT(hcs::OW_ROLE_NONE, r);
  TEST_ASSERT_TRUE(hcs::ow_role_from_name("outdoor", &r));
  TEST_ASSERT_EQUAL_INT(hcs::OW_ROLE_OUTDOOR, r);
  TEST_ASSERT_TRUE(hcs::ow_role_from_name("return", &r));
  TEST_ASSERT_EQUAL_INT(hcs::OW_ROLE_RETURN, r);
  TEST_ASSERT_TRUE(hcs::ow_role_from_name("OUTDOOR", &r));
  TEST_ASSERT_EQUAL_INT(hcs::OW_ROLE_OUTDOOR, r);
  TEST_ASSERT_TRUE(hcs::ow_role_from_name("custom", &r));
  TEST_ASSERT_EQUAL_INT(hcs::OW_ROLE_CUSTOM, r);
  TEST_ASSERT_TRUE(hcs::ow_role_from_name("x", &r));
  TEST_ASSERT_EQUAL_INT(hcs::OW_ROLE_CUSTOM, r);
  TEST_ASSERT_FALSE(hcs::ow_role_from_name("banana", &r));
  TEST_ASSERT_FALSE(hcs::ow_role_from_name(nullptr, &r));
}

void test_ow_sanitize_name(void) {
  char out[hcs::kOwNameMax + 1];
  TEST_ASSERT_TRUE(hcs::ow_sanitize_name("Hall Temp", out, sizeof(out)));
  TEST_ASSERT_EQUAL_STRING("hall_temp", out);
  TEST_ASSERT_TRUE(hcs::ow_sanitize_name("A1", out, sizeof(out)));
  TEST_ASSERT_EQUAL_STRING("a1", out);
  TEST_ASSERT_FALSE(hcs::ow_sanitize_name("1bad", out, sizeof(out)));  // leading digit
  TEST_ASSERT_FALSE(hcs::ow_sanitize_name("x", out, sizeof(out)));     // too short
  TEST_ASSERT_FALSE(hcs::ow_sanitize_name("", out, sizeof(out)));
  TEST_ASSERT_FALSE(hcs::ow_sanitize_name(nullptr, out, sizeof(out)));
}

void test_ow_classify_health(void) {
  TEST_ASSERT_EQUAL_INT(hcs::OW_HEALTH_DISCONNECTED,
                        hcs::ow_classify(-127.0f, false, 0));
  TEST_ASSERT_EQUAL_INT(hcs::OW_HEALTH_IMPLAUSIBLE,
                        hcs::ow_classify(130.0f, false, 0));
  TEST_ASSERT_EQUAL_INT(hcs::OW_HEALTH_OK,
                        hcs::ow_classify(21.5f, false, 0));
  // stuck at power-on default
  TEST_ASSERT_EQUAL_INT(hcs::OW_HEALTH_STUCK85,
                        hcs::ow_classify(85.0f, true, 85.0f));
  // first 85 is still OK (could be real hot water)
  TEST_ASSERT_EQUAL_INT(hcs::OW_HEALTH_OK,
                        hcs::ow_classify(85.0f, false, 0));
  TEST_ASSERT_EQUAL_INT(hcs::OW_HEALTH_UNSTABLE,
                        hcs::ow_classify(40.0f, true, 20.0f));
}

void test_ow_assign_roles_and_custom(void) {
  hcs::OwSlot slots[hcs::kOwMaxSlots] = {};
  const char* a1 = "28FF641E0B0000AB";
  const char* a2 = "28FF641E0B0000CD";
  TEST_ASSERT_TRUE(hcs::ow_assign(slots, hcs::kOwMaxSlots, a1,
                                  hcs::OW_ROLE_OUTDOOR, nullptr));
  TEST_ASSERT_EQUAL_STRING(a1, hcs::ow_addr_for_role(
      slots, hcs::kOwMaxSlots, hcs::OW_ROLE_OUTDOOR));
  // steal outdoor to a2
  TEST_ASSERT_TRUE(hcs::ow_assign(slots, hcs::kOwMaxSlots, a2,
                                  hcs::OW_ROLE_OUTDOOR, nullptr));
  TEST_ASSERT_EQUAL_STRING(a2, hcs::ow_addr_for_role(
      slots, hcs::kOwMaxSlots, hcs::OW_ROLE_OUTDOOR));
  // custom needs name
  TEST_ASSERT_FALSE(hcs::ow_assign(slots, hcs::kOwMaxSlots, a1,
                                   hcs::OW_ROLE_CUSTOM, ""));
  TEST_ASSERT_TRUE(hcs::ow_assign(slots, hcs::kOwMaxSlots, a1,
                                  hcs::OW_ROLE_CUSTOM, "Hall Temp"));
  int idx = hcs::ow_slot_find(slots, hcs::kOwMaxSlots, a1);
  TEST_ASSERT_TRUE(idx >= 0);
  TEST_ASSERT_EQUAL_INT(hcs::OW_ROLE_CUSTOM, slots[idx].role);
  TEST_ASSERT_EQUAL_STRING("hall_temp", slots[idx].name);
  // duplicate custom name rejected
  TEST_ASSERT_FALSE(hcs::ow_assign(slots, hcs::kOwMaxSlots, a2,
                                   hcs::OW_ROLE_CUSTOM, "hall_temp"));
  // clear
  TEST_ASSERT_TRUE(hcs::ow_assign(slots, hcs::kOwMaxSlots, a1,
                                  hcs::OW_ROLE_NONE, nullptr));
  TEST_ASSERT_EQUAL_INT(-1, hcs::ow_slot_find(slots, hcs::kOwMaxSlots, a1));
}

void test_ow_legacy_migration(void) {
  hcs::OwSlot slots[hcs::kOwMaxSlots] = {};
  uint8_t n = hcs::ow_slots_from_legacy(
      "28FF641E0B0000AB", "28FF641E0B0000CD", slots, hcs::kOwMaxSlots);
  TEST_ASSERT_EQUAL_UINT8(2, n);
  TEST_ASSERT_EQUAL_STRING("28FF641E0B0000AB",
      hcs::ow_addr_for_role(slots, hcs::kOwMaxSlots, hcs::OW_ROLE_OUTDOOR));
  TEST_ASSERT_EQUAL_STRING("28FF641E0B0000CD",
      hcs::ow_addr_for_role(slots, hcs::kOwMaxSlots, hcs::OW_ROLE_RETURN));
}

void test_sensor_override_rules(void) {
  // Boiler OT has priority even when a fresh 1-Wire probe is assigned.
  hcs::TempValue v = hcs::resolve_temp(true, true, 5.5f, true, 3.2f);
  TEST_ASSERT_TRUE(v.valid);
  TEST_ASSERT_FLOAT_WITHIN(0.01f, 3.2f, v.celsius);
  TEST_ASSERT_EQUAL_STRING("opentherm",
                           hcs::resolve_temp_src(true, true, true, 3.2f));

  // OT missing + assigned fresh sensor -> sensor backfill
  v = hcs::resolve_temp(true, true, 5.5f, false, NAN);
  TEST_ASSERT_TRUE(v.valid);
  TEST_ASSERT_FLOAT_WITHIN(0.01f, 5.5f, v.celsius);
  TEST_ASSERT_EQUAL_STRING("sensor",
                           hcs::resolve_temp_src(true, true, false, NAN));

  // OT missing + sensor stale -> invalid
  v = hcs::resolve_temp(true, false, 5.5f, false, NAN);
  TEST_ASSERT_FALSE(v.valid);

  // not assigned + OT present -> OpenTherm
  v = hcs::resolve_temp(false, true, 5.5f, true, 3.2f);
  TEST_ASSERT_FLOAT_WITHIN(0.01f, 3.2f, v.celsius);

  // nothing anywhere -> invalid (UI shows dash)
  v = hcs::resolve_temp(true, false, NAN, false, NAN);
  TEST_ASSERT_FALSE(v.valid);
}

void test_sensor_freshness_window(void) {
  TEST_ASSERT_TRUE(hcs::ow_reading_fresh(true, 0, 90000));
  TEST_ASSERT_TRUE(hcs::ow_reading_fresh(true, 90000, 90000));
  TEST_ASSERT_FALSE(hcs::ow_reading_fresh(true, 90001, 90000));
  TEST_ASSERT_FALSE(hcs::ow_reading_fresh(false, 0, 90000));
}

// ---------- boiler diagnostics text ----------
void test_boiler_diag_no_data_and_healthy(void) {
  char txt[160];
  hcs::BoilerDiag d;  // nothing seen yet
  TEST_ASSERT_EQUAL_INT(0, hcs::boiler_diag_text(d, txt, sizeof(txt)));
  TEST_ASSERT_EQUAL_STRING("no data", txt);
  TEST_ASSERT_EQUAL_STRING("unknown", hcs::boiler_diag_state(d));

  d.valid_asf = true;
  d.asf = 0;
  d.valid_oem = true;
  d.oem = 0;
  TEST_ASSERT_EQUAL_INT(0, hcs::boiler_diag_text(d, txt, sizeof(txt)));
  TEST_ASSERT_EQUAL_STRING("no faults", txt);
  TEST_ASSERT_EQUAL_STRING("ok", hcs::boiler_diag_state(d));
  TEST_ASSERT_FALSE(hcs::boiler_has_fault(d));
}

void test_boiler_diag_asf_bits(void) {
  char txt[160];
  hcs::BoilerDiag d;
  d.valid_asf = true;
  d.asf = 0x04;  // low water pressure
  TEST_ASSERT_EQUAL_INT(1, hcs::boiler_diag_text(d, txt, sizeof(txt)));
  TEST_ASSERT_EQUAL_STRING("low water pressure", txt);
  TEST_ASSERT_EQUAL_STRING("fault", hcs::boiler_diag_state(d));

  d.asf = 0x03;  // service request + lockout
  TEST_ASSERT_EQUAL_INT(2, hcs::boiler_diag_text(d, txt, sizeof(txt)));
  TEST_ASSERT_EQUAL_STRING("service request; lockout - reset required", txt);
}

void test_boiler_diag_oem_code(void) {
  char txt[160];
  hcs::BoilerDiag d;
  d.valid_oem = true;
  d.oem = 217;
  TEST_ASSERT_EQUAL_INT(1, hcs::boiler_diag_text(d, txt, sizeof(txt)));
  TEST_ASSERT_EQUAL_STRING("boiler diagnostic code 217", txt);

  // combined ASF + OEM
  d.valid_asf = true;
  d.asf = 0x08;
  TEST_ASSERT_EQUAL_INT(2, hcs::boiler_diag_text(d, txt, sizeof(txt)));
  TEST_ASSERT_EQUAL_STRING(
      "gas or flame fault; boiler diagnostic code 217", txt);
}

void test_boiler_diag_truncated_buffer_is_safe(void) {
  char tiny[12];
  hcs::BoilerDiag d;
  d.valid_asf = true;
  d.asf = 0xFF;  // many labels -> must not overflow
  hcs::boiler_diag_text(d, tiny, sizeof(tiny));
  TEST_ASSERT_TRUE(strlen(tiny) < sizeof(tiny));
}

// ---------- boiler capabilities ----------
void test_ot_clamp_bounds(void) {
  // known bounds enforced
  TEST_ASSERT_FLOAT_WITHIN(0.01f, 55.0f,
      hcs::ot_clamp_with_bounds(80.0f, true, 0, 55, 10, 90));
  TEST_ASSERT_FLOAT_WITHIN(0.01f, 20.0f,
      hcs::ot_clamp_with_bounds(20.0f, true, 0, 55, 10, 90));
  // unknown bounds -> defaults; 80 is inside [10,90] so passes through
  TEST_ASSERT_FLOAT_WITHIN(0.01f, 80.0f,
      hcs::ot_clamp_with_bounds(80.0f, false, 0, 55, 10, 90));
}

void test_ot_slow_read_round_robin(void) {
  // Legacy ring helper (the wire path now sweeps the hcs_ot_ids.h
  // registry; the ring stays as the documented minimal set): pressure,
  // cfgs, capacity, bounds, MaxTSet value, fhb.
  TEST_ASSERT_EQUAL_UINT16(18, hcs::ot_slow_read_id(0));
  TEST_ASSERT_EQUAL_UINT16(3, hcs::ot_slow_read_id(1));
  TEST_ASSERT_EQUAL_UINT16(2, hcs::ot_slow_read_id(2));
  TEST_ASSERT_EQUAL_UINT16(15, hcs::ot_slow_read_id(3));
  TEST_ASSERT_EQUAL_UINT16(48, hcs::ot_slow_read_id(4));
  TEST_ASSERT_EQUAL_UINT16(49, hcs::ot_slow_read_id(5));
  TEST_ASSERT_EQUAL_UINT16(57, hcs::ot_slow_read_id(6));
  TEST_ASSERT_EQUAL_UINT16(13, hcs::ot_slow_read_id(7));
  TEST_ASSERT_EQUAL_UINT16(18, hcs::ot_slow_read_id(8));   // wraps
  TEST_ASSERT_EQUAL_UINT16(3, hcs::ot_slow_read_id(1001)); // 1001 %% 8 == 1
}

void test_ot_registry_sweep_order_and_coverage(void) {
  // The wire sweep walks SWEEP entries in table order, starting with the
  // link-critical IDs the old ring had first.
  uint8_t seen = 0;
  uint8_t first[8] = {0};
  for (size_t i = 0; i < kHcsOtIdCount && seen < 8; i++) {
    if (kHcsOtIds[i].sweep != HCS_OT_SWEEP) continue;
    first[seen++] = kHcsOtIds[i].id;
  }
  TEST_ASSERT_EQUAL_UINT8(3, first[0]);
  TEST_ASSERT_EQUAL_UINT8(5, first[1]);
  TEST_ASSERT_EQUAL_UINT8(6, first[2]);
  // No duplicates anywhere in the table.
  for (size_t i = 0; i < kHcsOtIdCount; i++)
    for (size_t j = i + 1; j < kHcsOtIdCount; j++)
      TEST_ASSERT_NOT_EQUAL(kHcsOtIds[i].id, kHcsOtIds[j].id);
  // Write-only and indexed IDs never enter the read sweep.
  for (size_t i = 0; i < kHcsOtIdCount; i++) {
    uint8_t id = kHcsOtIds[i].id;
    if (id == 1 || id == 2 || id == 4 || id == 7 || id == 8 || id == 14 ||
        id == 11 || id == 12)
      TEST_ASSERT(kHcsOtIds[i].sweep != HCS_OT_SWEEP);
  }
  // Display names intentionally live outside this table (hub panel OT_NAMES
  // + firmware ot_log decoder): 52 name strings cost ~680 B of flash the
  // esp32_d1_mini_gw OTA slot does not have. Sweep membership + decode
  // type are asserted structurally below instead.
}

void test_ot_registry_decode_skips_writes(void) {
  // WRITE-only IDs never decode: the sweep must not store them even if a
  // stray READ_ACK arrived.
  float v = 0;
  TEST_ASSERT_FALSE(hcs_ot_decode(1, 0x3700, v));
  TEST_ASSERT_FALSE(hcs_ot_decode(2, 0x1234, v));
}

void test_ot_decode_types(void) {
  float v = 0;
  // f8.8: 0x3700 -> 55.0; negative slope: 0xFECD -> -1.2 (outdoor frost)
  TEST_ASSERT_TRUE(hcs_ot_decode(25, 0x3700, v));
  TEST_ASSERT_FLOAT_WITHIN(0.01, 55.0, v);
  TEST_ASSERT_TRUE(hcs_ot_decode(27, 0xFECD, v));
  TEST_ASSERT_FLOAT_WITHIN(0.01, -1.2, v);
  // u16 counters pass through as integers.
  TEST_ASSERT_TRUE(hcs_ot_decode(116, 1234, v));
  TEST_ASSERT_FLOAT_WITHIN(0.01, 1234.0, v);
  // raw pairs pass through untouched for hub-side splitting.
  TEST_ASSERT_TRUE(hcs_ot_decode(48, 0x3C1E, v));
  TEST_ASSERT_FLOAT_WITHIN(0.01, 0x3C1E, v);
  // Unknown and skipped IDs never decode.
  TEST_ASSERT_FALSE(hcs_ot_decode(200, 0x1234, v));
  TEST_ASSERT_FALSE(hcs_ot_decode(4, 0x1234, v));
}

void test_ot_rbp_dhw_write_flag(void) {
  TEST_ASSERT_TRUE(hcs::ot_rbp_dhw_write_enabled(0x10));
  TEST_ASSERT_TRUE(hcs::ot_rbp_dhw_write_enabled(0xF0));
  TEST_ASSERT_FALSE(hcs::ot_rbp_dhw_write_enabled(0x00));
  TEST_ASSERT_FALSE(hcs::ot_rbp_dhw_write_enabled(0x0F));
}

void test_ot_fhb_format(void) {
  uint8_t codes[] = {0x01, 0xAB, 0x05};
  char out[32];
  hcs::ot_fhb_format(codes, 3, out, sizeof(out));
  TEST_ASSERT_EQUAL_STRING("01 AB 05", out);
  hcs::ot_fhb_format(codes, 0, out, sizeof(out));
  TEST_ASSERT_EQUAL_STRING("", out);
  // truncation safety
  char tiny[5];
  hcs::ot_fhb_format(codes, 3, tiny, sizeof(tiny));
  TEST_ASSERT_TRUE(strlen(tiny) < sizeof(tiny));
}

// ---------- connection-loss failsafe policy ----------
void test_fs_states(void) {
  using hcs::FsState;
  // link up -> connected regardless
  TEST_ASSERT_EQUAL_INT((int)FsState::CONNECTED,
      (int)hcs::fs_evaluate(true, true, 0, 600000));
  // disabled owner switch -> never failsafe
  TEST_ASSERT_EQUAL_INT((int)FsState::CONNECTED,
      (int)hcs::fs_evaluate(false, false, 999999999UL, 600000));
  // inside grace -> hold
  TEST_ASSERT_EQUAL_INT((int)FsState::HOLD,
      (int)hcs::fs_evaluate(true, false, 599999, 600000));
  // beyond grace -> failsafe
  TEST_ASSERT_EQUAL_INT((int)FsState::FAILSAFE,
      (int)hcs::fs_evaluate(true, false, 600000, 600000));
}

void test_fs_ch_demand(void) {
  // freeze protection forces heat in failsafe
  TEST_ASSERT_TRUE(hcs::fs_ch_demand(hcs::FsState::FAILSAFE, false));
  // otherwise last command passes through
  TEST_ASSERT_FALSE(hcs::fs_ch_demand(hcs::FsState::CONNECTED, false));
  TEST_ASSERT_TRUE(hcs::fs_ch_demand(hcs::FsState::HOLD, true));
  TEST_ASSERT_TRUE(hcs::fs_ch_demand(hcs::FsState::CONNECTED, true));
}

void test_fs_undo_forced_heat_only_after_failsafe(void) {
  using hcs::FsState;
  TEST_ASSERT_FALSE(hcs::fs_undo_forced_heat(FsState::HOLD));
  TEST_ASSERT_FALSE(hcs::fs_undo_forced_heat(FsState::CONNECTED));
  TEST_ASSERT_TRUE(hcs::fs_undo_forced_heat(FsState::FAILSAFE));
}


// ── OT slave latch ring (hcs_ot_fifo.h) — back-to-back master requests ───
// The old single-slot latch overwrote un-serviced frames in bursts.

#include "hcs_ot_fifo.h"

void test_otfifo_order_preserved(void) {
  hcs::OtFifo f;
  f.reset();
  TEST_ASSERT_EQUAL_UINT8(0, f.items());
  const uint32_t vals[4] = {0x80000107u, 0x10000026u, 0x800000f5u,
                            0x0003642au};
  for (int i = 0; i < 4; i++) TEST_ASSERT_TRUE(f.push(vals[i]));
  TEST_ASSERT_EQUAL_UINT8(4, f.items());
  uint32_t out = 999;
  for (int i = 0; i < 4; i++) {
    TEST_ASSERT_TRUE(f.pop(out));
    TEST_ASSERT_EQUAL_UINT32(vals[i], out);
  }
  TEST_ASSERT_FALSE(f.pop(out));  // drained
}

void test_otfifo_full_rejects_and_counts(void) {
  hcs::OtFifo f;
  f.reset();
  for (uint8_t i = 0; i < hcs::OtFifo::kCapacity - 1; i++)
    TEST_ASSERT_TRUE(f.push((uint32_t)i));
  TEST_ASSERT_FALSE(f.push(0xBEEFu));  // full: newest rejected, oldest kept
  TEST_ASSERT_EQUAL_UINT8(hcs::OtFifo::kCapacity - 1, f.items());
  TEST_ASSERT_EQUAL_UINT32(1, f.drops());
}

void test_otfifo_wraps_around(void) {
  hcs::OtFifo f;
  f.reset();
  uint32_t out = 0, x = 0;
  for (int i = 0; i < (int)hcs::OtFifo::kCapacity * 3 + 2; i++) {
    TEST_ASSERT_TRUE(f.push(x));
    TEST_ASSERT_TRUE(f.pop(out));
    TEST_ASSERT_EQUAL_UINT32(x, out);
    x += 0x01020304u;
  }
  TEST_ASSERT_EQUAL_UINT8(0, f.items());
}

void test_otfifo_reset_clears(void) {
  hcs::OtFifo f;
  f.reset();
  TEST_ASSERT_TRUE(f.push(42u));
  TEST_ASSERT_TRUE(f.push(43u));
  f.reset();
  uint32_t out = 0;
  TEST_ASSERT_FALSE(f.pop(out));
  TEST_ASSERT_EQUAL_UINT32(0, f.drops());
  TEST_ASSERT_TRUE(f.push(7u));
  TEST_ASSERT_TRUE(f.pop(out));
  TEST_ASSERT_EQUAL_UINT32(7, out);
}

void test_otfifo_burst_keeps_all_Requests_on_slow_loop(void) {
  // Simulate the ISR pushing a burst while loop() is busy: nothing lost.
  hcs::OtFifo f;
  f.reset();
  const uint32_t burst[] = {1, 2, 3, 4, 5, 6, 7};
  for (uint32_t v : burst) TEST_ASSERT_TRUE(f.push(v));
  uint32_t out = 0;
  for (uint32_t v : burst) {
    TEST_ASSERT_TRUE(f.pop(out));
    TEST_ASSERT_EQUAL_UINT32(v, out);
  }
}



// ── TSet W-ACK echo cap learning (hcs_ot_caps.h) ─────────────────────────
// A boiler that ACKs 75 °C requests with 55.0 is silently capped at 55.

void test_tset_echo_cap_latches_after_three(void) {
  bool have = false; float cap = 0; uint8_t n = 0;
  hcs::ot_tset_echo_learn(have, cap, n, 75.0f, 55.0f);
  TEST_ASSERT_FALSE(have);
  hcs::ot_tset_echo_learn(have, cap, n, 75.0f, 55.0f);
  TEST_ASSERT_FALSE(have);
  hcs::ot_tset_echo_learn(have, cap, n, 75.0f, 55.0f);
  TEST_ASSERT_TRUE(have);
  TEST_ASSERT_EQUAL_FLOAT(55.0f, cap);
  TEST_ASSERT_EQUAL_FLOAT(55.0f,
      hcs::ot_tset_cap_apply(have, cap, 75.0f));   // wire gets 55
  TEST_ASSERT_EQUAL_FLOAT(40.0f,
      hcs::ot_tset_cap_apply(have, cap, 40.0f));   // lower request untouched
}

void test_tset_echo_cap_not_latched_by_single_echo(void) {
  bool have = false; float cap = 0; uint8_t n = 0;
  hcs::ot_tset_echo_learn(have, cap, n, 75.0f, 55.0f);
  hcs::ot_tset_echo_learn(have, cap, n, 75.0f, 74.9f);  // accepted once
  hcs::ot_tset_echo_learn(have, cap, n, 75.0f, 55.0f);
  TEST_ASSERT_FALSE(have);
}

void test_tset_echo_cap_lifts_when_boiler_accepts(void) {
  bool have = true; float cap = 55.0f; uint8_t n = 0;
  hcs::ot_tset_echo_learn(have, cap, n, 75.0f, 75.0f);
  TEST_ASSERT_FALSE(have);
  TEST_ASSERT_EQUAL_FLOAT(0.0f, cap);
}

void test_tset_echo_cap_rises_with_boiler_knob(void) {
  bool have = true; float cap = 55.0f; uint8_t n = 0;
  hcs::ot_tset_echo_learn(have, cap, n, 75.0f, 65.0f);
  TEST_ASSERT_TRUE(have);
  TEST_ASSERT_EQUAL_FLOAT(65.0f, cap);
}

void test_tset_echo_cap_does_not_clear_when_request_is_at_cap(void) {
  // Commanding the already-learned ceiling must not forget it.
  bool have = true; float cap = 55.0f; uint8_t n = 0;
  hcs::ot_tset_echo_learn(have, cap, n, 55.0f, 55.0f);
  TEST_ASSERT_TRUE(have);
  TEST_ASSERT_EQUAL_FLOAT(55.0f, cap);
}

void test_tset_echo_cap_lowers_after_three_lower_echoes(void) {
  bool have = true; float cap = 55.0f; uint8_t n = 0;
  hcs::ot_tset_echo_learn(have, cap, n, 75.0f, 45.0f);
  TEST_ASSERT_EQUAL_FLOAT(55.0f, cap);
  hcs::ot_tset_echo_learn(have, cap, n, 75.0f, 45.0f);
  TEST_ASSERT_EQUAL_FLOAT(55.0f, cap);
  hcs::ot_tset_echo_learn(have, cap, n, 75.0f, 45.0f);
  TEST_ASSERT_TRUE(have);
  TEST_ASSERT_EQUAL_FLOAT(45.0f, cap);
}

void test_tset_echo_cap_ignores_grid_noise(void) {
  bool have = false; float cap = 0; uint8_t n = 0;
  hcs::ot_tset_echo_learn(have, cap, n, 75.0f, 74.8f);
  hcs::ot_tset_echo_learn(have, cap, n, 75.0f, 74.7f);
  hcs::ot_tset_echo_learn(have, cap, n, 75.0f, 74.6f);
  TEST_ASSERT_FALSE(have);   // 0.3-0.4 °C echo deltas are rounding, not a cap
}
int main(void) {
  UNITY_BEGIN();
  RUN_TEST(test_ch_enable_on_variants);
  RUN_TEST(test_ch_enable_off_variants);
  RUN_TEST(test_dhw_enable_roundtrip);
  RUN_TEST(test_flow_setpoint_floats);
  RUN_TEST(test_flow_setpoint_garbage_is_rejected);
  RUN_TEST(test_max_modulation_rejects_out_of_range);
  RUN_TEST(test_reboot_and_ota_url);
  RUN_TEST(test_clear_tset_cap_parses_with_any_payload);
  RUN_TEST(test_max_tset_parses_float);
  RUN_TEST(test_check_update_parses);
  RUN_TEST(test_dispatch_matrix_empty_never_acts);
  RUN_TEST(test_max_tset_sanitize_accepts_and_clamps);
  RUN_TEST(test_max_tset_sanitize_rejects_garbage);
  RUN_TEST(test_unknown_topic_ignored);
  RUN_TEST(test_prefix_must_not_leak_into_other_commands);
  RUN_TEST(test_null_inputs_safe);
  RUN_TEST(test_wc_disabled_is_nan);
  RUN_TEST(test_wc_nan_outdoor_is_nan);
  RUN_TEST(test_wc_at_reference_returns_flow_min);
  RUN_TEST(test_wc_above_reference_clamps_to_flow_min);
  RUN_TEST(test_wc_at_design_returns_flow_max);
  RUN_TEST(test_wc_below_design_clamps_to_flow_max);
  RUN_TEST(test_wc_midpoint_interpolates);
  RUN_TEST(test_wc_quarter_point_interpolates);
  RUN_TEST(test_wc_cfg_parse_valid);
  RUN_TEST(test_wc_cfg_parse_rejects_garbage);
  RUN_TEST(test_wc_cfg_parse_rejects_contradictory);
  RUN_TEST(test_wc_cfg_design_below_reference_is_valid);
  RUN_TEST(test_wc_cfg_failure_leaves_struct_untouched);
  RUN_TEST(test_gw_forward_passthrough_by_default);
  RUN_TEST(test_gw_setpoint_override_rewrites_tset);
  RUN_TEST(test_gw_override_ignores_other_ids_and_reads);
  RUN_TEST(test_gw_override_disable_with_nan);
  RUN_TEST(test_gw_link_down_answers_local_from_cache);
  RUN_TEST(test_gw_link_down_unknown_id_is_unsupported_local);
  RUN_TEST(test_gw_cache_skips_invalid_responses);
  RUN_TEST(test_gw_link_up_always_forwards_even_if_cached);
  RUN_TEST(test_gw_f88_roundtrip);
  RUN_TEST(test_gw_set_mode_parse);
  RUN_TEST(test_gw_autodetect_undecided_before_window);
  RUN_TEST(test_gw_autodetect_master_when_silent);
  RUN_TEST(test_gw_autodetect_gateway_with_two_frames);
  RUN_TEST(test_gw_autodetect_custom_window);
  RUN_TEST(test_ow_addr_hex_roundtrip);
  RUN_TEST(test_ow_hex_rejects_bad_input);
  RUN_TEST(test_ow_role_parse);
  RUN_TEST(test_ow_sanitize_name);
  RUN_TEST(test_ow_classify_health);
  RUN_TEST(test_ow_assign_roles_and_custom);
  RUN_TEST(test_ow_legacy_migration);
  RUN_TEST(test_sensor_override_rules);
  RUN_TEST(test_sensor_freshness_window);
  RUN_TEST(test_boiler_diag_no_data_and_healthy);
  RUN_TEST(test_boiler_diag_asf_bits);
  RUN_TEST(test_boiler_diag_oem_code);
  RUN_TEST(test_boiler_diag_truncated_buffer_is_safe);
  RUN_TEST(test_ot_clamp_bounds);
  RUN_TEST(test_ot_slow_read_round_robin);
  RUN_TEST(test_ot_registry_sweep_order_and_coverage);
  RUN_TEST(test_ot_registry_decode_skips_writes);
  RUN_TEST(test_ot_decode_types);
  RUN_TEST(test_ot_rbp_dhw_write_flag);
  RUN_TEST(test_ot_fhb_format);
  RUN_TEST(test_fs_states);
  RUN_TEST(test_fs_ch_demand);
  RUN_TEST(test_fs_undo_forced_heat_only_after_failsafe);
  RUN_TEST(test_gw_override_parse);
  RUN_TEST(test_gw_topics_do_not_shadow_flow_setpoint);
  RUN_TEST(test_wifi_recon_first_fail_soft);
  RUN_TEST(test_wifi_recon_intermediate_passive);
  RUN_TEST(test_wifi_recon_minute_cadence);
  RUN_TEST(test_wifi_recon_reset_after_reconnect);
  RUN_TEST(test_wifi_recon_never_forces_full);
  RUN_TEST(test_wifi_heal_connected_no_restart);
  RUN_TEST(test_wifi_heal_reboot_pending_blocks_restart);
  RUN_TEST(test_wifi_heal_short_outage_no_restart);
  RUN_TEST(test_wifi_heal_needs_forced_attempts);
  RUN_TEST(test_wifi_heal_wedged_triggers_restart);
  RUN_TEST(test_otfifo_order_preserved);
  RUN_TEST(test_otfifo_full_rejects_and_counts);
  RUN_TEST(test_otfifo_wraps_around);
  RUN_TEST(test_otfifo_reset_clears);
  RUN_TEST(test_otfifo_burst_keeps_all_Requests_on_slow_loop);
  RUN_TEST(test_tset_echo_cap_latches_after_three);
  RUN_TEST(test_tset_echo_cap_not_latched_by_single_echo);
  RUN_TEST(test_tset_echo_cap_lifts_when_boiler_accepts);
  RUN_TEST(test_tset_echo_cap_rises_with_boiler_knob);
  RUN_TEST(test_tset_echo_cap_does_not_clear_when_request_is_at_cap);
  RUN_TEST(test_tset_echo_cap_lowers_after_three_lower_echoes);
  RUN_TEST(test_tset_echo_cap_ignores_grid_noise);
  return UNITY_END();
}
