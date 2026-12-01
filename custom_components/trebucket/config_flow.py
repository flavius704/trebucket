"""Adding a trebucket machine: its address and its Home Assistant key."""

from __future__ import annotations

from collections.abc import Mapping
from typing import Any

import voluptuous as vol

from homeassistant.config_entries import ConfigFlow, ConfigFlowResult
from homeassistant.const import CONF_API_KEY, CONF_HOST, CONF_PORT
from homeassistant.helpers.aiohttp_client import async_get_clientsession
from homeassistant.helpers.service_info.zeroconf import ZeroconfServiceInfo

from .api import TrebucketAuthError, TrebucketClient, TrebucketError
from .const import DEFAULT_PORT, DOMAIN


async def _check(hass, host: str, port: int, key: str) -> dict[str, Any]:
    client = TrebucketClient(async_get_clientsession(hass), host, port, key)
    me = await client.me()
    status = await client.status()
    if not status.get("control"):
        raise TrebucketError("this trebucket is too old for Home Assistant", "too_old")
    return {"me": me, "status": status}


class TrebucketConfigFlow(ConfigFlow, domain=DOMAIN):
    VERSION = 1

    def __init__(self) -> None:
        self._found: dict[str, Any] = {}

    async def async_step_zeroconf(self, discovery_info: ZeroconfServiceInfo) -> ConfigFlowResult:
        """`trebucket serve` announces itself (avahi) while it listens on the LAN."""
        host = str(discovery_info.ip_address)
        if discovery_info.ip_address.version == 6:
            host = f"[{host}]"
        port = discovery_info.port or DEFAULT_PORT
        await self.async_set_unique_id(f"{host}:{port}")
        self._abort_if_unique_id_configured(updates={CONF_HOST: host, CONF_PORT: port})
        name = discovery_info.name.split("._trebucket", 1)[0]
        self._found = {CONF_HOST: host, CONF_PORT: port, "name": name}
        self.context["title_placeholders"] = {"name": name}
        return await self.async_step_zeroconf_confirm()

    async def async_step_zeroconf_confirm(self, user_input: dict[str, Any] | None = None) -> ConfigFlowResult:
        errors: dict[str, str] = {}
        host, port = self._found[CONF_HOST], self._found[CONF_PORT]
        if user_input is not None:
            key = user_input[CONF_API_KEY].strip()
            try:
                await _check(self.hass, host, port, key)
            except TrebucketAuthError:
                errors["base"] = "invalid_auth"
            except TrebucketError as err:
                errors["base"] = "too_old" if err.code == "too_old" else "cannot_connect"
            else:
                return self.async_create_entry(
                    title=self._found["name"], data={CONF_HOST: host, CONF_PORT: port, CONF_API_KEY: key}
                )
        return self.async_show_form(
            step_id="zeroconf_confirm",
            data_schema=vol.Schema({vol.Required(CONF_API_KEY): str}),
            description_placeholders={"name": self._found["name"], "host": host, "port": str(port)},
            errors=errors,
        )

    async def async_step_user(self, user_input: dict[str, Any] | None = None) -> ConfigFlowResult:
        errors: dict[str, str] = {}
        if user_input is not None:
            host = user_input[CONF_HOST].strip()
            port = user_input[CONF_PORT]
            try:
                await _check(self.hass, host, port, user_input[CONF_API_KEY].strip())
            except TrebucketAuthError:
                errors["base"] = "invalid_auth"
            except TrebucketError as err:
                errors["base"] = "too_old" if err.code == "too_old" else "cannot_connect"
            else:
                await self.async_set_unique_id(f"{host}:{port}")
                self._abort_if_unique_id_configured()
                return self.async_create_entry(
                    title=f"trebucket ({host})",
                    data={CONF_HOST: host, CONF_PORT: port, CONF_API_KEY: user_input[CONF_API_KEY].strip()},
                )
        schema = vol.Schema(
            {
                vol.Required(CONF_HOST, default=(user_input or {}).get(CONF_HOST, "")): str,
                vol.Required(CONF_PORT, default=(user_input or {}).get(CONF_PORT, DEFAULT_PORT)): int,
                vol.Required(CONF_API_KEY): str,
            }
        )
        return self.async_show_form(step_id="user", data_schema=schema, errors=errors)

    async def async_step_reauth(self, entry_data: Mapping[str, Any]) -> ConfigFlowResult:
        return await self.async_step_reauth_confirm()

    async def async_step_reauth_confirm(self, user_input: dict[str, Any] | None = None) -> ConfigFlowResult:
        errors: dict[str, str] = {}
        entry = self._get_reauth_entry()
        if user_input is not None:
            key = user_input[CONF_API_KEY].strip()
            try:
                await _check(self.hass, entry.data[CONF_HOST], entry.data[CONF_PORT], key)
            except TrebucketAuthError:
                errors["base"] = "invalid_auth"
            except TrebucketError:
                errors["base"] = "cannot_connect"
            else:
                return self.async_update_reload_and_abort(entry, data_updates={CONF_API_KEY: key})
        return self.async_show_form(
            step_id="reauth_confirm", data_schema=vol.Schema({vol.Required(CONF_API_KEY): str}), errors=errors
        )
