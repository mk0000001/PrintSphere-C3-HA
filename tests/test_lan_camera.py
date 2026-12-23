import asyncio, sys, unittest
from enum import IntFlag
from pathlib import Path
from types import ModuleType

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_bridge_flow import module, importlib

module("homeassistant.components")
cam = module("homeassistant.components.camera")
cam.Camera = object


class Feature(IntFlag):
    STREAM = 2


cam.CameraEntityFeature = Feature
lan = importlib.import_module("bridge_flow_test_package.camera")


class CameraTests(unittest.IsolatedAsyncioTestCase):
    async def test_moonraker_latest_frame(self):
        from types import SimpleNamespace
        from unittest.mock import patch
        import time
        camera = lan.LanCamera("entry", 4, {"backend": 1, "enabled": True,
                                           "camera_entity": "camera.q2"})
        camera._moon_camera = lambda: SimpleNamespace(_mjpeg_url="http://printer.local/webcam/")
        camera.hass = SimpleNamespace(async_add_executor_job=asyncio.to_thread)
        camera._watch_until = time.monotonic()+3
        class Stream:
            status, content_type = 200, "multipart/x-mixed-replace"
            async def __aenter__(self):
                self.content = self
                return self
            async def __aexit__(self, *args):
                pass
            async def iter_any(self):
                yield b"headers\r\n\xff"
                yield b"\xd8old\xff\xd9\r\n\xff\xd8fresh\xff\xd9"
                camera._watch_until = 0
                yield b"end"
        def convert(data, size, wide):
            self.assertEqual((data, size, wide), (b"\xff\xd8fresh\xff\xd9", 152, True))
            return bytes(29200)
        with patch.dict(sys.modules, {
            "bridge_flow_test_package.media": SimpleNamespace(camera_square=convert),
            "homeassistant.helpers.aiohttp_client": SimpleNamespace(
                async_get_clientsession=lambda hass: SimpleNamespace(get=lambda *a, **k: Stream()))
        }):
            await camera._moon_stream()
            self.assertEqual(camera._transport, "MJPEG latest")
            self.assertEqual(len(camera._latest[2]), 29200)

    async def test_continuous_reader(self):
        from types import SimpleNamespace
        from unittest.mock import AsyncMock, Mock, patch
        import time
        camera=lan.LanCamera("entry",6,{"enabled":True,"backend":1,"creality_entry":"k2"})
        camera.entity_id="camera.p6"
        provider=SimpleNamespace(_url="managed",_update_stream_source=AsyncMock())
        camera.hass=SimpleNamespace(config_entries=SimpleNamespace(
            async_entries=lambda domain:[SimpleNamespace(runtime_data=provider)]))
        camera._watch_until=time.monotonic()+6
        async def read(size):
            self.assertEqual(size,43776)
            camera._watch_until=0
            return bytes(size)
        proc=SimpleNamespace(returncode=None,stdout=SimpleNamespace(readexactly=read),
            terminate=Mock(),communicate=AsyncMock())
        def pack(data,w,h):
            self.assertEqual((w,h),(152,96))
            return bytes(16+w*h*2)
        with patch.dict(sys.modules,{
            "bridge_flow_test_package.media":SimpleNamespace(pack_pixels=pack),
            "homeassistant.components.go2rtc.util":SimpleNamespace(get_camera_identifier=lambda c:"cam6"),
            "homeassistant.components.go2rtc.const":SimpleNamespace(HA_MANAGED_URL="managed")}), patch.object(
            asyncio,"create_subprocess_exec",AsyncMock(return_value=proc)) as spawn:
            await camera._continuous()
            self.assertIn("rtsp://127.0.0.1:18554/cam6",spawn.await_args.args)
            self.assertEqual(len(camera._latest[2]),29200)
            self.assertEqual(camera._transport,"continuous")
            proc.terminate.assert_called_once()
            proc.communicate.assert_awaited_once()

    async def test_display_latest(self):
        from types import SimpleNamespace
        from unittest.mock import patch
        import sys
        camera=lan.LanCamera("entry",6,{"enabled":True,"backend":1,"creality_entry":"k2"})
        camera.entity_id="camera.p6"
        tasks=[]
        def spawn(coro,name):
            tasks.append(asyncio.create_task(coro))
            return tasks[-1]
        async def transform(fn,data,*args):
            return bytes(12)+data
        frames=asyncio.Queue()
        camera.hass=SimpleNamespace(async_create_background_task=spawn,async_add_executor_job=transform)
        camera.async_camera_image=frames.get
        with patch.dict(sys.modules,{"bridge_flow_test_package.media":SimpleNamespace(camera_square=object())}):
            frames.put_nowait(bytes([1]))
            a,b=await asyncio.gather(camera.async_wide_frame(),camera.async_wide_frame())
            self.assertEqual(a,b)
            self.assertEqual(len(tasks),1)
            frames.put_nowait(bytes([2]))
            self.assertEqual((await camera.async_wide_frame("1"))[-1],2)
            camera._watch_until=0
            await asyncio.wait_for(tasks[0],1)
            self.assertIsNone(camera._latest)

    async def test_creality_server(self):
        from types import SimpleNamespace

        entry = SimpleNamespace(domain="moonraker", data={"url": "192.168.99.60"})
        camera = lan.LanCamera(
            "entry", 6, {"enabled": True, "backend": 1, "creality_entry": "k2"}
        )
        camera.hass = SimpleNamespace(
            config_entries=SimpleNamespace(async_get_entry=lambda key: entry)
        )
        self.assertFalse(camera.use_stream_for_stills)
        from unittest.mock import AsyncMock

        provider = SimpleNamespace(
            async_get_image=AsyncMock(side_effect=[TimeoutError(), b"frame"])
        )
        camera.hass.config_entries.async_entries = lambda domain: [
            SimpleNamespace(runtime_data=provider)
        ]
        for _ in range(2):
            self.assertEqual(await camera.async_camera_image(), b"frame")
        self.assertEqual(provider.async_get_image.await_count, 2)
        self.assertEqual(
            await camera.stream_source(),
            "webrtc:http://192.168.99.60:4409/creality-camera/call/webrtc_local#format=creality",
        )
        for bad in ["127.0.0.1", "8.8.8.8", "192.168.0.1:8000", "foo/bar"]:
            entry.data["url"] = bad
            self.assertIsNone(await camera.stream_source())

    async def test_h2c_snapshot(self):
        from types import SimpleNamespace as NS
        from unittest.mock import AsyncMock

        provider = NS(async_get_image=AsyncMock(return_value=b"jpeg"))
        camera = lan.LanCamera(
            "entry",
            1,
            dict(backend=2, host="h2c.local", access_code="example", lan_camera=True),
        )
        camera.hass = NS(
            config_entries=NS(async_entries=lambda domain: [NS(runtime_data=provider)])
        )
        self.assertFalse(camera.use_stream_for_stills)
        self.assertEqual(await camera.async_camera_image(128, 128), b"jpeg")
        provider.async_get_image.assert_awaited_once_with(camera, 640, 412)

    async def test_matched_lan_camera(self):
        from types import SimpleNamespace as NS
        from unittest.mock import AsyncMock, patch

        camera = lan.LanCamera(
            "entry",
            2,
            dict(
                backend=2,
                host="a1.local",
                access_code="example",
                lan_camera=True,
                jpeg_camera=True,
                serial="TEST",
            ),
        )
        entries = [NS(data=dict(serial="OTHER"), entry_id="other")]
        camera.hass = NS(
            config_entries=NS(async_entries=lambda domain: entries),
            states=NS(is_state=lambda e, s: s == "idle"),
        )
        entity = NS(
            entity_id="camera.local",
            domain="camera",
            platform="bambu_lab",
            disabled_by=None,
        )
        er = NS(
            async_get=lambda hass: None,
            async_entries_for_config_entry=lambda reg, e: (
                [entity] if e == "right" else []
            ),
        )
        jpeg = bytes.fromhex("ffd801ffd9")
        get = AsyncMock(return_value=NS(content=jpeg))
        with (
            patch.object(
                sys.modules["homeassistant.helpers"], "entity_registry", er, create=True
            ),
            patch.object(cam, "async_get_image", get, create=True),
        ):
            self.assertIsNone(await camera._shared_frame())
            entries.append(NS(data=dict(serial="test"), entry_id="right"))
            self.assertEqual(await camera.async_camera_image(), jpeg)
            get.assert_awaited_once_with(camera.hass, "camera.local")
            entries.append(entries[-1])
            self.assertIsNone(await camera._shared_frame())

    async def test_stream(self):
        profile = dict(
            backend=2,
            host="printer.local",
            access_code="a@b/x",
            serial="EXAMPLE",
            lan_camera=True,
        )
        c = lan.LanCamera("test", 1, profile)
        self.assertEqual(
            await c.stream_source(),
            "rtsps://bblp:a%40b%2Fx@printer.local:322/streaming/live/1",
        )
        self.assertIsNone(await lan.LanCamera("test", 2, {}).stream_source())
        self.assertIsNone(
            await lan.LanCamera(
                "test", 3, dict(profile, jpeg_camera=True)
            ).stream_source()
        )
        self.assertTrue(lan._camera_tls().check_hostname)
        self.assertGreater(lan._camera_tls().cert_store_stats()["x509"], 0)

    async def test_jpeg_reader_lifetime(self):
        from types import SimpleNamespace as NS
        from unittest.mock import AsyncMock, Mock, patch

        camera = lan.LanCamera(
            "entry",
            2,
            dict(
                backend=2,
                host="a1.local",
                access_code="example",
                lan_camera=True,
                jpeg_camera=True,
                serial="TEST",
            ),
        )
        camera.entity_id = "camera.test"
        camera.hass = NS(
            async_create_background_task=lambda coro, name: asyncio.create_task(
                coro, name=name
            ),
            async_add_executor_job=AsyncMock(return_value=object()),
        )
        camera._shared_frame = AsyncMock(return_value=None)
        reader = asyncio.StreamReader()
        writer = Mock()
        writer.drain = AsyncMock()
        jpeg = bytes.fromhex("ffd801ffd9")
        with patch.object(
            asyncio, "open_connection", AsyncMock(return_value=(reader, writer))
        ) as connect:
            waiting = asyncio.create_task(camera.async_camera_image())
            while not writer.drain.called:
                await asyncio.sleep(0.001)
            waiting.cancel()
            with self.assertRaises(asyncio.CancelledError):
                await waiting
            reader.feed_data(len(jpeg).to_bytes(16, "little") + jpeg)
            self.assertEqual(
                await asyncio.wait_for(camera.async_camera_image(), 1), jpeg
            )
            connect.assert_awaited_once()
            camera._reader_task.cancel()
            await asyncio.gather(camera._reader_task, return_exceptions=True)
            writer.close.assert_called_once()

    async def test_frames(self):
        for size, body in [(5, b"\xff\xd8a\xff\xd9"), (4, b"1234"), (3000000, b"")]:
            r = asyncio.StreamReader()
            r.feed_data(size.to_bytes(16, "little") + body)
            r.feed_eof()
            if size == 5:
                self.assertEqual(await lan.read_frame(r), body)
            else:
                with self.assertRaises(ValueError):
                    await lan.read_frame(r)


if __name__ == "__main__":
    unittest.main()
