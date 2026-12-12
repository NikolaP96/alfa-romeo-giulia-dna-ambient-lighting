# BLE protocol notes

## Investigation method

The communication between the Magic Lantern Android app and the ambient lighting controller was investigated by:

1. Enabling Bluetooth HCI snoop logging on the Android device.
2. Using the Magic Lantern app to change lighting settings.
3. Inspecting the captured Bluetooth traffic in Wireshark.
4. Implementing the color command used by the ESP32 firmware.

## GATT identifiers

The current firmware looks up:

- BLE service UUID: `0xFFF0`
- BLE characteristic UUID: `0xFFF3`

## Color command

The firmware sends a 9-byte payload using a write without response:

| Byte index | Value / meaning |
|---:|---|
| 0 | `0x7E` |
| 1 | `0x07` |
| 2 | `0x05` |
| 3 | `0x03` |
| 4 | Red component |
| 5 | Green component |
| 6 | Blue component |
| 7 | `0x10` |
| 8 | `0xEF` |

RGB values currently used:

| Color | RGB bytes |
|---|---|
| Red | `FF 00 00` |
| White | `CD CD CD` |
| Green | `00 FF 00` |

The packet format above is transcribed from the current firmware implementation. The repository does not yet include the original HCI snoop capture or a full protocol specification.

## Scope

The current firmware implements color updates only. It does not document or claim control of power, effects, brightness, or other features exposed by the mobile app.
