# uac2-bridge

An Atmosphère system module that lets the Nintendo Switch play system and game audio through **USB Audio Class 2.0 (UAC2) DACs**. The stock audio driver only understands UAC1. Many modern USB DACs and dongles are UAC2-only.

No game or system files are modified. The module sits between the audio sysmodule and the USB host service (`usb:hs`) and adjusts what audio sees.

> [!NOTE]
> **This project was written by AI.** The code, debugging and this README were produced by Claude (Anthropic's AI model) in Claude Code, directed and hardware-tested by a human. Read the code before trusting it with your console.

> [!WARNING]
> **Experimental.** Tested with **one DAC only** (Moondrop Dawn Pro 2) on Atmosphère 1.12.3, firmware 23.5.0, Switch 1. It may not work with yours. Read the known limitations below before installing.

## ⚠️ Known limitations

| Limitation | What it means for you |
|---|---|
| **Start of sounds after silence gets cut off** | Many DACs mute themselves during digital silence and take a moment to unmute. The first part of a sound (menu jingles, game launch sounds, dialogue after a pause) can be missing. This happens inside the DAC and the module cannot fix it. Continuous music and gameplay audio are fine. A USB-C splitter with PD charging between the console and the DAC makes this noticeably worse; plugging the DAC in directly mostly avoids it. Both setups work. |
| **16-bit stereo at 48 kHz required** | Your DAC must offer a 16-bit stereo playback mode that accepts 48 kHz. DACs with only 24/32-bit modes **will not work**: the module does not convert samples. |
| **High-speed (USB 2.0) DACs only** | A full-speed UAC2 DAC would be polled far too slowly and will not play correctly. |
| **Rate feedback ignored** | A DAC whose clock drifts noticeably from 48 kHz may click every so often. |
| **Tested on one DAC** | Everything beyond the Moondrop Dawn Pro 2 is untested. Expect problems and please [report](#reporting) your results. |
| **Slow wake from sleep** | For the first 2 to 5 seconds after waking, controller buttons do nothing while the DAC reconnects; the touchscreen works the whole time. Most of the delay is USB re-enumeration done by the console itself. The module also holds audio back for up to 1.5 s after a wake: a DAC that lost power during sleep (plugged in directly, no splitter) comes back so fast that audio would otherwise start too early and hang the system. |
| **One DAC at a time** | Several UAC2 DACs plugged in at once are not supported. |
| **No hardware volume/mute** | Use the console's volume. |
| **Changes system internals at runtime** | The module debug-attaches to the audio and usb sysmodules to patch memory. A bug here can freeze the console; see [recovery](#uninstall--recovery). |

## Install

1. Download the release zip and extract it to the root of your SD card. It contains:
   - `atmosphere/contents/0100000000005AC2/exefs.nsp`
   - `atmosphere/contents/0100000000005AC2/mitm.lst`
   - `atmosphere/contents/0100000000005AC2/flags/boot2.flag`
2. Reboot.
3. Plug in the DAC. When the volume indicator shows USB, audio is playing through the DAC.

## Uninstall / recovery

Delete `atmosphere/contents/0100000000005AC2` from the SD card on a PC and reboot.

If the console hangs at boot with the module installed, delete only the `flags` folder inside it. Please also open an issue with your log (`atmosphere/logs/uac2-bridge.log`).

## What works

- System sounds, home menu and games through the DAC at 48 kHz, 16-bit stereo.
- Sleep/wake and unplug/replug.
- The volume indicator switches to USB.

## How it works

The audio sysmodule (`0100000000000014`) talks to USB devices through `usb:hs`. This module man-in-the-middles that service for audio only (via Atmosphère's `mitm.lst` and boot2):

1. **Descriptors.** UAC2 interfaces are reported to audio as UAC1 (interface protocol 0x20 → 0x00). When audio reads the DAC's configuration descriptor, the module parses the real UAC2 descriptor. It then writes an equivalent UAC1 descriptor into audio's buffer, padded with skippable filler to the real length. The descriptor describes the DAC's own 16-bit stereo playback alt setting and endpoint.
2. **Packet timing.** Audio sends one 1 ms isochronous packet at a time. High-speed DACs usually poll every 125 µs microframe (`bInterval 1`), which would send audio's packets 8× too fast. Before audio opens the endpoint, the module sets `bInterval` to 4 (every 1 ms) in the usb sysmodule's copies of that endpoint descriptor.
3. **Sample rate.** UAC1 has no clock entities, and audio never sends a rate request. When audio selects the playback alt setting, the module sends the DAC a UAC2 `SET_CUR` for 48 kHz on the stream's clock source.
4. **Alt settings.** Audio drops to alt 0 and back each time it restarts its stream. The DAC stays on the playback alt, and those switches are answered from cached results, so the DAC does not mute and re-lock.

Everything else, including the audio data itself, is forwarded unchanged.

## Building

Requirements:
- devkitPro with devkitA64.
- libnx built from master: Atmosphère 1.12.3 needs a newer libnx than the last release.
- Atmosphère's source at the matching tag. It is included as a submodule.

```sh
git clone --recursive https://github.com/Flee-Time/uac2-bridge
cd uac2-bridge
make dist LIBNX=/path/to/libnx
```

`make dist` builds the module and writes the release zip to `dist/`. `make` alone builds only `uac2_bridge/out/nintendo_nx_arm64_armv8a/release/uac2_bridge.nsp`.

Repository layout:
- `uac2_bridge/` — the system module: `source/` (C++ module, `uac2.c` descriptor parser and UAC1 builder) and `uac2_bridge.json` (NPDM: permissions, syscalls)
- `sd/` — the SD-card files shipped next to the module (`mitm.lst`, `boot2.flag`)
- `tools/package.py` — builds the release zip
- `Atmosphere/` — Atmosphère source at the supported tag (submodule)

To build against an Atmosphère checkout somewhere else, pass `ATMOSPHERE_DIR=/path/to/Atmosphere`.

## Reporting

The module logs to `atmosphere/logs/uac2-bridge.log`. The previous boot's log is kept as `uac2-bridge.prev.log` in the same folder. When opening an issue, include:
- the DAC model,
- your Atmosphère and firmware versions,
- the log. The `patch: UAC2 ...`, `slow-ep:` and `rate:` lines show what the module found and did.

### Settings

On first boot the module writes `config/uac2-bridge/config.ini`. It contains `mode=8` (normal use) and a comment describing every mode. Modes 0–7 are diagnostic steps from development and give no USB audio. Reboot after editing it.

`hold_alt=1` (default) keeps the DAC on its playback alt setting when audio restarts its stream. With `hold_alt=0`, every switch goes to the DAC, which adds a mute and re-lock (about 180 ms on the Dawn Pro 2) each time.

## License

GPLv2, the same as Atmosphère. This module is built on libstratosphere. See [LICENSE](LICENSE).

Built on [Atmosphère](https://github.com/Atmosphere-NX/Atmosphere) and [libnx](https://github.com/switchbrew/libnx).
