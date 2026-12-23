"""PrintSphere configuration bridge constants (LAN telemetry on ESP32 and optional video on HA)."""

DOMAIN = "printsphere_bridge"
MAX_PRINTERS = 10
SOURCES = {
    0: "Home Assistant · Bambu Lab",
    1: "Home Assistant · Klipper / Moonraker",
    2: "ESP32 직접 연결 · Bambu LAN",
}
DEFAULT_URL = ""
