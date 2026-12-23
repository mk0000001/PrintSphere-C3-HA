"""Per-slot cover entities with small native RGB565 output for the C3."""

from __future__ import annotations

import asyncio
from pathlib import Path
import re
import time
from datetime import timedelta
from typing import Any

from homeassistant.components import camera, image
from homeassistant.components.image import ImageEntity
from homeassistant.config_entries import ConfigEntry
from homeassistant.core import HomeAssistant, callback
from homeassistant.exceptions import HomeAssistantError
from homeassistant.helpers.entity import DeviceInfo
from homeassistant.helpers.entity_platform import AddEntitiesCallback
from homeassistant.helpers.event import (
    async_track_state_change_event,
    async_track_time_interval,
)
from homeassistant.util import dt as dt_util
from .moon_cover import moon_cover

from .media import (
    DATA_KEY,
    NATIVE_PREFIX,
    SIZES,
    PreparedImage,
    Thumbnail,
    async_setup as async_setup_media,
    prepare_thumbnail,
    render_prepared,
)

DOMAIN = "printsphere_bridge"
_SOURCE_RE = re.compile(r"^(image|camera)\.[a-z0-9_]+$")


async def async_setup_entry(
    hass: HomeAssistant, entry: ConfigEntry, async_add_entities: AddEntitiesCallback
) -> None:
    await async_setup_media(hass)
    async_add_entities([BridgeThumbnail(hass, entry, slot) for slot in range(1, 11)])


def _last_alert(key: str):
    """Only Bambu image snapshots saved by the local print-start automation."""
    try:
        folder = Path("/media/printer-alerts/starts")
        path = max(folder.glob(key + "_????????T????????????.png"), default=None)
        if not path or path.is_symlink() or not path.is_file():
            return None
        with path.open("rb") as stream:
            data = stream.read(8 * 1024 * 1024 + 1)
        if not data.startswith(b"\x89PNG\r\n\x1a\n"):
            return None
        return path.stem[len(key)+1:], prepare_thumbnail(data, 128)[0]
    except (OSError, ValueError):
        return None


class BridgeThumbnail(ImageEntity):
    """A configured HA source resized outside the MCU's limited heap."""

    _attr_should_poll = False
    _attr_content_type = "image/jpeg"
    _attr_has_entity_name = True

    def __init__(self, hass: HomeAssistant, entry: ConfigEntry, slot: int) -> None:
        super().__init__(hass, verify_ssl=True)
        self._hass = hass
        self._entry = entry
        self._slot = slot
        self._attr_unique_id = f"{entry.entry_id}_p{slot}_cover"
        self.entity_id = f"image.printsphere_{entry.entry_id[:8]}_p{slot}_cover"
        label = str(self.profile.get("name") or f"Printer {slot}").strip()[:32]
        self._attr_name = f"{label} cover"
        self._attr_device_info = DeviceInfo(
            identifiers={(DOMAIN, entry.entry_id)},
            name="PrintSphere Bridge",
            manufacturer="PrintSphere",
            model="C3 printer configuration",
        )
        self._revision = 0
        self._alert = None
        self._status = ""
        self._removed = False
        self._cache: dict[int, Thumbnail] = {}
        self._cache_key: tuple[str, int] | None = None
        self._prepared: PreparedImage | None = None
        self._fetched_at = 0.0
        self._lock = asyncio.Lock()
        self._attr_image_last_updated = dt_util.utcnow()

    @property
    def profile(self) -> dict[str, Any]:
        return self._entry.options.get("printers", {}).get(str(self._slot), {})

    @property
    def source(self) -> str:
        source = str(self.profile.get("cover_entity", "")).strip()
        if not _SOURCE_RE.fullmatch(source):
            return ""
        # Never allow bridge-to-bridge recursion, including a renamed entity.
        if source in self._hass.data.get(DATA_KEY, {}):
            return ""
        return source

    @property
    def available(self) -> bool:
        if self._removed or not self.profile.get("enabled", False) or not self.source:
            return False
        state = self._hass.states.get(self.source)
        return (state is not None and state.state not in ("unavailable", "unknown")) or self._use_alert()

    def _use_alert(self) -> bool:
        if not self._alert:
            return False
        status = self._hass.states.get(self._status)
        state = self._hass.states.get(self.source)
        return bool(status and status.state == "idle" and state and state.state in ("unavailable", "unknown"))

    @property
    def extra_state_attributes(self) -> dict[str, Any]:
        return {
            "source_entity": self.source,
            "last_saved_preview": self._alert[0] if self._use_alert() else None,
            "printsphere_rgb565_url": f"{NATIVE_PREFIX}{self.entity_id}?token={self.access_tokens[-1]}",
            "thumbnail_sizes": [48, 64, 96, 128],
            "native_format": "PSR1 RGB565 LE",
        }

    async def async_added_to_hass(self) -> None:
        await super().async_added_to_hass()
        self._hass.data.setdefault(DATA_KEY, {})[self.entity_id] = self
        source = self.source
        match = re.fullmatch(r"image\.(a1_[a-z0-9]{15})_cover_image", source)
        if match:
            self._status = f"sensor.{match[1]}_print_status"
            self._alert = await self._hass.async_add_executor_job(_last_alert, match[1])
            self.async_on_remove(async_track_state_change_event(
                self._hass, self._status, self._source_changed
            ))
        if source:
            self.async_on_remove(
                async_track_state_change_event(self._hass, source, self._source_changed)
            )
            if source.startswith("camera."):
                # A camera thumbnail can change while the camera state stays
                # "idle". Advancing this stamp requests refresh only when the
                # display is actually viewing media; it does not fetch here.
                self.async_on_remove(
                    async_track_time_interval(
                        self._hass, self._source_changed, timedelta(seconds=15)
                    )
                )

    async def async_will_remove_from_hass(self) -> None:
        self._removed = True
        self._revision += 1
        self._hass.data.get(DATA_KEY, {}).pop(self.entity_id, None)
        self._clear_cache()
        await super().async_will_remove_from_hass()

    @callback
    def _source_changed(self, event) -> None:
        if self._status:
            status = self._hass.states.get(self._status)
            if status and status.state not in ("idle", "unknown", "unavailable"):
                self._alert = None
        self._revision += 1
        self._clear_cache()
        self._attr_image_last_updated = dt_util.utcnow()
        self.async_write_ha_state()

    @callback
    def _clear_cache(self) -> None:
        self._cache.clear()
        self._cache_key = None
        self._prepared = None

    def _check_current(self, source: str, revision: int) -> None:
        if source != self.source or revision != self._revision or not self.available:
            raise HomeAssistantError("Thumbnail changed while loading; retry")

    async def async_thumbnail(self, size: int) -> Thumbnail:
        if size not in SIZES:
            raise ValueError("Unsupported thumbnail size")
        async with self._lock:
            if not self.available:
                self._clear_cache()
                raise HomeAssistantError("Thumbnail source unavailable")
            source, revision = self.source, self._revision
            # Image states normally carry a changed timestamp. A bounded TTL
            # also accommodates integrations that fail to advance it. All
            # derivative sizes share the original fetch time, so requesting
            # another size never extends a stale source's lifetime.
            ttl = 10 if source.startswith("camera.") else 60
            if (
                self._cache_key != (source, revision)
                or time.monotonic() - self._fetched_at >= ttl
            ):
                self._clear_cache()
            if size in self._cache:
                return self._cache[size]
            if self._use_alert():
                self._prepared = self._alert[1]
                self._fetched_at = time.monotonic()
            if self._prepared is not None:
                prepared = self._prepared
                fetched_at = self._fetched_at
                rendered = await self._hass.async_add_executor_job(
                    render_prepared, prepared, size
                )
            else:
                fetched_at = time.monotonic()
                content = None
                if re.fullmatch(r"camera\..+_thumbnail(?:_\d+)?", source):
                    content = await moon_cover(self._hass, source)
                if not content and source.startswith("camera."):
                    result = await camera.async_get_image(
                        self._hass, source, timeout=8, width=128, height=128
                    )
                    content = result.content
                elif not content:
                    result = await image.async_get_image(self._hass, source, timeout=8)
                    content = result.content
                self._check_current(source, revision)
                prepared, rendered = await self._hass.async_add_executor_job(
                    prepare_thumbnail, content, size
                )
            # No stale thumbnail may be published after a source update or a
            # config reload while image loading runs in the executor.
            self._check_current(source, revision)
            self._cache_key = (source, revision)
            self._prepared = prepared
            self._fetched_at = fetched_at
            self._cache[size] = rendered
            return rendered

    async def async_image(self) -> bytes | None:
        try:
            return (await self.async_thumbnail(128)).jpeg
        except (HomeAssistantError, ValueError, TimeoutError):
            return None
