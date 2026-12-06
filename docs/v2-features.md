# HCS v2 feature plan

The board firmware (v1.5.37) rework: same programme as the HCC app v2 —
graphics rework (approved mock, `harness/hcs-mock.html`), then improvements,
optimisations and features worthy of a V2. Statuses:
`planned → mocked → building → shipped`.

| # | Item | Kind | Status | Notes |
|---|------|------|--------|-------|
| 1 | Device web UI — the v2 glasshouse redesign: 4 pages, hero boiler card, live flow/return/setpoint curve, WC curve with today's operating dots, fault-history hover, board card with log folds, plain-language gateway mode | firmware | **shipped** | served gzip-compressed from PROGMEM (10.8 KB vs 25.5 KB plain — the esp32_d1_mini stock-slot budget survives); `scripts/gen_web_ui.py` regenerates from the approved mock; verified round-trip + browser render |
| 2 | UI fixes riding the port: 401 → login overlay, sensors self-test ASYNC, failsafe controls disabled until the first status paint, ledSet label, the generated-password portal banner — all **shipped** | firmware | **shipped** | |
| 3 | Per-node `set/discovery_ping` — the hub's deaf-watch re-announce actually re-announces | firmware | **shipped** | commit 0a88d83 |
| 4 | Reject-don't-clamp for flow_setpoint/dhw_setpoint/max_modulation + `cmd_error` leaf | firmware | **shipped** | 0a88d83 |
| 5 | Auto-update cadence carries its due time through burn/OTA deferrals | firmware | **shipped** | 0a88d83 |
| 6 | Gateway FIFO SPSC race fixed (20 ms hold lives in loop context) | firmware | **shipped** | 0a88d83 |
| 7 | ESP8266 unclean-boot counter persists (EEPROM) — OT safe-mode reachable | firmware | **shipped** | 0a88d83 |
| 8 | 1-Wire periodic re-scan (probes plugged in after boot are found) | firmware | **shipped** | 0a88d83 |
| 9 | `dhw_bounds` + `maxtset_bounds` published as MQTT leaves — the hub range-checks its UI without HTTP | firmware | **shipped** | retained, published when the sweep reads valid bounds |
| 10 | Machine-readable boiler fault code leaf (`boiler_fault_code` = fault-ASF-OEM hex) beside the human `boiler_diag` text — HCC's warning engine can key on it | firmware | **shipped** | non-retained, per telemetry tick |
| 11 | Explicit OTA `rebooting` terminal state on `hcs/<node>/ota` — the hub's firmware tab stops guessing from LWT | firmware | **shipped** | verifying rides inside the download→done path |
| 12 | `mqtt_prefix` — the inert field is REMOVED from both UIs (board + HCC panel); `hcs/` is the product's fixed topic contract. The backend keeps accepting the key silently for back-compat | firmware + HCC | **shipped** | owner's call taken: removal over a risky runtime-prefix rewrite |
| 13 | Default admin password: a RANDOM password is generated once at first boot, persisted, printed on serial and shown in the portal banner until the owner sets their own | firmware | **shipped** | ~40 bits of entropy; replaces the MAC-derived guessable default |
| 14 | Topic-builder churn fixed at the source: one reserved buffer per topic (topics.h) instead of 3-4 heap Strings × ~25 topics × 2 s tick; JSON accumulators reserve()d | firmware | **shipped** | |
| 15 | ESP8266 loop watchdog: covered by design — the framework's soft WDT resets wedged loops, the reset reason counts as unclean (v2's persisted counter), and OT safe-mode then engages | firmware | **shipped (by design)** | no code needed |
| 16 | OTA hardening: the 8266 sig-fail path closes the Updater (end(false) — no wedge for later flashes); the `.sig` fetch drains all 64 bytes with a 5 s deadline (no false "signature missing" on slow servers) | firmware | **shipped** | |
| 17 | Doc truth maintained: MQTT-protocol.md matches the wire (flow=25/return=28, all commands, cmd_error, re-announce) | docs | **shipped** | 0a88d83 |

## Rules carried from the ledger

- UI work is mock-first; the approved mock is a stylesheet to copy, not a picture.
- One style everywhere: the glasshouse v2 language.
- Native host tests (`pio test -e native`) gate every pure-logic change;
  the build matrix gates every firmware change.
- No competitor/firmware project is named on public surfaces.
