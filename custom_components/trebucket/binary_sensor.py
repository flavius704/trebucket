"""Whether a front end (the kiosk or the window) is open on that machine."""

from __future__ import annotations

from homeassistant.components.binary_sensor import BinarySensorDeviceClass, BinarySensorEntity
from homeassistant.core import HomeAssistant
from homeassistant.helpers.entity_platform import AddEntitiesCallback

from . import TrebucketConfigEntry
from .entity import TrebucketEntity


async def async_setup_entry(hass: HomeAssistant, entry: TrebucketConfigEntry, add: AddEntitiesCallback) -> None:
    coordinator = entry.runtime_data
    add([FrontendSensor(coordinator), PlayingSensor(coordinator)])


class FrontendSensor(TrebucketEntity, BinarySensorEntity):
    _attr_translation_key = "frontend"
    _attr_device_class = BinarySensorDeviceClass.CONNECTIVITY

    def __init__(self, coordinator) -> None:
        super().__init__(coordinator, "frontend")

    @property
    def is_on(self) -> bool:
        return self.coordinator.data.frontend is not None

    @property
    def extra_state_attributes(self) -> dict:
        front = self.coordinator.data.frontend or {}
        return {"kind": front.get("front"), "in_front": front.get("inFront")}


class PlayingSensor(TrebucketEntity, BinarySensorEntity):
    _attr_translation_key = "playing"
    _attr_device_class = BinarySensorDeviceClass.RUNNING

    def __init__(self, coordinator) -> None:
        super().__init__(coordinator, "playing")

    @property
    def is_on(self) -> bool:
        return bool(self.coordinator.data.sessions)
