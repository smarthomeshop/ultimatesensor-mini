"""One owner for low-power measurements, pressure, ASC and forced calibration."""

import esphome.codegen as cg
from esphome.components import i2c, number, sensirion_common, sensor, switch, text_sensor
import esphome.config_validation as cv
from esphome.const import ICON_MOLECULE_CO2, ICON_THERMOMETER

DEPENDENCIES = ["i2c", "number", "switch", "text_sensor"]
AUTO_LOAD = ["sensirion_common"]
MiniSCD41 = cg.esphome_ns.namespace("mini_scd41").class_(
    "MiniSCD41", cg.PollingComponent, sensirion_common.SensirionI2CDevice
)
CONTROLS = {
    "co2_asc_switch": switch.Switch,
    "co2_asc_target": number.Number,
    "co2_calibration_reference": number.Number,
    "co2_asc_status": text_sensor.TextSensor,
    "co2_calibration_status": text_sensor.TextSensor,
}

def low_power_interval(value):
    interval = cv.positive_time_period_milliseconds(value)
    if interval.total_milliseconds < 30000:
        raise cv.Invalid("SCD41 low_power_periodic requires an update_interval of at least 30s")
    return interval


CONFIG_SCHEMA = (
    cv.Schema({
        cv.GenerateID(): cv.declare_id(MiniSCD41),
        cv.Required("co2"): sensor.sensor_schema(
            unit_of_measurement="ppm", device_class="carbon_dioxide",
            state_class="measurement", accuracy_decimals=0, icon=ICON_MOLECULE_CO2
        ),
        cv.Required("temperature"): sensor.sensor_schema(
            unit_of_measurement="°C", device_class="temperature",
            state_class="measurement", icon=ICON_THERMOMETER, accuracy_decimals=2
        ),
        # Match each ESPHome release's stock SCD4x humidity metadata.
        cv.Required("humidity"): (
            sensor.sensor_schema(kind=sensor.HUMIDITY, accuracy_decimals=2)
            if hasattr(sensor, "HUMIDITY")
            else sensor.sensor_schema(
                unit_of_measurement="%", device_class="humidity",
                state_class="measurement", icon="mdi:water-percent", accuracy_decimals=2
            )
        ),
        cv.Required("temperature_offset"): cv.All(cv.temperature_delta, cv.float_range(min=0, max=20)),
        cv.Required("measurement_mode"): cv.one_of("low_power_periodic"),
        **{cv.Optional(k, default=k): cv.use_id(cls) for k, cls in CONTROLS.items()},
    })
    .extend(cv.COMPONENT_SCHEMA)
    .extend({cv.Optional("update_interval", default="30s"): low_power_interval})
    .extend(i2c.i2c_device_schema(0x62))
)


async def to_code(config):
    var = await i2c.new_i2c_component(config)
    sensors = [await sensor.new_sensor(config[key]) for key in ("co2", "temperature", "humidity")]
    controls = [await cg.get_variable(config[key]) for key in CONTROLS]
    cg.add(var.configure(*sensors, *controls, config["temperature_offset"]))
