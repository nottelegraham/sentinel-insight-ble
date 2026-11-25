"""Whether the bridge currently holds a Bluetooth connection to the InSight Pro."""

from __future__ import annotations

from homeassistant.components.binary_sensor import (
    BinarySensorDeviceClass,
    BinarySensorEntity,
)
from homeassistant.const import EntityCategory
from homeassistant.core import HomeAssistant
from homeassistant.helpers.entity_platform import AddEntitiesCallback

from .coordinator import InSightBridgeCoordinator, InSightConfigEntry
from .entity import InSightBridgeEntity


async def async_setup_entry(
    hass: HomeAssistant,
    entry: InSightConfigEntry,
    async_add_entities: AddEntitiesCallback,
) -> None:
    async_add_entities([InSightConnectionSensor(entry.runtime_data, entry)])


class InSightConnectionSensor(InSightBridgeEntity, BinarySensorEntity):
    _attr_translation_key = "insight_connection"
    _attr_device_class = BinarySensorDeviceClass.CONNECTIVITY
    _attr_entity_category = EntityCategory.DIAGNOSTIC

    def __init__(
        self, coordinator: InSightBridgeCoordinator, entry: InSightConfigEntry
    ) -> None:
        super().__init__(coordinator, entry, "insight_connection")

    @property
    def is_on(self) -> bool:
        return bool((self.coordinator.data or {}).get("insightConnected"))
