# Third-party downloads and provenance

Every third-party download and provenance source is listed here with its exact URL and
SHA-256. Binaries are gitignored; only hash manifests (text) and this
file are tracked. No upload of any kind was made. Downloads were
fetched only by the pinned scripts in `scripts/` (firmware, libusb)
or by pip into the project `.venv/` (pyusb, and pip itself inside the
venv - see last section).

## 1. OV580 firmware blob (Sony firmware, community-redistributed dump)

- Project file: NOT shipped. The blob is neither tracked nor bundled in
  release packages; at install time it is written to
  `C:\ProgramData\PSCamera\app\firmware\ov580-firmware.bin`.
- Fetch script: `scripts/fetch-firmware.ps1` (runs during install).
- Sources tried in order: a verified offline side-load, then
  https://raw.githubusercontent.com/psxdev/OrbisEyeCam/master/bin/firmware.bin
  (primary), then
  https://raw.githubusercontent.com/Hackinside/PS4-CAMERA-DRIVERS/master/firmware.bin
  (mirror). Upstream project: https://github.com/psxdev/OrbisEyeCam
  (no LICENSE file detected in the repo at fetch time).
- Offline side-load: place a verified `firmware.bin` beside Install.bat
  (package root), or at `<root>\third_party\firmware\ov580-firmware.bin`;
  both are checked against the pins below before use.
- Size: 68,032 bytes
- SHA-256: `09513d1068b9b5e23b09e03bca5640ed4d01830b034b9802395006b14a927b01`
- SHA-1:   `8b8a6621d358f6782c2e3b31aac2cdfb25102c00`
  (matches upstream `bin/firmware.bin.md5` = 24afe3c941dc599aafd23ac5170a4d14
  and the machine-readable pin in `third_party/firmware/SHA256SUMS`)
- MD5:     `24afe3c941dc599aafd23ac5170a4d14`
- Licence/provenance note: Sony firmware dump, not open source and not
  redistributable from this repository or the release package. It is
  RAM-uploaded only and is fetched+hash-verified at install; the loader
  refuses any blob whose size/hashes differ from the pins above.
- Machine-readable manifest: `third_party/firmware/SHA256SUMS` (tracked text
  documenting the pins; no blob is stored in the repository or package).

## 2. libusb 1.0.30 Windows binaries (official release archive)

- Project file: `third_party/libusb/libusb-1.0.dll` (gitignored), staged
  from `VS2022/MS64/dll/libusb-1.0.dll` inside the archive; full archive
  and extraction tree under gitignored `third_party/libusb/archive/`
  and `third_party/libusb/_extract/`
- Fetch script: `scripts/fetch-libusb.ps1` (verifies archive SHA-256
  before extraction; extracts with Windows tar.exe)
- Archive URL:
  https://github.com/libusb/libusb/releases/download/v1.0.30/libusb-1.0.30.7z
- Archive size: 7,484,182 bytes
- Archive SHA-256: `7fb1dfec805b97983763d7d0ae244320da12add1003d4249c96cc4d586398c79`
  (matches the upstream release expanded_assets listing)
- Staged DLL SHA-256: `7cbf37e76dae9c840c7e8dbf7348ee8897dcc86c8ba45e46ada60b89411569f7`
- DLL size: 166,400 bytes
- Licence: LGPL (see COPYING inside the libusb archive; loaded by
  explicit path only, never copied to System32 or PATH)
- Machine-readable manifest: `third_party/libusb/SHA256SUMS` (tracked text)

## 3. PyUSB 1.3.1 (pip, project .venv only)

- Installed into the project-local `.venv/` (gitignored) only;
  system Python site-packages untouched.
  The venv was created with `--system-site-packages` to reuse the
  pre-existing numpy/opencv-headless/pillow installation, so no other
  packages were downloaded.
- Wheel URL:
  https://files.pythonhosted.org/packages/28/b8/27e6312e86408a44fe16bd28ee12dd98608b39f7e7e57884a24e8f29b573/pyusb-1.3.1-py3-none-any.whl
- Wheel SHA-256: `bf9b754557af4717fe80c2b07cc2b923a9151f5c08d17bdb5345dac09d6a0430`
- Requirement pin: `src/firmware-loader/requirements.txt` (`pyusb==1.3.1`)
- Licence: BSD-3-Clause (per PyUSB package metadata)

## 4. pip inside the project venv (disclosed extra)

- During venv creation, pip inside the venv was upgraded from the
  bundled 25.0.1 to 26.3.1 before installing pyusb. This is confined
  to the ignored `.venv/` and has no system effect, but it is recorded
  here for completeness because every download must be listed.
- Wheel URL:
  https://files.pythonhosted.org/packages/81/58/267b69da183283de67d6f1567dca30b7725f556a5a96451a096e426097e4/pip-26.3.1-py3-none-any.whl
- Wheel SHA-256: `5a08f47025d7d2502ca1434017098ba9ad26ab253cbfde8065aa4accc0d22afb`

## 5. Upstream sources read (not downloaded into the project)

Read-only via the GitHub API during implementation; no clones vendored:
- ps4eye/ps4eye `python/ps4eye_init.py` - chunk protocol (briefly described in docs/research.md §2)
- psxdev/OrbisEyeCam `source/OrbisEyeCam.cpp`, `README.md`, `bin/` listing
- bigboss-ps3dev/PS4EYECam `README.md` descriptor dump + per-row layout,
  `driver/src/ps4eye.cpp` buffer allocations (800 useful rows)
- libusb/libusb release v1.0.30 metadata

## 6. Pre-existing environment (not downloaded by this project)

Python 3.12.10, numpy, opencv-headless, pillow, ffmpeg (dshow build),
Git, CMake, Visual Studio Build Tools + Windows SDK 26100, and the
a pre-existing boot-mode WinUSB binding (see driver/README.md). None of these
were installed or modified by this project.

## 7. VB-CABLE Pack46 (VB-Audio) - fetch-at-install only

- Official source: https://download.vb-audio.com/Download_CABLE/VBCABLE_Driver_Pack46.zip
  (listed at https://vb-audio.com/Cable/; never bundled or committed)
- Fetched by: `scripts/fetch-vbcable.ps1` into `C:\ProgramData\PSCamera\state\vbcable-cache` (external state; the old gitignored `third_party/vbcable/` path is legacy).
- Size: 1,324,680 bytes
- SHA-256: bc44e8974191a5a2427d6c979e2dab08dbb09925f3f435dfa2f0ba3e45b6eb90
  (vendor publishes no hash; the pin above is the machine-readable entry in
  `third_party/vbcable/SHA256SUMS`, captured at the first verified fetch)
- Signing: setup exes Authenticode BUREL VINCENT (GlobalSign EV); Win10/11
  driver catalog WHQL Microsoft Windows Hardware Compatibility Publisher.
- Licence: donationware (vb-audio.com/Services/licensing.htm) - fetch-at-install
  of the unmodified official zip; nothing redistributed by this project.
- Silent switches (vendor forum/projects): install -i -h, uninstall -u -h.
  Status: installed by `Install.bat` / `scripts\install-all.ps1` when VB-CABLE
  is absent; a pre-existing installation is preserved.

## 8. Register-init tables (source transcription)

- src/pscam-app/register_tables.h transcribed from bigboss-ps3dev/PS4EYECam
  (GPL-2.0) driver/include/ps4eye_regs.h init tables, symbolic constants
  substituted numerically. Project adopts GPL-2.0-or-later (root LICENSE
  and full text licenses/GPL-2.0.txt).
  No other upstream code copied; PSCam4Win/PS4EYECam/OrbisEyeCam/ps4eye and
  Microsoft samples were read as documentation.
