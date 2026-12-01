"""The machine as a media player: the game in front, its cover, the library as
sources (select one to launch it), stop, pause and the sound."""

from __future__ import annotations

from typing import Any

from homeassistant.components.media_player import (
    BrowseMedia,
    MediaClass,
    MediaPlayerEntity,
    MediaPlayerEntityFeature,
    MediaPlayerState,
    MediaType,
)
from homeassistant.core import HomeAssistant
from homeassistant.exceptions import HomeAssistantError
from homeassistant.helpers.entity_platform import AddEntitiesCallback

from . import TrebucketConfigEntry
from .entity import TrebucketEntity

GAME = "game"


async def async_setup_entry(hass: HomeAssistant, entry: TrebucketConfigEntry, add: AddEntitiesCallback) -> None:
    add([TrebucketPlayer(entry.runtime_data)])


class TrebucketPlayer(TrebucketEntity, MediaPlayerEntity):
    _attr_name = None
    _attr_media_content_type = GAME
    _attr_media_image_remotely_accessible = False

    def __init__(self, coordinator) -> None:
        super().__init__(coordinator, "player")

    # ---- what it shows

    @property
    def _front(self) -> dict[str, Any] | None:
        return self.coordinator.data.frontend

    @property
    def supported_features(self) -> MediaPlayerEntityFeature:
        if self._front is None:
            return MediaPlayerEntityFeature(0)
        f = (
            MediaPlayerEntityFeature.SELECT_SOURCE
            | MediaPlayerEntityFeature.PLAY_MEDIA
            | MediaPlayerEntityFeature.BROWSE_MEDIA
            | MediaPlayerEntityFeature.STOP
        )
        s = self.coordinator.data.session
        if s and s.get("canPause"):
            f |= MediaPlayerEntityFeature.PAUSE | MediaPlayerEntityFeature.PLAY
        if self._front.get("volume", {}).get("available"):
            f |= (
                MediaPlayerEntityFeature.VOLUME_SET
                | MediaPlayerEntityFeature.VOLUME_STEP
                | MediaPlayerEntityFeature.VOLUME_MUTE
            )
        if any(self._front.get("power", {}).values()):
            f |= MediaPlayerEntityFeature.TURN_OFF
        return f

    @property
    def state(self) -> MediaPlayerState:
        data = self.coordinator.data
        s = data.session
        if s:
            return MediaPlayerState.PAUSED if s.get("paused") else MediaPlayerState.PLAYING
        if data.starting:
            return MediaPlayerState.BUFFERING
        if self._front is None:
            return MediaPlayerState.OFF
        return MediaPlayerState.IDLE

    def _current(self) -> dict[str, Any] | None:
        data = self.coordinator.data
        if data.session:
            return data.session
        return data.starting

    def _game_id(self) -> str | None:
        cur = self._current()
        if not cur:
            return None
        if cur.get("game"):
            return cur["game"]
        folder = cur.get("folder") or cur.get("gameFolder")
        for g in self.coordinator.data.library:
            if g.get("folder") == folder:
                return g.get("id")
        return None

    @property
    def media_content_id(self) -> str | None:
        return self._game_id()

    @property
    def media_title(self) -> str | None:
        cur = self._current()
        return cur.get("title") if cur else None

    @property
    def app_name(self) -> str | None:
        s = self.coordinator.data.session
        return s.get("version") if s else None

    @property
    def media_image_hash(self) -> str | None:
        return self._game_id()

    async def async_get_media_image(self) -> tuple[bytes | None, str | None]:
        game = self._game_id()
        if not game:
            return None, None
        got = await self.coordinator.client.cover(game)
        return got if got else (None, None)

    async def async_get_browse_image(
        self, media_content_type: str, media_content_id: str, media_image_id: str | None = None
    ) -> tuple[bytes | None, str | None]:
        got = await self.coordinator.client.cover(media_content_id)
        return got if got else (None, None)

    def _games(self) -> list[dict[str, Any]]:
        games = [g for g in self.coordinator.data.library if not g.get("missing")]
        return sorted(games, key=lambda g: (g.get("title") or g.get("id") or "").casefold())

    @property
    def source_list(self) -> list[str] | None:
        return [g.get("title") or g["id"] for g in self._games()] if self._front else None

    @property
    def source(self) -> str | None:
        return self.media_title

    @property
    def volume_level(self) -> float | None:
        v = (self._front or {}).get("volume", {})
        return v.get("level", 0) / 100 if v.get("available") else None

    @property
    def is_volume_muted(self) -> bool | None:
        v = (self._front or {}).get("volume", {})
        return v.get("muted") if v.get("available") else None

    @property
    def extra_state_attributes(self) -> dict[str, Any]:
        data = self.coordinator.data
        front = self._front or {}
        attrs: dict[str, Any] = {
            "frontend": front.get("front"),
            "profile": front.get("profile"),
            "in_front": front.get("inFront"),
            "games_running": len(data.sessions),
        }
        if data.starting:
            attrs["status"] = data.starting.get("status")
            attrs["progress"] = data.starting.get("progress")
        if data.session:
            attrs["started"] = data.session.get("started")
            attrs["player_profile"] = data.session.get("profile")
        return attrs

    # ---- what it does

    def _find(self, wanted: str) -> dict[str, Any]:
        for g in self._games():
            if wanted in (g.get("id"), g.get("title"), g.get("folder")):
                return g
        raise HomeAssistantError(f"trebucket has no game '{wanted}'")

    async def async_select_source(self, source: str) -> None:
        await self.coordinator.command("launch", game=self._find(source)["id"])

    async def async_play_media(self, media_type: str, media_id: str, **kwargs: Any) -> None:
        await self.coordinator.command("launch", game=self._find(media_id)["id"])

    async def async_media_stop(self) -> None:
        await self.coordinator.command("stop")

    async def async_media_pause(self) -> None:
        await self.coordinator.command("pause", paused=True)

    async def async_media_play(self) -> None:
        await self.coordinator.command("pause", paused=False)

    async def async_set_volume_level(self, volume: float) -> None:
        await self.coordinator.command("volume", level=round(volume * 100))

    async def async_volume_up(self) -> None:
        await self.coordinator.command("volume", step="up")

    async def async_volume_down(self) -> None:
        await self.coordinator.command("volume", step="down")

    async def async_mute_volume(self, mute: bool) -> None:
        await self.coordinator.command("volume", muted=mute)

    async def async_turn_off(self) -> None:
        power = (self._front or {}).get("power", {})
        action = "poweroff" if power.get("poweroff") else "suspend"
        await self.coordinator.command("power", action=action)

    async def async_browse_media(
        self, media_content_type: str | None = None, media_content_id: str | None = None
    ) -> BrowseMedia:
        children = [
            BrowseMedia(
                media_class=MediaClass.GAME,
                media_content_id=g["id"],
                media_content_type=GAME,
                title=g.get("title") or g["id"],
                can_play=True,
                can_expand=False,
                thumbnail=self.get_browse_image_url(GAME, g["id"]),
            )
            for g in self._games()
        ]
        return BrowseMedia(
            media_class=MediaClass.DIRECTORY,
            media_content_id="library",
            media_content_type=MediaType.APPS,
            title="trebucket",
            can_play=False,
            can_expand=True,
            children=children,
            children_media_class=MediaClass.GAME,
        )
