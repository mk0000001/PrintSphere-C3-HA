"""One verified TLS session for up to ten direct Bambu LAN profiles."""
import esphome.codegen as cg
import esphome.config_validation as cv
from esphome.components.esp32 import add_idf_sdkconfig_option, include_builtin_idf_component, request_tls
from esphome.const import CONF_ID

DEPENDENCIES = ["esp32", "network"]
AUTO_LOAD = ["network"]
ns = cg.esphome_ns.namespace("printsphere_bambu")
PrintSphereBambu = ns.class_("PrintSphereBambu", cg.Component)

CONFIG_SCHEMA = cv.All(
    cv.Schema({
        cv.GenerateID(): cv.declare_id(PrintSphereBambu),
        cv.Optional("dwell", default="5s"): cv.All(cv.positive_time_period_milliseconds, cv.Range(min=cv.TimePeriod(milliseconds=2000), max=cv.TimePeriod(milliseconds=10000))),
        cv.Optional("stale_after", default="180s"): cv.All(cv.positive_time_period_milliseconds, cv.Range(min=cv.TimePeriod(milliseconds=120000), max=cv.TimePeriod(milliseconds=600000))),
        cv.Optional("min_free_heap", default=98304): cv.int_range(65536, 262144),
        cv.Optional("min_largest_block", default=32768): cv.int_range(24576, 131072),
    }).extend(cv.COMPONENT_SCHEMA),
    cv.only_on_esp32,
    cv.only_with_framework(["esp-idf"]),
)

async def to_code(config):
    var = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(var, config)
    cg.add(var.set_dwell_ms(config["dwell"]))
    cg.add(var.set_stale_ms(config["stale_after"]))
    cg.add(var.set_min_free_heap(config["min_free_heap"]))
    cg.add(var.set_min_largest_block(config["min_largest_block"]))
    # ESP-IDF 5.5.x ships ESP-MQTT. Do not load ESPHome's single-broker MQTT
    # integration or create another broker connection for this component.
    include_builtin_idf_component("mqtt")
    request_tls()
    add_idf_sdkconfig_option("CONFIG_MQTT_TRANSPORT_SSL", True)
    add_idf_sdkconfig_option("CONFIG_MQTT_PROTOCOL_311", True)
    add_idf_sdkconfig_option("CONFIG_MQTT_TRANSPORT_WEBSOCKET", False)
    add_idf_sdkconfig_option("CONFIG_MQTT_TRANSPORT_WEBSOCKET_SECURE", False)
