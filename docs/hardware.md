# Hardware and wiring

## Main components

| Component | Role |
|---|---|
| Alfa Romeo Giulia (2017) with the DNA switch configuration used in this project | Vehicle providing the analog driving-mode signal |
| DNA switch connector, pin 5 | Analog signal source read by the ESP32 |
| DNA switch ground | Shared signal reference with ESP32 ground |
| ESP32 | Reads the analog signal on GPIO34 and controls the lighting controller over BLE |
| Aftermarket ambient lighting kit | LED lighting system controlled by its master module |
| Magic Lantern Android app | Original app used to control the lighting kit |
| Vehicle USB output | Power source used for the ESP32 installation |

## Wiring

The project uses two connections between the DNA switch connector and the ESP32:

```text
2017 Giulia DNA switch                 ESP32
┌─────────────────────┐               ┌─────────────┐
│ Pin 5 (analog)      ├──────────────►│ GPIO34 (ADC)│
│ Ground              ├──────────────►│ GND         │
└─────────────────────┘               └─────────────┘

ESP32 USB input  ◄──── Vehicle USB output (power)
```

- DNA switch connector **pin 5** is connected to ESP32 **GPIO34** (ADC input).
- DNA switch **ground** is connected to ESP32 **GND**.
- The ESP32 is powered from the vehicle USB output.
- The ESP32 communicates wirelessly with the ambient-lighting master module using BLE.

The shared ground provides the common reference required for the ESP32 to measure the analog signal.

## DNA switch compatibility

This implementation was developed for the **2017 Alfa Romeo Giulia and the DNA switch configuration installed in that vehicle**.

The project depends on the analog signal available on pin 5 of that particular switch configuration. Later Giulia versions use a different DNA switch configuration, so the pin assignment and analog voltage-detection approach documented here should not be assumed to apply to them.

This is therefore not a universal solution for every Giulia model year. Compatibility with another vehicle or DNA switch version would need to be checked independently before using this wiring or firmware.

## Notes and electrical caution

The ESP32 ADC thresholds in the firmware are based on readings obtained by the ESP32 itself. They are not direct copies of the approximate multimeter readings measured at the vehicle connector.

A complete vehicle wiring diagram is not provided; the diagram above shows only the two signal connections used by this project. Verify electrical compatibility for the exact vehicle and ESP32 board before connecting anything. Do not probe or modify safety-critical circuits.
