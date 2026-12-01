"""What every trebucket entity shares."""

from __future__ import annotations

from homeassistant.helpers.device_registry import DeviceInfo
from homeassistant.helpers.update_coordinator import CoordinatorEntity

from .const import DOMAIN
from .coordinator import TrebucketCoordinator


class TrebucketEntity(CoordinatorEntity[TrebucketCoordinator]):
    _attr_has_entity_name = True

    def __init__(self, coordinator: TrebucketCoordinator, key: str) -> None:
        super().__init__(coordinator)
        entry = coordinator.config_entry
        self._attr_unique_id = f"{entry.unique_id}-{key}"
        self._attr_device_info = DeviceInfo(
            identifiers={(DOMAIN, entry.unique_id)},
            name=entry.title,
            manufacturer="trebucket",
            model="game launcher",
            sw_version=coordinator.data.state.get("version") if coordinator.data else None,
            configuration_url=coordinator.client.base_url.removesuffix("/api/v1"),
        )


class FrontEntity(TrebucketEntity):
    """Needs the front end (the kiosk or the window) open on that machine."""

    @property
    def available(self) -> bool:
        return super().available and self.coordinator.data.frontend is not None
