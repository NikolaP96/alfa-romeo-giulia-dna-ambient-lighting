# DNA signal detection

The project uses the analog signal on pin 5 of the DNA switch connector found in the 2017 Giulia configuration used for development. The ESP32 reads this signal through GPIO34. The DNA switch ground is connected to ESP32 GND so both devices share a common reference.

**Compatibility limitation:** this method is specific to that DNA switch configuration. Later Giulia versions use a different switch configuration, and this pin-5 analog method should not be assumed to work on those vehicles.

## Approximate multimeter readings

The following approximate readings were observed at the DNA switch signal:

| DNA mode | Approximate voltage |
|---|---:|
| D | 200 mV |
| N | 400 mV |
| A | 600 mV |

## Firmware ADC ranges

The firmware uses `analogReadMilliVolts(GPIO34)` with `ADC_11db` attenuation and classifies the ESP32 readings using these ranges:

| Firmware range | Color sent | DNA mode mapping |
|---|---|---|
| 380–470 mV | Red | D |
| 580–670 mV | White | N |
| 720–800 mV | Green | A |

These are ESP32-reported millivolt ranges used by the current implementation. They are not interchangeable with the approximate multimeter readings above.

## Filtering and stability

- Samples are averaged over a 200 ms window.
- The same color range must be detected in two consecutive averaged readings before a color update is sent.
- Readings outside the configured ranges do not select a color.

The averaging and consecutive-reading check help prevent brief signal fluctuations from triggering unnecessary color changes.
