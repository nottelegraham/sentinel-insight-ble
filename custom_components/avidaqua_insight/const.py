"""Constants for the AvidAqua InSight bridge integration."""

DOMAIN = "avidaqua_insight"
PLATFORMS = ["sensor", "binary_sensor"]

DEFAULT_PORT = 80
API_PATH = "/insight"
API_VERSION = 1

# Home Assistant reads the bridge once a minute, at this second past the
# minute. Other clients (e.g. Sentinel) should poll at second 30 so the
# ESP32, which shares one radio between Wi-Fi and Bluetooth, never serves
# two requests at once.
POLL_SECOND = 0

# Readings stay available while the bridge's last InSight reading is this
# recent, so a short Bluetooth reconnect doesn't blank the sensors.
MAX_DATA_AGE_SECONDS = 300
