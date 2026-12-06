# HCS v2 feature plan

The board firmware (v1.5.37) rework: same programme as the HCC app v2 —
graphics rework (approved mock, `harness/hcs-mock.html`), then improvements,
optimisations and features worthy of a V2. Statuses:
`planned → mocked → building → shipped`.

| # | Item | Kind | Status | Notes |
|---|------|------|--------|-------|
| 1 | Device web UI — the v2 glasshouse redesign: 4 pages, hero boiler card, live flow/return/setpoint curve, WC curve with today's operating dots, fault-history hover, board card with log folds, plain-language gateway mode | firmware | **shipped** | served gzip-compressed from PROGMEM (10.8 KB vs 25.5 KB plain — the esp32_d1_mini stock-slot budget survives); `scripts/gen_web_ui.py` regenerates from the approved mock; verified round-trip + browser render |
| 2 | UI fixes riding the port: 401 → login overlay **(shipped)**, sensors self-test ASYNC — the loop-starving ~2 s blocking test is now a queued out-of-cadence conversion through the existing state machine **(shipped)**; failsafe buttons disabled until first paint + ledSet label | firmware | building | remainder rides the first firmware follow-up |
| 3 | Per-node `set/discovery_ping` — the hub's deaf-watch re-announce actually re-announces | firmware | **shipped** | commit 0a88d83 |
| 4 | Reject-don't-clamp for flow_setpoint/dhw_setpoint/max_modulation + `cmd_error` leaf | firmware | **shipped** | 0a88d83 |
| 5 | Auto-update cadence carries its due time through burn/OTA deferrals | firmware | **shipped** | 0a88d83 |
| 6 | Gateway FIFO SPSC race fixed (20 ms hold lives in loop context) | firmware | **shipped** | 0a88d83 |
| 7 | ESP8266 unclean-boot counter persists (EEPROM) — OT safe-mode reachable | firmware | **shipped** | 0a88d83 |
| 8 | 1-Wire periodic re-scan (probes plugged in after boot are found) | firmware | **shipped** | 0a88d83 |
| 9 | `dhw_bounds` + `maxtset_bounds` published as MQTT leaves — the hub range-checks its UI without HTTP | firmware | planned | currently /api/status-only |
| 10 | Machine-readable boiler fault code leaf (`boiler_fault_code`) beside the human `boiler_diag` text — HCC's warning engine can key on it | firmware | planned | |
| 11 | Explicit OTA states (`verifying`, `rebooting`) on `hcs/<node>/ota` — the hub's firmware tab stops guessing from LWT | firmware | planned | |
| 12 | `mqtt_prefix` wired end-to-end (board publishes it in the cfg snapshot; HCC firmware_manager builds topics from it) — or the field is removed. Needs the owner's call | firmware + HCC | planned | audit #3 |
| 13 | Default admin password: MAC-derived default is guessable from MQTT discovery. Options: per-boot random printed on serial + portal banner, or forced set-at-portal. Needs the owner's call | firmware | planned | audit #7 |
| 14 | Telemetry tick String churn: ~20 String builds every 2 s on ESP8266 → reserve/static buffers | firmware | planned | |
| 15 | ESP8266 loop watchdog feed (parity with the ESP32 builds) | firmware | planned | |
| 16 | OTA hardening: sig-fail path leaves Updater open (8266); `.sig` fetch drains only buffered bytes (slow server → false "signature missing") | firmware | planned | |
| 17 | Doc truth maintained: MQTT-protocol.md matches the wire (flow=25/return=28, all commands, cmd_error, re-announce) | docs | **shipped** | 0a88d83 |

## Rules carried from the ledger

- UI work is mock-first; the approved mock is a stylesheet to copy, not a picture.
- One style everywhere: the glasshouse v2 language.
- Native host tests (`pio test -e native`) gate every pure-logic change;
  the build matrix gates every firmware change.
- No competitor/firmware project is named on public surfaces.
