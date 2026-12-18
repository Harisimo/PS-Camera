# virtual-camera (media-source DLL + publisher host)

> Development reference for the media-source DLL and test publisher; see
the [root README](../../README.md) for product use.

- `mediasource.cpp` -> `pscam-mediasource.dll`: COM custom media source
  loaded by Windows Frame Server. Activate factory per CLSID: four are
  defined (frozen; see `pscam_vcam.h`) — legacy {319B5368-...} (retired
  at install), Left {682B42E3-...}, Right {BD03724C-...} and Combined
  {93DE04BF-...}. These give three virtual camera devices.
  Kind 0 = synthetic
  pattern (Step A), kind 1 = named-pipe live frames (NV12 at negotiated
  geometry; synthetic fallback if the app is absent).
- `publisher_main.cpp` -> `pscam-publisher-test.exe`: Step A test host
  (--selftest in-process, --direct stream contract, --activate-test via
  registered CLSID, --publish creates Left+Right virtual cameras for
  --seconds). The product registrar role lives in pscam-app.exe.
- Build: `scripts/build-virtual-camera.ps1`. Registration (HKLM, one
  elevated install): `scripts/register-mediasource.ps1` or the bundled
  `scripts/install-all.ps1` (single prompt total). Installed DLL copy:
  `C:\ProgramData\PSCamera\mediasource\`.