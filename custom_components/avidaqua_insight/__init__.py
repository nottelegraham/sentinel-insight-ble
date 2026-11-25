"""AvidAqua InSight: reads an InSight Pro through a TelegrahamTested InSight bridge."""

from __future__ import annotations

from datetime import datetime

from homeassistant.const import CONF_HOST
from homeassistant.core import HomeAssistant
from homeassistant.exceptions import ConfigEntryError
from homeassistant.helpers.event import async_track_utc_time_change

from .const import PLATFORMS, POLL_SECOND
from .coordinator import InSightBridgeCoordinator, InSightConfigEntry


async def async_setup_entry(hass: HomeAssistant, entry: InSightConfigEntry) -> bool:
    if CONF_HOST not in entry.data:
        # Entries made by the old Bluetooth version (0.3.x) store a BLE address.
        raise ConfigEntryError(
            "This entry is from the old Bluetooth version of the integration. "
            "Delete it and add the InSight bridge instead."
        )

    coordinator = InSightBridgeCoordinator(hass, entry)
    await coordinator.async_config_entry_first_refresh()
    entry.runtime_data = coordinator

    async def _poll(_now: datetime) -> None:
        await coordinator.async_refresh()

    # Poll at hh:mm:00 every minute (clock-aligned, so other clients can take :30).
    entry.async_on_unload(async_track_utc_time_change(hass, _poll, second=POLL_SECOND))
    await hass.config_entries.async_forward_entry_setups(entry, PLATFORMS)
    return True


async def async_unload_entry(hass: HomeAssistant, entry: InSightConfigEntry) -> bool:
    return await hass.config_entries.async_unload_platforms(entry, PLATFORMS)
