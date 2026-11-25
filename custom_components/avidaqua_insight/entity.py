"""Shared entity base: one Home Assistant device per bridge."""

from __future__ import annotations

from homeassistant.helpers.device_registry import DeviceInfo
from homeassistant.helpers.update_coordinator import CoordinatorEntity

from .api import bridge_url
from .const import DOMAIN
from .coordinator import InSightBridgeCoordinator, InSightConfigEntry


class InSightBridgeEntity(CoordinatorEntity[InSightBridgeCoordinator]):
    _attr_has_entity_name = True

    def __init__(
        self, coordinator: InSightBridgeCoordinator, entry: InSightConfigEntry, key: str
    ) -> None:
        super().__init__(coordinator)
        self._attr_unique_id = f"{entry.unique_id}_{key}"
        self._attr_device_info = DeviceInfo(
            identifiers={(DOMAIN, entry.unique_id)},
            name=entry.title,
            manufacturer="TelegrahamTested",
            model="InSight Pro Bridge",
            configuration_url=bridge_url(coordinator.host, coordinator.port, "/"),
        )
