"""The trebucket integration: a trebucket machine (`trebucket serve`) in Home
Assistant. It shows the library, the games running and the play time; with a
front end open on that machine (the kiosk or the window) it also launches,
stops and pauses games, presses buttons and sets the sound and the power."""

from __future__ import annotations

from homeassistant.config_entries import ConfigEntry
from homeassistant.const import CONF_API_KEY, CONF_HOST, CONF_PORT, Platform
from homeassistant.core import HomeAssistant
from homeassistant.helpers.aiohttp_client import async_get_clientsession

from .api import TrebucketClient
from .coordinator import TrebucketCoordinator
from .services import async_setup_services

PLATFORMS = [
    Platform.BINARY_SENSOR,
    Platform.BUTTON,
    Platform.MEDIA_PLAYER,
    Platform.REMOTE,
    Platform.SELECT,
    Platform.SENSOR,
]

type TrebucketConfigEntry = ConfigEntry[TrebucketCoordinator]


async def async_setup_entry(hass: HomeAssistant, entry: TrebucketConfigEntry) -> bool:
    client = TrebucketClient(
        async_get_clientsession(hass), entry.data[CONF_HOST], entry.data[CONF_PORT], entry.data[CONF_API_KEY]
    )
    coordinator = TrebucketCoordinator(hass, entry, client)
    await coordinator.async_config_entry_first_refresh()
    entry.runtime_data = coordinator
    coordinator.start_events()
    await hass.config_entries.async_forward_entry_setups(entry, PLATFORMS)
    async_setup_services(hass)
    return True


async def async_unload_entry(hass: HomeAssistant, entry: TrebucketConfigEntry) -> bool:
    return await hass.config_entries.async_unload_platforms(entry, PLATFORMS)
