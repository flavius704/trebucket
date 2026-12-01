"""trebucket.launch (a game, a version, for a profile) and
trebucket.change_disc."""

from __future__ import annotations

import voluptuous as vol

from homeassistant.const import ATTR_DEVICE_ID
from homeassistant.core import HomeAssistant, ServiceCall, callback
from homeassistant.exceptions import ServiceValidationError
from homeassistant.helpers import config_validation as cv, device_registry as dr

from .const import ATTR_DRIVE, ATTR_GAME, ATTR_PROFILE, ATTR_TARGET, ATTR_VERSION, DOMAIN, SERVICE_DISC, SERVICE_LAUNCH
from .coordinator import TrebucketCoordinator

LAUNCH_SCHEMA = vol.Schema(
    {
        vol.Optional(ATTR_DEVICE_ID): cv.string,
        vol.Required(ATTR_GAME): cv.string,
        vol.Optional(ATTR_VERSION): cv.string,
        vol.Optional(ATTR_PROFILE): cv.string,
        vol.Optional("update"): cv.boolean,
    }
)
DISC_SCHEMA = vol.Schema(
    {
        vol.Optional(ATTR_DEVICE_ID): cv.string,
        vol.Required(ATTR_TARGET): cv.string,
        vol.Optional(ATTR_DRIVE): cv.string,
    }
)


def _coordinator(hass: HomeAssistant, call: ServiceCall) -> TrebucketCoordinator:
    entries = [e for e in hass.config_entries.async_loaded_entries(DOMAIN)]
    device_id = call.data.get(ATTR_DEVICE_ID)
    if device_id:
        device = dr.async_get(hass).async_get(device_id)
        entries = [e for e in entries if device and e.entry_id in device.config_entries]
    if len(entries) != 1:
        raise ServiceValidationError("say which trebucket machine (device_id)" if entries else "no trebucket machine")
    return entries[0].runtime_data


@callback
def async_setup_services(hass: HomeAssistant) -> None:
    if hass.services.has_service(DOMAIN, SERVICE_LAUNCH):
        return

    async def launch(call: ServiceCall) -> None:
        coordinator = _coordinator(hass, call)
        wanted = call.data[ATTR_GAME]
        game = next(
            (g for g in coordinator.data.library if wanted in (g.get("id"), g.get("title"), g.get("folder"))), None
        )
        if game is None:
            raise ServiceValidationError(f"trebucket has no game '{wanted}'")
        profile = call.data.get(ATTR_PROFILE)
        if profile:
            for p in coordinator.data.profiles():
                if profile in (p["id"], p.get("name")):
                    profile = p["id"]
        await coordinator.command(
            "launch",
            game=game["id"],
            version=call.data.get(ATTR_VERSION),
            profile=profile,
            update=call.data.get("update"),
        )

    async def change_disc(call: ServiceCall) -> None:
        await _coordinator(hass, call).command(
            "disc", target=call.data[ATTR_TARGET], drive=call.data.get(ATTR_DRIVE)
        )

    hass.services.async_register(DOMAIN, SERVICE_LAUNCH, launch, schema=LAUNCH_SCHEMA)
    hass.services.async_register(DOMAIN, SERVICE_DISC, change_disc, schema=DISC_SCHEMA)
