# uac2-bridge

An Atmosphère system module that lets the Nintendo Switch play system and game audio through **USB Audio Class 2.0 (UAC2) DACs**. The stock audio driver only understands UAC1. Many modern USB DACs and dongles are UAC2-only.

No game or system files are modified. The module sits between the audio sysmodule and the USB host service (`usb:hs`) and adjusts what audio sees.

> **Status: experimental.** Tested only with a Moondrop Dawn Pro 2 on Atmosphère 1.12.3 and firmware 23.5.0 (Switch 1). Reports for other DACs are welcome. See [Reporting](#reporting).

## Install

1. Download the release zip and extract it to the root of your SD card. It contains:
   - `atmosphere/contents/0100000000005AC2/exefs.nsp`
   - `atmosphere/contents/0100000000005AC2/mitm.lst`
   - `atmosphere/contents/0100000000005AC2/flags/boot2.flag`
2. Reboot.
3. Plug in the DAC. When the volume indicator shows USB, audio is playing through the DAC.

## Uninstall / recovery

Delete `atmosphere/contents/0100000000005AC2` from the SD card on a PC and reboot.

If the console hangs at boot with the module installed, delete only the `flags` folder inside it. Please also open an issue with your `usbhs_probe.log`.

## What works

- System sounds, home menu and games through the DAC at 48 kHz, 16-bit stereo.
- Sleep/wake and unplug/replug.
- The volume indicator switches to USB.

## Known limits

- **The start of a sound after silence can be cut off.** Many DACs mute themselves on digital silence and take a moment to unmute; the Dawn Pro 2 does. This happens inside the DAC.
- **The DAC needs a 16-bit stereo playback mode that accepts 48 kHz.** The module does not convert samples, so DACs that only offer 24/32-bit modes will not work.
- **Only high-speed (USB 2.0) DACs are supported.** A full-speed UAC2 DAC would be polled far too slowly.
- **The DAC's rate feedback is ignored.** A DAC whose clock drifts noticeably from 48 kHz may click every so often.
- Only one DAC at a time.
- Hardware volume and mute are not exposed. Use the console volume.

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
git clone --recursive <this repo>
cd uac2-bridge/uac2_bridge
make -j8 nx_release LIBNX=/path/to/libnx
```

The output is `out/nintendo_nx_arm64_armv8a/release/uac2_bridge.nsp`. Copy it to `atmosphere/contents/0100000000005AC2/exefs.nsp`.

To build against an Atmosphère checkout somewhere else, pass `ATMOSPHERE_DIR=/path/to/Atmosphere`.

## Reporting

The module logs to `usbhs_probe.log` at the SD root. The previous boot's log is kept as `usbhs_probe.prev.log`. When opening an issue, include:
- the DAC model,
- your Atmosphère and firmware versions,
- the log. The `patch: UAC2 ...`, `slow-ep:` and `rate:` lines show what the module found and did.

### Debug modes

An optional file, `usbhs_probe.mode`, at the SD root holds a single digit. Without the file, the module runs mode 8 (normal operation). Modes 0–6 are diagnostic steps used during development: logging only, protocol rewrite only, and so on. See the top of `uac2_bridge/source/usbhs_probe_main.cpp`.

## License

GPLv2, the same as Atmosphère. This module is built on libstratosphere. See [LICENSE](LICENSE).

Built on [Atmosphère](https://github.com/Atmosphere-NX/Atmosphere) and [libnx](https://github.com/switchbrew/libnx).
