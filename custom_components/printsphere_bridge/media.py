"""Bounded thumbnail conversion and the authenticated native RGB565 endpoint.

The endpoint accepts an existing bridge image or HA camera entity, never a
URL. Its token has the same scope/lifetime as that entity's normal HA image
proxy token. Image processing runs in HA's executor, not the event loop.
"""

from __future__ import annotations

from dataclasses import dataclass
from io import BytesIO
from array import array
import asyncio
import secrets
import struct
import warnings
import zlib

from aiohttp import hdrs, web
from PIL import Image, ImageOps, UnidentifiedImageError

from homeassistant.components.http import KEY_AUTHENTICATED, HomeAssistantView
from homeassistant.core import HomeAssistant
from homeassistant.exceptions import HomeAssistantError

DATA_KEY = "_printsphere_bridge_native_images"
MOON_RELAYS = "_printsphere_moon_relays"
REGISTERED_KEY = "_printsphere_bridge_native_view_registered"
NATIVE_PREFIX = "/api/printsphere_bridge/rgb565/"
SIZES = (48, 64, 96, 128)
MAX_SOURCE_BYTES = 8 * 1024 * 1024
MAX_SOURCE_PIXELS = 16 * 1024 * 1024
CONTENT_TYPE = "application/x-printsphere-rgb565"


def deflate_camera(frame: bytes) -> bytes:
    """PSZ1 has the same dimensions and CRC as PSR1, but a raw DEFLATE payload."""
    if len(frame) != 29200 or frame[:8] != b"PSR1\x98\x00\x60\x00":
        return frame
    packed = zlib.compress(memoryview(frame)[16:], level=1, wbits=-15)
    if len(packed) + 16 >= len(frame):
        return frame
    return b"PSZ1" + frame[4:8] + struct.pack("<I", len(packed)) + frame[12:16] + packed


def delta_camera(previous: bytes, frame: bytes) -> bytes:
    """Encode exact RGB565 differences, in raster order, against the last sent frame."""
    if (len(previous) != 29200 or len(frame) != 29200 or
            frame[:8] != previous[:8] or frame[:4] != b"PSR1"):
        raise ValueError("Invalid camera reference")
    old, new = array("H", previous[16:]), array("H", frame[16:])
    if struct.pack("=H", 1) != struct.pack("<H", 1):
        old.byteswap()
        new.byteswap()
    table, palette, codes = {}, bytearray(), bytearray()
    gap = 0
    for before, after in zip(old, new):
        if before == after:
            gap += 1
            continue
        while gap > 4:
            skip = min(65, gap - 4)
            codes.append(189 + skip)
            gap -= skip
        diff = (after - before) & 65535
        key = (gap << 16) | diff
        code = table.get(key)
        if code is None:
            if len(table) < 190:
                code = table[key] = len(table)
                palette.extend(struct.pack("<BH", gap, diff))
            else:
                codes.append(255)
                codes.extend(struct.pack("<BH", gap, diff))
        if code is not None:
            codes.append(code)
        gap = 0
    payload = bytes([len(table)]) + palette + codes
    if len(payload) >= 29184:
        return frame
    return b"PSD1" + frame[4:8] + struct.pack("<I", len(payload)) + frame[12:16] + payload


@dataclass(frozen=True, slots=True)
class Thumbnail:
    """One bounded square image in HA and device-native representations."""

    jpeg: bytes
    native: bytes


@dataclass(frozen=True, slots=True)
class PreparedImage:
    """An oriented source retained at at most 128² RGBA pixels (64 KiB)."""

    width: int
    height: int
    rgba: bytes


def prepare_image(data: bytes) -> PreparedImage:
    """Decode the original once; retain no original bytes or large PIL image."""
    if not data or len(data) > MAX_SOURCE_BYTES:
        raise ValueError("Thumbnail source exceeds limit")
    try:
        with warnings.catch_warnings():
            warnings.simplefilter("error", Image.DecompressionBombWarning)
            with Image.open(BytesIO(data)) as source:
                if source.format not in {"PNG", "JPEG", "WEBP", "BMP"}:
                    raise ValueError("Unsupported thumbnail source format")
                width, height = source.size
                if width < 1 or height < 1 or width * height > MAX_SOURCE_PIXELS:
                    raise ValueError("Thumbnail source dimensions exceed limit")
                # JPEG can decode directly at a smaller DCT scale. Other
                # formats ignore draft, and are still bounded above.
                source.draft("RGB", (256, 256))
                with ImageOps.exif_transpose(source) as oriented:
                    oriented.thumbnail((128, 128), Image.Resampling.LANCZOS)
                    with oriented.convert("RGBA") as rgba:
                        return PreparedImage(rgba.width, rgba.height, rgba.tobytes())
    except (
        UnidentifiedImageError,
        OSError,
        Image.DecompressionBombError,
        Image.DecompressionBombWarning,
    ) as err:
        raise ValueError("Thumbnail source is corrupt or unsupported") from err


def render_prepared(source: PreparedImage, size: int) -> Thumbnail:
    """Render either center or cover size from a bounded decoded source."""
    if (
        size not in SIZES
        or not 1 <= source.width <= 128
        or not 1 <= source.height <= 128
        or len(source.rgba) != source.width * source.height * 4
    ):
        raise ValueError("Prepared thumbnail or requested size exceeds limit")
    with Image.frombytes("RGBA", (source.width, source.height), source.rgba) as rgba:
        rgba.thumbnail((size, size), Image.Resampling.LANCZOS)
        with Image.new("RGB", (size, size), (0, 8, 16)) as square:
            square.paste(
                rgba, ((size - rgba.width) // 2, (size - rgba.height) // 2), rgba
            )
            preview = BytesIO()
            square.save(preview, "JPEG", quality=85, optimize=True, progressive=False)
            rgb = square.tobytes()
    return Thumbnail(preview.getvalue(), pack_pixels(rgb, size))


def camera_square(data: bytes, size: int = 152, wide: bool = False) -> bytes:
    """Crop before downscaling. Never stretch the sensor aspect ratio."""
    if size != 152 or not data or len(data) > MAX_SOURCE_BYTES:
        raise ValueError("Invalid camera frame")
    with Image.open(BytesIO(data)) as source:
        if source.width * source.height > MAX_SOURCE_PIXELS or source.format not in (
            "JPEG",
            "PNG",
            "WEBP",
        ):
            raise ValueError("Unsupported camera frame")
        source.draft("RGB", (size * 2, size * 2))
        height = 96 if wide else size
        with ImageOps.fit(
            source.convert("RGB"), (size, height), method=Image.Resampling.LANCZOS
        ) as tile:
            return pack_pixels(tile.tobytes(), size, height)


# Per-channel contributions to RGB565, with no Python per-pixel loop.
_RED_HI = bytes(c & 248 for c in range(256))
_GREEN_HI = bytes(c >> 5 for c in range(256))
_GREEN_LO = bytes((c & 28) << 3 for c in range(256))
_BLUE_LO = bytes(c >> 3 for c in range(256))


def pack_pixels(rgb: bytes, size: int, height: int | None = None) -> bytes:
    height = size if height is None else height
    count = size * height
    if len(rgb) != count * 3:
        raise ValueError("Invalid RGB data")
    r, g, b = rgb[0::3], rgb[1::3], rgb[2::3]
    payload = bytearray(count * 2)
    payload[0::2] = (int.from_bytes(g.translate(_GREEN_LO), "little") |
                     int.from_bytes(b.translate(_BLUE_LO), "little")).to_bytes(count, "little")
    payload[1::2] = (int.from_bytes(r.translate(_RED_HI), "little") |
                     int.from_bytes(g.translate(_GREEN_HI), "little")).to_bytes(count, "little")
    header = struct.pack(
        "<4sHHII", b"PSR1", size, height, len(payload), zlib.crc32(payload)
    )
    return header + payload


def prepare_thumbnail(data: bytes, size: int) -> tuple[PreparedImage, Thumbnail]:
    """Prepare and render in one executor dispatch on the first request."""
    if size not in SIZES:
        raise ValueError("Unsupported thumbnail size")
    prepared = prepare_image(data)
    return prepared, render_prepared(prepared, size)


def transform_image(data: bytes, size: int) -> Thumbnail:
    """Return a padded baseline JPEG and PSR1 little-endian RGB565 stream."""
    return prepare_thumbnail(data, size)[1]


class NativeImageView(HomeAssistantView):
    """Native images guarded by the normal, per-image HA proxy token."""

    url = NATIVE_PREFIX + "{entity_id}"
    name = "api:printsphere_bridge:rgb565"
    requires_auth = False

    def __init__(self, hass: HomeAssistant) -> None:
        self.hass = hass

    async def get(self, request: web.Request, entity_id: str) -> web.Response:
        entity = self.hass.data.get(DATA_KEY, {}).get(entity_id)
        camera_frame = entity_id.startswith("camera.")
        if camera_frame:
            from homeassistant.components.camera.helper import get_camera_from_entity_id

            try:
                entity = get_camera_from_entity_id(self.hass, entity_id)
            except HomeAssistantError:
                entity = None
        authenticated = bool(request.get(KEY_AUTHENTICATED, False))
        token = request.query.get("token", "")
        valid_token = (
            entity is not None
            and bool(token)
            and any(
                secrets.compare_digest(token, str(current))
                for current in entity.access_tokens
            )
        )
        if entity is None or not (authenticated or valid_token):
            # Same distinction as HA ImageView: an expired query token is a
            # 403, not a failed login that can ban the display's LAN address.
            if not authenticated and hdrs.AUTHORIZATION in request.headers:
                raise web.HTTPUnauthorized
            if authenticated and entity is None:
                raise web.HTTPNotFound
            raise web.HTTPForbidden
        try:
            size = int(request.query.get("size", "128"))
        except (TypeError, ValueError) as err:
            raise web.HTTPBadRequest(text="Unsupported thumbnail size") from err
        if size not in ((152,) if camera_frame else SIZES):
            raise web.HTTPBadRequest(text="Unsupported thumbnail size")
        if camera_frame and request.query.get("view") == "wide":
            relay = self.hass.data.get(MOON_RELAYS, {}).get(entity_id)
            if relay is not None and relay.available:
                entity = relay
        if not entity.available:
            raise web.HTTPServiceUnavailable(text="Thumbnail source unavailable")
        try:
            if (camera_frame and request.query.get("view") == "wide"
                    and hasattr(entity, "async_wide_frame")):
                body = await entity.async_wide_frame(request.query.get("after", ""))
            elif camera_frame:
                from homeassistant.components.camera import async_get_image

                frame = await async_get_image(self.hass, entity_id)
                body = await self.hass.async_add_executor_job(
                    camera_square, frame.content, size, request.query.get("view") == "wide"
                )
            else:
                body = (await entity.async_thumbnail(size)).native
        except (HomeAssistantError, ValueError, OSError, TimeoutError) as err:
            # Do not include source URLs, image tokens or exception text.
            raise web.HTTPServiceUnavailable(
                text="Thumbnail source unavailable"
            ) from err
        if (camera_frame and request.query.get("view") == "wide"
                and hasattr(entity, "async_wide_frame")
                and request.headers.get("X-PrintSphere-Stream") in ("pss1", "psd1", "psd2")
                and request.headers.get("X-PrintSphere-Encoding") == "psz1"):
            return await self._stream(request, entity, body)
        if camera_frame and request.headers.get("X-PrintSphere-Encoding") == "psz1":
            body = await self.hass.async_add_executor_job(deflate_camera, body)
        return web.Response(
            body=body,
            content_type=CONTENT_TYPE,
            headers={"Cache-Control": "no-store", "X-Content-Type-Options": "nosniff"},
        )

    async def _stream(self, request, entity, frame):
        """Bound each burst and sample the producer's latest frame after backpressure."""
        response = web.StreamResponse(headers={
            "Content-Type": CONTENT_TYPE, "Cache-Control": "no-store, no-transform",
            "X-Accel-Buffering": "no", "X-Content-Type-Options": "nosniff",
        })
        await response.prepare(request)
        loop = asyncio.get_running_loop()
        start = loop.time()
        mode = request.headers.get("X-PrintSphere-Stream")
        delta = mode in ("psd1", "psd2")
        limit, deadline = (20, 1.65) if mode == "psd2" else (10, 1.15)
        reference = None
        try:
            for index in range(limit):
                sent = loop.time()
                if delta and reference is not None:
                    packet = await self.hass.async_add_executor_job(delta_camera, reference, frame)
                else:
                    packet = await self.hass.async_add_executor_job(deflate_camera, frame)
                reference = frame
                last = index == limit - 1 or sent - start >= deadline or packet[:4] == b"PSR1"
                if delta and packet[:4] == b"PSD1":
                    magic = b"PSE1" if last else b"PSD1"
                elif last:
                    magic = packet[:4]
                else:
                    magic = b"PSK1" if delta else b"PSS1"
                async with asyncio.timeout(1.5):
                    # Allow the TLS terminator to flush small records. Large
                    # writes can require a contiguous 16 KiB receive buffer
                    # while both the LCD and DEFLATE decoder are live.
                    wire = memoryview(magic + packet[4:])
                    # Keep delta records small while the C3 display and
                    # network are active on the same heap.
                    chunk = 2048 if mode == "psd2" else 3072
                    for offset in range(0, len(wire), chunk):
                        if offset:
                            await asyncio.sleep(0.002)
                        await response.write(wire[offset:offset + chunk])
                if last:
                    break
                previous = str(int.from_bytes(frame[12:16], "little"))
                await asyncio.sleep(max(0, sent + 0.064 - loop.time()))
                if request.transport is None or request.transport.is_closing() or not entity.available:
                    break
                frame = await entity.async_wide_frame(previous)
            await response.write_eof()
        except (ConnectionError, TimeoutError, OSError, ValueError, HomeAssistantError):
            response.force_close()
        return response


async def async_setup(hass: HomeAssistant) -> None:
    """Register one endpoint shared by all bridge config entries."""
    hass.data.setdefault(DATA_KEY, {})
    if not hass.data.get(REGISTERED_KEY):
        hass.http.register_view(NativeImageView(hass))
        hass.data[REGISTERED_KEY] = True
