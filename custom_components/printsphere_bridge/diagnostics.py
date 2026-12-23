"""Do not export access codes, hosts, serials, URLs or media tokens."""


async def async_get_config_entry_diagnostics(hass, entry):
    profiles = entry.options.get("printers", {})
    return {
        "version": "4.13.1",
        "profiles": [
            {
                "slot": key,
                "enabled": p.get("enabled", False),
                "backend": p.get("backend"),
                "dual": p.get("dual", False),
                "has_access_code": bool(p.get("access_code")),
                "has_cover": bool(p.get("cover_entity")),
            }
            for key, p in profiles.items()
        ],
    }
