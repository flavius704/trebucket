"""Selects: who plays (the front end's profile) and the sound output."""

from __future__ import annotations

from homeassistant.components.select import SelectEntity
from homeassistant.core import HomeAssistant
from homeassistant.helpers.entity_platform import AddEntitiesCallback

from . import TrebucketConfigEntry
from .entity import FrontEntity


async def async_setup_entry(hass: HomeAssistant, entry: TrebucketConfigEntry, add: AddEntitiesCallback) -> None:
    coordinator = entry.runtime_data
    add([ProfileSelect(coordinator), OutputSelect(coordinator)])


class ProfileSelect(FrontEntity, SelectEntity):
    _attr_translation_key = "profile"

    def __init__(self, coordinator) -> None:
        super().__init__(coordinator, "profile")

    @property
    def available(self) -> bool:
        return super().available and bool(self.coordinator.data.profiles())

    @property
    def options(self) -> list[str]:
        return [p.get("name") or p["id"] for p in self.coordinator.data.profiles()]

    @property
    def current_option(self) -> str | None:
        front = self.coordinator.data.frontend or {}
        return front.get("profileName") or front.get("profile") or None

    async def async_select_option(self, option: str) -> None:
        for p in self.coordinator.data.profiles():
            if option in (p.get("name"), p["id"]):
                await self.coordinator.command("profile", profile=p["id"])
                return


class OutputSelect(FrontEntity, SelectEntity):
    _attr_translation_key = "output"

    def __init__(self, coordinator) -> None:
        super().__init__(coordinator, "output")

    @property
    def _outputs(self) -> dict:
        return (self.coordinator.data.frontend or {}).get("outputs", {})

    @property
    def available(self) -> bool:
        return super().available and bool(self._outputs.get("list"))

    @property
    def options(self) -> list[str]:
        return [o.get("label") or o["name"] for o in self._outputs.get("list", [])]

    @property
    def current_option(self) -> str | None:
        current = self._outputs.get("current")
        for o in self._outputs.get("list", []):
            if o["name"] == current:
                return o.get("label") or o["name"]
        return None

    async def async_select_option(self, option: str) -> None:
        for o in self._outputs.get("list", []):
            if option in (o.get("label"), o["name"]):
                await self.coordinator.command("output", name=o["name"])
                return
