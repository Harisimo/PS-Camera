# PS Camera — PS4 Camera as three Windows 11 virtual cameras

PS Camera turns a PlayStation 4 Camera (OV580) into three Windows virtual cameras — **PSCamera Left**, **PSCamera Right** and **PSCamera Combined** — plus a microphone for calls. It is a small, self-contained Windows 11 x64 application: it uploads firmware to the camera, captures the stereo video and 4-channel microphone directly over USB, and publishes standard virtual cameras and a virtual mic that Zoom, Teams, the Camera app and OBS can select.

It is open source (GPL-2.0-or-later). No OBS, PSCam4Win, PyVirtualCam or UnityCapture is required.

> **Disclaimer — vibecoded:** this project was fully vibecoded: built end-to-end with AI assistance. It is provided as-is with no warranty; review it before trusting it with anything important.

## Quick start

1. **Download** the Windows 11 x64 release ZIP (`PS-Camera-v1.0.0.zip`) and extract it to a local folder.
2. **Run `Install.bat`** from that folder. Approve the single User Account Control (UAC) prompt; a separate signed-driver confirmation from VB-Audio may appear — approve it only if it names BUREL VINCENT / Microsoft WHQL.
3. **Plug the camera** into a rear USB 3 socket on the motherboard using its AUX-to-USB3 adapter. The tray icon appears and streaming starts automatically.
4. **Confirm the tray** icon is running (right-click it for Start/Stop streaming). If it is absent, start **PS Camera** from the Start menu.
5. **In your call app**, choose `PSCamera Left`, `PSCamera Right` or `PSCamera Combined` as the camera, and `PS Camera Microphone (VB-Audio Virtual Cable)` as the microphone.

The first install needs internet access (firmware and, if not already present, VB-CABLE). For an offline install, see [Install](#install).

## Requirements and limitations

- **Windows 11, 64-bit.** Visual Studio 2022 C++ build tools and Python 3 are needed only to [build from source](#build-from-source).
- **The PS4 Camera and an AUX-to-USB3 adapter** (Sony CFI-ZAA1 or equivalent).
- **Rear USB 3 ports only.** Proven motherboard sockets: the top blue USB3 (socket 3) and the stacked blue pair (socket 7) on the DEV_15B7 controller, and the rear USB-C socket (socket 8) on DEV_15B6. Front-panel ports (DEV_43F7) and USB 2.0 sockets cannot stream — see [Troubleshooting](#troubleshooting).
- **The tray must keep running.** There is no background service; when `pscam-app.exe` exits, the cameras disappear.
- **The microphone needs VB-CABLE.** Audio is delivered through VB-Audio Virtual Cable; the installer adds it if missing. Your system's default input/output is never changed.
- **Firmware is fetched at install**, not bundled (proprietary Sony blob). Offline installs can side-load a verified `firmware.bin`; see [Install](#install).
- **Video is NV12 only**: Left/Right up to 1280x800@60, 640x400@120, 320x192@240; Combined follows the current tier at 1312x800, 656x400 or 336x192 (up to 60 fps at the 1280x800 tier). There is no still-image capture and no camera calibration/rectification in the product.
- **The Combined view** is a fused frame from both eyes; expect a visible centre seam and some parallax at object boundaries.
- **Low light:** at 60 fps exposure is capped at 1/60 s. Pick a 30 fps tier for a brighter picture.
- No uploads of any kind; every download is hash-verified.

## Install

Double-click `Install.bat` in the extracted folder:

- One UAC prompt covers the whole install. A VB-CABLE vendor signed-driver dialog may appear inside it (BUREL VINCENT / Microsoft WHQL).
- It installs the WinUSB driver binding for the camera, the virtual-camera media source, the tray app and its libusb sidecar under `C:\ProgramData\PSCamera\`, fetches and verifies the firmware into `app\firmware\`, installs VB-CABLE if it is missing, and registers the app in the **Start menu** and **Settings → Apps**.
- It enables **Start with Windows** for the current user and launches the tray at the end. `scripts\install-all.ps1` is the same installer invoked from PowerShell.
- If the firmware fetch or VB-CABLE install fails, the rest still installs; the console prints a clear warning with retry URLs/pins and exits non-zero. The app entries are created regardless.
- **Offline install:** place a verified `firmware.bin` beside `Install.bat` (or at `third_party\firmware\ov580-firmware.bin`) before running it. Size and hashes are checked; a wrong blob is refused. VB-CABLE is still needed for the mic, and a pre-existing VB-CABLE is preserved.
- **Optional:** to keep the current VB-CABLE capture-device name, run `powershell -NoProfile -ExecutionPolicy Bypass -File scripts\install-all.ps1 -NoRename` instead of the .bat. Renaming is cosmetic; failure only warns.
- Driver signing uses SDK `makecat`/`signtool` when available, otherwise a prebuilt, hash-matched catalog and certificate are imported — no SDK download. Do not disable Secure Boot, HVCI or Smart App Control.

## Daily use

- The tray starts with Windows and when the camera is connected; it shows a system-tray icon. Right-click it for **Start streaming / Stop streaming** (one toggle), video mode, Video and Audio filter checkmarks, auto-connect and Start-with-Windows toggles, and Exit. A manual Stop keeps streaming off until you press Start again.
- Cameras: **PSCamera Left** and **PSCamera Right** (NV12) and **PSCamera Combined** (fused NV12). Tiers: 1280x800@60/30/15 (Combined 1312x800), 640x400@120/60/30 (Combined 656x400), 320x192@240/120/60 (Combined 336x192), all up to 60 fps at the top tier. Combined offers only the current tray tier's fused format — reopen the camera in your app after changing tiers.
- Microphone: **PS Camera Microphone (VB-Audio Virtual Cable)**, fallback name **CABLE Output**. Input and output are independent; keep Output on your speakers/headphones. If the endpoints do not appear after install, reboot (vendor requirement) and check again.
- Denoise and mic DSP are on by default and remembered; turning them off gives raw video/audio. Toggling restarts the engine.
- If no app requests frames for 30 s, capture pauses and resumes on demand.
- Logs: `%LOCALAPPDATA%\PSCamera\pscam-app.log`. If the tray hangs, exit it from the menu or end `pscam-app.exe` in Task Manager → Details.

## Troubleshooting

| Symptom | Fix |
|---|---|
| No image, black camera, or a wedged stream | Reseat the adapter and replug into a proven rear USB3 socket; wait about 10 s. |
| Camera is on a front-panel port | Front DEV_43F7 ports upload firmware but never stream. Move to a rear DEV_15B7 or DEV_15B6 port; `scripts\enumerate-camera.ps1` reports the controller. |
| Dark or dim picture at 60 fps | Choose a 30 fps tier in the tray Video menu (exposure is capped at 1/60 s at 60 fps). |
| Stale or wrong resolution/fps list in an app | Start the tray before opening the app; in the tray use Stop then Start, then reopen the app. If still stale, restart the Windows Camera Frame Server service or reboot. |
| Camera not found | Reseat/replug on a rear port; confirm `USB Boot` (0580) or `USB Camera-OV580` enumerates. If the old single `PSCamera (Windows Virtual Camera)` name appears, reinstall with `Install.bat`. |
| Tray not running / not autostarted | Start **PS Camera** from the Start menu; check that `Run\PSCamera` points to `C:\ProgramData\PSCamera\app\pscam-app.exe`, and rerun `Install.bat` if missing. |
| Microphone silent | Set **PS Camera Microphone (VB-Audio Virtual Cable)** as input in Windows Settings → Sound and in the call app; keep Output on your speakers. Restart the tray after VB-CABLE install; if endpoints are missing, reboot. |
| Sound Recorder shows the bare adapter name | An audio-service restart or reboot updates the display name; the registered device name is correct. |
| Firmware fetch failed, offline machine | Put the verified `firmware.bin` beside `Install.bat` (or in `third_party\firmware\`), then rerun `Install.bat` or `scripts\fetch-firmware.ps1 -OutDir third_party\firmware`. |
| Unsigned-driver prompt | The driver is self-signed (CN=PSCamera Project Driver Signing). Approve our prompt and the BUREL VINCENT / Microsoft WHQL dialog only. |

## Uninstall

Use **Settings → Apps → PS Camera → Uninstall**, or double-click `Uninstall.bat` in the extracted folder (one UAC prompt). This removes the app and media-source files, the driver binding and virtual-camera registrations, the Start-menu shortcut and Apps entry, the `Run\PSCamera` autostart value, preferences, logs and installer state under `C:\ProgramData\PSCamera\`. VB-CABLE — the virtual audio cable that carries the microphone sound — is removed too, but only if PS Camera installed it. If VB-CABLE was already on the PC before PS Camera, it is left in place: it is a separate third-party product (VB-Audio) that other apps may use. To remove a pre-existing VB-CABLE, use VB-Audio's own uninstaller. The extracted package folder and ZIP are left untouched. The pre-existing boot-mode driver binding is never changed.

## Build from source

You need **Windows 11 x64**, **Visual Studio 2022** with the "Desktop development with C++" workload (or Build Tools), the **Windows SDK** (for `rc.exe`) and **PowerShell**. **Python 3** is only for the small firmware-loader helper in step 1; the C++ binaries compile without it. The scripts find Visual Studio automatically. From the repository root, in PowerShell:

1. `python -m venv --system-site-packages .venv`, then `.\.venv\Scripts\python.exe -m pip install -r src\firmware-loader\requirements.txt` — creates a private Python environment for the firmware-loading tool. Optional: skip it if you only want the C++ binaries.
2. `powershell -NoProfile -ExecutionPolicy Bypass -File scripts\fetch-libusb.ps1` — **required before compiling**: downloads the official libusb 1.0.30 archive, checks its hash and stages the x64 `third_party\libusb\libusb-1.0.dll` with headers and an import library. The app build pins the pristine DLL hash, so the scrubbed copy shipped in a release would fail here.
3. `powershell -NoProfile -ExecutionPolicy Bypass -File scripts\fetch-firmware.ps1 -OutDir third_party\firmware` — **needed only to run with a camera, not to compile**: fetches and hash-verifies the Sony firmware blob into `third_party\firmware\`. Without `-OutDir` it goes to external installer state under `C:\ProgramData\PSCamera\` instead.
4. `powershell -NoProfile -ExecutionPolicy Bypass -File scripts\build-virtual-camera.ps1` — compiles the virtual-camera media-source DLL and a publisher test host into `build\`.
5. `powershell -NoProfile -ExecutionPolicy Bypass -File scripts\build-pscam-app.ps1` — compiles the tray/engine `build\pscam-app.exe`, generates its icon and resources and copies the checked libusb DLL beside it.
6. `.\build\pscam-app.exe --self-test-parser` — a quick non-elevated self-test that needs no camera or admin rights.

Every script prints what it produced and stops with an error if a required input is missing or a hash does not match. Binaries land in `build\`; downloaded inputs land in `third_party\`. Nothing proprietary is stored in the repository: the firmware blob, libusb archive/DLL and VB-CABLE ZIP are all fetched with hash pins.

**Running the result:** compiling alone does not install drivers, virtual cameras or the microphone cable. To use the camera, run `Install.bat` (or `scripts\install-all.ps1`), which registers those and places the firmware; then plug the camera into a rear USB3 port and start the tray. VB-CABLE is only needed for the microphone, never for compiling.

## Documentation map

- **Using the product:** this README; the measured specification is `SPEC.md` in the release package.
- **Contributing and provenance:** [third-party provenance](docs/third-party.md) lists download sources and hashes.
- **Engineering notes:** [research notes](docs/research.md) — findings, experiments and rejected approaches; how the camera, video and audio pipelines work.

## License and third party

GPL-2.0-or-later ([LICENSE](LICENSE), [licenses/GPL-2.0.txt](licenses/GPL-2.0.txt)). libusb is LGPL (fetched, not stored in the source tree); the Sony OV580 firmware is proprietary and fetched at install; VB-CABLE is donationware and never bundled. Provenance: [docs/third-party.md](docs/third-party.md).