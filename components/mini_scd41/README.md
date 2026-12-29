# Migrating custom UltimateSensor Mini SCD41 settings

Use the complete Mini profile for your board, network and radar. Keep the repository paths for `common/mini-co2.yaml` and `components/mini_scd41`. The supported Mini profiles supply both. Keep only one driver at I²C address 0x62. The V1 beta profiles continue to use ESPHome's standard `scd4x`.

## If you have local YAML overrides

- Keep the existing sensor id and output entities. The SCD41 id is `my_scd41` for V1 and `scd41` for V2. Remove any override that selects `platform: scd4x`. Change a supported setting with `!extend` on the existing id. Keep the existing `temperature_offset`, sensor filters and `low_power_periodic` mode.
- Set `update_interval` to at least 30 seconds. The Mini defaults are 60 seconds on V1 and 30 seconds on V2. A custom 45-second interval remains valid. Faster polling and `never` are unsupported.
- Record any custom calibration settings first. Remove `automatic_self_calibration` and `automatic_self_calibration_target` from local sensor overrides. Set **CO2 Automatic Self-Calibration** and **CO2 ASC Target** in the device controls after migration. Previous hard-coded overrides are not imported. Defaults are enabled and 400 ppm. Check **CO2 ASC Status** for actual confirmation. Older sensors may support the mode without a readable target.
- Replace a custom `scd4x.perform_forced_calibration` action with a deliberate press of the existing **CO2 Manual Calibration** button. Check **CO2 Calibration Reference** (default 420 ppm) against a known external reference first. Wait for more than three minutes of stable readings and check **CO2 Calibration Status**. Never bind this action to boot or an automatic retry. On V2 the button is disabled by default.
- On V2 send whole hPa through the existing `set_ambient_pressure` API action with `pressure_mbar`. Resend the current pressure after a device reboot if needed. Settings for a pressure-source sensor, altitude, other measurement modes and stock-driver actions require separate review. Check the resolved configuration before using a customized profile.

For example, to keep a 45-second interval on a V2 profile that already includes the Mini packages, use this override.

```yaml
sensor:
  - id: !extend scd41
    update_interval: 45s
```
