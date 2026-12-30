# Triscuit

A wardriving cluster made only of Seeed XIAO ESP32-C5 boards: one hub and up to 16 nodes scanning 2.4 GHz WiFi, 5 GHz WiFi and Bluetooth LE at the same time. Listening only.

**Status: 0.1.0, not yet tested on hardware.** The logic is tested on a PC and both firmwares compile. Unofficial; not made or endorsed by Biscuit Shop.

    manager  <--Bluetooth-->  hub  <--ESP-NOW-->  nodes

It grew out of [biscuit-diy-esp32](https://github.com/TheKurtRussell/biscuit-diy-esp32), which stays as it is. The Tab5 and Cardputer ADV managers there, and the Biscuit Manager app, work with the hub because it speaks the same protocol.

## Use
Flash and pair from the [web flasher](https://thekurtrussell.github.io/triscuit/).

## Who scans what
The hub shares the work out again whenever a node comes or goes.

| Nodes | Split | Every channel heard within* |
| --- | --- | --- |
| 1 | Everything, in turns | 9 s |
| 2 | 2.4 GHz + BLE / 5 GHz | 6.5 s |
| 3 | 2.4 GHz / 5 GHz / BLE | 6.5 s |
| 5 | 2.4 GHz / 5 GHz x3 / BLE | 2.5 s |
| 10 | 2.4 GHz x3 / 5 GHz x5 / BLE x2 | 1 s |

\* Calculated at 125 ms a channel; real rounds take a little longer.

## How it works
- The hub never scans, so it can stay on channel 1 and always hear its nodes. Nodes return there for a moment to hand over what they found.
- A node keeps its finds until the hub confirms them. If the manager is slow, the nodes wait. Losses are counted in the log.
- A node silent for 6 seconds is dropped, and the others take over its channels.
- A device is reported when new, when at least 6 dB stronger, or after 30 seconds.
- Messages between hub and nodes are not encrypted. The hub only listens to boards that were paired up close.

## Files
- `TriscuitHub`, `TriscuitNode`: the two firmwares
- `lib/Triscuit`: shared logic without radio code
- `test`: PC tests, with a pretend radio that loses packets

## Ways considered
More Bluetooth links (every link competes with scanning for the hub's radio), wires between boards (most reliable, but needs soldering), ESP-NOW (chosen).

## Later
A node screen in the managers; the Marauder v8 as a hub with its own screen; the original ESP32 boards as 2.4 GHz nodes; Zigbee and Thread.
