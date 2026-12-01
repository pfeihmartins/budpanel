# melobuds fork of ldac-a2dp-windows

Fork of [yariktop133/ldac-a2dp-windows](https://github.com/yariktop133/ldac-a2dp-windows)
(Apache-2.0, see `LICENSE` and `NOTICE`), branch `melobuds`, based on upstream `b616e01`.
Goal: LDAC up to 96 kHz / 24 bit from Windows 11 to the QCY MeloBuds Pro on an
Intel AX201 radio, without touching any other Bluetooth device.

LDAC is Sony's. The encoder (`third_party/libldac`, AOSP) is Apache-2.0; using it
in a product needs Sony's certification. This fork is for personal use.

## Changes from upstream

| Area | Change | Why |
|---|---|---|
| `driver/LdacA2dp/ioctl.c` | Every IOCTL except `GET_STATUS` requires the caller's process to run as LocalSystem (`CallerIsLocalSystem`, from the IRP's requestor process token) | The device interface has default PnP security, so any local program could inject audio or drop the link |
| `driver/LdacA2dp/ioctl.c`, `l2cap.c` | The `MediaInFlight` slot is reserved with one `InterlockedIncrement` before sending | Check-then-increment let parallel `SEND_MEDIA` requests overshoot the limit |
| `driver/LdacA2dp/driver.h` | `ntifs.h` instead of `ntddk.h` | Token queries for the caller check |
| `driver/LdacA2dp/LdacA2dp.inx` | Adds the generic `_LOCALMFG&0002` IDs (MeloBuds publish no VID/PID), keeps the JBL IDs | The headphones have no other hardware ID |
| `installer/bind-device.ps1` (new) | Forces the driver onto the 110B/110E/110C devnodes of one Bluetooth address with `DiInstallDevice`, records the previous drivers, `-Restore` puts them back, `-List` changes nothing | A wildcard INF with `/install` would take every sink on the radio |
| `installer/install.ps1` | `pnputil /add-driver` without `/install`, then `bind-device.ps1` (`-Address` / `-Name`) | Same |
| `installer/uninstall.ps1` | Deletes the bind record | Cleanup |
| `tools/stand/` | Removed `stand-admin-setup.ps1` (SYSTEM task any user can start) and `keylog.ps1` | Test-VM tooling that must never run on a real PC |

## Build on VS 2022 Build Tools (this machine)

1. VS component `Component.Microsoft.Windows.DriverKit.BuildTools` (registers the
   `WindowsKernelModeDriver10.0` toolset) and, for a release build, the Spectre-mitigated libraries.
2. `nuget restore driver\packages.vs17.config -PackagesDirectory driver\packages`
   (WDK/SDK 10.0.26100.6584: the 10.0.28000 packages only carry build tasks for VS 18;
   `driver\Directory.Build.props` picks the version from `$(VisualStudioVersion)`).
3. `build_driver.cmd Release`.

## User-mode route (Secure Boot stays on) - `usermode/`

The kernel driver above needs test signing (Secure Boot off) until it is attestation-signed.
The user-mode route instead lends the Intel radio to BTstack (`port/windows-winusb-intel`,
which uploads the Intel firmware itself) and gives it back:

- `usermode/radio-mode.ps1 -Mode List|Ldac|Windows`: switches `USB\VID_8087&PID_0026`
  between the Intel driver (recorded in `%ProgramData%\LdacA2dp\radio-previous.json`) and
  WinUSB. A compatible-driver search over all INFs fails with ERROR_NO_INF on this radio, so
  each direction builds its list from one INF.
- `usermode/winusb-intel/IntelBtWinUsb.inf`: class USBDevice, `Include=winusb.inf` (Microsoft's
  own winusb.sys, no binary of ours). `sign-winusb-inf.ps1` signs its catalog with a
  non-exportable key that is deleted right after signing and trusts only the public
  certificate; `unsign-winusb-inf.ps1` undoes it.
- Entering LDAC mode needs a restart: with Windows running, the switch is always vetoed
  (PNP_VetoOutstandingOpen on the headphones' A2DP devnode, held in the kernel by the Intel
  Smart Sound Bluetooth audio offload, even with the audio services stopped). So
  `radio-mode.ps1 -Mode Ldac -AtNextBoot` records WinUSB and the radio comes up on it at the
  next boot; `-Mode Windows` is instant. A vetoed switch is rolled back on the spot.
- `service/btstack_sink.cpp` + `ldacsvc-bt` (CMake option `BTSTACK_ROOT`): the service's own
  pipeline (source, resampler, libldac + ABR, warm-up) with a BTstack sink on its own thread:
  LDAC-only stream endpoint, configuration chosen by `a2dp_select_ldac` (prefers 96 kHz),
  complete media packets through `a2dp_source_stream_send_media_packet`, refused packets
  retried, `timeBeginPeriod(1)`. Reuses the Windows link key when run as LocalSystem.
- `usermode/btstack/btstack_chipset_intel_firmware.c`: BTstack's Intel loader plus the TLV
  Read Version this AX201 uses (upstream refuses it): firmware `ibt-1040-4150.sfi/.ddc`
  (linux-firmware alias of `ibt-1040-0041`), RSA header, ECDSA header skipped (payload at 964),
  boot address from the firmware's 0xfc0e (`0x00100800`). `test_intel_tlv.c` checks the parser
  against the controller's real reply.
- `usermode/test-ldac.ps1` (admin): runs `ldacsvc-bt` once as LocalSystem (temporary scheduled
  task) with a test tone, `-StayInLdac` keeps the radio in LDAC mode for repeated tests.
- Firmware in `build\firmware` (Intel redistributable licence, not in git).
- While in LDAC mode Windows has no Bluetooth (BLE mouse, speakers, headphone mic).

### Enabling LDAC in the headphones from Windows - `usermode/qcy/`

The MeloBuds Pro ship with LDAC off and only the Android QCY app has the switch. Its protocol
(QCY app 4.0.7, `com.qcymall.qcylibrary.QCYHeadsetClient`, read statically with jadx):
BLE service `0xA001`, write `0x1001`, notifications `0x1002`, frames `FF <len> <cmd> <n> <data>`;
LDAC is single value 35: read `FF 03 FE 01 23`, on `FF 03 23 01 01`. `qcyble.cpp`
(C++/WinRT) does `scan`, `read` and `ldac on|off`, nothing else. The headphones advertise as
their own LE address (company `0x521C`) only when no iPhone holds them. Never send commands
1/2/3/13 (reset, clear pairing, factory reset, test mode). `qcy-ldac.ps1` / `qcy-listen.ps1`
are the first attempts over the WuQi RFCOMM channel `0x7033` (the CLI, not the settings
channel): no reply there.

### Result (28/11/2026)

LDAC 96 kHz / stereo from Windows to the QCY MeloBuds Pro, Secure Boot on, heard by the user:
1021 packets, 0 dropped; ABR settles at ~330-500 kbit/s on the internal AX201 depending on where
the headphones are (in the ears: 396 kbit/s). Out of the ears they play nothing (wear detection).
Not done yet: system audio (a virtual endpoint to capture), volume (no AVRCP), panel buttons.

## Status (28/11/2026)

- Host tests built with MSVC directly (no CMake here): AVDTP core 326 checks, service +
  libldac + ABR + resampler 1454 checks, 0 failures.
- Kernel driver: Release build with Spectre mitigation, 0 errors, 0 warnings, inf2cat OK:
  `build\LdacA2dp\Release\LdacA2dp\` (`LdacA2dp.sys` 57 KB, `LdacA2dp.inf`, `ldaca2dp.cat`),
  unsigned (`SignMode=Off`). Binary has CFG, NX, dynamic base, high-entropy VA.
  `build\drv-check\` is an older check build without Spectre mitigation: do not install it.
- Not installed. Installing needs, as the user's own decision: Secure Boot off,
  `bcdedit /set testsigning on`, a certificate generated and kept on this machine.
- `bind-device.ps1 -List` verified on the real machine: finds the three MeloBuds devnodes
  and the drivers Windows offers for them.
- Expected on Intel (upstream `docs/real-machine.md`): LDAC 96 kHz/24 bit at ~500-660 kbps
  (ABR); 990 kbps not proven on this radio.
