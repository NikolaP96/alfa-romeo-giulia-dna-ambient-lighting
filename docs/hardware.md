# Hardware

## Main components

| Component | Role |
|---|---|
| Alfa Romeo Giulia (2017) | Vehicle providing the DNA driving-mode signal |
| DNA switch connector, pin 5 | Analog signal source used by the vehicle to identify the selected mode |
| ESP32 | Reads the analog signal and controls the lighting controller over BLE |
| Aftermarket ambient lighting kit | LED lighting system controlled by its master module |
| Magic Lantern Android app | Original app used to control the lighting kit |
| Vehicle USB output | Power source used for the ESP32 installation |

## Connections documented by the project

- DNA switch connector pin 5 is connected to ESP32 GPIO34 (ADC).
- The ESP32 is powered from the vehicle USB output.
- The ESP32 communicates wirelessly with the ambient lighting master module using BLE.

A complete pin-to-pin wiring diagram has not yet been added. Do not treat this note as a complete installation or vehicle wiring guide.

## Notes

The ESP32 ADC thresholds in the firmware are based on readings obtained by the ESP32 itself. They are not direct copies of the approximate multimeter readings measured at the vehicle connector.

Before working on vehicle wiring, identify the correct connector and signal for the exact vehicle configuration. Do not probe or modify safety-critical circuits.
