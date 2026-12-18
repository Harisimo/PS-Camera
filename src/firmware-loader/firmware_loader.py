#!/usr/bin/env python3
"""OV580 firmware loader for the PlayStation 4 Camera (VID_05A9/PID_0580).

Protocol (verified against ps4eye/ps4eye python/ps4eye_init.py and
psxdev/OrbisEyeCam source/OrbisEyeCam.cpp::firmware_upload, which agree):
  1. Set configuration 1 on the boot device (05A9:0580), claim interface 0.
  2. Upload the 68,032-byte firmware in 512-byte vendor control transfers:
     bmRequestType=0x40, bRequest=0x00, wValue=offset within the current
     64 KiB segment, wIndex starting at 0x14 and incrementing each time
     wValue wraps past 0xFFFF.
  3. Trigger reboot into the new firmware: 0x40/0x00, wValue=0x2200,
     wIndex=0x8018, one data byte 0x5B. The device tears down USB and
     re-enumerates, so this transfer normally errors -- that is expected.

Safety: the firmware blob is hash-pinned (size + SHA-1 + SHA-256) and is
verified BEFORE the device is opened. Only VID_05A9/PID_0580 is ever
transfer-targeted; if the device already runs firmware (PID_058A/058B)
the loader is a no-op. Firmware is RAM-only: unplug = full revert.

Exit codes: 0 ok / already running, 2 device not found or wrong device,
3 firmware verification failed, 4 USB transfer failed, 5 libusb backend
unavailable, 6 upload sent but re-enumeration not observed in time.
"""
from __future__ import annotations

import argparse
import ctypes
import hashlib
import logging
import os
import sys
import time
from pathlib import Path

VENDOR_ID = 0x05A9
BOOT_PID = 0x0580
RUNNING_PIDS = (0x058A, 0x058B)
CHUNK_SIZE = 512
TRIGGER_WVALUE = 0x2200
TRIGGER_WINDEX = 0x8018
TRIGGER_BYTE = 0x5B

EXPECTED_SIZE = 68032
EXPECTED_SHA1 = "8b8a6621d358f6782c2e3b31aac2cdfb25102c00"
EXPECTED_SHA256 = "09513d1068b9b5e23b09e03bca5640ed4d01830b034b9802395006b14a927b01"
EXPECTED_MD5 = "24afe3c941dc599aafd23ac5170a4d14"

REPO_ROOT = Path(__file__).resolve().parents[2]
DEFAULT_FIRMWARE = REPO_ROOT / "third_party" / "firmware" / "ov580-firmware.bin"
DEFAULT_LIBUSB = REPO_ROOT / "third_party" / "libusb" / "libusb-1.0.dll"
DEFAULT_LOG_DIR = REPO_ROOT / "logs"


class FirmwareVerificationError(ValueError):
    pass


def plan_chunks(total_size: int, chunk_size: int = CHUNK_SIZE):
    """Yield (wValue, wIndex, length) per upstream chunking algorithm."""
    value = 0
    index = 0x14
    pos = 0
    while pos < total_size:
        length = min(chunk_size, total_size - pos)
        yield value, index, length
        pos += length
        value += chunk_size
        if value >= 65536:
            value = 0
            index += 1


def verify_firmware(path: Path) -> dict:
    """Verify size and hashes of the firmware blob. Raises on mismatch."""
    if not path.is_file():
        raise FirmwareVerificationError(f"firmware not found: {path}")
    data = path.read_bytes()
    info = {
        "path": str(path),
        "size": len(data),
        "sha1": hashlib.sha1(data).hexdigest(),
        "sha256": hashlib.sha256(data).hexdigest(),
        "md5": hashlib.md5(data).hexdigest(),
    }
    problems = []
    if info["size"] != EXPECTED_SIZE:
        problems.append(f"size {info['size']} != {EXPECTED_SIZE}")
    if info["sha1"] != EXPECTED_SHA1:
        problems.append(f"sha1 {info['sha1']} != {EXPECTED_SHA1}")
    if info["sha256"] != EXPECTED_SHA256:
        problems.append(f"sha256 {info['sha256']} != {EXPECTED_SHA256}")
    if info["md5"] != EXPECTED_MD5:
        problems.append(f"md5 {info['md5']} != {EXPECTED_MD5}")
    if problems:
        raise FirmwareVerificationError("firmware verification failed: " + "; ".join(problems))
    return info


def make_backend(libusb_path: Path):
    """Create a PyUSB libusb1 backend pinned to an explicit DLL path."""
    import usb.backend.libusb1

    dll = str(libusb_path)
    if not Path(dll).is_file():
        raise FileNotFoundError(f"libusb DLL not found: {dll} (run scripts/fetch-libusb.ps1)")
    ctypes.CDLL(dll)
    backend = usb.backend.libusb1.get_backend(find_library=lambda _name: dll)
    if backend is None:
        raise RuntimeError("libusb backend could not be initialised from " + dll)
    return backend


def find_pids(backend, products):
    """Return list of (vid, pid) present for the requested product ids."""
    import usb.core

    found = []
    for pid in products:
        for dev in usb.core.find(find_all=True, idVendor=VENDOR_ID, idProduct=pid, backend=backend) or []:
            found.append((dev.idVendor, dev.idProduct))
    return found


def wait_for_running(libusb_path: Path, timeout_s: float, interval_s: float = 0.5, log=None):
    """Poll (fresh libusb context each time) for PID_058A/058B."""
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        try:
            backend = make_backend(libusb_path)
            found = find_pids(backend, RUNNING_PIDS)
        except Exception as exc:  # device mid-teardown; keep polling
            if log:
                log.debug("re-enumeration poll: %s", exc)
            found = []
        if found:
            return found
        time.sleep(interval_s)
    return []


def upload_firmware(dev, firmware: bytes, timeout_ms: int, log) -> None:
    """Run the upstream chunk upload + trigger against an opened device."""
    chunks = list(plan_chunks(len(firmware)))
    log.info("uploading %d bytes in %d chunks", len(firmware), len(chunks))
    for n, (w_value, w_index, length) in enumerate(chunks):
        offset = sum(c[2] for c in chunks[:n])
        chunk = firmware[offset:offset + length]
        try:
            sent = dev.ctrl_transfer(0x40, 0x00, w_value, w_index, chunk, timeout=timeout_ms)
        except Exception as exc:
            raise RuntimeError(
                f"chunk {n} failed at wValue=0x{w_value:04X} wIndex=0x{w_index:04X}: {exc!r} "
                "(device may need a physical replug)"
            ) from exc
        if sent != length:
            raise RuntimeError(f"chunk {n}: sent {sent}/{length} bytes")
        if (n + 1) % 32 == 0 or n == 0:
            log.info("  chunk %d/%d (wValue=0x%04X wIndex=0x%04X)", n + 1, len(chunks), w_value, w_index)
    log.info("all chunks sent; sending trigger 0x40/0x00 wValue=0x%04X wIndex=0x%04X [0x%02X]",
             TRIGGER_WVALUE, TRIGGER_WINDEX, TRIGGER_BYTE)
    try:
        dev.ctrl_transfer(0x40, 0x00, TRIGGER_WVALUE, TRIGGER_WINDEX, [TRIGGER_BYTE], timeout=timeout_ms)
        log.info("trigger accepted without error (disconnect may still follow)")
    except Exception as exc:
        log.info("trigger transfer raised %s: %s (expected: device resets/re-enumerates)",
                 type(exc).__name__, exc)


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(
        description="Upload OV580 firmware to a PS4 Camera in USB Boot mode (05A9:0580). "
                    "No-op if the camera is already running (058A/058B).",
        epilog="Exit codes: 0 ok/already-running, 2 device not found/wrong, "
               "3 firmware hash mismatch, 4 transfer failed, 5 backend unavailable, "
               "6 upload sent but re-enumeration not observed.",
    )
    parser.add_argument("--firmware", type=Path, default=DEFAULT_FIRMWARE,
                        help=f"firmware blob (default {DEFAULT_FIRMWARE})")
    parser.add_argument("--libusb", type=Path,
                        default=Path(os.environ.get("PSCam_LIBUSB_DLL", DEFAULT_LIBUSB)),
                        help="explicit path to libusb-1.0.dll; never copied to System32 "
                             "(default: third_party/libusb/libusb-1.0.dll, env PSCAM_LIBUSB_DLL overrides)")
    parser.add_argument("--timeout-ms", type=int, default=5000, help="per-transfer timeout (default 5000)")
    parser.add_argument("--reenumerate-timeout", type=float, default=20.0,
                        help="seconds to wait for 058A/058B after trigger (default 20)")
    parser.add_argument("--dry-run", action="store_true",
                        help="verify firmware + locate device; send NO transfers")
    parser.add_argument("--log-dir", type=Path, default=DEFAULT_LOG_DIR)
    args = parser.parse_args(argv)

    args.log_dir.mkdir(parents=True, exist_ok=True)
    stamp = time.strftime("%Y%m%d-%H%M%S")
    log_path = args.log_dir / f"firmware-loader-{stamp}.log"
    log = logging.getLogger("firmware-loader")
    log.setLevel(logging.DEBUG)
    fmt = logging.Formatter("%(asctime)s %(levelname)s %(message)s")
    console = logging.StreamHandler(sys.stdout)
    console.setFormatter(fmt)
    console.setLevel(logging.INFO)
    log.addHandler(console)
    fh = logging.FileHandler(log_path, encoding="utf-8")
    fh.setFormatter(fmt)
    fh.setLevel(logging.DEBUG)
    log.addHandler(fh)
    log.info("log file: %s", log_path)

    # 1. Verify firmware BEFORE touching any device.
    try:
        info = verify_firmware(args.firmware)
    except FirmwareVerificationError as exc:
        log.error("%s -- refusing to upload.", exc)
        return 3
    log.info("firmware verified: size=%d sha1=%s sha256=%s",
             info["size"], info["sha1"][:12] + "...", info["sha256"][:12] + "...")

    # 2. Backend pinned to the explicit project DLL.
    try:
        import usb.core
        import usb.util
        backend = make_backend(args.libusb)
    except Exception as exc:
        log.error("libusb backend unavailable: %r", exc)
        return 5
    log.info("libusb backend loaded from explicit path: %s", args.libusb)

    # 3. Already running? No-op (upstream ps4eye_init.py checks 058A first).
    running = find_pids(backend, RUNNING_PIDS)
    if running:
        log.info("camera already running as %s -- nothing to do (no transfers sent).",
                 ", ".join(f"{v:04X}:{p:04X}" for v, p in running))
        return 0

    # 4. Locate boot device; verify VID/PID strictly before any transfer.
    boots = list(usb.core.find(find_all=True, idVendor=VENDOR_ID, idProduct=BOOT_PID, backend=backend) or [])
    if not boots:
        log.error("no USB Boot device 05A9:0580 found (camera not attached / already running / wrong state).")
        return 2
    if len(boots) > 1:
        log.error("multiple 05A9:0580 devices found (%d) -- refusing to guess.", len(boots))
        return 2
    dev = boots[0]
    if dev.idVendor != VENDOR_ID or dev.idProduct != BOOT_PID:
        log.error("refusing: unexpected device %04X:%04X (expected %04X:%04X)",
                  dev.idVendor, dev.idProduct, VENDOR_ID, BOOT_PID)
        return 2
    log.info("boot device found: VID=%04X PID=%04X bus=%s address=%s speed=%s",
             dev.idVendor, dev.idProduct, getattr(dev, "bus", "?"),
             getattr(dev, "address", "?"), getattr(dev, "speed", "?"))

    if args.dry_run:
        plan = list(plan_chunks(len(Path(args.firmware).read_bytes())))
        log.info("DRY RUN: would send %d chunks then trigger; no transfers sent.", len(plan))
        return 0

    firmware = Path(args.firmware).read_bytes()
    try:
        try:
            dev.set_configuration(1)
            log.info("configuration 1 set")
        except Exception as exc:
            log.warning("set_configuration(1) failed (%r) -- continuing; transfers use the active config", exc)
            try:
                dev.claim_interface(0)
                log.info("interface 0 claimed")
            except Exception as exc2:
                log.warning("claim_interface(0) also failed (%r) -- attempting transfers anyway", exc2)
        upload_firmware(dev, firmware, args.timeout_ms, log)
    except RuntimeError as exc:
        log.error("%s", exc)
        return 4
    finally:
        try:
            usb.util.dispose_resources(dev)
        except Exception:
            pass

    # 5. Device should reset and re-enumerate as UVC (058A/058B).
    log.info("waiting up to %.0fs for re-enumeration as 058A/058B ...", args.reenumerate_timeout)
    found = wait_for_running(args.libusb, args.reenumerate_timeout, log=log)
    if found:
        log.info("SUCCESS: camera re-enumerated as %s -- firmware upload complete.",
                 ", ".join(f"{v:04X}:{p:04X}" for v, p in found))
        return 0
    log.error("upload+trigger sent but no 058A/058B observed within timeout. "
              "Check scripts/enumerate-camera.ps1; a replug may be needed.")
    return 6


if __name__ == "__main__":
    raise SystemExit(main())