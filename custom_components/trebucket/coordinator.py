"""Keeps the state of one trebucket server: a long poll for its events, and a
slow poll of the state, the library and the play time as a fallback."""

from __future__ import annotations

import asyncio
from dataclasses import dataclass, field
from datetime import timedelta
import logging
import time
from typing import Any

from homeassistant.config_entries import ConfigEntry
from homeassistant.core import HomeAssistant
from homeassistant.exceptions import ConfigEntryAuthFailed, HomeAssistantError
from homeassistant.helpers.update_coordinator import DataUpdateCoordinator, UpdateFailed

from .api import TrebucketAuthError, TrebucketClient, TrebucketError
from .const import DOMAIN, EVENTS_WAIT, LIBRARY_INTERVAL, STATE_INTERVAL, STATS_INTERVAL

_LOGGER = logging.getLogger(__name__)


@dataclass
class TrebucketData:
    """What is known of the server."""

    state: dict[str, Any] = field(default_factory=dict)  # GET /control/state
    library: list[dict[str, Any]] = field(default_factory=list)
    stats: dict[str, dict[str, Any]] = field(default_factory=dict)  # profile id ("" = none) -> stats

    @property
    def frontend(self) -> dict[str, Any] | None:
        return self.state.get("frontend") or None

    @property
    def sessions(self) -> list[dict[str, Any]]:
        """The games running: the front end's view, else serve's."""
        front = self.frontend
        if front is not None:
            return front.get("sessions", [])
        return self.state.get("sessions", [])

    @property
    def session(self) -> dict[str, Any] | None:
        """The game in front (the last one started)."""
        return self.sessions[-1] if self.sessions else None

    @property
    def starting(self) -> dict[str, Any] | None:
        front = self.frontend
        return front.get("starting") if front else None

    def game(self, game_id: str | None) -> dict[str, Any] | None:
        for g in self.library:
            if g.get("id") == game_id:
                return g
        return None

    def profiles(self) -> list[dict[str, Any]]:
        front = self.frontend
        return front.get("profiles", []) if front else []


class TrebucketCoordinator(DataUpdateCoordinator[TrebucketData]):
    """One server."""

    config_entry: ConfigEntry

    def __init__(self, hass: HomeAssistant, entry: ConfigEntry, client: TrebucketClient) -> None:
        super().__init__(
            hass,
            _LOGGER,
            config_entry=entry,
            name=DOMAIN,
            update_interval=timedelta(seconds=STATE_INTERVAL),
        )
        self.client = client
        self._library_at = 0.0
        self._stats_at = 0.0
        self._seq: int | None = None
        self._task: asyncio.Task | None = None

    async def _async_update_data(self) -> TrebucketData:
        data = TrebucketData(**vars(self.data)) if self.data else TrebucketData()
        try:
            data.state = await self.client.state()
            now = time.monotonic()
            if not data.library or now - self._library_at > LIBRARY_INTERVAL:
                data.library = await self.client.library()
                self._library_at = now
            if now - self._stats_at > STATS_INTERVAL:
                data.stats = await self._fetch_stats(data)
                self._stats_at = now
        except TrebucketAuthError as err:
            raise ConfigEntryAuthFailed(str(err)) from err
        except TrebucketError as err:
            raise UpdateFailed(str(err)) from err
        return data

    async def _fetch_stats(self, data: TrebucketData) -> dict[str, dict[str, Any]]:
        stats: dict[str, dict[str, Any]] = {}
        profiles = [p["id"] for p in data.profiles()] or [""]
        for p in profiles:
            try:
                stats[p] = await self.client.stats(p or None)
            except TrebucketError as err:
                _LOGGER.debug("no play time for %s: %s", p or "this machine", err)
        return stats

    async def refresh_library(self) -> None:
        self._library_at = 0
        await self.async_request_refresh()

    def start_events(self) -> None:
        self._task = self.config_entry.async_create_background_task(
            self.hass, self._events_loop(), f"{DOMAIN} events"
        )

    async def _events_loop(self) -> None:
        delay = 1
        while True:
            try:
                answer = await self.client.events(self._seq, EVENTS_WAIT)
                delay = 1
            except TrebucketError as err:
                _LOGGER.debug("events: %s; again in %s s", err, delay)
                self._seq = None
                await asyncio.sleep(delay)
                delay = min(delay * 2, 30)
                continue
            await self.handle_events(answer)

    async def handle_events(self, answer: dict[str, Any]) -> None:
        """One answer of GET /control/events."""
        self._seq = answer.get("seq", self._seq)
        if self.data is None:
            return
        changed = False
        refresh = False
        if answer.get("reset"):
            self.data.state = answer.get("state", self.data.state)
            changed = True
        for item in answer.get("events", []):
            ev = item.get("event", {})
            kind = ev.get("event")
            if kind == "state":
                self.data.state["frontend"] = ev.get("state")
                changed = True
            elif kind == "front":
                self.data.state["frontend"] = None
                changed = True
            elif kind == "sessions":
                refresh = True
            elif kind == "ended":
                self._stats_at = 0
                refresh = True
                self.hass.bus.async_fire(
                    f"{DOMAIN}_game_ended", {"folder": ev.get("folder"), "report": ev.get("report", {})}
                )
            elif kind == "disc":
                self.hass.bus.async_fire(
                    f"{DOMAIN}_disc", {"folder": ev.get("folder"), "ok": ev.get("ok"), "message": ev.get("message")}
                )
        if refresh:
            await self.async_request_refresh()
        elif changed:
            self.async_set_updated_data(self.data)

    async def command(self, cmd: str, **body: Any) -> dict[str, Any]:
        """A request to the front end; its refusal as a HomeAssistantError."""
        try:
            return await self.client.command(cmd, **body)
        except TrebucketError as err:
            raise HomeAssistantError(f"trebucket: {err}") from err
