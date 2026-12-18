# PS Camera — engineering notes

These notes explain how the PlayStation 4 Camera works with this project, what was built around it, and what was learned along the way — including the approaches tried and rejected. They are written for anyone who wants to understand the device and the engineering behind it. They are not setup instructions: see the [README](../README.md) for installation and use, and the `SPEC.md` in the release package for measured performance figures.

## 1. What the camera is

The PS4 Camera (CUH-ZEY1 and CUH-ZEY2) shares one hardware platform: an OmniVision OV580 USB bridge ASIC, a pair of OV9713 1280×800 CMOS sensors in a stereo arrangement, an AKM AK5703 four-channel 24-bit microphone ADC, and a small EEPROM holding startup configuration. The two models differ mainly in shell and stand; their imaging hardware and behaviour are the same. Maximum resolution is 1280×800 per eye (16:10), not 1080p — side by side that is 2560×800.

On a PS4, Sony's integrated driver owns the entire device: it uploads firmware, splits the stereo picture and extracts the microphone audio. Windows has no equivalent integrated driver, so this project does that work itself:

- the camera boots as a proprietary USB device and only becomes useful after a firmware upload;
- the "video" stream is a packed super-frame containing both eyes, a header, smaller-scale copies and embedded audio — not a normal webcam picture;
- the microphone has no USB audio interface at all; its samples travel inside the video rows.

Everything below follows from those three facts.

## 2. USB, firmware and ports

| Stage | What happens |
|---|---|
| Plug in | The device enumerates as VID 05A9, PID 0580 ("USB Boot") with bulk endpoints. No streaming yet. |
| Firmware upload | A Sony firmware blob of 68,032 bytes is written to the device in 512-byte vendor control transfers. |
| Re-enumerate | The camera resets and returns as 05A9:058B, a UVC-shaped composite device with an interface association. The final firmware presents the camera function on interface 0 (MI_00). |

Firmware lives only in RAM. Every power cycle or replug returns the device to boot mode, so the running tray re-uploads it automatically. The blob is proprietary Sony code and is not redistributed: the installer fetches a hash-pinned copy (or accepts a verified offline side-load) and the loader refuses anything with a different size or hash. See [third-party provenance](third-party.md) for the exact pins and sources.

At 1280×800@60 the packed USB payload is about 334 MB/s (5,571,968 bytes per frame × 60), so a USB 3.x SuperSpeed connection is mandatory. In practice only certain rear motherboard ports work: the top blue USB3 socket (3) and stacked blue pair (7) on the DEV_15B7 controller, and the rear USB-C socket (8) on DEV_15B6. Front-panel ports on the DEV_43F7 controller enumerate, upload firmware and read the sensors, but every isochronous transfer then completes empty — the camera never streams there. A grey rear USB2-only socket does not work either. Disabling USB selective suspend did not change the front-port result; the split appears to be in the controller's isochronous scheduling or the front-panel cabling, and the two could not be separated on this machine. Only one application can own the streaming interface at a time; a second concurrent capture fails until the first is closed.

## 3. Video pipeline

### Modes and the packed frame

The engine knows 13 modes, of which nine deliver frames on the final firmware and are offered in the app:

| Per-eye mode | Rates offered |
|---|---|
| 1280×800 | 60, 30, 15 fps |
| 640×400 | 120, 60, 30 fps |
| 320×192 | 240, 120, 60 fps |

Lower-rate variants exist in the mode table but produce no frames with this firmware. The USB frame is larger than the visible picture: at the top tier each row has a 32-byte header, 64 bytes of audio, the left and right 1280-pixel YUY2 lines, and an interleave region holding smaller scales. One eye is split out, converted to NV12 and published. Apps that open the raw UVC device directly see garbled, mixed images because they interpret the whole buffer as one picture.

This project publishes three standard Windows cameras — **PSCamera Left**, **PSCamera Right** and **PSCamera Combined**. They are software Media Foundation virtual cameras; no kernel camera driver is involved. Only NV12 media types are advertised. YUY2 or a DirectShow-style capture pin is deliberately not offered: apps that need another format convert it themselves, and the virtual-camera path is the supported way for Windows 11 apps to pick a camera by name. The tray must stay running — there is no background service — and apps should be opened after the tray starts.

### Combined view

Combined is a fused frame from the same packed USB frame, so the two eyes have no temporal skew. At the 1280 tier the canvas is 1312×800: a 32-pixel horizontal extension and a 12-row vertical alignment offset, with 788 content rows expanded to fill the 800 output rows. The 640 and 320 tiers use smaller offsets (16/6 for 656×400 with 394 content rows; 8/2 for 336×192 with 190 content rows). The compositor estimates and corrects brightness and colour differences between the eyes, finds a minimum-error seam inside the overlap, stabilises that seam over time and feathers across it.

The stereo geometry was measured — roughly a 78.6 mm eye baseline, a couple of degrees of toe-in and a focal length near 824 pixels at 1280 width — and a checkerboard calibration flow was studied for sub-pixel rectification of the pair. A classical board-and-bundle-adjustment method can reach that accuracy, but it needs the user to hold a board in about 10–20 varied poses. A calibration tool was deliberately not shipped. Instead the compositor uses fixed, measured offsets plus the photometric and seam steps above.

A homography warp to align the two views was also tested. On distant scenery it improved median alignment, but a simple shift captured nearly the same benefit, a nearest-plane fit could latch onto a close subject instead of the background, and near-object parallax cannot be removed by a single homography. The warp also cost far more CPU than the existing seam. Dense disparity warps, learning-based stitching, Poisson blending and graph-cut seams were likewise rejected on quality or CPU grounds. The remaining limitation is real: close or moving subjects can still show a visible centre seam and some parallax.

### Denoise

The noise you see is overwhelmingly sensor and bridge output. The decode path on Left and Right is a byte copy with no gain, sharpening or gamma applied, and the Combined path only performs mild photometric correction. At 60 fps the firmware caps exposure at one frame period (1/60 s); in a dim scene the ISP raises gain instead, which amplifies shot and read noise. On a dark wall, per-pixel temporal noise is about a third of the signal level; on a bright wall it is a few percent. The grain is temporally random but spatially correlated. Chroma noise is smooth, low-frequency blotching that crawls over time — spatial chroma filtering barely helps, temporal filtering does.

The shipped chain applies two stages to each client, after composition:

- **Temporal smoothing:** an exponential moving average (about 25% new frame) per plane, with an 8×8-block motion mask that passes moving areas through unchanged and resets the filter on scene cuts, size changes or long pauses between frames.
- **Spatial smoothing:** a light 3×3 binomial blur on luma, blended by local gradient so flat areas are smoothed and edges stay sharp.

This was compared with several alternatives and kept because none of the others was better under the project's constraints:

- A plain moving average without a motion mask smears moving edges badly.
- Per-pixel motion masks replace that smear with a checkerboard of noisy and smoothed pixels.
- Stronger spatial filters (Gaussian, bilateral) cost too much CPU at Combined@60.
- The UVC sharpness control was tested for noise amplification; the firmware ignores that control, so changing it had no effect.
- Register-level gain and auto-exposure experiments were set aside: a wrong sequence can wedge the sensor until a replug, and behaviour depends on firmware version.

The practical lever is exposure. Selecting a 30 fps tier gives roughly 4–5× more light in low scenes, at the cost of motion smoothness. Denoise reduces grain but cannot remove an inherently starved exposure.

## 4. Microphone pipeline

Four microphones feed the AK5703 ADC. There is no USB audio interface; instead each video row carries 64 bytes of audio — four channels × eight 16-bit samples. The firmware needs a 72-register initialisation before streaming starts, and delivers 808 of every 828 samples per frame, leaving a 20-sample gap at the true ~49,680 Hz cadence. Older firmware builds produced video with a silent microphone. Because there is no audio endpoint, the samples cannot appear directly as a Windows recording device: they are decoded in the engine and rendered into VB-Audio Virtual Cable, which apps can select as a microphone. VB-CABLE is fetched at install time only if it is not already present, and is never bundled.

The shipped audio chain is:

1. Split the four channels and decimate 8:1 with a windowed-sinc filter.
2. Apply fixed per-channel delays and average to mono. An automatic steering estimator exists but is off by default.
3. Conceal the 20-sample gap by inserting pitch-concealed samples at each frame boundary with a short crossfade, restoring a continuous stream.
4. Convert the ~49,680 Hz stream to the 48,000 Hz endpoint rate with an adaptive resampler.
5. Apply two cascaded 90 Hz high-pass filters to remove rumble.
6. Apply automatic gain aimed at −24 dBFS, clamped to 1–12× and frozen during pauses, followed by a noise gate that holds for 0.40 s and then releases with a 0.20 s time constant toward a fixed closed floor (0.03 effective gain, about −30.5 dB).
7. Apply a soft limiter (tanh roll-off above 0.7, ceiling about 0.891).
8. Render to the "CABLE Input" playback endpoint; call apps pick "CABLE Output" as the microphone.

Getting there took several iterations, and the rejected variants are instructive:

- Early versions sounded robotic because of the un-repaired sample gap; gap concealment fixed that timbre.
- Spectral analysis found a tonal comb in the source signal — peaks around 100, 120, 141, 180, 384, 460 and 495 Hz — that becomes audible when the gate opens.
- Deeper gate settings (floor values such as 0.18, 0.075, 0.048 and 0.036) made that buzz or clipping more obvious and were rejected. The gentler 0.03 constant floor with a timed hold and smooth release gives a consistent, low pause floor regardless of the frozen gain history, and was kept.
- Raising the AGC target by 6 dB raised the audible floor and was reverted.
- Pairing only the inner microphones was measured and rejected, as were a more open gate, alternative high-pass and EQ shapes and an adaptive steering variant.

On the final build, pause noise measured at the cable endpoint is around −86.7 dBFS (median, with a −92.5 dB band measure and no audible pops); at the camera-head validation point it is about −85.6 dBFS. Windows Sound Recorder can keep showing the bare adapter name until the audio service restarts or the machine is rebooted, even though the registered device name is correct. Some residual buzz can still be heard under speech while the gate is held open; it is a property of the source microphones, not something the later processing introduces.

## 5. Windows integration

- **Driver binding:** a small INF binds only the camera's running-mode interface (058B&MI_00) to Microsoft's in-box WinUSB driver. The generic parent driver keeps the composite device together, so no binding is needed for the other interface or for the whole device. The catalog is self-signed, with a prebuilt hash-matched catalog and certificate available when the SDK signing tools are not installed. Secure Boot, HVCI and Smart App Control are left on.
- **Virtual cameras:** a media-source DLL is registered with Windows and published through the Media Foundation virtual-camera API; a companion process owns USB capture and passes frames to it. Two CLSIDs give the Left and Right cameras stable identities, and Combined is a third. This is Microsoft's documented software-camera pattern and avoids kernel signing entirely.
- **Tray and engine:** a tray app starts/stops streaming, selects the video tier and toggles denoise and mic DSP. Capture pauses when no app requests frames for a while and resumes on demand. Mutable state and logs live outside the installation folder: logs in the user profile (%LOCALAPPDATA%\PSCamera\pscam-app.log), preferences in the registry (HKCU\Software\PSCamera), and installer state plus the fetched firmware under C:\ProgramData\PSCamera\ (with installer state in its state\ subfolder). The extracted package folder is never modified.
- **Install and uninstall:** one installer runs elevated (one UAC prompt, plus a possible VB-Audio driver prompt) and stages the driver, virtual camera, app, libusb sidecar and hash-verified firmware. Firmware and VB-CABLE are downloaded at install rather than shipped. Uninstall reverses these steps, removing only the driver, certificate, virtual cameras, preferences and VB-CABLE copy that this project added; an existing VB-CABLE and the pre-existing boot-mode binding are left alone.

Three other routes were also considered and rejected:

- Repackaging a third-party webcam application would make the project depend on someone else's binary and identity.
- Cropping the raw frame with a recorder and republishing its virtual camera needs that recorder running, a manual firmware upload on every replug, and gives no microphone.
- A custom kernel or UMDF driver requires EV signing and either Hardware Dev Center submission or disabling Secure Boot for test signing.

None was proportionate to a userspace pipeline that Microsoft already documents.

## 6. Known limitations

- Front-panel USB3 ports do not stream; only the tested rear ports work.
- The Combined view is a fused approximation: a centre seam and parallax on close or moving subjects remain, and no calibration tool is shipped.
- Cameras advertise NV12 only; apps must accept or convert it.
- There is no still-image stream and no exposed camera control panel — the media source offers only video capture.
- Low-light noise is inherent to the short exposure at 60 fps; use a 30 fps tier for a brighter image.
- The microphones need VB-CABLE present when the engine starts, and a faint source buzz can remain under speech.
- The name shown by Windows Sound Recorder may lag behind the registered microphone name until the audio service restarts or the machine reboots.
- The tray process must be running for the virtual cameras to exist.

## 7. Where the upstream work came from

This project did not start from nothing. The firmware upload protocol and packed-frame layout follow public work by the PS4 homebrew community, including the psxdev OrbisEyeCam firmware loader, bigboss-ps3dev's PS4EYECam parser and register tables, and the original ps4eye tools. The virtual-camera shape follows Microsoft's published sample and Media Foundation documentation, and VB-CABLE is a VB-Audio product. Those sources were read as documentation; the code in this repository is original to the project, with the register tables transcribed from the GPL-2.0 PS4EYECam tables. Exact URLs, hashes and licence notes are in [third-party provenance](third-party.md), and the project licence is GPL-2.0-or-later (see [LICENSE](../LICENSE)).
