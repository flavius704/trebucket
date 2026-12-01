"""Buttons: suspend, reboot and power off the machine (refused while a game
runs), stop the game, and the next disc."""

from __future__ import annotations

from homeassistant.components.button import ButtonDeviceClass, ButtonEntity
from homeassistant.const import EntityCategory
from homeassistant.core import HomeAssistant
from homeassistant.helpers.entity_platform import AddEntitiesCallback

from . import TrebucketConfigEntry
from .const import POWER_ACTIONS
from .entity import FrontEntity


async def async_setup_entry(hass: HomeAssistant, entry: TrebucketConfigEntry, add: AddEntitiesCallback) -> None:
    coordinator = entry.runtime_data
    add([PowerButton(coordinator, a) for a in POWER_ACTIONS] + [StopButton(coordinator), NextDiscButton(coordinator)])


class PowerButton(FrontEntity, ButtonEntity):
    _attr_entity_category = EntityCategory.CONFIG

    def __init__(self, coordinator, action: str) -> None:
        super().__init__(coordinator, f"power-{action}")
        self._action = action
        self._attr_translation_key = action
        if action == "reboot":
            self._attr_device_class = ButtonDeviceClass.RESTART

    @property
    def available(self) -> bool:
        front = self.coordinator.data.frontend or {}
        return super().available and bool(front.get("power", {}).get(self._action))

    async def async_press(self) -> None:
        await self.coordinator.command("power", action=self._action)


class StopButton(FrontEntity, ButtonEntity):
    _attr_translation_key = "stop"

    def __init__(self, coordinator) -> None:
        super().__init__(coordinator, "stop")

    @property
    def available(self) -> bool:
        return super().available and bool(self.coordinator.data.sessions)

    async def async_press(self) -> None:
        await self.coordinator.command("stop")


class NextDiscButton(FrontEntity, ButtonEntity):
    _attr_translation_key = "next_disc"

    def __init__(self, coordinator) -> None:
        super().__init__(coordinator, "next_disc")

    @property
    def available(self) -> bool:
        s = self.coordinator.data.session
        return super().available and bool(s and s.get("discs"))

    async def async_press(self) -> None:
        await self.coordinator.command("disc", target="next")
