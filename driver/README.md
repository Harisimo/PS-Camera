# Driver bindings and virtual-camera registration

## Supported path — one approval

Normal users need only one of these commands (each shows exactly one UAC prompt; a VB-Audio signed-driver dialog may appear inside):

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\install-all.ps1     # install everything
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\uninstall-all.ps1   # remove everything
```

Build the binaries first (non-elevated): `scripts\build-virtual-camera.ps1` and `scripts\build-pscam-app.ps1`.

`install-all.ps1` registers the media source, installs the WinUSB INF, deploys the app, fetches and verifies the firmware, installs VB-CABLE if missing, registers the app in the Start menu and Settings → Apps, enables autostart, launches the tray and prints an Installed / warnings / next-steps summary. `uninstall-all.ps1` reverses it.

## Virtual cameras and CLSIDs

Four media-source CLSIDs are defined (frozen in `src/virtual-camera/pscam_vcam.h`):

| Camera | CLSID | Status |
|---|---|---|
| Legacy single camera | {319B5368-213F-47FF-8CDA-83CE6C69C509} | registered, then retired on install |
| PSCamera Left | {682B42E3-9AE4-4524-A659-77B7278D27BC} | active |
| PSCamera Right | {BD03724C-7878-4046-953D-33DD023D5E4C} | active |
| PSCamera Combined | {93DE04BF-C6B6-429E-935B-7DB044A585FF} | active |

That is **three virtual camera devices** (Left, Right, Combined) plus one legacy compatibility CLSID. `scripts\register-mediasource.ps1` deletes the retired legacy key right after `regsvr32` (before restarting Frame Server), then verifies that the three active CLSIDs point at the installed DLL; the engine recreates the cameras with fixed per-eye SIDs. See `src/virtual-camera/README.md`.

## Driver bindings

- **Boot mode (PID_0580):** a pre-existing staged package (originally `usb_boot.inf`, Microsoft WinUSB) predates this project. Our scripts never install, delete or modify it, and its published `oem<NN>.inf` name is left alone.
- **Running mode (PID_058B&MI_00):** our `driver/inf/pscam-running.inf` binds inbox WinUSB to the IAD function node only (no MI_01 or whole-device line), with its own DeviceInterfaceGUID {09400284-9E3A-49D7-91C1-57AFB5FD1A14}, provider and catalog. At install the driver is published under a dynamically assigned `oem<NN>.inf` name, recorded in the install record; the number varies by machine. Signing uses SDK `makecat`/`signtool` when available, otherwise a prebuilt, hash-matched catalog and certificate are imported (no SDK download). Do not disable Secure Boot, HVCI or Smart App Control. On uninstall the device rebinds to inbox `usbvideo` (rescan or replug if it shows absent/unknown).

## Historical provenance (dated records)

- Published `oemNN.inf` names vary by machine. Treat any specific number as history, not as a current installed name.
- Standalone helpers (`driver/install-driver.ps1`, `driver/uninstall-driver.ps1`, `scripts/register-mediasource.ps1`, `scripts/install-vbcable.ps1`, `scripts/uninstall-vbcable.ps1`) are developer tools and each self-elevates once. Normal users should not need them.