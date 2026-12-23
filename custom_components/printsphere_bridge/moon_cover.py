"""Read a Moonraker job preview even when its HA thumbnail camera is idle."""
import asyncio
import json
from pathlib import PurePosixPath
from urllib.parse import quote

from aiohttp import ClientError
from yarl import URL


async def job_cover(get):
    stats = (await get("/printer/objects/query?print_stats"))["status"]["print_stats"]
    filename = stats.get("filename")
    if not filename:
        if stats.get("state") in ("printing", "paused"):
            return None
        jobs = (await get("/server/history/list?limit=1"))["jobs"]
        if not jobs or jobs[0].get("exists") is False:
            return None
        filename = jobs[0]["filename"]
    if not filename or filename.startswith("/") or ".." in filename.split("/"):
        return None
    meta = await get("/server/files/metadata?filename=" + quote(filename, safe=""))
    images = sorted(meta.get("thumbnails", []),
                    key=lambda t: int(t.get("width", 0)) * int(t.get("height", 0)),
                    reverse=True)
    for item in images[:8]:
        rel = item.get("relative_path") or ""
        if (not rel.startswith(".thumbs/") or ".." in rel.split("/") or "\\" in rel
                or not rel.lower().endswith((".png", ".jpg", ".jpeg", ".webp"))):
            continue
        path = PurePosixPath(filename).parent / rel
        try:
            data = await get("/server/files/gcodes/" + quote(str(path)), binary=True)
        except ClientError:
            continue
        if data:
            return data
    return None


async def moon_cover(hass, entity_id):
    from homeassistant.helpers import entity_registry as er
    from homeassistant.helpers.aiohttp_client import async_get_clientsession

    record = er.async_get(hass).async_get(entity_id)
    if not record or record.platform != "moonraker" or not record.config_entry_id:
        return None
    entry = hass.config_entries.async_get_entry(record.config_entry_id)
    if not entry or entry.domain != "moonraker":
        return None
    config = entry.data
    try:
        base = URL.build(scheme="https" if config.get("tls") else "http",
                         host=config["url"], port=int(config.get("port", 7125)))
        headers = {"X-Api-Key": config["api_key"]} if config.get("api_key") else {}
        session = async_get_clientsession(hass)

        async def get(path, binary=False):
            async with session.get(str(base) + path, headers=headers,
                                   allow_redirects=False) as response:
                response.raise_for_status()
                if response.status != 200:
                    raise ValueError("Unexpected Moonraker response")
                limit = 8_388_608 if binary else 1_048_576
                data = bytearray()
                async for chunk in response.content.iter_chunked(65536):
                    if len(data) + len(chunk) > limit:
                        raise ValueError("Oversized Moonraker response")
                    data.extend(chunk)
                return bytes(data) if binary else json.loads(data)["result"]

        async with asyncio.timeout(5):
            return await job_cover(get)
    except (TimeoutError, ClientError, KeyError, TypeError, ValueError, AttributeError):
        return None
