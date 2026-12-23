"""Pure validation shared by configuration flows and tests. Never formats credentials."""

from __future__ import annotations
import re
import ipaddress
from urllib.parse import urlsplit
from .const import MAX_PRINTERS


class ProfileError(ValueError):
    """A stable, non-secret error code suitable for the frontend."""


def valid_hostname(value: str, max_length: int = 63) -> bool:
    """Match the firmware's ASCII DNS/IPv4 host rules without resolving it."""
    if (
        not isinstance(value, str)
        or not 1 <= len(value) <= max_length
        or not value.isascii()
        or value.startswith(".")
        or value.endswith(".")
    ):
        return False
    if "." in value and all(c.isdigit() or c == "." for c in value):
        parts = value.split(".")
        return len(parts) == 4 and all(
            1 <= len(part) <= 3 and part.isdigit() and int(part) <= 255
            for part in parts
        )
    return all(
        re.fullmatch(r"[a-zA-Z0-9](?:[a-zA-Z0-9-]{0,61}[a-zA-Z0-9])?", part)
        for part in value.split(".")
    )


def validate_origin(value: str) -> str:
    if not isinstance(value, str):
        raise ProfileError("invalid_url")
    value = value.strip(" \t\r\n\f\v")
    if not value or len(value) > 191 or any(not 0x21 <= ord(c) <= 0x7E for c in value):
        raise ProfileError("invalid_url")
    value = value.removesuffix("/")
    try:
        parts = urlsplit(value)
        if (
            not parts.hostname
            or parts.port is not None
            and not 1 <= parts.port <= 65535
        ):
            raise ValueError
    except (ValueError, AttributeError):
        raise ProfileError("invalid_url") from None
    if (
        parts.scheme not in ("http", "https")
        or parts.path
        or parts.query
        or parts.fragment
        or parts.username
        or parts.password
        or any(c in value for c in "?#@\\")
    ):
        raise ProfileError("invalid_url")
    host = parts.hostname
    if ":" in host:
        # Firmware supports plain bracketed IPv6, without scope IDs or embedded IPv4.
        try:
            if "%" in host or "." in host:
                raise ValueError
            ipaddress.IPv6Address(host)
        except ValueError:
            raise ProfileError("invalid_url") from None
        host = f"[{host}]"
    elif not valid_hostname(host, 253):
        raise ProfileError("invalid_url")
    authority = parts.netloc
    if authority.endswith(":"):
        raise ProfileError("invalid_url")
    port = ":" + authority.rsplit(":", 1)[1] if parts.port is not None else ""
    if port and (len(port) > 6 or not port[1:].isdigit()):
        raise ProfileError("invalid_url")
    if authority.lower() != host.lower() + port:
        raise ProfileError("invalid_url")
    return parts.scheme + "://" + host + port


def infer_prefix(entities: list[str], backend: int) -> str:
    suffix = "_current_print_state" if backend == 1 else "_print_status"
    matches = [
        entity[7 : -len(suffix)]
        for entity in entities
        if entity.startswith("sensor.") and entity.endswith(suffix)
    ]
    if len(matches) != 1:
        raise ProfileError("ambiguous_printer")
    prefix = matches[0]
    companion = "_progress" if backend == 1 else "_print_progress"
    if "sensor." + prefix + companion not in entities:
        raise ProfileError("renamed_entities")
    return prefix


def validate_profile(slot: int, data: dict, other: dict) -> dict:
    if (
        not isinstance(slot, int)
        or isinstance(slot, bool)
        or not 1 <= slot <= MAX_PRINTERS
    ):
        raise ProfileError("invalid_slot")
    p = dict(data)
    p["name"] = str(p.get("name", "")).strip() or f"Printer {slot}"
    if not re.fullmatch(r"[ -~]{1,24}", p["name"]):
        raise ProfileError("invalid_name")
    if isinstance(p.get("backend"), bool) or p.get("backend") not in (0, 1, 2):
        raise ProfileError("invalid_backend")
    for key in (
        "prefix",
        "host",
        "serial",
        "access_code",
        "cover_entity",
        "camera_entity",
        "light_entity",
        "download_entity",
    ):
        p[key] = str(p.get(key, "")).strip()
    p["serial"] = p["serial"].upper()
    p["host"] = p["host"].lower()
    p["ams"] = str(p.get("ams", "AUTO")).strip() or "AUTO"
    if p["prefix"] and not re.fullmatch(r"[a-z0-9_]{1,63}", p["prefix"]):
        raise ProfileError("invalid_prefix")
    for key, domains in (
        ("cover_entity", "image|camera"),
        ("camera_entity", "camera"),
        ("download_entity", "sensor"),
        ("light_entity", "light|switch"),
    ):
        if p[key] and (
            len(p[key]) > 127
            or not re.fullmatch(r"(?:" + domains + r")\.[a-z0-9_]+", p[key])
        ):
            raise ProfileError("invalid_entity")
    if p.get("enabled", True):
        if p["backend"] == 2:
            if (
                not valid_hostname(p["host"])
                or not re.fullmatch(r"[A-Z0-9]{1,32}", p["serial"])
                or not re.fullmatch(r"[!-~]{1,32}", p["access_code"])
            ):
                raise ProfileError("missing_lan_settings")
        elif not p["prefix"]:
            raise ProfileError("missing_printer")
        for key, old in other.items():
            if str(key) == str(slot) or not old.get("enabled", True):
                continue
            if (
                p["prefix"]
                and old.get("prefix") == p["prefix"]
                or p["backend"] == 2
                and old.get("backend") == 2
                and old.get("serial", "").upper() == p["serial"]
            ):
                raise ProfileError("duplicate_printer")
    p["dual"] = bool(p.get("dual", False)) and p["backend"] != 1
    p["enabled"] = bool(p.get("enabled", True))
    return p


def action_payload(slot: int, profile: dict, origin: str, bridge_cover: str) -> dict:
    """Only this payload crosses the encrypted ESPHome API; credentials stay out of states."""
    return {
        "slot": slot,
        "enabled": profile["enabled"],
        "backend": profile["backend"],
        "name": profile["name"],
        "prefix": profile["prefix"],
        "dual": profile["dual"],
        "ams": profile["ams"],
        "host": profile["host"],
        "serial": profile["serial"],
        "access_code": profile["access_code"],
        "keep_access_code": False,
        "ha_base_url": origin,
        "cover_entity": bridge_cover if profile["cover_entity"] else "",
        "camera_entity": profile["camera_entity"],
        "download_entity": profile["download_entity"],
    }
