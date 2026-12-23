# Protocol and certificate provenance

Reviewed 2026-12-09 UTC. No printer connection was made during development.

- ha-bambulab commit: `834aed1b6b8d023dc1785103833137fba86e70f5`.
- BambuStudio reference commit: `2273faba1db5df289d62bb06884547c632bb9768`.
- BambuStudio was read for corroboration; no implementation was copied from it.
- Stage names, packed temperature formats and public certificates follow ha-bambulab. Its MIT notice is included in `LICENSE.ha-bambulab`.

## Trust anchors

The PEM bundle includes the complete upstream `bambu.cert` (five certificates, including legacy BBL CA) and H2C intermediate. TLS verifies the certificate chain, certificate dates, and expected printer serial common name. It never uses verify-none, skips identity checks, downloads arbitrary trust anchors, or falls back to plain MQTT. Untrusted certificates fail closed. SNTP must set a plausible date before connections start.

- `bambu.cert` SHA-256 `36f2bcee347ec7adce719b5fd350099591a4d3d0ec4e039c7019890d78e152a0`
  https://github.com/greghesp/ha-bambulab/blob/834aed1b6b8d023dc1785103833137fba86e70f5/custom_components/bambu_lab/pybambu/certs/bambu.cert
- `bambu_h2c_251122.cert` SHA-256 `60a45afe6e1ce9bc031e97422da409d9e2e2fcd6f58650a776933cd8bcf8de90`
  https://github.com/greghesp/ha-bambulab/blob/834aed1b6b8d023dc1785103833137fba86e70f5/custom_components/bambu_lab/pybambu/certs/bambu_h2c_251122.cert

## Read-only transport

Only subscribe to `device/<configured serial>/report` and publish the documented status request `pushall` to `device/<configured serial>/request`. No movement, temperature, light, job, credential, or authorization commands are implemented. IP, serial and access code are explicitly configured by the owner.

A maximum of ten profiles share one TLS session. The normal dwell is five seconds after connection. A single configured profile keeps its session. Connection attempts and each socket operation have a five-second timeout; scheduler and cleanup overhead can extend the total wall-clock attempt. Network work, TLS handshakes, MQTT stop and destroy run on background tasks; telemetry decoding and callbacks run in the main loop. Received frames are bounded at 32 KiB. One ownership token spans assembly, the one-entry queue and parsing, so only one raw frame is allocated. A dropped, malformed, oversized or missing frame invalidates the delta baseline and requests a new full report. Full print objects normally include `msg:0`; `msg:1` deltas require a valid full baseline.

Media first requests pause and waits for `network_idle()`. An atomic session gate prevents a worker with an old unpaused observation from starting TLS after that request. The worker acknowledges pause only after MQTT stop/destroy and TLS cleanup; queued/raw data must also be released before media admission. Authentication and certificate failures latch against the configuration generation until settings change, including when old telemetry was already queued.

A background profile may miss a short operation while another profile is connected. A direct connection does not create telemetry the printer firmware does not publish. Three-minute freshness applies to every slot; rotation itself does not mark it offline.

## Field semantics

- `stg_cur` (or `stage._id`) is the activity stage. 13 means homing toolhead. `mc_print_stage` and `home_flag` are not used to infer homing.
- H2C `device.extruder.info` is keyed by id: 0 right, 1 left. `temp` packs current in the low 16 bits and target in the high 16 bits. The active index is bits 4..7 of `device.extruder.state`; 15 is unknown while switching.
- On a configured dual-nozzle printer, legacy `nozzle_temper` is never assigned to a fixed side.
- Per-extruder `snow` encodes the source unit in the high byte and tray in the low byte. It takes precedence over legacy `tray_now`. External holder metadata uses top-level `vir_slot`: id 255 is right/only and 254 is left; a legacy `vt_tray` object is the single holder.
- `gcode_file_prepare_percent` is used only while the observed status is PREPARE. A first 100 is left unknown until a value below 100 was observed in that preparation session. `mc_percent` remains print progress.
- `humidity` is a 1..5 index; only `humidity_raw` is emitted as percent. Unknown AMS fields remain unknown.
- External holders do not expose a verified remaining-percent estimate. Firmware virtual-tray `remain:0` placeholders are emitted as unknown, matching ha-bambulab's external-spool model.
- HMS codes are preserved without fabricating human-readable error descriptions. The documented first-layer inspection notification is excluded from errors.

## Primary references

https://github.com/greghesp/ha-bambulab/blob/834aed1b6b8d023dc1785103833137fba86e70f5/custom_components/bambu_lab/pybambu/bambu_client.py
https://github.com/greghesp/ha-bambulab/blob/834aed1b6b8d023dc1785103833137fba86e70f5/custom_components/bambu_lab/pybambu/models.py
https://github.com/greghesp/ha-bambulab/blob/834aed1b6b8d023dc1785103833137fba86e70f5/custom_components/bambu_lab/pybambu/const.py
https://github.com/bambulab/BambuStudio/blob/2273faba1db5df289d62bb06884547c632bb9768/src/slic3r/GUI/DeviceManager.cpp
https://docs.espressif.com/projects/esp-idf/en/v5.5.6/esp32c3/api-reference/protocols/mqtt.html
https://docs.espressif.com/projects/esp-idf/en/v5.5.6/esp32c3/api-reference/protocols/esp_tls.html
