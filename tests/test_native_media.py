#!/usr/bin/env python3
"""Exercise real Pillow transforms and bridge authentication with small HA stubs.

This verifies endpoint/entity logic and output framing. It does not replace a
live Home Assistant or ESP32 networking test.
"""
import asyncio
import importlib.util
from io import BytesIO
from pathlib import Path
import struct
import sys
import types
import unittest
from unittest.mock import patch
import zlib
from collections import deque
from datetime import datetime, timezone

from aiohttp import web
from PIL import Image

ROOT = Path(__file__).resolve().parents[1]
COMPONENT = ROOT / "custom_components/printsphere_bridge"


def module(name):
    value = types.ModuleType(name)
    value.__path__ = []
    sys.modules[name] = value
    return value


for name in (
    "homeassistant", "homeassistant.components", "homeassistant.components.http",
    "homeassistant.components.image", "homeassistant.components.camera", "homeassistant.core",
    "homeassistant.config_entries", "homeassistant.exceptions", "homeassistant.helpers",
    "homeassistant.helpers.entity", "homeassistant.helpers.entity_platform",
    "homeassistant.helpers.event", "homeassistant.util", "homeassistant.util.dt", "printsphere_bridge",
):
    module(name)


class HAError(Exception):
    pass


class Entity:
    def __init__(self, hass, verify_ssl=False):
        assert verify_ssl
        self.access_tokens = deque(["previous-token", "current-token"], maxlen=2)
        self.removers = []
        self.writes = 0

    async def async_added_to_hass(self):
        pass

    async def async_will_remove_from_hass(self):
        pass

    def async_on_remove(self, call):
        self.removers.append(call)

    def async_write_ha_state(self):
        self.writes += 1


sys.modules["homeassistant.components.http"].KEY_AUTHENTICATED = "authenticated"
sys.modules["homeassistant.components.http"].HomeAssistantView = object
sys.modules["homeassistant.core"].HomeAssistant = object
sys.modules["homeassistant.core"].callback = lambda callback: callback
sys.modules["homeassistant.config_entries"].ConfigEntry = object
sys.modules["homeassistant.exceptions"].HomeAssistantError = HAError
sys.modules["homeassistant.components.image"].ImageEntity = Entity
sys.modules["homeassistant.helpers.entity"].DeviceInfo = dict
sys.modules["homeassistant.helpers.entity_platform"].AddEntitiesCallback = object
sys.modules["homeassistant.helpers.event"].async_track_state_change_event = lambda *a, **k: lambda: None
sys.modules["homeassistant.helpers.event"].async_track_time_interval = lambda *a, **k: lambda: None
sys.modules["homeassistant.util.dt"].utcnow = lambda: datetime.now(timezone.utc)
sys.modules["homeassistant.util"].dt = sys.modules["homeassistant.util.dt"]


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    value = importlib.util.module_from_spec(spec)
    sys.modules[name] = value
    spec.loader.exec_module(value)
    return value


media = load("printsphere_bridge.media", COMPONENT / "media.py")
moon = load("printsphere_bridge.moon_cover", COMPONENT / "moon_cover.py")
images = load("printsphere_bridge.image", COMPONENT / "image.py")


class MoonTests(unittest.IsolatedAsyncioTestCase):
    async def test_job_selection(self):
        stats = {"state": "standby", "filename": ""}
        paths = []

        async def get(path, binary=False):
            paths.append(path)
            if binary:
                return b"preview"
            if "objects" in path:
                return {"status": {"print_stats": stats}}
            if "history" in path:
                return {"jobs": [{"filename": "nested/a b.3mf"}]}
            return {"thumbnails": [
                {"width": 32, "height": 32, "relative_path": ".thumbs/small.png"},
                {"width": 512, "height": 512, "size": 0, "relative_path": ".thumbs/a b/plate.png"},
            ]}

        self.assertEqual(await moon.job_cover(get), b"preview")
        self.assertEqual(paths[-1], "/server/files/gcodes/nested/.thumbs/a%20b/plate.png")
        stats.update(state="paused")
        self.assertIsNone(await moon.job_cover(get))
        stats.update(state="cancelled", filename="job.gcode")
        paths.clear()
        self.assertEqual(await moon.job_cover(get), b"preview")
        self.assertNotIn("history", "".join(paths))
        self.assertEqual(paths[-1], "/server/files/gcodes/.thumbs/a%20b/plate.png")


def png(width=400, height=300, mode="RGB", color=(32, 144, 224)):
    out = BytesIO()
    Image.new(mode, (width, height), color).save(out, "PNG")
    return out.getvalue()


class Request(dict):
    def __init__(self, token="current-token", size="128", authenticated=False, bearer=False):
        super().__init__(authenticated=authenticated)
        self.query = {"token": token, "size": size}
        self.headers = {"Authorization": "Bearer fixture"} if bearer else {}


class Hass:
    def __init__(self):
        self.data = {}
        self.views = []
        self.http = types.SimpleNamespace(register_view=self.views.append)
        self.states = types.SimpleNamespace(get=lambda entity: types.SimpleNamespace(state="2026-12-09T00:00:00") if entity in ("image.original", "camera.original") else None)
        self.reads = 0
        self.source = png()
        self.executors = 0
        self.during_read = None
        self.during_executor = None

    async def async_add_executor_job(self, function, *args):
        self.executors += 1
        result = await asyncio.to_thread(function, *args)
        if self.during_executor:
            self.during_executor()
        return result

    async def fetch(self, hass, source, **kwargs):
        self.reads += 1
        if self.during_read:
            self.during_read()
        return types.SimpleNamespace(content=self.source)


class TransformTests(unittest.TestCase):
    def test_camera_wire_roundtrip(self):
        import zlib
        raw = media.pack_pixels(bytes(range(256)) * 171, 152, 96)
        wire = media.deflate_camera(raw)
        self.assertEqual(wire[:8], b"PSZ1" + raw[4:8])
        self.assertEqual(int.from_bytes(wire[8:12], "little"), len(wire)-16)
        self.assertEqual(wire[12:16], raw[12:16])
        self.assertEqual(zlib.decompress(wire[16:], -15), raw[16:])
        self.assertEqual(media.deflate_camera(wire), wire)

    def test_all_sizes_crc_and_rgb565_order(self):
        for size in (48, 64, 96, 128):
            value = media.transform_image(png(), size)
            magic, width, height, length, crc = struct.unpack("<4sHHII", value.native[:16])
            self.assertEqual((magic, width, height, length), (b"PSR1", size, size, size * size * 2))
            self.assertEqual(zlib.crc32(value.native[16:]), crc)
            pixel = struct.unpack_from("<H", value.native, 16 + (size // 2 * size + size // 2) * 2)[0]
            self.assertEqual(pixel, ((32 >> 3) << 11) | ((144 >> 2) << 5) | (224 >> 3))
            preview = Image.open(BytesIO(value.jpeg))
            self.assertEqual(preview.size, (size, size))
            self.assertFalse(preview.info.get("progressive", False))

    def test_transparency_padded_background(self):
        value = media.transform_image(png(100, 50, "RGBA", (255, 0, 0, 0)), 64)
        pixels = value.native[16:]
        background = struct.pack("<H", (8 >> 2) << 5 | (16 >> 3))
        self.assertEqual(pixels, background * (64 * 64))

    def test_corrupt_and_bounded_inputs(self):
        for body, size in ((b"not image", 64), (png(), 65), (b"X" * (media.MAX_SOURCE_BYTES + 1), 64), (png(4097, 4097), 64)):
            with self.assertRaises(ValueError):
                media.transform_image(body, size)

    def test_progressive_jpeg_reencoded_baseline(self):
        source = BytesIO()
        Image.new("RGB", (512, 256), (12, 44, 120)).save(source, "JPEG", progressive=True)
        result = media.transform_image(source.getvalue(), 128)
        self.assertFalse(Image.open(BytesIO(result.jpeg)).info.get("progressive", False))

    def test_prepared_source_is_bounded_and_validated(self):
        prepared = media.prepare_image(png(2048, 1536))
        self.assertEqual((prepared.width, prepared.height), (128, 96))
        self.assertLessEqual(len(prepared.rgba), 128 * 128 * 4)
        self.assertEqual(len(prepared.rgba), prepared.width * prepared.height * 4)
        for invalid in (
            media.PreparedImage(129, 128, b""),
            media.PreparedImage(128, 128, b"bad"),
            media.PreparedImage(0, 1, b""),
        ):
            with self.assertRaises(ValueError):
                media.render_prepared(invalid, 48)


class BridgeTests(unittest.IsolatedAsyncioTestCase):
    async def asyncSetUp(self):
        self.hass = Hass()
        self.entry = types.SimpleNamespace(entry_id="abcdef123456", options={"printers": {"1": {"enabled": True, "cover_entity": "image.original"}}})
        sys.modules["homeassistant.components.image"].async_get_image = self.hass.fetch
        sys.modules["homeassistant.components.camera"].async_get_image = self.hass.fetch
        self.entity = images.BridgeThumbnail(self.hass, self.entry, 1)
        await media.async_setup(self.hass)
        await self.entity.async_added_to_hass()
        self.view = media.NativeImageView(self.hass)

    async def test_delta_stream(self):
        from aiohttp.test_utils import TestClient, TestServer
        frames = [media.pack_pixels(bytes([0,0,0])*i + bytes([255,255,255])*(152*96-i),152,96)
                  for i in range(0,10000,500)]
        pending = iter(frames[1:])
        async def next_frame(previous):
            return next(pending)
        entity = types.SimpleNamespace(available=True,async_wide_frame=next_frame)
        async def stream(request):
            return await self.view._stream(request,entity,frames[0])
        app=web.Application()
        app.router.add_get("/",stream)
        async with TestClient(TestServer(app)) as client:
            for mode, limit in (("psd1",10),("psd2",20)):
                pending = iter(frames[1:])
                async with client.get("/",headers={"X-PrintSphere-Stream":mode}) as resp:
                    for i, frame in enumerate(frames[:limit]):
                        h=await resp.content.readexactly(16)
                        self.assertEqual(h[:4], b"PSK1" if i==0 else b"PSE1" if i==limit-1 else b"PSD1")
                        self.assertEqual(h[12:],frame[12:16])
                        payload=await resp.content.readexactly(int.from_bytes(h[8:12],"little"))
                        if i:
                            self.assertEqual(payload,media.delta_camera(frames[i-1],frame)[16:])
                    self.assertEqual(await resp.content.read(),b"")

    async def test_stream_is_bounded_and_pixel_exact(self):
        from aiohttp.test_utils import TestClient, TestServer
        import random
        rng = random.Random(13)
        frames = [media.pack_pixels(rng.randbytes(152*48*3)*2,152,96) for i in range(10)]
        self.assertGreater(len(media.deflate_camera(frames[0])), 3*3072)
        sent = [frames[0]]
        async def next_frame(previous):
            self.assertEqual(previous, str(int.from_bytes(sent[-1][12:16], "little")))
            sent.append(frames[len(sent)])
            return sent[-1]
        entity = types.SimpleNamespace(available=True,async_wide_frame=next_frame)
        async def stream(request):
            return await self.view._stream(request,entity,frames[0])
        app=web.Application()
        app.router.add_get("/",stream)
        async with TestClient(TestServer(app)) as client:
            async with client.get("/") as response:
                self.assertEqual(response.headers.get("Transfer-Encoding"), "chunked")
                for index, frame in enumerate(frames):
                    header = await response.content.readexactly(16)
                    self.assertEqual(header[:4], b"PSS1" if index<9 else b"PSZ1")
                    self.assertEqual(header[4:8],frame[4:8])
                    self.assertEqual(header[12:],frame[12:16])
                    packet = await response.content.readexactly(int.from_bytes(header[8:12],"little"))
                    self.assertEqual(zlib.decompress(packet,-15),frame[16:])
                self.assertEqual(await response.content.read(), b"")

    async def test_idle_alert_cover(self):
        from tempfile import TemporaryDirectory
        key = "a1_123456789012345"
        source = "image." + key + "_cover_image"
        status = "sensor." + key + "_print_status"
        self.entry.options["printers"]["1"]["cover_entity"] = source
        self.hass.states = {source: types.SimpleNamespace(state="unavailable"),
                            status: types.SimpleNamespace(state="idle")}
        with TemporaryDirectory() as directory:
            folder = Path(directory)
            (folder / (key + "_20261217T182757339947.png")).write_bytes(png())
            (folder / "a1_123456789012346_20261218T182757339947.png").write_bytes(b"wrong")
            with patch.object(images, "Path", return_value=folder):
                await self.entity.async_added_to_hass()
            self.assertTrue(self.entity.available)
            self.assertTrue((await self.entity.async_thumbnail(128)).jpeg)
            self.hass.states[status].state = "running"
            self.entity._source_changed(None)
            self.assertFalse(self.entity.available)
            self.hass.states[status].state = "idle"
            self.assertFalse(self.entity.available)

    async def test_registration_and_10_slots(self):
        await media.async_setup(self.hass)
        self.assertEqual(len(self.hass.views), 1)
        added = []
        await images.async_setup_entry(self.hass, self.entry, added.extend)
        self.assertEqual(len(added), 10)
        self.assertEqual(len({entity._attr_unique_id for entity in added}), 10)
        self.assertEqual(added[-1]._attr_unique_id, "abcdef123456_p10_cover")
        self.assertEqual(added[-1].entity_id, "image.printsphere_abcdef12_p10_cover")
        self.assertIn("?token=current-token", self.entity.extra_state_attributes["printsphere_rgb565_url"])

    async def test_auth_current_previous_and_ha_session(self):
        for request in (Request(), Request(token="previous-token"), Request(token="", authenticated=True)):
            result = await self.view.get(request, self.entity.entity_id)
            self.assertEqual(result.content_type, media.CONTENT_TYPE)
            self.assertEqual(len(result.body), 16 + 128 * 128 * 2)
        self.assertEqual(self.hass.reads, 1)  # Shared cache, not three source requests.

    async def test_camera_native(self):
        from unittest.mock import patch
        import io
        src=Image.new("RGB",(640,360),"red")
        src.paste("green",(140,0,500,360))
        buf=io.BytesIO()
        src.save(buf,"PNG")
        async def read(hass,entity_id):
            self.assertEqual(entity_id,"camera.test")
            return types.SimpleNamespace(content=buf.getvalue())
        helper=types.SimpleNamespace(get_camera_from_entity_id=lambda h,e:types.SimpleNamespace(available=True,access_tokens=["camera-only"]))
        with patch.dict(sys.modules,{"homeassistant.components.camera.helper":helper}),patch.object(sys.modules["homeassistant.components.camera"],"async_get_image",read):
            with self.assertRaises(web.HTTPForbidden):
                await self.view.get(Request(size="152"),"camera.test")
            result=await self.view.get(Request(token="camera-only",size="152"),"camera.test")
            req=Request(token="camera-only",size="152")
            req.query["view"]="wide"
            wide=(await self.view.get(req,"camera.test")).body
            self.assertEqual(len(wide),16+152*96*2)
            self.assertEqual(struct.unpack("<4sHHII",wide[:16]),(b"PSR1",152,96,29184,zlib.crc32(wide[16:])))
            self.assertEqual(wide[16:18],bytes([0,248]))
            self.assertEqual(len(result.body),16+152*152*2)
            self.assertLess(len(result.body),49152)
            self.assertEqual(result.body[16:18],result.body[-2:])
            center=16+2*(76*152+76)
            self.assertEqual(result.body[center:center+2],bytes([0,4]))

    async def test_bad_token_unknown_and_size_never_fetch(self):
        for request, entity, expected in (
            (Request(token="wrong"), self.entity.entity_id, web.HTTPForbidden),
            (Request(token="wrong", bearer=True), self.entity.entity_id, web.HTTPUnauthorized),
            (Request(), "image.arbitrary", web.HTTPForbidden),
            (Request(authenticated=True), "image.arbitrary", web.HTTPNotFound),
            (Request(size="5000"), self.entity.entity_id, web.HTTPBadRequest),
        ):
            with self.assertRaises(expected):
                await self.view.get(request, entity)
        self.assertEqual(self.hass.reads, 0)

    async def test_state_invalidation_and_executor(self):
        first = await self.entity.async_thumbnail(64)
        second = await self.entity.async_thumbnail(64)
        self.assertIs(first, second)
        self.entity._source_changed(None)
        third = await self.entity.async_thumbnail(64)
        self.assertEqual(first.native, third.native)
        self.assertEqual(self.hass.reads, 2)
        self.assertEqual(self.hass.executors, 2)

    async def test_center_cover_and_concurrent_requests_share_original(self):
        with patch.object(media, "prepare_image", wraps=media.prepare_image) as decode:
            center, cover, repeated = await asyncio.gather(
                self.entity.async_thumbnail(48),
                self.entity.async_thumbnail(128),
                self.entity.async_thumbnail(48),
            )
        self.assertEqual(self.hass.reads, 1)
        self.assertEqual(decode.call_count, 1)
        self.assertEqual(self.hass.executors, 2)
        self.assertIs(center, repeated)
        self.assertEqual(len(center.native), 16 + 48 * 48 * 2)
        self.assertEqual(len(cover.native), 16 + 128 * 128 * 2)
        self.assertLessEqual(len(self.entity._prepared.rgba), 65536)

    async def test_source_option_change_cannot_hit_old_cache(self):
        before = await self.entity.async_thumbnail(48)
        # The options object changes before HA completes its entity reload.
        # No state event from the old source is required to invalidate it.
        self.entry.options["printers"]["1"]["cover_entity"] = "camera.original"
        self.hass.source = png(color=(224, 32, 16))
        after = await self.entity.async_thumbnail(48)
        self.assertNotEqual(before.native, after.native)
        self.assertEqual(self.hass.reads, 2)

    async def test_new_size_does_not_extend_original_ttl(self):
        clock = [100.0]
        with patch.object(images, "time", types.SimpleNamespace(monotonic=lambda: clock[0])):
            await self.entity.async_thumbnail(48)
            clock[0] = 159.0
            await self.entity.async_thumbnail(128)
            self.assertEqual(self.hass.reads, 1)
            clock[0] = 161.0
            await self.entity.async_thumbnail(128)
        self.assertEqual(self.hass.reads, 2)

    async def test_inflight_derivative_update_not_published(self):
        await self.entity.async_thumbnail(48)
        self.hass.during_executor = lambda: self.entity._source_changed(None)
        with self.assertRaises(HAError):
            await self.entity.async_thumbnail(128)
        self.assertFalse(self.entity._cache)
        self.assertIsNone(self.entity._prepared)
        self.assertEqual(self.hass.reads, 1)

    async def test_unsupported_direct_size_never_fetches(self):
        with self.assertRaises(ValueError):
            await self.entity.async_thumbnail(512)
        self.assertEqual(self.hass.reads, 0)

    async def test_inflight_update_not_published(self):
        self.hass.during_read = lambda: self.entity._source_changed(None)
        with self.assertRaises(HAError):
            await self.entity.async_thumbnail(64)
        self.assertFalse(self.entity._cache)
        self.assertIsNone(self.entity._prepared)

    async def test_disabled_or_recursive_source(self):
        self.entry.options["printers"]["1"]["enabled"] = False
        with self.assertRaises(web.HTTPServiceUnavailable):
            await self.view.get(Request(), self.entity.entity_id)
        self.entry.options["printers"]["1"].update(enabled=True, cover_entity=self.entity.entity_id)
        self.assertFalse(self.entity.available)
        self.assertEqual(self.entity.source, "")
        self.assertEqual(self.hass.reads, 0)

    async def test_remove_invalidates_entity_and_cache(self):
        await self.entity.async_thumbnail(64)
        await self.entity.async_will_remove_from_hass()
        self.assertFalse(self.entity.available)
        self.assertFalse(self.entity._cache)
        with self.assertRaises(web.HTTPForbidden):
            await self.view.get(Request(), self.entity.entity_id)

    async def test_camera_refresh_stamp_without_fetch(self):
        self.entry.options["printers"]["1"]["cover_entity"] = "camera.original"
        self.entity._source_changed(None)
        await self.entity.async_thumbnail(48)
        self.assertEqual(self.hass.reads, 1)
        self.entity._source_changed(None)
        self.assertEqual(self.hass.reads, 1)
        self.assertEqual(len((await self.entity.async_thumbnail(48)).native), 16 + 48 * 48 * 2)


if __name__ == "__main__":
    unittest.main(verbosity=2)
