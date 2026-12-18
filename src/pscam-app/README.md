# pscam-app (developer build of the product engine)

> Development reference. This is a dev build target, not the product
> installer; end users should follow the [root README](../../README.md).

One native exe: firmware loader -> register init -> isoch capture ->
packed parse -> three IMFVirtualCamera publishers (Left/Right/Combined,
via the media-source DLL named pipes) -> WASAPI mic render to VB-CABLE
Input if present. No Python/OpenCV/ffmpeg in this path. Build:
`scripts/build-pscam-app.ps1` (copies hash-verified libusb-1.0.dll beside
the exe in build/).

## Run

```
build\pscam-app.exe                      # live publish (default)
build\pscam-app.exe --full-init          # also replay full PS4EYECam register init pre-alt
build\pscam-app.exe --synthetic          # publish DLL synthetic pattern (no device)
build\pscam-app.exe --self-test-parser   # parser/audio synthetic check (no device)
build\pscam-app.exe --test-tone --seconds 10   # 440 Hz tone to CABLE Input (test-only)
build\pscam-app.exe --probe-regs         # register-tunnel diagnostic (sensor/AK reads)
build\pscam-app.exe --gain 4             # PU gain 0..8 (live exposure trim)
build\pscam-app.exe --exposure-manual 100  # CT manual attempt (100us units; firmware AE compensates)
build\pscam-app.exe --reset-first        # port-reset then loader cycle (bus reset only)
build\pscam-app.exe --seconds 30         # auto-exit
```

Bring-up order (default): set config, claim IF0+IF1, sensor check log,
AK5703 grouped bring-up (pre-alt), alt 1, VS probe/get/commit
(payload 49152, bmHint=1), CT AE auto (+PU gain if --gain), iso ring
16pkts x 8, parse, pipe-serve NV12 to the media-source DLL.
Idle: capture pauses after 30 s without pipe demand, resumes on demand.
Logs: console + `build/logs/pscam-app-run.log`.

Status note (final 1.0.0): on a proven rear USB3 port (DEV_15B7)
streaming restarts between program runs without a replug; a replug is
only required to re-upload firmware after power loss. Front DEV_43F7
ports upload/init but stall iso streaming (see the [root README](../../README.md)).
Synthetic/publisher paths work without a device.