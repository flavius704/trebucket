"""The integration against a pretend `trebucket serve` (aioclient_mock)."""

from __future__ import annotations

import json
from unittest.mock import patch

import pytest

from homeassistant import config_entries
from homeassistant.const import CONF_API_KEY, CONF_HOST, CONF_PORT, STATE_OFF, STATE_UNAVAILABLE
from homeassistant.core import HomeAssistant
from homeassistant.data_entry_flow import FlowResultType
from homeassistant.exceptions import HomeAssistantError
from homeassistant.setup import async_setup_component
from pytest_homeassistant_custom_component.common import MockConfigEntry
from pytest_homeassistant_custom_component.test_util.aiohttp import AiohttpClientMocker

from custom_components.trebucket.api import TrebucketError
from custom_components.trebucket.const import DOMAIN

BASE = "http://box:7480/api/v1"
KEY = "tbh_secret"

FRONT = {
    "front": "kiosk",
    "profiles": [{"id": "sam", "name": "Sam"}, {"id": "kim", "name": "Kim"}],
    "profile": "sam",
    "profileName": "Sam",
    "codeExecution": True,
    "volume": {"available": True, "level": 40, "muted": False},
    "outputs": {
        "list": [
            {"name": "hdmi", "label": "TV", "available": True},
            {"name": "jack", "label": "Speakers", "available": True},
        ],
        "current": "hdmi",
    },
    "power": {"suspend": True, "reboot": True, "poweroff": True},
    "sessions": [],
    "starting": None,
    "inFront": "frontend",
    "keys": ["up", "down", "left", "right", "enter", "back"],
    "gamepads": [{"id": "ps-controller-battery-aa", "name": "Wireless Controller", "level": 65, "status": "Discharging"}],
}

LIBRARY = {
    "games": [
        {
            "id": "mm7",
            "title": "Might and Magic VII",
            "folder": "/g/mm7",
            "missing": False,
            "genre": "RPG",
            "platform": "Windows / Linux",
            "favourite": True,
            "lastPlayed": "2026-11-29T19:38:19+02:00",
        },
        {
            "id": "zulu",
            "title": "Zulu",
            "folder": "/g/zulu",
            "missing": False,
            "mirror": True,
            "genre": "Action, RPG",
            "platform": "PlayStation 2",
            "lastPlayed": "2026-11-30T10:00:00+02:00",
        },
        {"id": "alpha", "title": "alpha", "folder": "/g/alpha", "missing": False},
        {"id": "gone", "title": "Gone", "folder": "/g/gone", "missing": True},
    ]
}

STATS = {
    "profile": "sam",
    "playSeconds": 7200,
    "gamesPlayed": 1,
    "lastPlayed": {"id": "mm7", "title": "Might and Magic VII", "playSeconds": 7200, "lastPlayed": "2026-11-29T19:38:19+02:00"},
    "games": [{"id": "mm7", "title": "Might and Magic VII", "playSeconds": 7200, "lastPlayed": "2026-11-29T19:38:19+02:00"}],
}


def serve(aioclient_mock: AiohttpClientMocker, front: dict | None = FRONT) -> None:
    aioclient_mock.clear_requests()
    aioclient_mock.get(f"{BASE}/me", json={"name": "Home Assistant", "via": "ha"})
    aioclient_mock.get(f"{BASE}/status", json={"version": "0.1.1", "control": True})
    aioclient_mock.get(
        f"{BASE}/control/state",
        json={"frontend": front, "sessions": [], "codeExecution": True, "version": "0.1.1", "seq": 0},
    )
    aioclient_mock.get(f"{BASE}/library", json=LIBRARY)
    aioclient_mock.get(f"{BASE}/control/stats", json=STATS)
    for cmd in ("launch", "stop", "pause", "key", "volume", "output", "power", "profile", "disc"):
        aioclient_mock.post(f"{BASE}/control/{cmd}", json={"ok": True})


@pytest.fixture
def no_events():
    with patch("custom_components.trebucket.coordinator.TrebucketCoordinator.start_events"):
        yield


async def setup(hass: HomeAssistant) -> MockConfigEntry:
    entry = MockConfigEntry(
        domain=DOMAIN,
        unique_id="box:7480",
        title="trebucket (box)",
        data={CONF_HOST: "box", CONF_PORT: 7480, CONF_API_KEY: KEY},
    )
    entry.add_to_hass(hass)
    assert await hass.config_entries.async_setup(entry.entry_id)
    await hass.async_block_till_done()
    return entry


def posted(aioclient_mock: AiohttpClientMocker, cmd: str) -> list[dict]:
    return [
        json.loads(data) if isinstance(data, (str, bytes)) else data
        for method, url, data, _ in aioclient_mock.mock_calls
        if method == "POST" and str(url).endswith(f"/control/{cmd}")
    ]


async def test_config_flow(hass: HomeAssistant, aioclient_mock: AiohttpClientMocker) -> None:
    result = await hass.config_entries.flow.async_init(DOMAIN, context={"source": config_entries.SOURCE_USER})
    assert result["type"] is FlowResultType.FORM

    aioclient_mock.get(f"{BASE}/me", status=401, json={"error": {"code": "unauthorized", "message": "no"}})
    result = await hass.config_entries.flow.async_configure(
        result["flow_id"], {CONF_HOST: "box", CONF_PORT: 7480, CONF_API_KEY: "wrong"}
    )
    assert result["errors"] == {"base": "invalid_auth"}

    serve(aioclient_mock)
    with patch("custom_components.trebucket.async_setup_entry", return_value=True):
        result = await hass.config_entries.flow.async_configure(
            result["flow_id"], {CONF_HOST: " box ", CONF_PORT: 7480, CONF_API_KEY: KEY}
        )
    assert result["type"] is FlowResultType.CREATE_ENTRY
    assert result["data"] == {CONF_HOST: "box", CONF_PORT: 7480, CONF_API_KEY: KEY}
    assert aioclient_mock.mock_calls[0][3]["Authorization"] == f"Bearer {KEY}"


async def test_cannot_connect(hass: HomeAssistant, aioclient_mock: AiohttpClientMocker) -> None:
    import aiohttp

    aioclient_mock.get(f"{BASE}/me", exc=aiohttp.ClientConnectionError())
    result = await hass.config_entries.flow.async_init(DOMAIN, context={"source": config_entries.SOURCE_USER})
    result = await hass.config_entries.flow.async_configure(
        result["flow_id"], {CONF_HOST: "box", CONF_PORT: 7480, CONF_API_KEY: KEY}
    )
    assert result["errors"] == {"base": "cannot_connect"}


async def test_entities(hass: HomeAssistant, aioclient_mock: AiohttpClientMocker, no_events) -> None:
    serve(aioclient_mock)
    await setup(hass)

    player = hass.states.get("media_player.trebucket_box")
    assert player.state == "idle"
    # The missing game is left out; the mirror is in.
    assert player.attributes["source_list"] == ["alpha", "Might and Magic VII", "Zulu"]
    assert player.attributes["volume_level"] == 0.4
    assert hass.states.get("binary_sensor.trebucket_box_front_end").state == "on"
    assert hass.states.get("select.trebucket_box_profile").state == "Sam"
    assert hass.states.get("select.trebucket_box_sound_output").state == "TV"
    assert hass.states.get("sensor.trebucket_box_play_time_sam").state == "2.0"
    assert hass.states.get("sensor.trebucket_box_wireless_controller_battery").state == "65"
    assert hass.states.get("remote.trebucket_box_remote").state == "on"
    assert hass.states.get("button.trebucket_box_stop_game").state == STATE_UNAVAILABLE

    await hass.services.async_call(
        "media_player", "select_source", {"entity_id": player.entity_id, "source": "Zulu"}, blocking=True
    )
    assert posted(aioclient_mock, "launch") == [{"game": "zulu"}]

    await hass.services.async_call(
        "media_player", "volume_set", {"entity_id": player.entity_id, "volume_level": 0.55}, blocking=True
    )
    assert posted(aioclient_mock, "volume") == [{"level": 55}]

    await hass.services.async_call(
        "remote", "send_command", {"entity_id": "remote.trebucket_box_remote", "command": ["up", "enter"]}, blocking=True
    )
    assert posted(aioclient_mock, "key") == [{"key": "up"}, {"key": "enter"}]
    with pytest.raises(HomeAssistantError):
        await hass.services.async_call(
            "remote", "send_command", {"entity_id": "remote.trebucket_box_remote", "command": ["warp"]}, blocking=True
        )

    await hass.services.async_call(
        "select", "select_option", {"entity_id": "select.trebucket_box_profile", "option": "Kim"}, blocking=True
    )
    assert posted(aioclient_mock, "profile") == [{"profile": "kim"}]
    await hass.services.async_call(
        "select", "select_option", {"entity_id": "select.trebucket_box_sound_output", "option": "Speakers"}, blocking=True
    )
    assert posted(aioclient_mock, "output") == [{"name": "jack"}]

    await hass.services.async_call(
        DOMAIN, "launch", {"game": "Might and Magic VII", "profile": "Kim", "version": "en-gog"}, blocking=True
    )
    assert posted(aioclient_mock, "launch")[-1] == {"game": "mm7", "profile": "kim", "version": "en-gog"}

    await hass.services.async_call("button", "press", {"entity_id": "button.trebucket_box_suspend"}, blocking=True)
    assert posted(aioclient_mock, "power") == [{"action": "suspend"}]


async def test_refusal(hass: HomeAssistant, aioclient_mock: AiohttpClientMocker, no_events) -> None:
    serve(aioclient_mock)
    await setup(hass)
    aioclient_mock.clear_requests()
    aioclient_mock.post(
        f"{BASE}/control/power",
        status=409,
        json={"error": {"code": "game_running", "message": "a game is running"}},
    )
    with pytest.raises(HomeAssistantError, match="a game is running"):
        await hass.services.async_call("button", "press", {"entity_id": "button.trebucket_box_reboot"}, blocking=True)


async def test_events(hass: HomeAssistant, aioclient_mock: AiohttpClientMocker, no_events) -> None:
    serve(aioclient_mock)
    entry = await setup(hass)
    coordinator = entry.runtime_data
    player = "media_player.trebucket_box"

    # A game starting: buffering with its progress.
    starting = dict(FRONT, starting={"folder": "/g/zulu", "title": "Zulu", "status": "fetching", "progress": 0.25})
    await coordinator.handle_events({"seq": 3, "events": [{"seq": 3, "event": {"event": "state", "state": starting}}]})
    await hass.async_block_till_done()
    assert hass.states.get(player).state == "buffering"
    assert hass.states.get("sensor.trebucket_box_starting").state == "25"

    # Running, paused.
    session = {"game": "zulu", "title": "Zulu", "gameFolder": "/g/zulu", "version": "v1", "canPause": True, "paused": True}
    running = dict(FRONT, sessions=[session])
    await coordinator.handle_events({"seq": 4, "events": [{"seq": 4, "event": {"event": "state", "state": running}}]})
    await hass.async_block_till_done()
    st = hass.states.get(player)
    assert st.state == "paused"
    assert st.attributes["media_title"] == "Zulu"
    assert hass.states.get("sensor.trebucket_box_game").state == "Zulu"
    assert hass.states.get("button.trebucket_box_stop_game").state != STATE_UNAVAILABLE

    # The end comes as an event on the bus.
    ended = []
    hass.bus.async_listen(f"{DOMAIN}_game_ended", ended.append)
    await coordinator.handle_events({"seq": 5, "events": [{"seq": 5, "event": {"event": "ended", "folder": "/g/zulu"}}]})
    await hass.async_block_till_done()
    assert ended and ended[0].data["folder"] == "/g/zulu"

    # The front end closes: only the library and the sensors are left.
    await coordinator.handle_events({"seq": 6, "events": [{"seq": 6, "event": {"event": "front", "front": None}}]})
    await hass.async_block_till_done()
    assert hass.states.get(player).state == STATE_OFF
    assert hass.states.get("remote.trebucket_box_remote").state == STATE_UNAVAILABLE
    assert hass.states.get("select.trebucket_box_profile").state == STATE_UNAVAILABLE
    assert hass.states.get("binary_sensor.trebucket_box_front_end").state == "off"


@pytest.mark.parametrize("answer", [{"text": "<html>proxy</html>"}, {"text": ""}, {"json": []}])
async def test_answer_of_something_else(
    hass: HomeAssistant, aioclient_mock: AiohttpClientMocker, no_events, answer: dict
) -> None:
    """A 200 that is not trebucket's is an error the event loop survives."""
    serve(aioclient_mock)
    entry = await setup(hass)
    aioclient_mock.clear_requests()
    aioclient_mock.get(f"{BASE}/control/events", **answer)
    with pytest.raises(TrebucketError):
        await entry.runtime_data.client.events(None, 1)


async def test_auth_failure_starts_reauth(hass: HomeAssistant, aioclient_mock: AiohttpClientMocker, no_events) -> None:
    aioclient_mock.get(f"{BASE}/control/state", status=401, json={"error": {"code": "unauthorized", "message": "no"}})
    entry = MockConfigEntry(
        domain=DOMAIN, unique_id="box:7480", data={CONF_HOST: "box", CONF_PORT: 7480, CONF_API_KEY: KEY}
    )
    entry.add_to_hass(hass)
    assert not await hass.config_entries.async_setup(entry.entry_id)
    flows = hass.config_entries.flow.async_progress()
    assert any(f["context"]["source"] == config_entries.SOURCE_REAUTH for f in flows)


async def test_zeroconf(hass: HomeAssistant, aioclient_mock: AiohttpClientMocker) -> None:
    from ipaddress import ip_address

    from homeassistant.helpers.service_info.zeroconf import ZeroconfServiceInfo

    info = ZeroconfServiceInfo(
        ip_address=ip_address("192.168.1.20"),
        ip_addresses=[ip_address("192.168.1.20")],
        hostname="box.local.",
        name="trebucket on box._trebucket._tcp.local.",
        port=7480,
        type="_trebucket._tcp.local.",
        properties={"version": "0.1.1", "path": "/api/v1"},
    )
    result = await hass.config_entries.flow.async_init(
        DOMAIN, context={"source": config_entries.SOURCE_ZEROCONF}, data=info
    )
    assert result["type"] is FlowResultType.FORM
    assert result["step_id"] == "zeroconf_confirm"

    base = "http://192.168.1.20:7480/api/v1"
    aioclient_mock.get(f"{base}/me", json={"name": "Home Assistant"})
    aioclient_mock.get(f"{base}/status", json={"control": True})
    with patch("custom_components.trebucket.async_setup_entry", return_value=True):
        result = await hass.config_entries.flow.async_configure(result["flow_id"], {CONF_API_KEY: KEY})
    assert result["type"] is FlowResultType.CREATE_ENTRY
    assert result["title"] == "trebucket on box"
    assert result["data"] == {CONF_HOST: "192.168.1.20", CONF_PORT: 7480, CONF_API_KEY: KEY}

    # Found again: already there.
    result = await hass.config_entries.flow.async_init(
        DOMAIN, context={"source": config_entries.SOURCE_ZEROCONF}, data=info
    )
    assert result["type"] is FlowResultType.ABORT


async def test_browse(hass: HomeAssistant, aioclient_mock: AiohttpClientMocker, hass_ws_client, no_events) -> None:
    serve(aioclient_mock)
    await setup(hass)
    client = await hass_ws_client(hass)
    player = "media_player.trebucket_box"

    async def browse(content_id: str | None = None) -> dict:
        msg = {"type": "media_player/browse_media", "entity_id": player}
        if content_id is not None:
            msg |= {"media_content_type": "directory", "media_content_id": content_id}
        await client.send_json_auto_id(msg)
        answer = await client.receive_json()
        assert answer["success"], answer
        return answer["result"]

    root = await browse()
    assert root["children_media_class"] == "directory"
    assert [c["title"] for c in root["children"]] == [
        "Recently played (2)",
        "Favourites (1)",
        "All games (3)",
        "Genres (2)",
        "Platforms (2)",
    ]
    # A folder shows its first game's cover.
    assert "/browse_media/game/zulu" in root["children"][0]["thumbnail"]

    recent = await browse("recent")
    assert recent["children_media_class"] == "game"
    assert [c["media_content_id"] for c in recent["children"]] == ["zulu", "mm7"]
    assert all(c["can_play"] and "/browse_media/game/" in c["thumbnail"] for c in recent["children"])
    assert [c["title"] for c in (await browse("all"))["children"]] == ["alpha", "Might and Magic VII", "Zulu"]

    genres = await browse("genre")
    assert [c["title"] for c in genres["children"]] == ["Action (1)", "RPG (2)"]
    assert [c["media_content_id"] for c in (await browse("genre/RPG"))["children"]] == ["mm7", "zulu"]
    platforms = await browse("platform")
    assert [c["media_content_id"] for c in platforms["children"]] == ["platform/Linux", "platform/PlayStation 2", "platform/Windows"]

    await client.send_json_auto_id(
        {"type": "media_player/browse_media", "entity_id": player, "media_content_type": "directory", "media_content_id": "nope"}
    )
    assert not (await client.receive_json())["success"]

    # Playing one launches it.
    await hass.services.async_call(
        "media_player", "play_media", {"entity_id": player, "media_content_type": "game", "media_content_id": "zulu"}, blocking=True
    )
    assert posted(aioclient_mock, "launch")[-1] == {"game": "zulu"}


async def test_brand(hass: HomeAssistant, hass_client) -> None:
    """Home Assistant shows the integration's own icon and logo."""
    assert await async_setup_component(hass, "brands", {})
    client = await hass_client()
    for image in ("icon.png", "icon@2x.png", "logo.png", "dark_logo.png", "dark_icon.png"):
        resp = await client.get(f"/api/brands/integration/{DOMAIN}/{image}")
        assert resp.status == 200, image
        assert (await resp.read()).startswith(b"\x89PNG"), image
