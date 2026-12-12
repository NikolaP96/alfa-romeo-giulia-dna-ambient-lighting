# Alfa Romeo Giulia – DNA-Mode Ambient Lighting

ESP32-based integration that automatically changes an aftermarket ambient-lighting system according to the selected Alfa Romeo Giulia DNA driving mode.

The project connects the vehicle's DNA selector signal to an aftermarket ambient-lighting controller operated by the **Magic Lantern** mobile application. An ESP32 reads the analog mode signal and sends the corresponding lighting command to the controller over Bluetooth Low Energy (BLE).

## Project overview

The goal was to make the ambient-lighting colour follow the car's selected driving mode:

| DNA mode | Ambient-light colour |
|---|---|
| D – Dynamic | Red |
| N – Natural | White |
| A – Advanced Efficiency | Green |

The ambient-lighting kit was purchased as an aftermarket kit and is controlled through the Magic Lantern Android application. The ESP32 provides the automatic mode-dependent control.

## How it works

1. The ESP32 is connected to pin 5 of the DNA switch connector.
2. This pin carries an analog signal that the vehicle's Body Control Module (BCM) uses to identify the selected DNA mode.
3. The ESP32 samples and averages the analog input.
4. Firmware classifies the measured ADC value into one of the three experimentally calibrated mode ranges.
5. When a mode is identified, the ESP32 communicates with the ambient-lighting master controller over BLE and sends the colour command associated with that mode.

The approximate voltages measured at the vehicle connector with a multimeter were:

| DNA mode | Approximate multimeter reading |
|---|---:|
| D | 200 mV |
| N | 400 mV |
| A | 600 mV |

**Important:** These are approximate multimeter readings at the vehicle connector. They are not the ADC thresholds used by the ESP32 firmware. The firmware uses empirically observed ESP32 ADC readings and stable ranges established during testing.

## Bluetooth protocol investigation

The aftermarket controller is normally operated using the Magic Lantern mobile application. To understand the commands sent by the application, Bluetooth traffic was captured on an Android device using the Bluetooth HCI snoop log feature. The resulting log was inspected in Wireshark while testing application actions such as changing the lighting colour and switching the lighting on or off.

This analysis was used to identify the BLE communication needed by the ESP32. Exact service/characteristic identifiers, packet layout, and command bytes will be documented alongside the firmware and protocol captures.

## Hardware and wiring compatibility

This implementation was developed for the **2017 Giulia with the DNA switch configuration used in this project**. It relies on the analog output available on pin 5 of that switch connector. It is not a universal Giulia retrofit: later Giulia versions use a different DNA switch configuration, so this wiring and signal-detection method should not be assumed to work on them.

The two signal connections used by this project are:

```text
2017 Giulia DNA switch                 ESP32
┌─────────────────────┐               ┌─────────────┐
│ Pin 5 (analog)      ├──────────────►│ GPIO34 (ADC)│
│ Ground              ├──────────────►│ GND         │
└─────────────────────┘               └─────────────┘

ESP32 USB input  ◄──── Vehicle USB output (power)
```

The DNA switch ground and ESP32 ground are connected together to provide a common reference for the analog measurement. See [hardware wiring notes](docs/hardware.md).

- ESP32 development board
- Aftermarket ambient-lighting kit with its master controller
- Alfa Romeo Giulia DNA switch connector (analog signal from pin 5)
- USB connection to the vehicle's USB output for powering the ESP32

The ESP32 is powered through the car's USB output. The installation uses the DNA selector's analog signal as an input; it does not require the ESP32 to replace or modify the factory DNA selector logic.

## Repository structure

```text
.
├── README.md
├── firmware/        # ESP32 firmware
├── docs/            # Hardware and protocol notes
└── captures/        # Optional Bluetooth/Wireshark captures
```

Firmware, photographs, and sanitized protocol captures will be added as they are prepared for publication.

## Notes and limitations

- The analog voltage figures above are approximate measurements, not universal calibration values for every vehicle or ESP32 board.
- Compatibility is limited to the 2017 DNA switch configuration described above; later switch configurations are different and are not supported by this documented wiring.
- ESP32 ADC readings and thresholds depend on the board and its analog-input characteristics; use the values validated for the actual installation.
- BLE identifiers and command payloads should be taken from the captured traffic and the working firmware, not guessed.
- Do not connect an automotive signal directly to an ESP32 input unless its voltage range and electrical compatibility have been checked. The ESP32 input is not automotive 12 V tolerant.

## Disclaimer

This is an independent, personal retrofit project. It is not affiliated with, endorsed by, or supported by Alfa Romeo, Stellantis, or the manufacturer of the aftermarket ambient-lighting kit. Vehicle modifications are performed at the owner's discretion and responsibility.
