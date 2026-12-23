"""Bounded, staged HA images for a PSRAM-less ESP32-C3."""
from esphome import automation
import esphome.codegen as cg
import esphome.config_validation as cv
from esphome.components import image, runtime_image
from esphome.components.http_request import CONF_HTTP_REQUEST_ID, HttpRequestComponent
from esphome.const import CONF_ID, CONF_ON_ERROR, CONF_TIMEOUT

AUTO_LOAD = ["runtime_image", "image"]
DEPENDENCIES = ["http_request"]
MULTI_CONF = True
ns = cg.esphome_ns.namespace("printsphere_image")
StagedImage = ns.class_("StagedImage", cg.Component, image.Image_)
CONF_RESOLUTION = "resolution"
CONF_MAX_DOWNLOAD_BYTES = "max_download_bytes"
CONF_MIN_FREE_HEAP = "min_free_heap"
CONF_MIN_LARGEST_BLOCK = "min_largest_block"
CONF_RESERVE_BYTES = "reserve_bytes"
CONF_ON_FINISHED = "on_finished"

CONFIG_SCHEMA = cv.Schema({
    cv.GenerateID(): cv.declare_id(StagedImage),
    cv.GenerateID(CONF_HTTP_REQUEST_ID): cv.use_id(HttpRequestComponent),
    cv.Optional(CONF_RESOLUTION, default=128): cv.one_of(48, 64, 80, 96, 112, 128, int=True),
    cv.Optional(CONF_MAX_DOWNLOAD_BYTES, default=49152): cv.int_range(4096, 49152),
    cv.Optional(CONF_MIN_FREE_HEAP, default=65536): cv.int_range(32768, 262144),
    cv.Optional(CONF_MIN_LARGEST_BLOCK, default=24576): cv.int_range(8192, 131072),
    cv.Optional(CONF_RESERVE_BYTES, default=12288): cv.int_range(8192, 65536),
    cv.Optional(CONF_TIMEOUT, default="8s"): cv.positive_time_period_milliseconds,
    cv.Optional(CONF_ON_FINISHED): automation.validate_automation({}),
    cv.Optional(CONF_ON_ERROR): automation.validate_automation({}),
}).extend(cv.COMPONENT_SCHEMA)

async def to_code(config):
    # Register only the decoders this component accepts. In particular, AUTO
    # does not silently pull in formats with unbounded working storage.
    runtime_image.get_format("JPEG").actions()
    runtime_image.get_format("PNG").actions()
    var = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(var, config)
    await cg.register_parented(var, config[CONF_HTTP_REQUEST_ID])
    for name in (CONF_RESOLUTION, CONF_MAX_DOWNLOAD_BYTES, CONF_MIN_FREE_HEAP,
                 CONF_MIN_LARGEST_BLOCK, CONF_RESERVE_BYTES):
        cg.add(getattr(var, "set_" + name)(config[name]))
    cg.add(var.set_timeout(config[CONF_TIMEOUT]))
    await automation.build_callback_automations(var, config, (
        automation.CallbackAutomation(CONF_ON_FINISHED, "add_on_finished_callback"),
        automation.CallbackAutomation(CONF_ON_ERROR, "add_on_error_callback"),
    ))
