"""InSight Pro readings, served by the bridge."""

from __future__ import annotations

import re
from dataclasses import dataclass

from homeassistant.components.sensor import (
    SensorDeviceClass,
    SensorEntity,
    SensorEntityDescription,
    SensorStateClass,
)
from homeassistant.const import (
    CONCENTRATION_PARTS_PER_BILLION,
    CONCENTRATION_PARTS_PER_MILLION,
    PERCENTAGE,
    SIGNAL_STRENGTH_DECIBELS_MILLIWATT,
    EntityCategory,
    UnitOfTemperature,
)
from homeassistant.core import HomeAssistant, callback
from homeassistant.helpers.entity_platform import AddEntitiesCallback

from .coordinator import InSightBridgeCoordinator, InSightConfigEntry
from .entity import InSightBridgeEntity


@dataclass(frozen=True, kw_only=True)
class InSightSensorDescription(SensorEntityDescription):
    json_key: str
    insight_reading: bool = True  # False for bridge diagnostics


SENSORS: tuple[InSightSensorDescription, ...] = (
    InSightSensorDescription(
        key="co2",
        json_key="co2",
        translation_key="co2",
        device_class=SensorDeviceClass.CO2,
        native_unit_of_measurement=CONCENTRATION_PARTS_PER_MILLION,
        state_class=SensorStateClass.MEASUREMENT,
        suggested_display_precision=0,
    ),
    InSightSensorDescription(
        key="room_temperature",
        json_key="roomTempF",
        translation_key="room_temperature",
        device_class=SensorDeviceClass.TEMPERATURE,
        native_unit_of_measurement=UnitOfTemperature.FAHRENHEIT,
        state_class=SensorStateClass.MEASUREMENT,
        suggested_display_precision=1,
    ),
    InSightSensorDescription(
        key="humidity",
        json_key="humidity",
        device_class=SensorDeviceClass.HUMIDITY,
        native_unit_of_measurement=PERCENTAGE,
        state_class=SensorStateClass.MEASUREMENT,
        suggested_display_precision=1,
    ),
    InSightSensorDescription(
        key="tvoc",
        json_key="voc",
        translation_key="voc",
        device_class=SensorDeviceClass.VOLATILE_ORGANIC_COMPOUNDS_PARTS,
        native_unit_of_measurement=CONCENTRATION_PARTS_PER_BILLION,
        state_class=SensorStateClass.MEASUREMENT,
        suggested_display_precision=0,
    ),
    InSightSensorDescription(
        key="wifi_rssi",
        json_key="wifiRSSI",
        translation_key="wifi_signal",
        device_class=SensorDeviceClass.SIGNAL_STRENGTH,
        native_unit_of_measurement=SIGNAL_STRENGTH_DECIBELS_MILLIWATT,
        state_class=SensorStateClass.MEASUREMENT,
        entity_category=EntityCategory.DIAGNOSTIC,
        insight_reading=False,
    ),
)


# Tiles that already have a sensor above. They are not added a second time.
KNOWN_TILE_KEYS = frozenset(
    {
        "insight::SCD30_CO2",
        "insight::SCD30_TEMP",
        "insight::SCD30_HUM",
        "insight::SGP30_TVOC",
    }
)

# A value such as "783" or "78.6". Anything else is shown as text.
PLAIN_NUMBER = re.compile(r"[+-]?\d+(\.\d+)?")

# What the InSight shows on a tile that has no reading.
NO_READING = frozenset({"", "--", "---"})


async def async_setup_entry(
    hass: HomeAssistant,
    entry: InSightConfigEntry,
    async_add_entities: AddEntitiesCallback,
) -> None:
    coordinator = entry.runtime_data
    async_add_entities(InSightSensor(coordinator, entry, d) for d in SENSORS)

    # One sensor for every other tile the InSight shows. Tiles can appear later
    # (for example when another controller is connected to the InSight), so the
    # list is checked after every poll.
    added: set[str] = set()

    @callback
    def add_new_tiles() -> None:
        new = [
            InSightTileSensor(coordinator, entry, identity)
            for identity, tile in coordinator.tiles.items()
            if identity not in added and tile.get("key") not in KNOWN_TILE_KEYS
        ]
        if new:
            added.update(sensor.identity for sensor in new)
            async_add_entities(new)

    add_new_tiles()
    entry.async_on_unload(coordinator.async_add_listener(add_new_tiles))


class InSightSensor(InSightBridgeEntity, SensorEntity):
    entity_description: InSightSensorDescription

    def __init__(
        self,
        coordinator: InSightBridgeCoordinator,
        entry: InSightConfigEntry,
        description: InSightSensorDescription,
    ) -> None:
        super().__init__(coordinator, entry, description.key)
        self.entity_description = description

    @property
    def native_value(self) -> float | None:
        return (self.coordinator.data or {}).get(self.entity_description.json_key)

    @property
    def available(self) -> bool:
        if not super().available or self.native_value is None:
            return False
        if self.entity_description.insight_reading:
            return self.coordinator.readings_fresh
        return True


class InSightTileSensor(InSightBridgeEntity, SensorEntity):
    """One tile from the InSight's display list, passed on as the InSight sends it."""

    def __init__(
        self,
        coordinator: InSightBridgeCoordinator,
        entry: InSightConfigEntry,
        identity: str,
    ) -> None:
        super().__init__(coordinator, entry, f"tile_{identity}")
        self.identity = identity
        tile = self._tile or {}
        # The label can be blank in the bridge's first answer; the key always names the tile.
        self._attr_name = (tile.get("label") or tile.get("key") or identity).strip()

    @property
    def _tile(self) -> dict | None:
        return self.coordinator.tiles.get(self.identity)

    @property
    def name(self) -> str:
        # Use the InSight's label once the bridge has it.
        label = str((self._tile or {}).get("label") or "").strip()
        if label:
            self._attr_name = label
        return self._attr_name

    @property
    def _number(self) -> int | float | None:
        tile = self._tile
        if tile is None:
            return None
        text = str(tile.get("value", "")).strip()
        if not PLAIN_NUMBER.fullmatch(text):
            return None
        return float(text) if "." in text else int(text)

    @property
    def native_value(self) -> int | float | str | None:
        tile = self._tile
        if tile is None:
            return None
        number = self._number
        if number is not None:
            return number
        text = str(tile.get("value", "")).strip()
        return None if text in NO_READING else text

    @property
    def native_unit_of_measurement(self) -> str | None:
        tile = self._tile
        if tile is None or isinstance(self.native_value, str):
            return None  # Home Assistant does not allow a unit on a text value
        return str(tile.get("unit", "")).strip() or None

    @property
    def device_class(self) -> SensorDeviceClass | None:
        if self.native_unit_of_measurement in (
            UnitOfTemperature.FAHRENHEIT,
            UnitOfTemperature.CELSIUS,
        ):
            return SensorDeviceClass.TEMPERATURE
        return None

    @property
    def state_class(self) -> SensorStateClass | None:
        return (
            None if isinstance(self.native_value, str) else SensorStateClass.MEASUREMENT
        )

    @property
    def extra_state_attributes(self) -> dict[str, str | int] | None:
        tile = self._tile
        if tile is None:
            return None
        return {"key": tile.get("key", ""), "tile": tile.get("index", 0)}

    @property
    def available(self) -> bool:
        return (
            super().available
            and self._tile is not None
            and self.coordinator.tiles_fresh
        )
