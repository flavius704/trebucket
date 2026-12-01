"""Sensors: the game being played, what is starting and how far it is, the
play time of each profile, and the gamepads' batteries."""

from __future__ import annotations

from datetime import datetime
from typing import Any

from homeassistant.components.sensor import SensorDeviceClass, SensorEntity, SensorStateClass
from homeassistant.const import PERCENTAGE, EntityCategory, UnitOfTime
from homeassistant.core import HomeAssistant, callback
from homeassistant.helpers.entity_platform import AddEntitiesCallback
from homeassistant.util import dt as dt_util

from . import TrebucketConfigEntry
from .entity import FrontEntity, TrebucketEntity


async def async_setup_entry(hass: HomeAssistant, entry: TrebucketConfigEntry, add: AddEntitiesCallback) -> None:
    coordinator = entry.runtime_data
    add([GameSensor(coordinator), GamesRunningSensor(coordinator), StartingSensor(coordinator)])

    # Profiles and gamepads come and go: an entity for each one seen.
    known: set[str] = set()

    @callback
    def add_new() -> None:
        data = coordinator.data
        if data is None:
            return
        new: list[SensorEntity] = []
        names = {p["id"]: p.get("name") or p["id"] for p in data.profiles()}
        for profile in data.stats:
            if f"stats-{profile}" not in known:
                known.add(f"stats-{profile}")
                new.append(PlayTimeSensor(coordinator, profile, names.get(profile)))
        for pad in (data.frontend or {}).get("gamepads", []):
            if f"pad-{pad['id']}" not in known:
                known.add(f"pad-{pad['id']}")
                new.append(GamepadBatterySensor(coordinator, pad["id"], pad.get("name") or pad["id"]))
        if new:
            add(new)

    add_new()
    entry.async_on_unload(coordinator.async_add_listener(add_new))


class GameSensor(TrebucketEntity, SensorEntity):
    """The title of the game in front, or nothing."""

    _attr_translation_key = "game"

    def __init__(self, coordinator) -> None:
        super().__init__(coordinator, "game")

    @property
    def native_value(self) -> str | None:
        s = self.coordinator.data.session
        return s.get("title") if s else None

    @property
    def extra_state_attributes(self) -> dict[str, Any]:
        s = self.coordinator.data.session or {}
        return {
            "game_id": s.get("game"),
            "version": s.get("version"),
            "profile": s.get("profile"),
            "started": s.get("started"),
            "paused": s.get("paused"),
            "discs": s.get("discs"),
        }


class GamesRunningSensor(TrebucketEntity, SensorEntity):
    _attr_translation_key = "games_running"
    _attr_state_class = SensorStateClass.MEASUREMENT

    def __init__(self, coordinator) -> None:
        super().__init__(coordinator, "games_running")

    @property
    def native_value(self) -> int:
        return len(self.coordinator.data.sessions)

    @property
    def extra_state_attributes(self) -> dict[str, Any]:
        return {
            "games": [
                {k: s.get(k) for k in ("game", "title", "version", "profile", "started", "paused")}
                for s in self.coordinator.data.sessions
            ]
        }


class StartingSensor(FrontEntity, SensorEntity):
    """How far a launch is: a remote game being fetched, a build, the start."""

    _attr_translation_key = "starting"
    _attr_native_unit_of_measurement = PERCENTAGE

    def __init__(self, coordinator) -> None:
        super().__init__(coordinator, "starting")

    @property
    def native_value(self) -> int | None:
        st = self.coordinator.data.starting
        if not st:
            return None
        p = st.get("progress")
        return round(p * 100) if isinstance(p, (int, float)) and 0 <= p <= 1 else None

    @property
    def extra_state_attributes(self) -> dict[str, Any]:
        st = self.coordinator.data.starting or {}
        return {"title": st.get("title"), "status": st.get("status"), "folder": st.get("folder")}


class PlayTimeSensor(TrebucketEntity, SensorEntity):
    """A profile's play time over the whole library (the machine's, without
    profiles)."""

    _attr_translation_key = "play_time"
    _attr_device_class = SensorDeviceClass.DURATION
    _attr_native_unit_of_measurement = UnitOfTime.SECONDS
    _attr_suggested_unit_of_measurement = UnitOfTime.HOURS
    _attr_state_class = SensorStateClass.TOTAL_INCREASING

    def __init__(self, coordinator, profile: str, name: str | None) -> None:
        super().__init__(coordinator, f"play_time-{profile or 'machine'}")
        self._profile = profile
        self._attr_translation_placeholders = {"profile": name or profile or "all"}

    @property
    def _stats(self) -> dict[str, Any]:
        return self.coordinator.data.stats.get(self._profile, {})

    @property
    def available(self) -> bool:
        return super().available and self._profile in self.coordinator.data.stats

    @property
    def native_value(self) -> float | None:
        return self._stats.get("playSeconds")

    @property
    def extra_state_attributes(self) -> dict[str, Any]:
        st = self._stats
        last = st.get("lastPlayed") or {}
        when = dt_util.parse_datetime(last["lastPlayed"]) if last.get("lastPlayed") else None
        return {
            "profile": self._profile or None,
            "games_played": st.get("gamesPlayed"),
            "last_game": last.get("title"),
            "last_played": when.isoformat() if isinstance(when, datetime) else None,
            "top_games": [
                {"title": g.get("title"), "hours": round(g.get("playSeconds", 0) / 3600, 1)}
                for g in st.get("games", [])[:10]
            ],
        }


class GamepadBatterySensor(FrontEntity, SensorEntity):
    _attr_device_class = SensorDeviceClass.BATTERY
    _attr_native_unit_of_measurement = PERCENTAGE
    _attr_state_class = SensorStateClass.MEASUREMENT
    _attr_entity_category = EntityCategory.DIAGNOSTIC
    _attr_translation_key = "gamepad_battery"

    def __init__(self, coordinator, pad_id: str, name: str) -> None:
        super().__init__(coordinator, f"pad-{pad_id}")
        self._pad = pad_id
        self._attr_translation_placeholders = {"pad": name}

    def _find(self) -> dict[str, Any] | None:
        for pad in (self.coordinator.data.frontend or {}).get("gamepads", []):
            if pad.get("id") == self._pad:
                return pad
        return None

    @property
    def available(self) -> bool:
        return super().available and self._find() is not None

    @property
    def native_value(self) -> int | None:
        pad = self._find()
        return pad["level"] if pad and pad.get("level", -1) >= 0 else None

    @property
    def extra_state_attributes(self) -> dict[str, Any]:
        pad = self._find() or {}
        return {"status": pad.get("status")}
