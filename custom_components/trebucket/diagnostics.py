"""Diagnostics: what the integration knows of the server, without the key."""

from __future__ import annotations

from typing import Any

from homeassistant.components.diagnostics import async_redact_data
from homeassistant.const import CONF_API_KEY
from homeassistant.core import HomeAssistant

from . import TrebucketConfigEntry


async def async_get_config_entry_diagnostics(hass: HomeAssistant, entry: TrebucketConfigEntry) -> dict[str, Any]:
    data = entry.runtime_data.data
    return {
        "entry": async_redact_data(dict(entry.data), {CONF_API_KEY}),
        "state": data.state,
        "library": [{k: g.get(k) for k in ("id", "title", "mirror", "missing", "running")} for g in data.library],
        "stats": {p: {k: v for k, v in s.items() if k != "games"} for p, s in data.stats.items()},
    }
