"""Ten independent printer profiles; masked access-code entry with no secret sensor."""

from __future__ import annotations
from copy import deepcopy
import voluptuous as vol
from homeassistant import config_entries
from homeassistant.core import callback
from homeassistant.helpers import device_registry as dr, entity_registry as er, selector
from homeassistant.exceptions import HomeAssistantError
from homeassistant.util import slugify
from .const import DOMAIN, DEFAULT_URL, MAX_PRINTERS, SOURCES
from .profile import (
    ProfileError,
    action_payload,
    infer_prefix,
    validate_origin,
    validate_profile,
)


def _action_for_device(hass, device_id):
    device = dr.async_get(hass).async_get(device_id)
    if not device:
        raise ProfileError("missing_display")
    for ident in device.config_entries:
        entry = hass.config_entries.async_get_entry(ident)
        if entry is None or entry.domain != "esphome":
            continue
        runtime = getattr(entry, "runtime_data", None)
        info = getattr(runtime, "device_info", None)
        name = getattr(info, "name", None)
        if name:
            action = slugify(name) + "_configure_printer"
            if hass.services.has_service("esphome", action):
                return action
    raise ProfileError("display_not_ready")


def _entities_for(hass, device):
    return [
        e
        for e in er.async_entries_for_device(er.async_get(hass), device)
        if not e.disabled
    ]


async def _send(hass, action, payload):
    if not hass.services.has_service("esphome", action):
        raise ProfileError("display_not_ready")
    try:
        result = await hass.services.async_call(
            "esphome", action, payload, blocking=True, return_response=False
        )
    except (HomeAssistantError, vol.Invalid, TimeoutError):
        # Do not interpolate exceptions: some dispatchers include the input payload.
        raise ProfileError("apply_failed") from None
    # ESPHome STATUS maps to HA SupportsResponse.NONE. Blocking still waits for device acknowledgement.
    # Native API status responses raise on rejection. Also handle explicit JSON responders.
    if isinstance(result, dict) and (
        result.get("success") is False or result.get("ok") is False
    ):
        raise ProfileError("apply_failed")


class PrintSphereConfigFlow(config_entries.ConfigFlow, domain=DOMAIN):
    VERSION = 1

    async def async_step_user(self, user_input=None):
        errors = {}
        if user_input is not None:
            try:
                action = _action_for_device(self.hass, user_input["device_id"])
                origin = validate_origin(user_input["ha_base_url"])
                await self.async_set_unique_id(user_input["device_id"])
                self._abort_if_unique_id_configured()
                device = dr.async_get(self.hass).async_get(user_input["device_id"])
                return self.async_create_entry(
                    title=f"PrintSphere · {device.name_by_user or device.name}",
                    data={"device_id": user_input["device_id"], "action": action},
                    options={"ha_base_url": origin, "printers": {}},
                )
            except ProfileError as err:
                errors["base"] = str(err)
        return self.async_show_form(
            step_id="user",
            data_schema=vol.Schema(
                {
                    vol.Required("device_id"): selector.DeviceSelector(
                        selector.DeviceSelectorConfig(integration="esphome")
                    ),
                    vol.Required(
                        "ha_base_url", default=DEFAULT_URL
                    ): selector.TextSelector(),
                }
            ),
            errors=errors,
        )

    @staticmethod
    @callback
    def async_get_options_flow(config_entry):
        return PrintSphereOptionsFlow()


class PrintSphereOptionsFlow(config_entries.OptionsFlow):
    def __init__(self):
        self._slot = 1
        self._draft = {}

    async def async_step_init(self, user_input=None):
        return self.async_show_menu(
            step_id="init",
            menu_options=[
                "klipper",
                "migrate",
                "direct",
                "printer",
                "display",
                "connection",
            ],
        )

    def _slot_selector(self):
        profiles = self.config_entry.options.get("printers", {})
        choices = [
            {
                "value": str(i),
                "label": f"{i} · " + profiles.get(str(i), {}).get("name", "—"),
            }
            for i in range(1, MAX_PRINTERS + 1)
        ]
        return selector.SelectSelector(
            selector.SelectSelectorConfig(options=choices, mode="dropdown")
        )

    async def async_step_klipper(self, user_input=None):
        errors = {}
        if user_input is not None:
            self._slot = int(user_input["slot"])
            device = user_input["printer_device_id"]
            try:
                ids = [e.entity_id for e in _entities_for(self.hass, device)]
                prefix = infer_prefix(ids, 1)
                light = user_input.get("light_entity", "")
                if light and (
                    light not in ids
                    or (
                        light.startswith("switch.")
                        and not any(word in light for word in ("light", "led", "lamp"))
                    )
                ):
                    raise ProfileError("invalid_entity")

                def unique(domain, suffix):
                    candidates = [
                        i
                        for i in ids
                        if i.startswith(domain)
                        and i.endswith(suffix)
                        and (suffix or not i.endswith("_thumbnail"))
                    ]
                    return candidates[0] if len(candidates) == 1 else ""

                self._draft = {
                    "backend": 1,
                    "enabled": True,
                    "printer_device_id": device,
                    "prefix": prefix,
                    "name": user_input.get("name", "").strip()
                    or prefix.replace("_", " ")[:24],
                    "camera_entity": user_input.get("camera_entity")
                    or unique("camera.", ""),
                    "light_entity": user_input.get("light_entity", ""),
                    "cover_entity": unique(("image.", "camera."), "_thumbnail"),
                }
                return await self._apply()
            except ProfileError as err:
                errors["base"] = str(err)
        return self.async_show_form(
            step_id="klipper",
            errors=errors,
            data_schema=vol.Schema(
                {
                    vol.Required("slot"): self._slot_selector(),
                    vol.Required("printer_device_id"): selector.DeviceSelector(
                        selector.DeviceSelectorConfig(integration="moonraker")
                    ),
                    vol.Optional("name"): selector.TextSelector(),
                    vol.Optional("camera_entity"): selector.EntitySelector(
                        selector.EntitySelectorConfig(domain="camera")
                    ),
                    vol.Optional("light_entity"): selector.EntitySelector(
                        selector.EntitySelectorConfig(domain=["light", "switch"])
                    ),
                }
            ),
        )

    def _existing_bambu(self, slot):
        """Use only an exact serial match for an existing ESPHome Bambu slot."""
        entities = _entities_for(self.hass, self.config_entry.data["device_id"])

        def current(suffix):
            ids = [
                e.entity_id
                for e in entities
                if e.entity_id.endswith(f"_printer_{slot}_{suffix}")
            ]
            state = self.hass.states.get(ids[0]) if len(ids) == 1 else None
            if not state or state.state in ("unknown", "unavailable", ""):
                raise ProfileError("display_not_ready")
            return state.state

        if current("backend") not in ("Bambu Lab", "Bambu LAN"):
            raise ProfileError("invalid_backend")
        prefix = current("sensor_id")
        serial = prefix.rsplit("_", 1)[-1].upper()
        items = [
            e
            for e in self.hass.config_entries.async_entries("bambu_lab")
            if e.data.get("serial", "").upper() == serial
        ]
        if not serial or len(items) != 1:
            raise ProfileError("ambiguous_printer")
        entry = items[0]
        opts = entry.options
        old = self.config_entry.options.get("printers", {}).get(str(slot), {})
        if old and old.get("prefix") != prefix:
            raise ProfileError("ambiguous_printer")
        return dict(
            old,
            enabled=True,
            backend=2,
            name=current("display_name"),
            prefix=prefix,
            ams=current("ams_prefixes"),
            dual=current("nozzle_layout") == "Dual nozzle",
            host=opts.get("host") or "",
            serial=serial,
            access_code=opts.get("access_code") or "",
            lan_camera=True,
            jpeg_camera=entry.data.get("device_type", "")
            .upper()
            .startswith(("A1", "P1")),
        )

    async def async_step_migrate(self, user_input=None):
        errors = {}
        if user_input is not None:
            self._slot = int(user_input["slot"])
            try:
                self._draft = self._existing_bambu(self._slot)
                return await self._apply()
            except ProfileError as err:
                errors["base"] = str(err)
        choices = []
        for slot in (1, 2, 3):
            try:
                draft = self._existing_bambu(slot)
            except ProfileError:
                continue
            choices.append(
                {
                    "value": str(slot),
                    "label": f"{slot} · {draft['name']} (…{draft['serial'][-4:]})",
                }
            )
        if not choices:
            return self.async_abort(reason="no_bambu")
        return self.async_show_form(
            step_id="migrate",
            errors=errors,
            data_schema=vol.Schema(
                {
                    vol.Required("slot"): selector.SelectSelector(
                        selector.SelectSelectorConfig(options=choices, mode="dropdown")
                    )
                }
            ),
        )

    async def async_step_direct(self, user_input=None):
        if user_input is not None:
            self._slot = int(user_input["slot"])
            old = self.config_entry.options.get("printers", {}).get(str(self._slot), {})
            self._draft = {
                "enabled": True,
                "backend": 2,
                "name": user_input["name"],
                "dual": user_input["dual"],
                "lan_camera": True,
            }
            if old.get("backend") == 2:
                self._draft.update(
                    {k: old.get(k, "") for k in ("host", "serial", "access_code")}
                )
            return await self.async_step_lan()
        return self.async_show_form(
            step_id="direct",
            data_schema=vol.Schema(
                {
                    vol.Required("slot"): self._slot_selector(),
                    vol.Required("name"): selector.TextSelector(),
                    vol.Required("dual", default=False): selector.BooleanSelector(),
                }
            ),
        )

    async def async_step_printer(self, user_input=None):
        if user_input is not None:
            self._slot = int(user_input["slot"])
            self._draft = deepcopy(
                self.config_entry.options.get("printers", {}).get(str(self._slot), {})
            )
            return await self.async_step_edit()
        profiles = self.config_entry.options.get("printers", {})
        options = [
            {
                "value": str(i),
                "label": f"{i} · {profiles.get(str(i), {}).get('name', 'Printer ' + str(i))}",
            }
            for i in range(1, MAX_PRINTERS + 1)
        ]
        return self.async_show_form(
            step_id="printer",
            data_schema=vol.Schema(
                {
                    vol.Required("slot", default="1"): selector.SelectSelector(
                        selector.SelectSelectorConfig(options=options, mode="dropdown")
                    )
                }
            ),
        )

    async def async_step_edit(self, user_input=None):
        errors = {}
        if user_input is not None:
            old = self._draft
            p = {**old, **user_input}
            # Optional selectors omit a cleared field. Do not merge the old
            # selection back in when the user deliberately removes it.
            for field in (
                "printer_device_id",
                "cover_entity",
                "camera_entity",
                "download_entity",
            ):
                p[field] = user_input.get(field) or ""
            device_changed = p["printer_device_id"] != (
                old.get("printer_device_id") or ""
            )
            if device_changed and p["printer_device_id"]:
                # A newly selected device owns its inferred fields. Keep an
                # explicitly edited override, but never silently retain A's
                # prefilled prefix/images after the user selected printer B.
                for field in (
                    "prefix",
                    "cover_entity",
                    "camera_entity",
                    "download_entity",
                ):
                    if p.get(field) == old.get(field) or not p.get(field):
                        p[field] = ""
            p["backend"] = int(p["backend"])
            if device_changed or p["backend"] != 1:
                p.pop("light_entity", None)
            if p["backend"] != 2:
                for key in ("host", "serial", "access_code", "lan_camera"):
                    p.pop(key, None)
            try:
                device = p.get("printer_device_id", "")
                if device:
                    entities = _entities_for(self.hass, device)
                    ids = [e.entity_id for e in entities]
                    # Direct mode may also select an existing HA printer for cover images.
                    source_backend = 1 if p["backend"] == 1 else 0
                    if not p.get("prefix"):
                        p["prefix"] = infer_prefix(ids, source_backend)
                    if not p.get("cover_entity") and device_changed:
                        suffix = "_thumbnail" if source_backend == 1 else "_cover_image"
                        covers = [
                            i
                            for i in ids
                            if i.startswith(("image.", "camera."))
                            and i.endswith(suffix)
                        ]
                        if len(covers) == 1:
                            p["cover_entity"] = covers[0]
                    if not p.get("camera_entity") and device_changed:
                        cameras = [
                            i
                            for i in ids
                            if i.startswith("camera.") and i.endswith("_camera")
                        ]
                        if len(cameras) == 1:
                            p["camera_entity"] = cameras[0]
                    if device_changed and p.get("dual", False) == old.get(
                        "dual", False
                    ):
                        p["dual"] = any(
                            i.endswith("_left_nozzle_temperature") for i in ids
                        )
                self._draft = p
                if p["backend"] == 2 and p.get("enabled", True):
                    return await self.async_step_lan()
                return await self._apply()
            except ProfileError as err:
                errors["base"] = str(err)
        p = self._draft
        schema = {
            vol.Required(
                "enabled", default=p.get("enabled", True)
            ): selector.BooleanSelector(),
            vol.Required(
                "name", default=p.get("name", f"Printer {self._slot}")
            ): selector.TextSelector(),
            vol.Required(
                "backend", default=str(p.get("backend", 0))
            ): selector.SelectSelector(
                selector.SelectSelectorConfig(
                    options=[{"value": str(k), "label": v} for k, v in SOURCES.items()]
                )
            ),
            vol.Optional(
                "printer_device_id",
                **(
                    {"default": p["printer_device_id"]}
                    if p.get("printer_device_id")
                    else {}
                ),
            ): selector.DeviceSelector(
                selector.DeviceSelectorConfig(
                    filter=[{"integration": "bambu_lab"}, {"integration": "moonraker"}]
                )
            ),
            vol.Optional(
                "prefix", default=p.get("prefix", "")
            ): selector.TextSelector(),
            vol.Required(
                "dual", default=p.get("dual", False)
            ): selector.BooleanSelector(),
            vol.Optional(
                "cover_entity",
                **({"default": p["cover_entity"]} if p.get("cover_entity") else {}),
            ): selector.EntitySelector(
                selector.EntitySelectorConfig(domain=["image", "camera"])
            ),
            vol.Optional(
                "camera_entity",
                **({"default": p["camera_entity"]} if p.get("camera_entity") else {}),
            ): selector.EntitySelector(selector.EntitySelectorConfig(domain="camera")),
            vol.Optional(
                "download_entity",
                **(
                    {"default": p["download_entity"]}
                    if p.get("download_entity")
                    else {}
                ),
            ): selector.EntitySelector(selector.EntitySelectorConfig(domain="sensor")),
            vol.Optional("ams", default=p.get("ams", "AUTO")): selector.TextSelector(),
        }
        return self.async_show_form(
            step_id="edit", data_schema=vol.Schema(schema), errors=errors
        )

    async def async_step_lan(self, user_input=None):
        errors = {}
        if user_input is not None:
            old = self._draft
            code = user_input.get("access_code", "").strip()
            if not code and (
                user_input["serial"].strip().upper() != old.get("serial", "").upper()
                or user_input["host"].strip().lower() != old.get("host", "").lower()
            ):
                errors["base"] = "missing_lan_settings"
            else:
                self._draft = {
                    **old,
                    **user_input,
                    "access_code": code or old.get("access_code", ""),
                }
                try:
                    return await self._apply()
                except ProfileError as err:
                    errors["base"] = str(err)
        p = self._draft
        return self.async_show_form(
            step_id="lan",
            data_schema=vol.Schema(
                {
                    vol.Required(
                        "host", default=p.get("host", "")
                    ): selector.TextSelector(),
                    vol.Required(
                        "lan_camera", default=p.get("lan_camera", False)
                    ): selector.BooleanSelector(),
                    vol.Required(
                        "jpeg_camera", default=p.get("jpeg_camera", False)
                    ): selector.BooleanSelector(),
                    vol.Required(
                        "serial", default=p.get("serial", "")
                    ): selector.TextSelector(),
                    vol.Optional("access_code"): selector.TextSelector(
                        selector.TextSelectorConfig(type="password")
                    ),
                }
            ),
            errors=errors,
        )

    async def _apply(self):
        options = deepcopy(dict(self.config_entry.options))
        profiles = options.setdefault("printers", {})
        p = validate_profile(self._slot, self._draft, profiles)
        origin = validate_origin(options.get("ha_base_url", DEFAULT_URL))
        registry = er.async_get(self.hass)
        cover = registry.async_get_entity_id(
            "image", DOMAIN, f"{self.config_entry.entry_id}_p{self._slot}_cover"
        )
        if p["cover_entity"] and not cover:
            raise ProfileError("media_not_ready")
        action = _action_for_device(self.hass, self.config_entry.data["device_id"])
        payload = action_payload(self._slot, p, origin, cover or "")
        if p["backend"] == 1:
            payload["ams"] = "none"
        if p["backend"] == 1 and p.get("light_entity"):
            # Klipper has no AMS. Firmware 4.6 ignores this optional extension.
            payload["ams"] = "klight:" + p["light_entity"]
        p.pop("creality_entry", None)
        if (
            p["backend"] == 1
            and p["enabled"]
            and p["camera_entity"].endswith("_k2_plus_camera")
        ):
            source = registry.async_get(p["camera_entity"])
            if (
                source
                and source.platform == "moonraker"
                and source.device_id == p.get("printer_device_id")
            ):
                p["creality_entry"] = source.config_entry_id
        if p.get("creality_entry") or (
            p["backend"] == 2 and p["enabled"] and p.get("lan_camera")
        ):
            camera = registry.async_get_entity_id(
                "camera", DOMAIN, f"{self.config_entry.entry_id}_p{self._slot}_lan"
            )
            if not camera or not camera.startswith("camera."):
                raise ProfileError("media_not_ready")
            payload["camera_entity"] = camera
        await _send(self.hass, action, payload)
        # Commit HA preferences only after the device acknowledges durable save.
        profiles[str(self._slot)] = p
        return self.async_create_entry(title="", data=options)

    async def async_step_connection(self, user_input=None):
        errors = {}
        options = deepcopy(dict(self.config_entry.options))
        if user_input is not None:
            try:
                origin = validate_origin(user_input["ha_base_url"])
                action = _action_for_device(
                    self.hass, self.config_entry.data["device_id"]
                )
                await _send(
                    self.hass,
                    action.removesuffix("configure_printer") + "configure_origin",
                    {"ha_base_url": origin},
                )
                options["ha_base_url"] = origin
                return self.async_create_entry(title="", data=options)
            except ProfileError as err:
                errors["base"] = str(err)
        return self.async_show_form(
            step_id="connection",
            data_schema=vol.Schema(
                {
                    vol.Required(
                        "ha_base_url", default=options.get("ha_base_url", DEFAULT_URL)
                    ): selector.TextSelector()
                }
            ),
            errors=errors,
        )

    async def async_step_display(self, user_input=None):
        errors = {}
        options = deepcopy(dict(self.config_entry.options))
        d = options.get("display", {})
        if user_input is not None:
            try:
                action = _action_for_device(
                    self.hass, self.config_entry.data["device_id"]
                )
                items = user_input["items"]
                mask = sum(1 << int(i) for i in set(items))
                if not mask:
                    raise ProfileError("empty_items")
                await _send(
                    self.hass,
                    action.removesuffix("configure_printer") + "configure_display",
                    {
                        "center_auto": user_input["center_auto"],
                        "items_mask": mask,
                        "center_seconds": int(user_input["center_seconds"]),
                        "page_auto": user_input["page_auto"],
                        "page_seconds": int(user_input["page_seconds"]),
                    },
                )
                options["display"] = dict(user_input)
                return self.async_create_entry(title="", data=options)
            except ProfileError as err:
                errors["base"] = str(err)
        return self.async_show_form(
            step_id="display",
            data_schema=vol.Schema(
                {
                    vol.Required(
                        "center_auto", default=d.get("center_auto", True)
                    ): selector.BooleanSelector(),
                    vol.Required(
                        "items", default=d.get("items", ["0", "1", "2", "3"])
                    ): selector.SelectSelector(
                        selector.SelectSelectorConfig(
                            multiple=True,
                            options=[
                                {"value": "0", "label": "진행률"},
                                {"value": "1", "label": "썸네일"},
                                {"value": "2", "label": "남은 시간"},
                                {"value": "3", "label": "노즐·베드 온도"},
                            ],
                        )
                    ),
                    vol.Required(
                        "center_seconds", default=d.get("center_seconds", 5)
                    ): selector.NumberSelector(
                        selector.NumberSelectorConfig(
                            min=3, max=60, step=1, unit_of_measurement="s", mode="box"
                        )
                    ),
                    vol.Required(
                        "page_auto", default=d.get("page_auto", False)
                    ): selector.BooleanSelector(),
                    vol.Required(
                        "page_seconds", default=d.get("page_seconds", 12)
                    ): selector.NumberSelector(
                        selector.NumberSelectorConfig(
                            min=5, max=120, step=1, unit_of_measurement="s", mode="box"
                        )
                    ),
                }
            ),
            errors=errors,
        )
