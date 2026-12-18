# Firmware loader (OV580 upload)

> **Development tool only.** A product install needs no Python and no
> firmware loader: `Install.bat` / `scripts\install-all.ps1` fetches and
> verifies the firmware automatically. See the [root README](../../README.md).

Uploads the pinned Sony OV580 firmware to a PS4 Camera in USB Boot mode
(VID_05A9/PID_0580) over USB control transfers, per the protocol in
ps4eye/ps4eye `ps4eye_init.py` and psxdev/OrbisEyeCam
`OrbisEyeCam.cpp::firmware_upload` (512-byte chunks `0x40/0x00`,
wValue=offset, wIndex from 0x14 incrementing per 64 KiB segment;
trigger `0x2200/0x8018/[0x5B]`). Verified blob: 68,032 bytes,
SHA-1 8b8a6621d358f6782c2e3b31aac2cdfb25102c00 (see
docs/third-party.md). The loader refuses mismatched blobs, verifies
VID/PID before any transfer, and is a no-op if the camera already runs
firmware (PID_058A/058B). Firmware is RAM-only: replug = re-run.

## Setup (once, project-local only)

```powershell
python -m venv --system-site-packages .venv
.\.venv\Scripts\python.exe -m pip install -r src\firmware-loader\requirements.txt
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\fetch-firmware.ps1 -OutDir third_party\firmware
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\fetch-libusb.ps1
```

## Usage

`fetch-firmware.ps1` now defaults its `-OutDir` to
`C:\ProgramData\PSCamera\state\firmware`; pass
`-OutDir third_party\firmware` as above so the loader's default blob path
`<repo>\third_party\firmware\ov580-firmware.bin` is populated. The script's
parameters are `-OutDir` and optional `-SideLoadPath` (no positional args).

```powershell
.\.venv\Scripts\python.exe src\firmware-loader\firmware_loader.py --help
.\.venv\Scripts\python.exe src\firmware-loader\firmware_loader.py --dry-run
.\.venv\Scripts\python.exe src\firmware-loader\firmware_loader.py
```

libusb is loaded from the explicit path `third_party/libusb/libusb-1.0.dll`
(override: `--libusb` or env `PSCam_LIBUSB_DLL`); it is never copied to
System32. Logs go to `logs/` (gitignored). Exit codes: 0 ok/already
running, 2 device not found/wrong, 3 firmware hash mismatch,
4 transfer failed, 5 backend unavailable, 6 upload sent but
re-enumeration not observed.