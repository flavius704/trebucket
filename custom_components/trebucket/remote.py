"""The machine as a remote: buttons go to whatever is in front, the kiosk's
menus or the game (send_command with up, down, left, right, enter, back, menu,
view, home, prev, next, x, y)."""

from __future__ import annotations

import asyncio
from collections.abc import Iterable
from typing import Any

from homeassistant.components.remote import (
    ATTR_DELAY_SECS,
    ATTR_NUM_REPEATS,
    DEFAULT_DELAY_SECS,
    RemoteEntity,
)
from homeassistant.core import HomeAssistant
from homeassistant.exceptions import HomeAssistantError
from homeassistant.helpers.entity_platform import AddEntitiesCallback

from . import TrebucketConfigEntry
from .entity import FrontEntity


async def async_setup_entry(hass: HomeAssistant, entry: TrebucketConfigEntry, add: AddEntitiesCallback) -> None:
    add([TrebucketRemote(entry.runtime_data)])


class TrebucketRemote(FrontEntity, RemoteEntity):
    _attr_translation_key = "remote"

    def __init__(self, coordinator) -> None:
        super().__init__(coordinator, "remote")

    @property
    def is_on(self) -> bool:
        return self.coordinator.data.frontend is not None

    @property
    def extra_state_attributes(self) -> dict[str, Any]:
        front = self.coordinator.data.frontend or {}
        return {"keys": front.get("keys", []), "in_front": front.get("inFront")}

    async def async_send_command(self, command: Iterable[str], **kwargs: Any) -> None:
        keys = (self.coordinator.data.frontend or {}).get("keys", [])
        for key in command:
            if keys and key not in keys:
                raise HomeAssistantError(f"trebucket has no button '{key}' (it has: {', '.join(keys)})")
        repeats = kwargs.get(ATTR_NUM_REPEATS, 1)
        delay = kwargs.get(ATTR_DELAY_SECS, DEFAULT_DELAY_SECS)
        for i in range(repeats):
            for j, key in enumerate(command):
                if i or j:
                    await asyncio.sleep(delay)
                await self.coordinator.command("key", key=key)
