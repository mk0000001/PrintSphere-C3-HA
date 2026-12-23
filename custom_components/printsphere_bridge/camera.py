"""Direct Bambu LAN video. HA Stream shares decoding between viewers and C3."""

import asyncio
import logging
import ssl
import struct
import time
from pathlib import Path
from urllib.parse import quote


def _camera_tls():
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
    ctx.load_verify_locations(cafile=str(Path(__file__).with_name("bambu_ca.pem")))
    return ctx


async def read_frame(reader):
    header = await reader.readexactly(16)
    size = int.from_bytes(header[:3], "little")
    if not 4 <= size <= 2 * 1024 * 1024:
        raise ValueError("Invalid LAN frame size")
    frame = await reader.readexactly(size)
    if not frame.startswith(b"\xff\xd8") or not frame.endswith(b"\xff\xd9"):
        raise ValueError("Invalid JPEG")
    return frame


from homeassistant.components.camera import Camera, CameraEntityFeature
from .const import MAX_PRINTERS


async def async_setup_entry(hass, entry, async_add_entities):
    profiles = entry.options.get("printers", {})
    # Reserve stable registry IDs before the first ESPHome save, like image.py.
    async_add_entities(
        LanCamera(entry.entry_id, slot, profiles.get(str(slot), {}))
        for slot in range(1, MAX_PRINTERS + 1)
    )


class LanCamera(Camera):
    _attr_should_poll = False
    _attr_supported_features = CameraEntityFeature.STREAM

    def __init__(self, entry_id, slot, profile):
        super().__init__()
        self._creality = (
            profile.get("creality_entry")
            if profile.get("backend") == 1 and profile.get("enabled")
            else None
        )
        self._moon = (profile.get("camera_entity", "") if not self._creality
                      and profile.get("enabled") and profile.get("backend") == 1 else "")
        self._jpeg = bool(not self._creality and profile.get("jpeg_camera", False))
        self._lock = asyncio.Lock()
        self._cached = None
        self._expires = 0
        self._reader_task = None
        self._requested = 0
        self._frame_ready = asyncio.Event()
        self._transport = "idle"
        self._pump = None
        self._watch_until = 0.0
        self._latest = None
        self._ready = asyncio.Event()
        self._stopped = False
        if self._jpeg or self._creality or self._moon:
            self._attr_supported_features = CameraEntityFeature(0)
        self._attr_unique_id = f"{entry_id}_p{slot}_lan"
        self._attr_name = f"PrintSphere P{slot} LAN"
        self._attr_available = bool(
            profile.get("enabled", True)
            and profile.get("backend") == 2
            and profile.get("lan_camera")
            and profile.get("host")
            and profile.get("access_code")
        )
        if self._creality or self._moon:
            self._attr_available = True
        self._profile = profile if self._attr_available else {}

    @property
    def extra_state_attributes(self):
        return {
            "printsphere_source": self._profile.get("camera_entity", "")
            if self._creality or self._moon
            else "",
            "display_transport": self._transport,
            "printsphere_mode": "Moonraker" if self._moon else "Creality WebRTC"
            if self._creality
            else "Bambu JPEG"
            if self._jpeg
            else "Bambu RTSPS",
        }

    @property
    def use_stream_for_stills(self):
        return False

    async def async_added_to_hass(self):
        await super().async_added_to_hass()
        if self._moon:
            from homeassistant.helpers import entity_registry as er
            from homeassistant.helpers.event import async_track_state_change_event
            from homeassistant.core import callback
            from .media import MOON_RELAYS

            @callback
            def refresh(event=None):
                record = er.async_get(self.hass).async_get(self._moon)
                state = self.hass.states.get(self._moon)
                self._attr_available = bool(record and record.platform == "moonraker"
                                            and state and state.state not in ("unavailable", "unknown"))
                if event is not None:
                    self.async_write_ha_state()

            refresh()
            self.async_on_remove(async_track_state_change_event(self.hass, self._moon, refresh))
            self.hass.data.setdefault(MOON_RELAYS, {})[self._moon] = self

    def _moon_camera(self):
        from homeassistant.components.camera.helper import get_camera_from_entity_id
        if not self.available:
            raise ValueError("Moonraker camera unavailable")
        return get_camera_from_entity_id(self.hass, self._moon)

    async def handle_async_mjpeg_stream(self, request):
        if self._moon:
            return await self._moon_camera().handle_async_mjpeg_stream(request)
        return await super().handle_async_mjpeg_stream(request)

    async def stream_source(self):
        if self._moon:
            return None
        if self._creality:
            from .creality import stream_url

            return stream_url(self.hass.config_entries.async_get_entry(self._creality))
        if not self._profile or self._jpeg:
            return None
        code = quote(self._profile["access_code"], safe="")
        host = self._profile["host"]
        return f"rtsps://bblp:{code}@{host}:322/streaming/live/1"

    async def _shared_frame(self):
        """Reuse only the same printer's local Bambu chamber JPEG."""
        from homeassistant.components.camera import async_get_image
        from homeassistant.helpers import entity_registry as er

        serial = self._profile["serial"].upper()
        if not serial:
            return None
        matches = [
            e
            for e in self.hass.config_entries.async_entries("bambu_lab")
            if e.data.get("serial", "").upper() == serial
        ]
        if len(matches) != 1:
            return None
        cameras = [
            e.entity_id
            for e in er.async_entries_for_config_entry(
                er.async_get(self.hass), matches[0].entry_id
            )
            if e.platform == "bambu_lab"
            and e.domain == "camera"
            and not e.disabled_by
            and (
                self.hass.states.is_state(e.entity_id, "idle")
                or self.hass.states.is_state(e.entity_id, "streaming")
            )
        ]
        if len(cameras) != 1:
            return None
        image = await async_get_image(self.hass, cameras[0])
        if image.content.startswith(b"\xff\xd8") and image.content.endswith(
            b"\xff\xd9"
        ):
            return image.content
        return None

    async def async_wide_frame(self, previous=""):
        """One producer per entity. No FIFO of stale frames for a slow display."""
        self._watch_until = time.monotonic() + 6
        if self._stopped:
            raise ValueError("Camera removed")
        if self._pump is None or self._pump.done():
            self._pump = self.hass.async_create_background_task(
                self._produce(), f"{self.entity_id} display frames"
            )
        async with asyncio.timeout(7):
            while not self._stopped:
                item = self._latest
                if item and time.monotonic() - item[0] < 1.6:
                    if previous != item[1]:
                        return item[2]
                    # Static scenes must not block the display indefinitely.
                    self._ready.clear()
                    try:
                        async with asyncio.timeout(0.45):
                            await self._ready.wait()
                    except TimeoutError:
                        if time.monotonic() - item[0] < 1.6 and not self._stopped:
                            return item[2]
                    previous = ""
                    continue
                self._ready.clear()
                await self._ready.wait()
        raise ValueError("Camera removed")

    def _publish(self, body):
        crc = str(int.from_bytes(body[12:16], "little"))
        changed = not self._latest or self._latest[1] != crc
        self._latest = (time.monotonic(), crc, body)
        if changed:
            self._ready.set()

    def _mode(self, value):
        if value != self._transport and not self._stopped:
            self._transport = value
            if getattr(self, "async_write_ha_state", None):
                self.async_write_ha_state()

    async def _continuous(self):
        """Consume HA-managed go2rtc over loopback. Never pass device credentials to ffmpeg."""
        from homeassistant.components.go2rtc.util import get_camera_identifier
        from homeassistant.components.go2rtc.const import HA_MANAGED_URL
        from .media import pack_pixels
        provider = next(e.runtime_data for e in self.hass.config_entries.async_entries("go2rtc")
                        if hasattr(e, "runtime_data") and getattr(e.runtime_data,"_url",None)==HA_MANAGED_URL)
        async with asyncio.timeout(3):
            await provider._update_stream_source(self)
        url = "rtsp://127.0.0.1:18554/" + quote(get_camera_identifier(self), safe="._-")
        # Native RGB, no JPEG round-trip. Bound both decoder and filter threads.
        proc = await asyncio.create_subprocess_exec(
            "ffmpeg", "-nostdin", "-loglevel", "error", "-rtsp_transport", "tcp",
            "-analyzeduration", "250000", "-probesize", "65536", "-threads", "2",
            "-i", url, "-an", "-filter_threads", "1", "-vf",
            "fps=15,crop='min(iw,ih*19/12)':'min(ih,iw*12/19)',scale=152:96:flags=lanczos",
            "-pix_fmt", "rgb24", "-f", "rawvideo", "pipe:1",
            stdout=asyncio.subprocess.PIPE, stderr=asyncio.subprocess.DEVNULL,
            limit=152*96*6)
        try:
            while not self._stopped and time.monotonic() < self._watch_until:
                async with asyncio.timeout(4 if self._latest is None else 2):
                    rgb = await proc.stdout.readexactly(152*96*3)
                self._publish(pack_pixels(rgb,152,96))
                self._mode("continuous")
        finally:
            if proc.returncode is None:
                try:
                    proc.terminate()
                except ProcessLookupError:
                    pass
            try:
                async with asyncio.timeout(1):
                    await proc.communicate()
            except TimeoutError:
                if proc.returncode is None:
                    try:
                        proc.kill()
                    except ProcessLookupError:
                        pass
                await proc.communicate()

    async def _moon_stream(self):
        """Drain the original MJPEG continuously. Convert at most one latest JPEG at a time."""
        from homeassistant.helpers.aiohttp_client import async_get_clientsession
        from .media import camera_square
        from aiohttp import ClientTimeout
        from yarl import URL

        url = URL(self._moon_camera()._mjpeg_url)
        if url.scheme not in ("http", "https") or url.user or url.password:
            raise ValueError("Use HA snapshot")
        session = async_get_clientsession(self.hass)
        timeout = ClientTimeout(total=None, sock_connect=3, sock_read=3)
        async with session.get(url, timeout=timeout, allow_redirects=False) as response:
            if response.status != 200 or "multipart" not in response.content_type:
                raise ValueError("MJPEG unavailable")
            buffer = bytearray()
            next_convert = 0
            async for chunk in response.content.iter_any():
                now = time.monotonic()
                if self._stopped or now >= self._watch_until:
                    return
                buffer.extend(chunk)
                if len(buffer) > 4194304:
                    raise ValueError("MJPEG oversized")
                end = buffer.rfind(b"\xff\xd9")
                if end < 0:
                    continue
                start = buffer.rfind(b"\xff\xd8", 0, end)
                jpeg = bytes(buffer[start:end+2]) if start >= 0 and now >= next_convert else None
                del buffer[:end+2]
                if jpeg:
                    next_convert = now + 0.055
                    self._publish(await self.hass.async_add_executor_job(camera_square, jpeg, 152, True))
                    self._mode("MJPEG latest")
            raise ValueError("Stream ended")

    async def _produce(self):
        from .media import camera_square
        last = None
        try:
            if self._moon:
                try:
                    await self._moon_stream()
                    return
                except Exception as err:
                    self._mode("snapshot " + type(err).__name__)
            elif not self._jpeg:
                try:
                    await self._continuous()
                    return
                except Exception as err:
                    logging.getLogger(__name__).debug("Stream fallback %s",type(err).__name__)
                    self._mode("snapshot " + type(err).__name__)
            else:
                self._mode("LAN JPEG")
            while not self._stopped and time.monotonic() < self._watch_until:
                start = time.monotonic()
                try:
                    data = await self.async_camera_image()
                    if not data:
                        await asyncio.sleep(0.4)
                        continue
                    if last != data or not self._latest:
                        body = await self.hass.async_add_executor_job(
                            camera_square, data, 152, True
                        )
                        last = data
                    else:
                        body = self._latest[2]
                    self._publish(body)
                except Exception as err:
                    logging.getLogger(__name__).debug("Frame read %s", type(err).__name__)
                    await asyncio.sleep(0.5)
                await asyncio.sleep(max(0.015, 0.26 - (time.monotonic() - start)))
        finally:
            self._latest = None
            self._ready.set()
            self._mode("idle")

    async def async_camera_image(self, width=None, height=None):
        if self._moon:
            return await self._moon_camera().async_camera_image(width=width, height=height)
        if not self._jpeg:
            # Never hand Creality signaling URLs to the HA HLS/PyAV worker.
            async with self._lock:
                if time.monotonic() < self._expires:
                    return self._cached
                if not await self.stream_source():
                    return None
                entries = self.hass.config_entries.async_entries("go2rtc")
                provider = next(
                    (e.runtime_data for e in entries if hasattr(e, "runtime_data")),
                    None,
                )
                if not provider:
                    return None
                for attempt in range(2):
                    try:
                        async with asyncio.timeout(5):
                            frame = await provider.async_get_image(
                                self, 640, 360 if self._creality else 412
                            )
                        if frame:
                            self._cached = frame
                            self._expires = time.monotonic() + 0.2
                            return frame
                    except Exception as err:
                        logging.getLogger(__name__).debug(
                            "LAN snapshot %s", type(err).__name__
                        )
                    if not attempt:
                        await asyncio.sleep(0.25)
                return None
        if not self._jpeg or not self._profile:
            return None
        async with self._lock:
            if time.monotonic() < self._expires:
                self._requested = time.monotonic()
                return self._cached
            try:
                async with asyncio.timeout(1.5):
                    shared = await self._shared_frame()
                if shared:
                    self._cached = shared
                    self._expires = time.monotonic() + 0.25
                    return shared
            except Exception as err:
                logging.getLogger(__name__).debug(
                    "Shared LAN snapshot %s", type(err).__name__
                )
            self._requested = time.monotonic()
            if self._reader_task is None or self._reader_task.done():
                self._frame_ready.clear()
                self._reader_task = self.hass.async_create_background_task(
                    self._read_jpegs(), f"{self.entity_id} local JPEG"
                )
            if time.monotonic() >= self._expires:
                self._frame_ready.clear()
            try:
                async with asyncio.timeout(5):
                    await self._frame_ready.wait()
            except TimeoutError:
                return None
            return self._cached if time.monotonic() < self._expires else None

    async def async_will_remove_from_hass(self):
        if self._moon:
            from .media import MOON_RELAYS
            relays = self.hass.data.get(MOON_RELAYS, {})
            if relays.get(self._moon) is self:
                relays.pop(self._moon)
        self._stopped = True
        self._ready.set()
        if self._pump:
            self._pump.cancel()
            await asyncio.gather(self._pump, return_exceptions=True)
        if self._reader_task:
            self._reader_task.cancel()
            await asyncio.gather(self._reader_task, return_exceptions=True)
        await super().async_will_remove_from_hass()

    async def _read_jpegs(self):
        # Let the first frame outlive a slow HTTP request, but stop on inactivity.
        stage = "connect"
        writer = None
        try:
            async with asyncio.timeout(12):
                context = await self.hass.async_add_executor_job(_camera_tls)
                reader, writer = await asyncio.open_connection(
                    self._profile["host"],
                    6000,
                    ssl=context,
                    server_hostname=self._profile["serial"],
                )
                stage = "request"
                writer.write(
                    struct.pack(
                        "<IIII32s32s",
                        64,
                        0x3000,
                        0,
                        0,
                        b"bblp",
                        self._profile["access_code"].encode("ascii"),
                    )
                )
                await writer.drain()
            stage = "first_frame"
            while time.monotonic() - self._requested < 40:
                async with asyncio.timeout(30):
                    frame = await read_frame(reader)
                self._cached = frame
                self._expires = time.monotonic() + 4
                self._frame_ready.set()
                stage = "next_frame"
                await asyncio.sleep(0)
        except (OSError, EOFError, ValueError) as err:
            logging.getLogger(__name__).warning(
                "%s frame failed %s at %s", self._attr_name, type(err).__name__, stage
            )
        finally:
            if writer:
                writer.close()
            self._frame_ready.set()
