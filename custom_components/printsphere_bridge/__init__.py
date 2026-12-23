"""Home Assistant UI for a PrintSphere ESP32; telemetry can remain fully LAN-direct."""

from homeassistant.const import Platform
from pathlib import Path
from homeassistant.components.http import StaticPathConfig
from homeassistant.components import panel_custom
from . import media
from .builder import sync_builder

PLATFORMS = [Platform.IMAGE, Platform.CAMERA]


async def async_setup_entry(hass, entry):
    await media.async_setup(hass)
    await hass.config_entries.async_forward_entry_setups(entry, PLATFORMS)
    entry.async_on_unload(entry.add_update_listener(_reload))
    return True


async def _reload(hass, entry):
    await hass.config_entries.async_reload(entry.entry_id)


async def async_unload_entry(hass, entry):
    return await hass.config_entries.async_unload_platforms(entry, PLATFORMS)


async def async_setup(hass, config):
    await hass.async_add_executor_job(sync_builder, hass.config.path("esphome"))
    path = "/printsphere_bridge/panel.js"
    await hass.http.async_register_static_paths(
        [StaticPathConfig(path, str(Path(__file__).with_name("panel.js")), False)]
    )
    await panel_custom.async_register_panel(
        hass,
        "printsphere",
        "printsphere-panel",
        sidebar_title="PrintSphere",
        sidebar_icon="mdi:printer-3d",
        module_url=path + "?v=4135",
        require_admin=True,
    )
    return True
