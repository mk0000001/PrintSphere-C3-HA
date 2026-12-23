#!/usr/bin/env python3
"""Exercise production bridge flow methods with explicit HA transport fixtures.

This imports the real config_flow/profile modules. Only HA's registry, service
dispatcher and frontend flow base classes are fixtures; no live HA claim.
"""
from __future__ import annotations
import asyncio
from copy import deepcopy
import importlib
from pathlib import Path
import sys
from types import ModuleType, SimpleNamespace
import unittest


ROOT=Path(__file__).resolve().parents[1]


def module(name):
    value=ModuleType(name)
    sys.modules[name]=value
    return value


ha=module("homeassistant")
config_entries=module("homeassistant.config_entries")
core=module("homeassistant.core")
helpers=module("homeassistant.helpers")
dr=module("homeassistant.helpers.device_registry")
er=module("homeassistant.helpers.entity_registry")
selector=module("homeassistant.helpers.selector")
exceptions=module("homeassistant.exceptions")
util=module("homeassistant.util")


class FlowBase:
    def __init_subclass__(cls,**kwargs):
        return super().__init_subclass__()
    def async_show_form(self,**kwargs):return {"type":"form",**kwargs}
    def async_show_menu(self,**kwargs):return {"type":"menu",**kwargs}
    def async_create_entry(self,**kwargs):return {"type":"create_entry",**kwargs}


class Selector:
    def __init__(self,config=None):self.config=config or {}
    def __call__(self,value):return value


class HomeAssistantError(Exception):pass


config_entries.ConfigFlow=config_entries.OptionsFlow=FlowBase
core.callback=lambda fn:fn
exceptions.HomeAssistantError=HomeAssistantError
util.slugify=lambda value:value.lower().replace("-","_").replace(" ","_")
dr.async_get=lambda hass:hass.devices
er.async_get=lambda hass:hass.registry
er.async_entries_for_device=lambda registry,device:[entry for entry in registry.entries if entry.device_id==device]
for name in ("DeviceSelector","TextSelector","SelectSelector","BooleanSelector","EntitySelector","NumberSelector"):
    setattr(selector,name,Selector)
    setattr(selector,name+"Config",lambda **kwargs:kwargs)
ha.config_entries=config_entries
helpers.device_registry=dr;helpers.entity_registry=er;helpers.selector=selector

package=module("bridge_flow_test_package")
package.__path__=[str(ROOT/"custom_components/printsphere_bridge")]
profile=importlib.import_module("bridge_flow_test_package.profile")
flow=importlib.import_module("bridge_flow_test_package.config_flow")


class Registry:
    def __init__(self):
        self.entries=[]
        for device,prefix,dual in (("printer-a","a",True),("printer-b","b",False)):
            names=["sensor."+prefix+"_print_status","sensor."+prefix+"_print_progress",
                   "image."+prefix+"_cover_image","camera."+prefix+"_camera",
                   "sensor."+prefix+"_print_file_download"]
            if dual:names.append("sensor."+prefix+"_left_nozzle_temperature")
            self.entries.extend(SimpleNamespace(entity_id=name,device_id=device,disabled=False) for name in names)
    def async_get_entity_id(self,domain,integration,unique):return "image.bridge_slot_cover"


class Services:
    def __init__(self):self.calls=[];self.failure=None
    def has_service(self,domain,action):return domain=="esphome" and action.startswith("printsphere_c3_")
    async def async_call(self,domain,action,payload,**kwargs):
        if kwargs.get("return_response") or not kwargs.get("blocking"):
            raise HomeAssistantError("STATUS requires blocking without response data")
        self.calls.append((domain,action,deepcopy(payload),kwargs))
        if self.failure:raise self.failure
        return {"success":True}


def make_hass():
    device=SimpleNamespace(config_entries=["esp-entry"],name="PrintSphere C3",name_by_user=None)
    entry=SimpleNamespace(domain="esphome",runtime_data=SimpleNamespace(device_info=SimpleNamespace(name="printsphere-c3")))
    return SimpleNamespace(devices=SimpleNamespace(async_get=lambda key:device if key=="display" else None),
        registry=Registry(),services=Services(),config_entries=SimpleNamespace(async_get_entry=lambda key:entry))


def printer(**extra):
    values={"enabled":True,"name":"Printer 1","backend":0,"prefix":"a","dual":True,
            "printer_device_id":"printer-a","cover_entity":"image.a_cover_image",
            "camera_entity":"camera.a_camera","download_entity":"sensor.a_print_file_download"}
    values.update(extra)
    return profile.validate_profile(1,values,{})


def new_flow(old):
    instance=flow.PrintSphereOptionsFlow()
    instance.hass=make_hass()
    instance.config_entry=SimpleNamespace(entry_id="bridge-entry",data={"device_id":"display"},
        options={"ha_base_url":"https://ha.example","printers":{"1":deepcopy(old)}})
    instance._slot=1;instance._draft=deepcopy(old)
    return instance


def edit_input(old,**changes):
    data={key:old[key] for key in ("enabled","name","backend","prefix","dual","printer_device_id",
                                  "cover_entity","camera_entity","download_entity","ams") if key in old}
    data["backend"]=str(data["backend"])
    data.update(changes)
    return data


class FlowTests(unittest.IsolatedAsyncioTestCase):
    async def test_migration(self):
        f=new_flow(printer())
        fields={"nozzle_layout":"Single nozzle","backend":"Bambu Lab","display_name":"A1-1","sensor_id":"a1_testserial","ams_prefixes":"AUTO"}
        for name in fields:
            f.hass.registry.entries.append(SimpleNamespace(device_id="display",disabled=False,entity_id="text.ps_printer_2_"+name))
        f.hass.states=SimpleNamespace(get=lambda entity:SimpleNamespace(state=fields[entity.split("_2_")[-1]]))
        entry=SimpleNamespace(data={"serial":"TESTSERIAL","device_type":"A1"},options={"host":"192.168.1.5","access_code":"testcode","local_mqtt":False})
        f.hass.config_entries.async_entries=lambda domain:[entry]
        f.hass.registry.async_get_entity_id=lambda *args:"camera.ps_2"
        result=await f.async_step_migrate({"slot":"2"})
        saved=result["data"]["printers"]
        self.assertEqual(saved["1"],f.config_entry.options["printers"]["1"])
        self.assertEqual((saved["2"]["name"],saved["2"]["backend"],saved["2"]["jpeg_camera"]),("A1-1",2,True))
        self.assertFalse(entry.options["local_mqtt"])
        entry.data["serial"]="MISMATCH"
        with self.assertRaises(profile.ProfileError):f._existing_bambu(2)
    async def test_klipper(self):
        f=new_flow(printer())
        for name in ["sensor.q_current_print_state","sensor.q_progress","camera.q_thumbnail","camera.q_qidi","switch.q_caselight"]:
            f.hass.registry.entries.append(SimpleNamespace(device_id="q",entity_id=name,disabled=False))
        result=await f.async_step_klipper(dict(slot="4",printer_device_id="q",light_entity="switch.q_caselight"))
        self.assertEqual(result["data"]["printers"]["4"]["cover_entity"],"camera.q_thumbnail")
        payload=f.hass.services.calls[0][2]
        self.assertEqual(payload["camera_entity"],"camera.q_qidi")
        self.assertEqual(payload["ams"],"klight:switch.q_caselight")
        self.assertEqual(payload["prefix"],"q")

    async def test_k2_camera_binding(self):
        f=new_flow(printer())
        reg=f.hass.registry
        source="camera.chamber_k2_plus_camera"
        for name in ("sensor.k2_current_print_state","sensor.k2_progress",source):
            reg.entries.append(SimpleNamespace(device_id="k2",entity_id=name,disabled=False,platform="moonraker",config_entry_id="k2_entry"))
        reg.async_get=lambda entity: next(e for e in reg.entries if e.entity_id==entity)
        reg.async_get_entity_id=lambda *args:"camera.ps_lan"
        result=await f.async_step_klipper(dict(slot="6",printer_device_id="k2",camera_entity=source))
        self.assertEqual(result["data"]["printers"]["6"]["creality_entry"],"k2_entry")
        self.assertEqual(f.hass.services.calls[0][2]["camera_entity"],"camera.ps_lan")

    async def test_power_is_not_a_light(self):
        f=new_flow(printer())
        for name in ("sensor.q_current_print_state","sensor.q_progress","switch.q_power"):
            f.hass.registry.entries.append(SimpleNamespace(device_id="q",entity_id=name,disabled=False))
        result=await f.async_step_klipper(dict(slot="4",printer_device_id="q",light_entity="switch.q_power"))
        self.assertEqual(result["errors"]["base"],"invalid_entity")
        self.assertFalse(f.hass.services.calls)

    async def test_direct_lan(self):
        f=new_flow(printer())
        f.hass.registry.async_get_entity_id=lambda *args:"camera.ps_lan"
        await f.async_step_direct(dict(slot="4",name="Bambu",dual=True))
        await f.async_step_lan(dict(host="printer.local",serial="TEST",access_code="example",lan_camera=True))
        payload=f.hass.services.calls[0][2]
        self.assertEqual(payload["camera_entity"],"camera.ps_lan")
        self.assertEqual(payload["prefix"],"")
        self.assertEqual(payload["backend"],2)

    async def test_changed_device_replaces_inherited_identity(self):
        old=printer();f=new_flow(old)
        result=await f.async_step_edit(edit_input(old,printer_device_id="printer-b"))
        saved=result["data"]["printers"]["1"]
        self.assertEqual(saved["prefix"],"b")
        self.assertEqual(saved["cover_entity"],"image.b_cover_image")
        self.assertEqual(saved["camera_entity"],"camera.b_camera")
        self.assertEqual(saved["download_entity"],"")
        self.assertFalse(saved["dual"])
        self.assertEqual(f.hass.services.calls[0][2]["prefix"],"b")

    async def test_changed_device_preserves_explicit_overrides(self):
        old=printer();f=new_flow(old)
        result=await f.async_step_edit(edit_input(old,printer_device_id="printer-b",prefix="custom_b",
            cover_entity="image.custom_b",camera_entity="camera.custom_b",download_entity="sensor.custom_download"))
        saved=result["data"]["printers"]["1"]
        self.assertEqual(saved["prefix"],"custom_b")
        self.assertEqual(saved["cover_entity"],"image.custom_b")
        self.assertEqual(saved["camera_entity"],"camera.custom_b")
        self.assertEqual(saved["download_entity"],"sensor.custom_download")

    async def test_cleared_optional_selectors_stay_cleared(self):
        old=printer();f=new_flow(old)
        incoming=edit_input(old)
        for key in ("printer_device_id","cover_entity","camera_entity","download_entity"):incoming.pop(key)
        result=await f.async_step_edit(incoming)
        saved=result["data"]["printers"]["1"]
        for key in ("printer_device_id","cover_entity","camera_entity","download_entity"):
            self.assertEqual(saved[key],"")
        self.assertEqual(f.hass.services.calls[0][2]["cover_entity"],"")

    async def test_cleared_cover_does_not_autofill_same_device(self):
        old=printer();f=new_flow(old);incoming=edit_input(old);incoming.pop("cover_entity")
        saved=(await f.async_step_edit(incoming))["data"]["printers"]["1"]
        self.assertEqual(saved["cover_entity"],"")
        self.assertEqual(saved["camera_entity"],"camera.a_camera")

    async def test_previously_cleared_media_stays_empty_on_later_edit(self):
        old=printer(cover_entity="",camera_entity="")
        f=new_flow(old)
        incoming=edit_input(old,name="Renamed printer")
        incoming.pop("cover_entity");incoming.pop("camera_entity")
        saved=(await f.async_step_edit(incoming))["data"]["printers"]["1"]
        self.assertEqual(saved["cover_entity"],"")
        self.assertEqual(saved["camera_entity"],"")

    async def test_blank_code_retains_only_same_printer(self):
        old=printer(backend=2,host="192.168.1.8",serial="SAMPLE001",access_code="fixture-code")
        f=new_flow(old)
        result=await f.async_step_lan({"host":"192.168.1.8","serial":"sample001","access_code":""})
        self.assertEqual(result["type"],"create_entry")
        self.assertEqual(result["data"]["printers"]["1"]["access_code"],"fixture-code")
        self.assertFalse(f.hass.services.calls[0][2]["keep_access_code"])
        for update in ({"host":"192.168.1.9","serial":"SAMPLE001"},
                       {"host":"192.168.1.8","serial":"SAMPLE002"}):
            f=new_flow(old);result=await f.async_step_lan(update)
            self.assertEqual(result["type"],"form")
            self.assertEqual(result["errors"]["base"],"missing_lan_settings")
            self.assertFalse(f.hass.services.calls)
            self.assertNotIn("fixture-code",repr(result))

    async def test_failed_ack_does_not_commit_or_echo_payload(self):
        old=printer(backend=2,host="192.168.1.8",serial="SAMPLE001",access_code="fixture-code")
        f=new_flow(old);before=deepcopy(f.config_entry.options)
        f.hass.services.failure=HomeAssistantError("dispatcher includes fixture-code in exception")
        result=await f.async_step_lan({"host":"192.168.1.8","serial":"SAMPLE001","access_code":""})
        self.assertEqual(result["type"],"form")
        self.assertEqual(result["errors"]["base"],"apply_failed")
        self.assertEqual(f.config_entry.options,before)
        self.assertNotIn("fixture-code",repr(result))

    async def test_secret_has_password_selector_and_no_default(self):
        f=new_flow(printer(backend=2,host="192.168.1.8",serial="SAMPLE001",access_code="fixture-code"))
        result=await f.async_step_lan()
        rows=result["data_schema"].schema
        key=next(key for key in rows if key.schema=="access_code")
        self.assertEqual(rows[key].config,{"type":"password"})
        self.assertNotIn("fixture-code",repr(rows))


class ValidationTests(unittest.TestCase):
    def test_host_rules_match_firmware(self):
        for host in ("printer","printer.local","192.168.1.8","001.002.003.004","a-b"):
            self.assertTrue(profile.valid_hostname(host),host)
        for host in ("","printer.",".printer","a..b","-printer","printer-","999.1.1.1","1.2.3","a"*64,"한글.local"):
            self.assertFalse(profile.valid_hostname(host),host)
            with self.assertRaises(profile.ProfileError):
                printer(backend=2,host=host,serial="SAMPLE001",access_code="fixture-code")

    def test_origin_canonical_and_rejected_forms(self):
        self.assertEqual(profile.validate_origin(" HTTPS://HA.EXAMPLE:8123/ "),"https://ha.example:8123")
        self.assertEqual(profile.validate_origin("http://[2001:DB8::1]:8123/"),"http://[2001:db8::1]:8123")
        longest="http://"+"a"*63+"."+"b"*63+"."+"c"*56
        self.assertEqual(len(longest),191)
        self.assertEqual(profile.validate_origin(longest),longest)
        for value in ("http://host:","http://host:000080","http://host?","http://host#","http://@host",
                      "http://ha..example","http://999.0.0.1","http://[fe80::1%eth0]","http://[::ffff:127.0.0.1]",
                      "https://ha.example/path","https://ha.example//","http://[::1]junk",
                      "http://host\x00",longest+"/"):
            with self.assertRaises(profile.ProfileError,msg=value):profile.validate_origin(value)
        with self.assertRaises(profile.ProfileError):printer(backend=True)


if __name__=="__main__":
    print("Production bridge methods with HA registry/service/frontend fixtures; no live Home Assistant runtime.")
    unittest.main(verbosity=2)
