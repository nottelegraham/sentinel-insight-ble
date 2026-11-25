"""Polls the InSight bridge over the LAN."""

from __future__ import annotations

import logging
from typing import Any

from homeassistant.config_entries import ConfigEntry
from homeassistant.const import CONF_HOST, CONF_PORT
from homeassistant.core import HomeAssistant
from homeassistant.helpers.aiohttp_client import async_get_clientsession
from homeassistant.helpers.update_coordinator import DataUpdateCoordinator, UpdateFailed
from homeassistant.util import slugify

from .api import BridgeError, fetch_insight
from .const import DEFAULT_PORT, DOMAIN, MAX_DATA_AGE_SECONDS

_LOGGER = logging.getLogger(__name__)

type InSightConfigEntry = ConfigEntry["InSightBridgeCoordinator"]


class InSightBridgeCoordinator(DataUpdateCoordinator[dict[str, Any]]):
    """Reads http://<bridge>/insight once a minute, at POLL_SECOND (scheduled in __init__.py)."""

    config_entry: InSightConfigEntry

    def __init__(self, hass: HomeAssistant, entry: InSightConfigEntry) -> None:
        super().__init__(
            hass,
            _LOGGER,
            config_entry=entry,
            name=DOMAIN,
            update_interval=None,  # clock-aligned polling instead; see __init__.py
        )
        self.host: str = entry.data[CONF_HOST]
        self.port: int = entry.data.get(CONF_PORT, DEFAULT_PORT)
        self._session = async_get_clientsession(hass)

    async def _async_update_data(self) -> dict[str, Any]:
        try:
            return await fetch_insight(self._session, self.host, self.port)
        except BridgeError as err:
            raise UpdateFailed(str(err)) from err

    @property
    def readings_fresh(self) -> bool:
        """True while the bridge's last InSight reading is recent enough to show."""
        age = (self.data or {}).get("dataAgeSeconds")
        return isinstance(age, (int, float)) and age <= MAX_DATA_AGE_SECONDS

    @property
    def tiles(self) -> dict[str, dict[str, Any]]:
        """The InSight's tiles from the bridge (firmware 0.7.4+), by identity.

        The InSight decides which tiles exist, and they can change. A tile is
        identified by its key when it has one (for example "insight::SCD30_CO2"),
        otherwise by its label, so it stays the same sensor wherever it sits in
        the list.
        """
        found: dict[str, dict[str, Any]] = {}
        tiles = (self.data or {}).get("tiles")
        if not isinstance(tiles, list):
            return found
        for tile in tiles:
            if not isinstance(tile, dict):
                continue
            identity = tile_identity(tile)
            if identity and identity not in found:
                found[identity] = tile
        return found

    @property
    def tiles_fresh(self) -> bool:
        """True while the bridge's last tile list is recent enough to show."""
        age = (self.data or {}).get("tilesAgeSeconds")
        return isinstance(age, (int, float)) and age <= MAX_DATA_AGE_SECONDS


def tile_identity(tile: dict[str, Any]) -> str | None:
    """A stable name for a tile: its key if it has one, else its label."""
    for field in ("key", "label"):
        text = tile.get(field)
        if isinstance(text, str) and text.strip():
            return slugify(text.strip()) or None
    return None
