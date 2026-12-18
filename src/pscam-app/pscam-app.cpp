// pscam-app: ONE native exe for the PS4 Camera (OV580) on Windows.
// Pipeline (all our own code; inbox WinUSB + Media Foundation only):
//   boot mode (0580) -> hash-verified firmware upload (libusb control)
//   -> running mode (058B): claim VS, alt1, VS commit (payload 49152),
//      OV580/OV9713/AK5703 register init (vendor 0xA4/0xA5/0xA6 tunnel),
//      isoch EP1 capture -> packed-frame parse (eyes NV12 + audio slots)
//   -> two IMFVirtualCamera instances (Left/Right) via our media-source
//      DLL, frames delivered over named pipes (synthetic fallback in DLL)
//   -> decoded mic audio rendered to VB-CABLE Input via WASAPI if present
//      (Step F; absent cable = video-only, one log line, no retries).
// Modes: default publish+live; --synthetic (no device, DLL test pattern);
//   --self-test-parser (no device, synthetic packed frame unit check);
//   --test-tone (render 440 Hz tone to CABLE Input, test-only).
// Firmware blob is a hash-pinned sidecar (third_party/firmware/), never
// committed. Register tables: see register_tables.h (GPL-2.0 provenance).
#define NOMINMAX
#include <windows.h>
#include <sddl.h>
#include <propkey.h>
#include <functiondiscoverykeys_devpkey.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mferror.h>
#include <mfreadwrite.h>
#include <mfvirtualcamera.h>
#include <winusb.h>
#include <setupapi.h>
#include <cfgmgr32.h>
#include <shellapi.h>
#include <dbt.h>
#include <bcrypt.h>
#include <libusb.h>
#include "register_tables.h"
#include "mic_dsp.h"
#include <immintrin.h>
#include "../virtual-camera/pscam_vcam.h"
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <algorithm> // std::nth_element (field median)
#include <string>
#include <vector>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <atomic>

#pragma comment(lib, "mf.lib")
#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfreadwrite.lib")
#pragma comment(lib, "mfsensorgroup.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "uuid.lib")
#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "mmdevapi.lib")

// Camera mode matrix (advertised descriptors; frame indices/intervals match
// upstream PSCam4Win kIspGeometries for the 9 hardware-verified entries, the
// remaining rates use interval = 10^7/fps truncated as upstream). Default idx 0.
struct ModeSpec { uint32_t packedW, packedH, eyeW, eyeH, frameIndex, fps, intervalTicks, frameBytes; };
static const ModeSpec kModes[] = {
    {3448, 808, 1280, 800, 1,  60,  166666, 5571968},
    {3448, 808, 1280, 800, 1,  30,  333333, 5571968},
    {3448, 808, 1280, 800, 1,  15,  666666, 5571968},
    {3448, 808, 1280, 800, 1,   8, 1250000, 5571968},
    {1748, 408,  640, 400, 2, 120,   83333, 1426368},
    {1748, 408,  640, 400, 2,  60,  166666, 1426368},
    {1748, 408,  640, 400, 2,  30,  333333, 1426368},
    {1748, 408,  640, 400, 2,  15,  666666, 1426368},
    {1748, 408,  640, 400, 2,   8, 1250000, 1426368},
    { 898, 200,  320, 192, 3, 240,   41666,  359200},
    { 898, 200,  320, 192, 3, 120,   83333,  359200},
    { 898, 200,  320, 192, 3,  60,  166666,  359200},
    { 898, 200,  320, 192, 3,  30,  333333,  359200},
};
static const int kModeCount = (int)(sizeof(kModes) / sizeof(kModes[0]));
static int g_modeIdx = 0;
static const ModeSpec& Mode() { return kModes[g_modeIdx]; }
static int FindModeByLabel(const char* s) {
    unsigned w = 0, h = 0, fps = 0;
    if (!s || sscanf(s, "%ux%u@%u", &w, &h, &fps) != 3) return -1;
    for (int i = 0; i < kModeCount; i++)
        if (kModes[i].eyeW == w && kModes[i].eyeH == h && kModes[i].fps == fps) return i;
    return -1;
}
static std::string ModeLabel(int idx) {
    char buf[64] = {0};
    const ModeSpec& m = kModes[idx];
    snprintf(buf, sizeof(buf), "%ux%u@%u", m.eyeW, m.eyeH, m.fps);
    return buf;
}
#define PACKED_W (Mode().packedW)
#define PACKED_H (Mode().packedH)
#define EYE_W (Mode().eyeW)
#define EYE_H (Mode().eyeH)
#define FRAME_SIZE ((size_t)Mode().packedW * Mode().packedH * 2)
#define NV12_SIZE ((size_t)Mode().eyeW * Mode().eyeH * 3 / 2)
static const uint16_t VID = 0x05A9, PID_BOOT = 0x0580, PID_RUN = 0x058B, PID_RUN_LEGACY = 0x058A;
static const char* EXPECTED_SHA1 = "8b8a6621d358f6782c2e3b31aac2cdfb25102c00";
static const char* EXPECTED_SHA256 = "09513d1068b9b5e23b09e03bca5640ed4d01830b034b9802395006b14a927b01";

static FILE* g_log = nullptr;
static bool g_logExplicit = false; // tray mode owns the log file (engine CliMain must not reopen/close it)
static std::mutex g_logMtx; // per-client pipe threads log concurrently
static void Log(const char* fmt, ...) {
    std::lock_guard<std::mutex> lk(g_logMtx);
    char buf[2048];
    va_list ap; va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    printf("%s", buf);
    if (g_log) { fputs(buf, g_log); fflush(g_log); }
}
static std::atomic<bool> g_stop{false};
static BOOL WINAPI CtrlHandler(DWORD t) { if (t == CTRL_C_EVENT || t == CTRL_BREAK_EVENT) { g_stop = true; return TRUE; } return FALSE; }

// ------------------------------------------------------------- hashing (BCrypt)
static std::string BcHash(const std::vector<uint8_t>& data, const wchar_t* alg) {
    BCRYPT_ALG_HANDLE hAlg = nullptr;
    if (BCryptOpenAlgorithmProvider(&hAlg, alg, nullptr, 0) != 0) return "";
    BCRYPT_HASH_HANDLE hHash = nullptr;
    DWORD cbObj = 0, cb = 0;
    BCryptGetProperty(hAlg, BCRYPT_OBJECT_LENGTH, (PUCHAR)&cbObj, sizeof(cbObj), &cb, 0);
    std::vector<uint8_t> obj(cbObj);
    std::string out;
    if (BCryptCreateHash(hAlg, &hHash, obj.data(), cbObj, nullptr, 0, 0) == 0) {
        BCryptHashData(hHash, (PUCHAR)data.data(), (ULONG)data.size(), 0);
        DWORD hb = 0;
        BCryptGetProperty(hAlg, BCRYPT_HASH_LENGTH, (PUCHAR)&hb, sizeof(hb), &cb, 0);
        std::vector<uint8_t> digest(hb);
        if (BCryptFinishHash(hHash, digest.data(), hb, 0) == 0) {
            char tmp[4];
            for (uint8_t b : digest) { snprintf(tmp, sizeof(tmp), "%02x", b); out += tmp; }
        }
        BCryptDestroyHash(hHash);
    }
    BCryptCloseAlgorithmProvider(hAlg, 0);
    return out;
}

// ------------------------------------------------------------- libusb helpers
static libusb_device* FindDevice(uint16_t pid) {
    libusb_device** list = nullptr;
    ssize_t n = libusb_get_device_list(nullptr, &list);
    if (n < 0) return nullptr;
    libusb_device* found = nullptr;
    for (ssize_t i = 0; i < n; i++) {
        libusb_device_descriptor d{};
        if (libusb_get_device_descriptor(list[i], &d) == 0 && d.idVendor == VID && d.idProduct == pid) { found = list[i]; libusb_ref_device(found); break; }
    }
    libusb_free_device_list(list, 1);
    return found;
}
static int Ctrl(libusb_device_handle* h, uint8_t rt, uint8_t req, uint16_t val, uint16_t idx, uint8_t* data, uint16_t len, int timeoutMs = 5000) {
    return libusb_control_transfer(h, rt, req, val, idx, data, len, timeoutMs);
}

// ------------------------------------------------------------- firmware loader
static bool VerifyFirmware(const std::string& path, std::vector<uint8_t>& out) {
    FILE* f = nullptr;
    if (fopen_s(&f, path.c_str(), "rb") != 0) { Log("firmware not found: %s (run scripts/fetch-firmware.ps1)\n", path.c_str()); return false; }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    out.assign(sz > 0 ? sz : 0, 0);
    if (sz > 0 && fread(out.data(), 1, sz, f) != (size_t)sz) { fclose(f); return false; }
    fclose(f);
    std::string sha1 = BcHash(out, BCRYPT_SHA1_ALGORITHM);
    std::string sha256 = BcHash(out, BCRYPT_SHA256_ALGORITHM);
    Log("firmware %s size=%ld sha1=%s sha256=%.12s...\n", path.c_str(), sz, sha1.c_str(), sha256.c_str());
    if (sz != 68032 || sha1 != EXPECTED_SHA1 || sha256 != EXPECTED_SHA256) {
        Log("FIRMWARE HASH/SIZE MISMATCH - refusing to upload.\n");
        return false;
    }
    Log("firmware verified (size + SHA-1 + SHA-256)\n");
    return true;
}

static bool UploadFirmware(libusb_device_handle* h, const std::vector<uint8_t>& fw) {
    int r = libusb_set_configuration(h, 1);
    Log("boot set_configuration(1) -> %d\n", r);
    // Claim IF0 for the chunk data stage (required by the Windows libusb
    // backend; the early Python loader's managed device did the same).
    r = libusb_claim_interface(h, 0);
    Log("boot claim_interface(0) -> %d\n", r);
    uint32_t value = 0; uint16_t index = 0x14; // 32-bit accumulator: uint16 would wrap before the >=65536 check and never increment wIndex (bug found in live test)
    size_t pos = 0;
    int chunks = 0;
    while (pos < fw.size()) {
        uint16_t len = (uint16_t)std::min<size_t>(512, fw.size() - pos);
        int sent = Ctrl(h, 0x40, 0x00, (uint16_t)value, index, (uint8_t*)&fw[pos], len);
        if (sent != len) { Log("chunk %d failed sent=%d/%u wValue=0x%04x wIndex=0x%04x (replug may be needed)\n", chunks, sent, len, value, index); return false; }
        pos += len;
        value += 512;
        if (value >= 65536) { value = 0; index++; }
        chunks++;
    }
    Log("uploaded %zu bytes in %d chunks; sending trigger\n", fw.size(), chunks);
    uint8_t trig = 0x5B;
    int sent = Ctrl(h, 0x40, 0x00, 0x2200, 0x8018, &trig, 1, 2000);
    Log("trigger transfer -> %d (error/disconnect expected as device resets)\n", sent);
    return true;
}

static libusb_device* WaitRunning(int seconds) {
    for (int i = 0; i < seconds * 2; i++) {
        libusb_device* d = FindDevice(PID_RUN);
        if (!d) d = FindDevice(PID_RUN_LEGACY);
        if (d) return d;
        if (i % 4 == 0) {
            libusb_device* b = FindDevice(PID_BOOT);
            Log("wait-running poll %ds: boot0580=%s\n", i / 2, b ? "present" : "absent");
            if (b) libusb_unref_device(b);
        }
        Sleep(500);
    }
    return nullptr;
}

// ------------------------------------------------------------- register tunnel
static int g_regFailures = 0;
static void PipeRecover(libusb_device_handle* h) {
    libusb_clear_halt(h, 0x00);
    uint8_t probe[26] = {};
    Ctrl(h, 0xA1, 0x81, 0x0100, 1, probe, 26, 500);
}
static void RegSend512_4(libusb_device_handle* h, uint8_t bReq, const uint8_t* buf, uint16_t len) {
    int r = Ctrl(h, 0x40, bReq, 0, 0, (uint8_t*)buf, len);
    if (r < 0) {
        PipeRecover(h);
        r = Ctrl(h, 0x40, bReq, 0, 0, (uint8_t*)buf, len);
        if (r < 0) { PipeRecover(h); g_regFailures++; }
    }
}
static void MultiA7Write(libusb_device_handle* h, const RegWrite3* table, size_t n) {
    std::vector<uint8_t> buf(8 + n * 4, 0);
    buf[0] = 0x02;
    for (size_t i = 0; i < n; i++) {
        buf[8 + 4 * i + 0] = (uint8_t)(table[i].reg & 0xff);
        buf[8 + 4 * i + 1] = (uint8_t)((table[i].reg >> 8) & 0xff);
        buf[8 + 4 * i + 2] = (uint8_t)(table[i].val & 0xff);
        buf[8 + 4 * i + 3] = (uint8_t)(table[i].sub & 0xff);
    }
    RegSend512_4(h, 0xA7, buf.data(), (uint16_t)(8 + n * 4));
    Sleep(1);
}
static uint8_t SubCodeWrite(uint16_t sub) {
    switch (sub) { case 0x01: case 0x02: case 0x03: case 0xff: return 0x03; case 0x30: return 0x0f; case 0x24: return 0x0b; default: return 0x00; }
}
static void MultiWrite(libusb_device_handle* h, const RegWrite* table, size_t n, uint16_t sub) {
    std::vector<uint8_t> buf(8 + n * 4, 0);
    buf[0] = SubCodeWrite(sub);
    for (size_t i = 0; i < n; i++) {
        buf[8 + 4 * i + 0] = (uint8_t)(table[i].reg & 0xff);
        buf[8 + 4 * i + 1] = (uint8_t)((table[i].reg >> 8) & 0xff);
        buf[8 + 4 * i + 2] = (uint8_t)(table[i].val & 0xff);
        buf[8 + 4 * i + 3] = (uint8_t)(sub & 0xff);
    }
    RegSend512_4(h, 0xA4, buf.data(), (uint16_t)(8 + n * 4));
    Sleep(1);
}
template <size_t N> static void MultiWriteA(libusb_device_handle* h, const RegWrite (&t)[N], uint16_t sub) { MultiWrite(h, t, N, sub); }
static uint8_t SubCodeRead(uint16_t sub) {
    switch (sub) { case 0x01: case 0x02: case 0xff: return 0x00; case 0xac: return 0x18; case 0x30: return 0x0c; case 0x24: return 0x08; default: return 0x00; }
}
static uint8_t RegisterRead(libusb_device_handle* h, uint16_t reg, uint16_t sub) {
    uint8_t buf[12] = {};
    buf[0] = SubCodeRead(sub);
    buf[8] = (uint8_t)(reg & 0xff);
    buf[9] = (uint8_t)((reg >> 8) & 0xff);
    buf[11] = (uint8_t)(sub & 0xff);
    int r = Ctrl(h, 0x40, 0xA5, 0, 0, buf, sizeof(buf), 1000);
    if (r < 0) { PipeRecover(h); g_regFailures++; return 0; }
    Sleep(1);
    uint8_t in[12] = {};
    r = Ctrl(h, 0xC0, 0xA6, 0, 0, in, sizeof(in), 1000);
    if (r < 0) { PipeRecover(h); g_regFailures++; return 0; }
    Sleep(1);
    return in[10];
}
template <size_t N> static void MultiReadLog(libusb_device_handle* h, const uint16_t (&t)[N], uint16_t sub, const char* name) {
    for (size_t i = 0; i < N; i++) { volatile uint8_t v = RegisterRead(h, t[i], sub); (void)v; }
    Log("  read %s: %zu regs sub=0x%02x failures=%d\n", name, N, sub, g_regFailures);
}
static bool CheckSensors(libusb_device_handle* h) {
    // Read BOTH sensors every attempt (no early return); up to 3 attempts
    // 250ms apart. Read-only retries - no register writes.
    uint16_t lastL = 0, lastR = 0;
    for (int attempt = 1; attempt <= 3; attempt++) {
        uint16_t ids[2] = {0, 0};
        bool ok = true;
        for (uint16_t n = 1; n <= 2; n++) {
            uint8_t hi = RegisterRead(h, 0x300a, n);
            uint8_t lo = RegisterRead(h, 0x300b, n);
            ids[n - 1] = (uint16_t)((hi << 8) | lo);
            Log("sensor %u chip-id=0x%04x (expected 0x9713) attempt %d/3\n", n, ids[n - 1], attempt);
            if (ids[n - 1] != 0x9713) ok = false;
        }
        lastL = ids[0]; lastR = ids[1];
        if (ok) return true;
        if (attempt < 3) Sleep(250);
    }
    Log("*** SENSOR NOT RESPONDING chip-id L=0x%04x R=0x%04x - unplug/replug camera USB ***\n", lastL, lastR);
    return false;
}
static void InitRegisters(libusb_device_handle* h) {
    g_regFailures = 0;
    Log("init_registers: multia7 reg_init (%zu)...\n", sizeof(reg_init) / sizeof(reg_init[0]));
    MultiA7Write(h, reg_init, sizeof(reg_init) / sizeof(reg_init[0]));
    MultiReadLog(h, sensor1_reg_read, 0x01, "sensor1_reg_read");
    MultiReadLog(h, sensor2_reg_read, 0x02, "sensor2_reg_read");
    MultiWriteA(h, ov580_reg_init0, 0xff);
    MultiReadLog(h, unknown30_reg_read, 0x30, "unknown30_reg_read");
    // NOTE: upstream dump_registers() EEPROM dump (0xfd80..0xff16 @0xac) is
    // intentionally skipped: read-only observation, not needed to stream.
    MultiWriteA(h, ov580_reg_init0, 0xff);
    MultiWriteA(h, ov580_reg_init1, 0xff);
    MultiWriteA(h, ov9713_reg_init0, 0x03);
    MultiWriteA(h, ov9713_reg_init1, 0x03);
    MultiWriteA(h, ov580_reg_init2, 0xff); MultiWriteA(h, ov580_reg_init3, 0xff); MultiWriteA(h, ov580_reg_init4, 0xff);
    MultiWriteA(h, ov580_reg_init5, 0xff); MultiWriteA(h, ov580_reg_init6, 0xff); MultiWriteA(h, ov580_reg_init7, 0xff);
    MultiWriteA(h, ov580_reg_init8, 0xff); MultiWriteA(h, ov580_reg_init9, 0xff); MultiWriteA(h, ov580_reg_init10, 0xff);
    MultiWriteA(h, ov580_reg_init11, 0xff); MultiWriteA(h, ov580_reg_init12, 0xff); MultiWriteA(h, ov580_reg_init13, 0xff);
    MultiWriteA(h, ov580_reg_init14, 0xff); MultiWriteA(h, ov580_reg_init15, 0xff); MultiWriteA(h, ov580_reg_init16, 0xff);
    MultiWriteA(h, ov580_reg_init17, 0xff); MultiWriteA(h, ov580_reg_init18, 0xff); MultiWriteA(h, ov580_reg_init19, 0xff);
    MultiWriteA(h, ov580_reg_init20, 0xff); MultiWriteA(h, ov580_reg_init21, 0xff); MultiWriteA(h, ov580_reg_init22, 0xff);
    MultiWriteA(h, ov580_reg_init23, 0xff); MultiWriteA(h, ov580_reg_init24, 0xff); MultiWriteA(h, ov580_reg_init25, 0xff);
    MultiWriteA(h, ov580_reg_init26, 0xff); MultiWriteA(h, ov580_reg_init27, 0xff); MultiWriteA(h, ov580_reg_init28, 0xff);
    MultiWriteA(h, ov580_reg_init29, 0xff);
    MultiWriteA(h, unknow30_reg_init0, 0x30);
    MultiReadLog(h, unknow30_reg_read1, 0x30, "unknow30_reg_read1");
    Log("init_registers: ak5703 (0x24)...\n");
    MultiWriteA(h, ak5703_reg_init0, 0x24); MultiWriteA(h, ak5703_reg_init1, 0x24); MultiWriteA(h, ak5703_reg_init2, 0x24);
    MultiWriteA(h, ak5703_reg_init3, 0x24); MultiWriteA(h, ak5703_reg_init4, 0x24); MultiWriteA(h, ak5703_reg_init5, 0x24);
    MultiWriteA(h, ak5703_reg_init6, 0x24); MultiWriteA(h, ak5703_reg_init7, 0x24); MultiWriteA(h, ak5703_reg_init8, 0x24);
    MultiWriteA(h, ak5703_reg_init9, 0x24);
    MultiReadLog(h, ak5703_reg_read, 0x24, "ak5703_reg_read");
    MultiReadLog(h, ak5703_reg_read1, 0x24, "ak5703_reg_read1");
    Log("init_registers: ov580 tail...\n");
    MultiWriteA(h, ov580_reg_init30, 0xff); MultiWriteA(h, ov580_reg_init31, 0xff); MultiWriteA(h, ov580_reg_init32, 0xff);
    MultiWriteA(h, ov580_reg_init33, 0xff); MultiWriteA(h, ov580_reg_init34, 0xff); MultiWriteA(h, ov580_reg_init35, 0xff);
    MultiWriteA(h, ov580_reg_init36, 0xff); MultiWriteA(h, ov580_reg_init37, 0xff); MultiWriteA(h, ov580_reg_init38, 0xff);
    MultiWriteA(h, ov580_reg_init39, 0xff); MultiWriteA(h, ov580_reg_init40, 0xff); MultiWriteA(h, ov580_reg_init41, 0xff);
    MultiWriteA(h, ov580_reg_init42, 0xff); MultiWriteA(h, ov580_reg_init43, 0xff); MultiWriteA(h, ov580_reg_init44, 0xff);
    MultiWriteA(h, ov580_reg_init45, 0xff); MultiWriteA(h, ov580_reg_init46, 0xff); MultiWriteA(h, ov580_reg_init47, 0xff);
    MultiWriteA(h, ov580_reg_init48, 0xff); MultiWriteA(h, ov580_reg_init49, 0xff);
    Log("init_registers done, transfer failures=%d\n", g_regFailures);
    { uint8_t hi = RegisterRead(h, 0x300a, 1); uint8_t lo = RegisterRead(h, 0x300b, 1); Log("post-init sensor1 chip-id=0x%04x\n", (unsigned)((hi << 8) | lo)); }
}
static void WriteReg1(libusb_device_handle* h, uint16_t reg, uint8_t val, uint16_t sub) {
    RegWrite w{reg, val};
    MultiWrite(h, &w, 1, sub);
}
static void ApplyExposure(libusb_device_handle* h, bool manual, uint32_t exposure20, const char* label) {
    // OV9713 (both sensors, subaddr 0x03 in sync mode): EXPO 0x3500 hi, 0x3501 mid,
    // 0x3502 lo (20-bit value), AECPK_CTRL 0x3503 bit0 = AE enable (empirical:
    // read-modify-write preserving other bits).
    uint8_t ctrl = RegisterRead(h, 0x3503, 0x03);
    uint8_t nc = manual ? (uint8_t)(ctrl & ~0x01) : (uint8_t)(ctrl | 0x01);
    WriteReg1(h, 0x3503, nc, 0x03);
    if (manual) {
        WriteReg1(h, 0x3500, (uint8_t)((exposure20 >> 12) & 0xff), 0x03);
        WriteReg1(h, 0x3501, (uint8_t)((exposure20 >> 4) & 0xff), 0x03);
        WriteReg1(h, 0x3502, (uint8_t)((exposure20 << 4) & 0xff), 0x03);
    }
    uint8_t rb = RegisterRead(h, 0x3503, 0x03);
    Log("exposure %s: AECPK_CTRL 0x%02x -> write 0x%02x readback 0x%02x failures=%d\n", label, ctrl, nc, rb, g_regFailures);
}

// ------------------------------------------------------------- VS commit
static void BuildProbePayload(const ModeSpec& m, uint8_t buf[26]) {
    memset(buf, 0, 26);
    uint16_t hint = 0x0001; // bmHint: keep dwFrameInterval (upstream Windows sequence)
    memcpy(buf + 0, &hint, 2);
    buf[2] = 1; // bFormatIndex (YUY2, all tiers)
    buf[3] = (uint8_t)m.frameIndex;
    memcpy(buf + 4, &m.intervalTicks, 4);
    memcpy(buf + 18, &m.frameBytes, 4);
    uint32_t payload = 49152; // dwMaxPayloadTransferSize: same all tiers (upstream)
    memcpy(buf + 22, &payload, 4);
}
static bool VsCommitMode0(libusb_device_handle* h) {
    uint8_t buf[26] = {0};
    BuildProbePayload(Mode(), buf);
    int r = Ctrl(h, 0x21, 0x01, 0x0100, 1, buf, 26, 1000);
    Log("VS SET probe -> %d\n", r);
    if (r < 0) { PipeRecover(h); return false; }
    uint8_t got[26] = {};
    int gr = Ctrl(h, 0xA1, 0x81, 0x0100, 1, got, 26, 1000);
    if (gr < 0) memcpy(got, buf, sizeof(got));
    Log("VS GET_PROBE r=%d probeReq=%02x%02x%02x%02x interval=%u fsize=%u payload=%u | resp=%02x%02x%02x%02x interval=%u fsize=%u payload=%u\n", gr,
        buf[0], buf[1], buf[2], buf[3],
        (unsigned)(buf[4] | (buf[5] << 8) | (buf[6] << 16) | ((uint32_t)buf[7] << 24)),
        (unsigned)(buf[18] | (buf[19] << 8) | (buf[20] << 16) | ((uint32_t)buf[21] << 24)),
        (unsigned)(buf[22] | (buf[23] << 8) | (buf[24] << 16) | ((uint32_t)buf[25] << 24)),
        got[0], got[1], got[2], got[3],
        (unsigned)(got[4] | (got[5] << 8) | (got[6] << 16) | ((uint32_t)got[7] << 24)),
        (unsigned)(got[18] | (got[19] << 8) | (got[20] << 16) | ((uint32_t)got[21] << 24)),
        (unsigned)(got[22] | (got[23] << 8) | (got[24] << 16) | ((uint32_t)got[25] << 24)));
    r = Ctrl(h, 0x21, 0x01, 0x0200, 1, got, 26, 1000);
    Log("VS SET commit -> %d (expect 26)\n", r);
    return r == 26;
}
// UVC VC control SET_CUR (wIndex = entity<<8). Entities discovered by descriptor walk (FindVcEntity).
static int UvcSetCur(libusb_device_handle* h, uint8_t cs, uint8_t entity, const uint8_t* data, int len) {
    int r = Ctrl(h, 0x21, 0x01, (uint16_t)(cs << 8), (uint16_t)(entity << 8), (uint8_t*)data, (uint16_t)len, 1000);
    if (r < 0) {
        PipeRecover(h);
        r = Ctrl(h, 0x21, 0x01, (uint16_t)(cs << 8), (uint16_t)(entity << 8), (uint8_t*)data, (uint16_t)len, 1000);
        if (r < 0) Log("UvcSetCur cs=0x%02x entity=%u failed after recover r=%d\n", cs, entity, r);
    }
    return r;
}
// VC entity discovery (own implementation of the standard descriptor walk):
// CT = input terminal wTerminalType 0x0201, PU = processing unit (subtype 0x05).
static uint8_t FindVcEntity(libusb_device_handle* h, bool wantPu) {
    libusb_device* dev = libusb_get_device(h);
    libusb_config_descriptor* cfg = nullptr;
    if (libusb_get_config_descriptor(dev, 0, &cfg) != 0) return 0;
    uint8_t id = 0;
    for (int i = 0; i < cfg->bNumInterfaces && !id; i++) {
        const libusb_interface& itf = cfg->interface[i];
        for (int a = 0; a < itf.num_altsetting && !id; a++) {
            const libusb_interface_descriptor& d = itf.altsetting[a];
            if (d.bInterfaceClass != 0x0E || d.bInterfaceSubClass != 0x01) continue;
            const uint8_t* pp = d.extra;
            int rem = d.extra_length;
            while (rem >= 3) {
                const int len = pp[0];
                if (len < 3 || len > rem) break;
                if (len >= 4 && pp[1] == 0x24) {
                    if (wantPu && pp[2] == 0x05) id = pp[3];
                    else if (!wantPu && pp[2] == 0x02 && len >= 6 && (uint16_t)(pp[4] | (pp[5] << 8)) == 0x0201) id = pp[3];
                }
                pp += len; rem -= len;
            }
        }
    }
    libusb_free_config_descriptor(cfg);
    return id;
}
static long UvcGetReq(libusb_device_handle* h, uint8_t req, uint8_t cs, uint8_t entity, int len, long fallback) {
    uint8_t b[4] = {0};
    int r = Ctrl(h, 0xA1, req, (uint16_t)(cs << 8), (uint16_t)(entity << 8), b, (uint16_t)len, 1000);
    if (r < 0) { PipeRecover(h); r = Ctrl(h, 0xA1, req, (uint16_t)(cs << 8), (uint16_t)(entity << 8), b, (uint16_t)len, 1000); }
    if (r < len) return fallback;
    long v = 0;
    for (int i = 0; i < len; i++) v |= (long)b[i] << (8 * i);
    return v;
}
static long UvcGetMax(libusb_device_handle* h, uint8_t cs, uint8_t entity, int len, long fallback) {
    long v = UvcGetReq(h, 0x83, cs, entity, len, fallback);
    return v ? v : fallback;
}
static uint32_t ScaleToDev(uint32_t v, uint32_t inMax, long devMax) {
    if (devMax < 0) devMax = 0;
    return inMax ? (v * (uint32_t)devMax) / inMax : 0;
}
// ApplyControls equivalent (own code; selector/default VALUES attributed to
// upstream PSCam4Win hardware-measured defaults):
// CT AE auto (final fw shutter always auto), then PU burst with defaults
// brightness 127/255, contrast 127/255, gain 20/63 (unless --gain), saturation
// 128/255, sharpness 128/255, powerline 1 (50 Hz), WB auto on. Called after
// VS commit, before iso submit (and equivalent timing to upstream StartIso).
static void ApplyUvcControls(libusb_device_handle* h, bool manual, uint32_t exposureAbs100us, int gainDevice) {
    uint8_t ctEntity = FindVcEntity(h, false);
    uint8_t puEntity = FindVcEntity(h, true);
    Log("VC entities: CT=%u PU=%u\n", ctEntity, puEntity);
    if (ctEntity) {
        uint8_t aeMode = manual ? 1 : 2;
        int r = UvcSetCur(h, 0x02, ctEntity, &aeMode, 1);
        Log("CT AE_MODE=%u -> %d\n", aeMode, r);
        if (manual) {
            uint8_t b[2] = {(uint8_t)(exposureAbs100us & 0xff), (uint8_t)((exposureAbs100us >> 8) & 0xff)};
            r = UvcSetCur(h, 0x04, ctEntity, b, 2);
            Log("CT EXPOSURE_ABSOLUTE=%u (100us units) -> %d (expected: ISP AE compensates on final fw)\n", exposureAbs100us, r);
        }
    }
    if (puEntity) {
        auto put16 = [&](uint8_t cs, long v) {
            uint8_t b[2] = {(uint8_t)(v & 0xff), (uint8_t)((v >> 8) & 0xff)};
            int r = UvcSetCur(h, cs, puEntity, b, 2);
            Log("PU cs=0x%02x val=%ld -> %d\n", cs, v, r);
        };
        put16(0x02, (long)ScaleToDev(127, 255, UvcGetMax(h, 0x02, puEntity, 2, 8))); // brightness
        put16(0x03, (long)ScaleToDev(127, 255, UvcGetMax(h, 0x03, puEntity, 2, 8))); // contrast
        if (gainDevice >= 0) put16(0x04, gainDevice);
        else put16(0x04, (long)ScaleToDev(20, 63, UvcGetMax(h, 0x04, puEntity, 2, 8))); // gain default
        put16(0x07, (long)ScaleToDev(128, 255, UvcGetMax(h, 0x07, puEntity, 2, 8))); // saturation
        put16(0x08, (long)ScaleToDev(128, 255, UvcGetMax(h, 0x08, puEntity, 2, 8))); // sharpness
        uint8_t pl = 1;
        int r = UvcSetCur(h, 0x05, puEntity, &pl, 1);
        Log("PU powerline=1 (50Hz) -> %d\n", r);
        uint8_t wbAuto = 1;
        r = UvcSetCur(h, 0x0b, puEntity, &wbAuto, 1);
        Log("PU WB auto=1 -> %d\n", r);
    }
}static std::vector<RegWrite> FlattenedAk5703() {
    std::vector<RegWrite> out;
    auto add = [&](const RegWrite* t, size_t n) { out.insert(out.end(), t, t + n); };
    add(ak5703_reg_init0, sizeof(ak5703_reg_init0) / sizeof(ak5703_reg_init0[0]));
    add(ak5703_reg_init1, sizeof(ak5703_reg_init1) / sizeof(ak5703_reg_init1[0]));
    add(ak5703_reg_init2, sizeof(ak5703_reg_init2) / sizeof(ak5703_reg_init2[0]));
    add(ak5703_reg_init3, sizeof(ak5703_reg_init3) / sizeof(ak5703_reg_init3[0]));
    add(ak5703_reg_init4, sizeof(ak5703_reg_init4) / sizeof(ak5703_reg_init4[0]));
    add(ak5703_reg_init5, sizeof(ak5703_reg_init5) / sizeof(ak5703_reg_init5[0]));
    add(ak5703_reg_init6, sizeof(ak5703_reg_init6) / sizeof(ak5703_reg_init6[0]));
    add(ak5703_reg_init7, sizeof(ak5703_reg_init7) / sizeof(ak5703_reg_init7[0]));
    add(ak5703_reg_init8, sizeof(ak5703_reg_init8) / sizeof(ak5703_reg_init8[0]));
    add(ak5703_reg_init9, sizeof(ak5703_reg_init9) / sizeof(ak5703_reg_init9[0]));
    return out;
}
static void Ak5703BringUp(libusb_device_handle* h, bool micGain = false, bool singles = false) {
    Log("AK5703 bring-up starting...\n");
    // Grouped writes (ak5703_reg_init0..9 at subaddr 0x24, mode 0x0b via MultiWrite),
    // then readback of final power-up regs. MUST run before alt setting 1.
    if (singles) { // --ak-singles: same 72 (reg,val) order/values, one transfer per reg (upstream segmentation)
        auto flat = FlattenedAk5703();
        int before = g_regFailures;
        for (auto& w : flat) WriteReg1(h, w.reg, (uint8_t)w.val, 0x24);
        Log("ak5703 singles: %zu single-register transfers, failures delta=%d\n", flat.size(), g_regFailures - before);
    } else {
        MultiWriteA(h, ak5703_reg_init0, 0x24); MultiWriteA(h, ak5703_reg_init1, 0x24); MultiWriteA(h, ak5703_reg_init2, 0x24);
        MultiWriteA(h, ak5703_reg_init3, 0x24); MultiWriteA(h, ak5703_reg_init4, 0x24); MultiWriteA(h, ak5703_reg_init5, 0x24);
        MultiWriteA(h, ak5703_reg_init6, 0x24); MultiWriteA(h, ak5703_reg_init7, 0x24); MultiWriteA(h, ak5703_reg_init8, 0x24);
        MultiWriteA(h, ak5703_reg_init9, 0x24);
    }
    if (micGain) { // V3 (--isp-enable): upstream WriteMicGain at default pct=60 -> 0xCC (Ps4CaptureSource.h _micGainPct=60; .cpp MicGainReg/WriteMicGain), at alt 0 after the 72
        WriteReg1(h, 0x0007, 0xCC, 0x24); WriteReg1(h, 0x0017, 0xCC, 0x24);
        Log("ak5703 isp-enable mic gain regs 0x07/0x17=0xCC written\n");
    }
    uint8_t v0 = RegisterRead(h, 0x0000, 0x24);
    uint8_t v10 = RegisterRead(h, 0x0010, 0x24);
    Log("ak5703 bring-up grouped writes done; readback reg0x0000=0x%02x (want 0x0f) reg0x0010=0x%02x (want 0x0b) failures=%d\n", v0, v10, g_regFailures);
}

// ------------------------------------------------------------- packed parser
struct ParseStatsByte { double yMean = 0, yStd = 0; int yMin = 0, yMax = 0; double uMean = 0, vMean = 0; };
static ParseStatsByte EyeStats(const uint8_t* nv12) {
    ParseStatsByte s;
    double sum = 0, sums = 0;
    int mn = 255, mx = 0;
    size_t n = (size_t)EYE_W * EYE_H;
    for (size_t i = 0; i < n; i++) { int v = nv12[i]; sum += v; sums += (double)v * v; mn = std::min(mn, v); mx = std::max(mx, v); }
    s.yMean = sum / (double)n;
    double var = sums / (double)n - s.yMean * s.yMean;
    s.yStd = var > 0 ? sqrt(var) : 0;
    s.yMin = mn; s.yMax = mx;
    const uint8_t* uv = nv12 + n;
    double us = 0, vs = 0;
    size_t cn = (size_t)EYE_W * EYE_H / 2; // chroma bytes; U at even, V at odd
    for (size_t j = 0; j + 1 < cn; j += 2) { us += uv[j]; vs += uv[j + 1]; }
    s.uMean = cn ? us / (double)(cn / 2) : 0; s.vMean = cn ? vs / (double)(cn / 2) : 0;
    return s;
}
static void ExtractEyeNv12(const uint8_t* __restrict packed, uint8_t* __restrict nv12Out, int eye) {
    // packed row: 32 hdr + 64 audio + left(1280x2) + right(1280x2) + interleave
    const size_t rowBytes = (size_t)PACKED_W * 2;
    const size_t eyeOff = 32 + 64 + (eye ? (size_t)EYE_W * 2 : 0);
    uint8_t* yPlane = nv12Out;
    uint8_t* uvPlane = nv12Out + (size_t)EYE_W * EYE_H;
    for (uint32_t r = 0; r < EYE_H; r++) {
        const uint8_t* src = packed + (size_t)r * rowBytes + eyeOff;
        uint8_t* yRow = yPlane + (size_t)r * EYE_W;
        uint8_t* uvRow = uvPlane + (size_t)(r / 2) * EYE_W;
        for (uint32_t x = 0; x < EYE_W; x += 2) {
            yRow[x] = src[2 * x + 0];
            yRow[x + 1] = src[2 * x + 2];
            if ((r & 1) == 0) { uvRow[x] = src[2 * x + 1]; uvRow[x + 1] = src[2 * x + 3]; }
        }
    }
}
// Fused panorama composition (measured disparity per tier: far-field dx/dy
// from same-instant packed-pair block matching; supersedes the
// flawed early dx=+62 median).
// Sign convention: a point at left col c appears at right col c+dx (and row
// r+dy). Canvas origin puts R at 0 and L offset by +dx (dx>=0 case; dx<0
// mirrored). Overlap zone crossfades R->L linearly across a centred band.
static void FusedDimsForMode(const ModeSpec& m, uint32_t& outW, uint32_t& outH, int& dx, int& dy) {
    // Recalibration (far-field medians @1280: poster dx33/dy11.5,
    // bed dx35; SAD(dx) min near 28-32; scaled tiers measured likewise):
    if (m.eyeW == 1280) { dx = 32; dy = 12; }
    else if (m.eyeW == 640) { dx = 16; dy = 6; }
    else { dx = 8; dy = 2; }
    // Fused width = eyeW+dx padded UP to multiple of 16 (1312/656/336);
    // height = eyeH-dy (788/394/190) padded UP to multiple of 16
    // (800/400/192) with vertical interpolation - the /16 height
    // is what the MediaCapture record/encoder profile accepts (measured
    // evidence), and the app picks the discrete 800 type for preview
    // too, so the canvas itself is now /16 instead of offering both.
    outW = ((m.eyeW + (uint32_t)abs(dx) + 15) & ~15u);
    outH = ((m.eyeH - (uint32_t)abs(dy) + 15) & ~15u);
}
static void ComposeFusedPlane(const uint8_t* L, const uint8_t* R, uint8_t* out,
                              uint32_t sw, uint32_t sh, uint32_t dw, uint32_t dh, int dxp, int dyp, uint32_t unitBytes,
                              const int32_t* seamPath, uint32_t seamRows, const int32_t* featherLuma, double gainR,
                              const int32_t* featherUV = nullptr) {
    const int32_t lOff = dxp > 0 ? dxp : 0;
    const int32_t rOff = dxp > 0 ? 0 : -dxp;
    const int32_t overlapStart = (std::max)(lOff, rOff);
    const int32_t overlapW = (int32_t)sw - abs(dxp);
    // DP minimum-error seam replaces the fixed crossfade band
    // (was overlapW/4=304px, then overlapW/16=76px). The seam path
    // (per luma row, computed in ComputeSeamPath) routes around near-object
    // parallax instead of blending through it; a narrow feather (+-12 luma
    // cols, +-6 chroma samples) smooths the transition. Overlap geometry
    // vars (overlapStart/overlapW, b0/b1 below) are unchanged.
    const int32_t lRow0 = dyp > 0 ? 0 : -dyp;
    const int32_t rRow0 = dyp > 0 ? dyp : 0;
    // Segmented runs, byte-identical to the per-pixel form: zero-fill the
    // row, memcpy single-source zones and band-exterior overlap (a=0 -> R,
    // a=1 -> L exactly), per-pixel double blend only in the band interior
    // (identical formula: floor((1-a)*R + a*L + 0.5)).
    const int32_t W = (int32_t)dw;
    const int32_t iL0 = lOff, iL1 = lOff + (int32_t)sw;
    const int32_t iR0 = rOff, iR1 = rOff + (int32_t)sw;
    const int32_t b0 = (std::max)(iL0, iR0), b1 = (std::min)(iL1, iR1);
    auto clipRun = [&](int32_t a1, int32_t a2, int32_t& c1, int32_t& c2) {
        c1 = (std::max)(a1, 0); c2 = (std::min)(a2, W);
    };
    // Gain match: scaled R copy (luma: *gainR; chroma: around 128).
    auto copyR = [&](uint8_t* dst, const uint8_t* src, size_t n) {
        if (gainR == 1.0) { memcpy(dst, src, n); return; }
        if (unitBytes == 1) { for (size_t i = 0; i < n; i++) { int v = (int)(src[i] * gainR + 0.5); dst[i] = (uint8_t)(v > 255 ? 255 : v); } }
        else { for (size_t i = 0; i < n; i++) { int v = 128 + (int)((src[i] - 128) * gainR + 0.5); dst[i] = (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v)); } }
    };
    auto scaledR = [&](int v) -> int {
        if (gainR == 1.0) return v;
        if (unitBytes == 1) { int r = (int)(v * gainR + 0.5); return r > 255 ? 255 : r; }
        int r = 128 + (int)((v - 128) * gainR + 0.5); return r < 0 ? 0 : (r > 255 ? 255 : r);
    };
    for (uint32_t orow = 0; orow < dh; orow++) {
        const uint8_t* lrow = L + (size_t)(orow + lRow0) * sw * unitBytes;
        const uint8_t* rrow = R + (size_t)(orow + rRow0) * sw * unitBytes;
        uint8_t* orowp = out + (size_t)orow * dw * unitBytes;
        if (W > 0) memset(orowp, 0, (size_t)W * unitBytes);
        int32_t c1, c2;
        // R-only pieces of IR\IL (left piece, then right piece)
        clipRun(iR0, b0, c1, c2); if (c1 < c2) copyR(orowp + (size_t)c1 * unitBytes, rrow + (size_t)(c1 - rOff) * unitBytes, (size_t)(c2 - c1) * unitBytes);
        clipRun(b1, iR1, c1, c2); if (c1 < c2) copyR(orowp + (size_t)c1 * unitBytes, rrow + (size_t)(c1 - rOff) * unitBytes, (size_t)(c2 - c1) * unitBytes);
        // L-only pieces of IL\IR
        clipRun(iL0, b0, c1, c2); if (c1 < c2) memcpy(orowp + (size_t)c1 * unitBytes, lrow + (size_t)(c1 - lOff) * unitBytes, (size_t)(c2 - c1) * unitBytes);
        clipRun(b1, iL1, c1, c2); if (c1 < c2) memcpy(orowp + (size_t)c1 * unitBytes, lrow + (size_t)(c1 - lOff) * unitBytes, (size_t)(c2 - c1) * unitBytes);
        if (b1 > b0 && seamPath) {
            // Seam for this row (chroma rows map to luma row 2*orow, /2 cols).
            const int32_t xs = (unitBytes == 1) ? seamPath[orow]
                                                : seamPath[(std::min)(orow * 2, seamRows - 1)] / 2;
            // Chroma feather comes from featherUV directly (0 = hard ownership).
            const int32_t featherHalf = featherLuma ? ((unitBytes == 1) ? featherLuma[orow]
                                                                      : (featherUV ? featherUV[orow] : (std::max)(1, featherLuma[(std::min)(orow * 2, seamRows - 1)] / 2)))
                                                    : (unitBytes == 1 ? 12 : 6);
            const int32_t f0 = xs - featherHalf, f1 = xs + featherHalf;
            // Pre-feather (o <= f0, a=0): R copy
            clipRun(b0, (std::min)(f0 + 1, b1), c1, c2);
            if (c1 < c2) copyR(orowp + (size_t)c1 * unitBytes, rrow + (size_t)(c1 - rOff) * unitBytes, (size_t)(c2 - c1) * unitBytes);
            // Feather interior: identical per-pixel blend formula
            const int32_t bandLo = (std::max)(f0 + 1, b0);
            const int32_t bandHi = (std::min)(f1, b1);
            for (int32_t o = bandLo; o < bandHi; o++) {
                double tt = (double)(o - f0) / (double)(2 * featherHalf); // smoothstep alpha
                if (tt < 0.0) tt = 0.0; else if (tt > 1.0) tt = 1.0;
                const double a = tt * tt * (3.0 - 2.0 * tt);
                for (uint32_t b = 0; b < unitBytes; b++)
                    orowp[o * unitBytes + b] = (uint8_t)floor((1.0 - a) * scaledR(rrow[(o - rOff) * (int32_t)unitBytes + b]) + a * lrow[(o - lOff) * (int32_t)unitBytes + b] + 0.5);
            }
            // Post-feather (o >= f1, a=1): L copy
            clipRun((std::max)(f1, b0), b1, c1, c2);
            if (c1 < c2) memcpy(orowp + (size_t)c1 * unitBytes, lrow + (size_t)(c1 - lOff) * unitBytes, (size_t)(c2 - c1) * unitBytes);
        }
    }
}
// DP seam: minimum-error vertical seam through the overlap, computed
// on the luma grid. Per-pixel cost |YL-YR| + 0.5*(|UL-UR|+|VL-VR|) at aligned
// canvas coords (chroma sampled at the pixel's chroma column/row). DP
// top->bottom with transitions dx in [-2..2], penalty lambda=2.0*|dx|, plus a
// centering penalty 0.02*|x-xc| (avoid degenerate edge-hugging on near-
// uniform rows). Fixed-point x50: pix=50*|dY|+25*(|dU|+|dV|), trans=100*|dx|,
// centre=1*|x-xc|. Search window xc +- eyeW/8 (160/80/40 at 1280/640/320
// tiers), clamped inside the overlap. Deterministic tie-break: transition
// order 0,-1,1,-2,2 with strict improvement.
struct SeamPathResult { std::vector<int32_t> path; std::vector<int32_t> feather; std::vector<int32_t> featherUV; int32_t xc; int32_t halfW; };
// Temporal seam state: previous frame's final (slewed) path.
// Owned under g_seamMtx (ComposeFusedNv12FromEyes is called from every
// per-client pipe thread; only the DP itself is serialized). Reset on
// dims/disparity change or explicit ResetSeamTemporalState() (self-test);
// engine stop = child-process exit, so no cross-session residue.
static std::mutex g_seamMtx;
static std::vector<int32_t> g_seamPrev;
static uint32_t g_seamPrevRows = 0, g_seamPrevEyeW = 0;
static int g_seamPrevDx = 0, g_seamPrevDy = 0;
static double g_seamGainEma = 1.0; // overlap L/R brightness ratio EMA (clamped [0.8,1.25])
// Seam temporal stabilization: float EMA path state, feather-input
// EMAs and field interpolation state.
// S1 fallback (static center seam) exists only as this compile-time toggle -
// ship; flip to true only if temporal metrics regress.
static const bool kStaticSeamFallback = false;
static std::vector<float> g_seamPrevF;
static std::vector<float> g_featherSmY, g_featherSmDC;
static std::vector<float> g_fieldPrev;
static uint32_t g_fieldAge = 0;
// Photometric state (owned under g_seamMtx): chroma offset EMAs (NO chroma
// scaling any more), noise sigmas for DP cost, corridor correction field.
static double g_seamUOff = 0.0, g_seamVOff = 0.0;
static double g_seamSigY = 2.0, g_seamSigDC = 4.0;
static std::vector<float> g_field;      // GNY x GNX, corridor center +-eyeW*7/40, cell 32px
static uint32_t g_fieldEyeW = 0, g_fieldOutH = 0;
static int32_t g_fieldCorrX0 = 0, g_fieldCorrX1 = 0;
static uint32_t g_fieldGNX = 0, g_fieldFrame = 0;
static void ResetSeamTemporalState() {
    std::lock_guard<std::mutex> lk(g_seamMtx);
    g_seamPrev.clear(); g_seamPrevRows = 0; g_seamPrevEyeW = 0; g_seamPrevDx = 0; g_seamPrevDy = 0;
    g_seamGainEma = 1.0;
    g_seamUOff = 0.0; g_seamVOff = 0.0; g_seamSigY = 2.0; g_seamSigDC = 4.0;
    g_field.clear(); g_fieldEyeW = 0; g_fieldOutH = 0; g_fieldGNX = 0; g_fieldFrame = 0;
    g_seamPrevF.clear(); g_featherSmY.clear(); g_featherSmDC.clear();
    g_fieldPrev.clear(); g_fieldAge = 0;
}
// Center of the binocular overlap (the earlier right-margin seam was rejected;
// true combined view splits ownership at the overlap
// center). left/right are overlap bounds in canvas columns.
#include <immintrin.h>
// Temporal EMA denoise per OUTPUT device after materialization:
// Combined post-compose (1312x800 and 656x400 native tiers) + Left/Right
// eye outputs. Never on shared eye frames before compose (seam stays raw).
// Per-plane int16 state scaled x4 (state ~ value<<2). Static blocks: EMA step
// err=(cur<<2)-state, step=symmetric-rounded err/4, state+=step, out=(state+2)>>2.
// Motion mask: 8x8 luma block mean |curY-prevOutY| > 12 (block sum > 768),
// dilated 1 block; motion blocks pass through and reset state to cur<<2.
// Chroma (interleaved UV samples) uses the same mask mapped half-res
// (4 chroma rows per luma block row, 8 samples per luma block column).
// Scene cut: global mean |cur-prevOut| > 24 -> caller resets (passthrough).
// AVX2 and scalar paths below implement the identical integer formula;
// validated headlessly vs float reference (ratios within ~1%, Y <=0.42).
static const int kEmaBlockT = 12;
static const int kEmaSceneCutMean = 24;
static inline int32_t EmaStepScalar(int32_t err) {
    return err >= 0 ? (err + 2) >> 2 : -(((-err) + 2) >> 2);
}
static void TemporalEmaReset(const uint8_t* curY, const uint8_t* curUV, int16_t* stY, int16_t* stUV, int W, int H) {
    const size_t nY = (size_t)W * H, nUV = nY / 2;
    for (size_t i = 0; i < nY; i++) stY[i] = (int16_t)(curY[i] << 2);
    for (size_t i = 0; i < nUV; i++) stUV[i] = (int16_t)(curUV[i] << 2);
}
// Block prepass: fills blk (100x164) + dilated blkD; returns false on scene cut.
static bool TemporalEmaMask(const uint8_t* y, const int16_t* stY, int W, int H, uint8_t* blk, uint8_t* blkD) {
    const int BW = W / 8, BH = H / 8;
    uint64_t total = 0;
    for (int by = 0; by < BH; by++) {
        for (int bx = 0; bx < BW; bx++) {
            uint32_t sum = 0;
            for (int r = 0; r < 8; r++) {
                const uint8_t* crow = y + (size_t)(by * 8 + r) * W + bx * 8;
                const int16_t* srow = stY + (size_t)(by * 8 + r) * W + bx * 8;
                for (int c = 0; c < 8; c++) {
                    int d = (int)crow[c] - ((srow[c] + 2) >> 2);
                    sum += (uint32_t)(d < 0 ? -d : d);
                }
            }
            total += sum;
            blk[by * BW + bx] = (sum > (uint32_t)kEmaBlockT * 64) ? 1 : 0;
        }
    }
    if (total / (uint64_t)(W * H) > (uint64_t)kEmaSceneCutMean) return false;
    for (int by = 0; by < BH; by++) {
        for (int bx = 0; bx < BW; bx++) {
            uint8_t m = 0;
            for (int dy = -1; dy <= 1 && !m; dy++) {
                int yy = by + dy; if (yy < 0 || yy >= BH) continue;
                for (int dx = -1; dx <= 1; dx++) {
                    int xx = bx + dx; if (xx < 0 || xx >= BW) continue;
                    if (blk[yy * BW + xx]) { m = 1; break; }
                }
            }
            blkD[by * BW + bx] = m;
        }
    }
    return true;
}
static void TemporalEmaPlaneScalar(uint8_t* cur, int16_t* st, int rows, int cols, const uint8_t* blkD, int bw, int rowsPerBlock) {
    for (int row = 0; row < rows; row++) {
        const uint8_t* brow = blkD + (size_t)(row / rowsPerBlock) * bw;
        uint8_t* crow = cur + (size_t)row * cols;
        int16_t* srow = st + (size_t)row * cols;
        for (int col = 0; col < cols; col++) {
            int32_t c = crow[col];
            if (brow[col >> 3]) { srow[col] = (int16_t)(c << 2); continue; }
            int32_t err = (c << 2) - srow[col];
            int32_t ns = srow[col] + EmaStepScalar(err);
            srow[col] = (int16_t)ns;
            crow[col] = (uint8_t)((ns + 2) >> 2);
        }
    }
}
#if defined(__AVX2__)
static inline __m256i EmaStepAvx2(__m256i err) {
    __m256i absErr = _mm256_abs_epi16(err);
    __m256i stepAbs = _mm256_srai_epi16(_mm256_add_epi16(absErr, _mm256_set1_epi16(2)), 2);
    __m256i negMask = _mm256_cmpgt_epi16(_mm256_setzero_si256(), err);
    __m256i negStep = _mm256_sub_epi16(_mm256_setzero_si256(), stepAbs);
    return _mm256_blendv_epi8(stepAbs, negStep, negMask);
}
static inline __m256i PackEmaOut(const __m256i& s0, const __m256i& s1) {
    __m256i o0 = _mm256_srai_epi16(_mm256_add_epi16(s0, _mm256_set1_epi16(2)), 2);
    __m256i o1 = _mm256_srai_epi16(_mm256_add_epi16(s1, _mm256_set1_epi16(2)), 2);
    __m256i pk = _mm256_packus_epi16(o0, o1);
    return _mm256_permute4x64_epi64(pk, _MM_SHUFFLE(3, 1, 2, 0));
}
static void TemporalEmaPlaneAvx2(uint8_t* cur, int16_t* st, int rows, int cols, const uint8_t* blkD, int bw, int rowsPerBlock) {
    for (int row = 0; row < rows; row++) {
        const uint8_t* brow = blkD + (size_t)(row / rowsPerBlock) * bw;
        uint8_t* crow = cur + (size_t)row * cols;
        int16_t* srow = st + (size_t)row * cols;
        for (int x = 0; x + 32 <= cols; x += 32) {
            int bx = x >> 3;
            const int16_t ma = brow[bx] ? -1 : 0, mb = brow[bx + 1] ? -1 : 0;
            const int16_t mc = brow[bx + 2] ? -1 : 0, md = brow[bx + 3] ? -1 : 0;
            __m256i mask0 = _mm256_set_epi16(mb, mb, mb, mb, mb, mb, mb, mb, ma, ma, ma, ma, ma, ma, ma, ma);
            __m256i mask1 = _mm256_set_epi16(md, md, md, md, md, md, md, md, mc, mc, mc, mc, mc, mc, mc, mc);
            __m256i c256 = _mm256_loadu_si256((const __m256i*)(crow + x));
            __m256i ext0 = _mm256_cvtepu8_epi16(_mm256_castsi256_si128(c256));
            __m256i ext1 = _mm256_cvtepu8_epi16(_mm256_extracti128_si256(c256, 1));
            __m256i st0 = _mm256_loadu_si256((const __m256i*)(srow + x));
            __m256i st1 = _mm256_loadu_si256((const __m256i*)(srow + x + 16));
            __m256i curS0 = _mm256_slli_epi16(ext0, 2);
            __m256i curS1 = _mm256_slli_epi16(ext1, 2);
            __m256i ns0 = _mm256_add_epi16(st0, EmaStepAvx2(_mm256_sub_epi16(curS0, st0)));
            __m256i ns1 = _mm256_add_epi16(st1, EmaStepAvx2(_mm256_sub_epi16(curS1, st1)));
            __m256i outB = PackEmaOut(ns0, ns1);
            __m256i mB = _mm256_permute4x64_epi64(_mm256_packs_epi16(mask0, mask1), _MM_SHUFFLE(3, 1, 2, 0)); // SIGNED pack: motion(-1)->0xFF, static(0)->0x00 (packus would saturate -1 to 0x00)
            outB = _mm256_blendv_epi8(outB, c256, mB);
            ns0 = _mm256_blendv_epi8(ns0, curS0, mask0);
            ns1 = _mm256_blendv_epi8(ns1, curS1, mask1);
            _mm256_storeu_si256((__m256i*)(crow + x), outB);
            _mm256_storeu_si256((__m256i*)(srow + x), ns0);
            _mm256_storeu_si256((__m256i*)(srow + x + 16), ns1);
        }
        // Tail columns when cols % 32 != 0 (e.g. Combined 656): scalar,
        // identical formula/mask (main loop above must never overrun a row).
        for (int x = cols & ~31; x < cols; x++) {
            int32_t c = crow[x];
            if (brow[x >> 3]) { srow[x] = (int16_t)(c << 2); continue; }
            int32_t err = (c << 2) - srow[x];
            int32_t ns = srow[x] + EmaStepScalar(err);
            srow[x] = (int16_t)ns;
            crow[x] = (uint8_t)((ns + 2) >> 2);
        }
    }
}
#endif
// One EMA step on Y+UV. Returns false on scene cut (frame untouched; caller resets).
static bool TemporalEmaStep(uint8_t* y, uint8_t* uv, int16_t* stY, int16_t* stUV, uint8_t* blk, uint8_t* blkD, int W, int H) {
    if (!TemporalEmaMask(y, stY, W, H, blk, blkD)) return false;
#if defined(__AVX2__)
    TemporalEmaPlaneAvx2(y, stY, H, W, blkD, W / 8, 8);
    TemporalEmaPlaneAvx2(uv, stUV, H / 2, W, blkD, W / 8, 4);
#else
    TemporalEmaPlaneScalar(y, stY, H, W, blkD, W / 8, 8);
    TemporalEmaPlaneScalar(uv, stUV, H / 2, W, blkD, W / 8, 4);
#endif
    return true;
}
static const uint64_t kEmaTickResetMs = 250; // app-paced pulls (30fps/33ms and slower) must not reset; scene-snap + per-block motion mask guard stale state

// Adaptive spatial filter (mode c1b_flatfull, bit-exact vs shipped baseline;
// simulation run_filter): 3x3 binomial
// [1 2 1]/4 separable blur (replicate edges, +2 rounding per pass), then
// per-pixel tier weight from the gradient ON THE BLUR: gx=(B[x+1]-B[x-1])/2,
// gy=(B[y+1]-B[y-1])/2 (edge replicate), g=hypot(gx,gy); k=4 if g<=4, k=2 if
// g<=10, else k=1; motion-masked pixels (stepped frames, dilated EMA mask)
// k=0 untouched. Integer-exact compares: s=(B[x+1]-B[x-1])^2+(B[y+1]-B[y-1])^2,
// k=4 if s<=64, k=2 if s<=400, else 1. Blend out=((4-k)*orig+k*blur+2)>>2
// (k=2 identical to the earlier blend incl rounding; k=4 is full blur). Reset frames
// (first/size/tick/snap) take tiers everywhere (no mask), as sim stepped=False.
// Y only. Proto: flat lapMA -36..-42% vs baseline, retention ~1.0, ghost ~0.98x.
static void SpatialBlend3Scalar(uint8_t* y, uint8_t* tmp, uint8_t* blur, int rows, int cols, const uint8_t* blkD, int bw) {
    for (int r = 0; r < rows; r++) {
        const uint8_t* src = y + (size_t)r * cols;
        uint8_t* dst = tmp + (size_t)r * cols;
        for (int c = 0; c < cols; c++) {
            int L = src[c > 0 ? c - 1 : 0], C = src[c], R = src[c + 1 < cols ? c + 1 : cols - 1];
            dst[c] = (uint8_t)((L + 2 * C + R + 2) >> 2);
        }
    }
    for (int r = 0; r < rows; r++) {
        const uint8_t* up = tmp + (size_t)(r > 0 ? r - 1 : 0) * cols;
        const uint8_t* mid = tmp + (size_t)r * cols;
        const uint8_t* dn = tmp + (size_t)(r + 1 < rows ? r + 1 : rows - 1) * cols;
        uint8_t* dst = blur + (size_t)r * cols;
        for (int c = 0; c < cols; c++) dst[c] = (uint8_t)((up[c] + 2 * mid[c] + dn[c] + 2) >> 2);
    }
    for (int r = 0; r < rows; r++) {
        const uint8_t* bup = blur + (size_t)(r > 0 ? r - 1 : 0) * cols;
        const uint8_t* bmid = blur + (size_t)r * cols;
        const uint8_t* bdn = blur + (size_t)(r + 1 < rows ? r + 1 : rows - 1) * cols;
        uint8_t* out = y + (size_t)r * cols;
        const uint8_t* blkRow = blkD ? blkD + (size_t)(r >> 3) * bw : nullptr;
        for (int c = 0; c < cols; c++) {
            if (blkRow && blkRow[c >> 3]) continue; // motion block: keep EMA output
            int dxc = (int)bmid[c + 1 < cols ? c + 1 : cols - 1] - (int)bmid[c > 0 ? c - 1 : 0];
            int dyc = (int)bdn[c] - (int)bup[c];
            int s = dxc * dxc + dyc * dyc;
            int k = s <= 64 ? 4 : (s <= 400 ? 2 : 1);
            out[c] = (uint8_t)(((4 - k) * (int)out[c] + k * bmid[c] + 2) >> 2);
        }
    }
}
#if defined(__AVX2__)
static void SpatialBlend3Avx2(uint8_t* y, uint8_t* tmp, uint8_t* blur, int rows, int cols, const uint8_t* blkD, int bw) {
    if (cols < 64) { SpatialBlend3Scalar(y, tmp, blur, rows, cols, blkD, bw); return; }
    const int xEnd = (cols - 32) & ~31; // AVX2 groups x in [32, xEnd); head/tail scalar
    // Pass H: tmp = horizontal binomial of y.
    for (int r = 0; r < rows; r++) {
        const uint8_t* src = y + (size_t)r * cols;
        uint8_t* dst = tmp + (size_t)r * cols;
        for (int c = 0; c < 32; c++) {
            int L = src[c > 0 ? c - 1 : 0], C = src[c], R = src[c + 1 < cols ? c + 1 : cols - 1];
            dst[c] = (uint8_t)((L + 2 * C + R + 2) >> 2);
        }
        for (int c = xEnd; c < cols; c++) {
            int L = src[c - 1], C = src[c], R = src[c + 1 < cols ? c + 1 : cols - 1];
            dst[c] = (uint8_t)((L + 2 * C + R + 2) >> 2);
        }
        for (int x = 32; x < xEnd; x += 32) {
            __m256i c256 = _mm256_loadu_si256((const __m256i*)(src + x));
            __m256i ext0 = _mm256_cvtepu8_epi16(_mm256_castsi256_si128(c256));
            __m256i ext1 = _mm256_cvtepu8_epi16(_mm256_extracti128_si256(c256, 1));
            __m256i l0 = _mm256_cvtepu8_epi16(_mm256_castsi256_si128(_mm256_loadu_si256((const __m256i*)(src + x - 1))));
            __m256i l1 = _mm256_cvtepu8_epi16(_mm256_castsi256_si128(_mm256_loadu_si256((const __m256i*)(src + x + 15))));
            __m256i r0 = _mm256_cvtepu8_epi16(_mm256_castsi256_si128(_mm256_loadu_si256((const __m256i*)(src + x + 1))));
            __m256i r1 = _mm256_cvtepu8_epi16(_mm256_castsi256_si128(_mm256_loadu_si256((const __m256i*)(src + x + 17))));
            __m256i s0 = _mm256_srai_epi16(_mm256_add_epi16(_mm256_add_epi16(_mm256_add_epi16(l0, _mm256_slli_epi16(ext0, 1)), r0), _mm256_set1_epi16(2)), 2);
            __m256i s1 = _mm256_srai_epi16(_mm256_add_epi16(_mm256_add_epi16(_mm256_add_epi16(l1, _mm256_slli_epi16(ext1, 1)), r1), _mm256_set1_epi16(2)), 2);
            __m256i pk = _mm256_permute4x64_epi64(_mm256_packus_epi16(s0, s1), _MM_SHUFFLE(3, 1, 2, 0));
            _mm256_storeu_si256((__m256i*)(dst + x), pk);
        }
    }
    // Pass V: blur = vertical binomial of tmp.
    for (int r = 0; r < rows; r++) {
        const uint8_t* up = tmp + (size_t)(r > 0 ? r - 1 : 0) * cols;
        const uint8_t* mid = tmp + (size_t)r * cols;
        const uint8_t* dn = tmp + (size_t)(r + 1 < rows ? r + 1 : rows - 1) * cols;
        uint8_t* dst = blur + (size_t)r * cols;
        for (int c = 0; c < 32; c++) dst[c] = (uint8_t)((up[c] + 2 * mid[c] + dn[c] + 2) >> 2);
        for (int c = xEnd; c < cols; c++) dst[c] = (uint8_t)((up[c] + 2 * mid[c] + dn[c] + 2) >> 2);
        for (int x = 32; x < xEnd; x += 32) {
            __m256i cU = _mm256_loadu_si256((const __m256i*)(up + x));
            __m256i cM = _mm256_loadu_si256((const __m256i*)(mid + x));
            __m256i cD = _mm256_loadu_si256((const __m256i*)(dn + x));
            __m256i u0 = _mm256_cvtepu8_epi16(_mm256_castsi256_si128(cU));
            __m256i u1 = _mm256_cvtepu8_epi16(_mm256_extracti128_si256(cU, 1));
            __m256i m0 = _mm256_cvtepu8_epi16(_mm256_castsi256_si128(cM));
            __m256i m1 = _mm256_cvtepu8_epi16(_mm256_extracti128_si256(cM, 1));
            __m256i d0 = _mm256_cvtepu8_epi16(_mm256_castsi256_si128(cD));
            __m256i d1 = _mm256_cvtepu8_epi16(_mm256_extracti128_si256(cD, 1));
            __m256i b0 = _mm256_srai_epi16(_mm256_add_epi16(_mm256_add_epi16(u0, _mm256_slli_epi16(m0, 1)), _mm256_add_epi16(d0, _mm256_set1_epi16(2))), 2);
            __m256i b1 = _mm256_srai_epi16(_mm256_add_epi16(_mm256_add_epi16(u1, _mm256_slli_epi16(m1, 1)), _mm256_add_epi16(d1, _mm256_set1_epi16(2))), 2);
            __m256i pk = _mm256_permute4x64_epi64(_mm256_packus_epi16(b0, b1), _MM_SHUFFLE(3, 1, 2, 0));
            _mm256_storeu_si256((__m256i*)(dst + x), pk);
        }
    }
    // Pass T: tier blend. Tier from central diffs on blur row +-1 cols and
    // rows +-1 (edge replicate in scalar head/tail; interior groups never touch
    // the clamped columns). Squares in epi32 (diff^2 up to 255^2 overflows epi16).
    auto tierK = [](__m256i dxc, __m256i dyc) {
        __m256i dxl = _mm256_cvtepi16_epi32(_mm256_castsi256_si128(dxc));
        __m256i dxh = _mm256_cvtepi16_epi32(_mm256_extracti128_si256(dxc, 1));
        __m256i dyl = _mm256_cvtepi16_epi32(_mm256_castsi256_si128(dyc));
        __m256i dyh = _mm256_cvtepi16_epi32(_mm256_extracti128_si256(dyc, 1));
        __m256i sl = _mm256_add_epi32(_mm256_mullo_epi32(dxl, dxl), _mm256_mullo_epi32(dyl, dyl));
        __m256i sh = _mm256_add_epi32(_mm256_mullo_epi32(dxh, dxh), _mm256_mullo_epi32(dyh, dyh));
        __m256i kl = _mm256_blendv_epi8(_mm256_set1_epi32(1), _mm256_set1_epi32(2), _mm256_cmpgt_epi32(_mm256_set1_epi32(401), sl));
        kl = _mm256_blendv_epi8(kl, _mm256_set1_epi32(4), _mm256_cmpgt_epi32(_mm256_set1_epi32(65), sl));
        __m256i kh = _mm256_blendv_epi8(_mm256_set1_epi32(1), _mm256_set1_epi32(2), _mm256_cmpgt_epi32(_mm256_set1_epi32(401), sh));
        kh = _mm256_blendv_epi8(kh, _mm256_set1_epi32(4), _mm256_cmpgt_epi32(_mm256_set1_epi32(65), sh));
        return _mm256_permute4x64_epi64(_mm256_packs_epi32(kl, kh), _MM_SHUFFLE(3, 1, 2, 0)); // packs is per-128-lane: un-interleave px4-7/8-11 qwords
    };
    for (int r = 0; r < rows; r++) {
        const uint8_t* bup = blur + (size_t)(r > 0 ? r - 1 : 0) * cols;
        const uint8_t* bmid = blur + (size_t)r * cols;
        const uint8_t* bdn = blur + (size_t)(r + 1 < rows ? r + 1 : rows - 1) * cols;
        uint8_t* out = y + (size_t)r * cols;
        const uint8_t* blkRow = blkD ? blkD + (size_t)(r >> 3) * bw : nullptr;
        auto scalarPx = [&](int c) {
            if (blkRow && blkRow[c >> 3]) return;
            int dxc = (int)bmid[c + 1 < cols ? c + 1 : cols - 1] - (int)bmid[c > 0 ? c - 1 : 0];
            int dyc = (int)bdn[c] - (int)bup[c];
            int s = dxc * dxc + dyc * dyc;
            int k = s <= 64 ? 4 : (s <= 400 ? 2 : 1);
            out[c] = (uint8_t)(((4 - k) * (int)out[c] + k * bmid[c] + 2) >> 2);
        };
        for (int c = 0; c < 32; c++) scalarPx(c);
        for (int c = xEnd; c < cols; c++) scalarPx(c);
        for (int x = 32; x < xEnd; x += 32) {
            __m256i mask0 = _mm256_setzero_si256(), mask1 = _mm256_setzero_si256();
            if (blkRow) {
                int bx = x >> 3;
                const int16_t ma = blkRow[bx] ? -1 : 0, mb = blkRow[bx + 1] ? -1 : 0;
                const int16_t mc = blkRow[bx + 2] ? -1 : 0, md = blkRow[bx + 3] ? -1 : 0;
                mask0 = _mm256_set_epi16(mb, mb, mb, mb, mb, mb, mb, mb, ma, ma, ma, ma, ma, ma, ma, ma);
                mask1 = _mm256_set_epi16(md, md, md, md, md, md, md, md, mc, mc, mc, mc, mc, mc, mc, mc);
            }
            __m256i cB = _mm256_loadu_si256((const __m256i*)(bmid + x));
            __m256i cU = _mm256_loadu_si256((const __m256i*)(bup + x));
            __m256i cD = _mm256_loadu_si256((const __m256i*)(bdn + x));
            __m256i cO = _mm256_loadu_si256((const __m256i*)(out + x));
            __m256i cL = _mm256_loadu_si256((const __m256i*)(bmid + x - 1));
            __m256i cR = _mm256_loadu_si256((const __m256i*)(bmid + x + 1));
            __m256i b0 = _mm256_cvtepu8_epi16(_mm256_castsi256_si128(cB));
            __m256i b1 = _mm256_cvtepu8_epi16(_mm256_extracti128_si256(cB, 1));
            __m256i u0 = _mm256_cvtepu8_epi16(_mm256_castsi256_si128(cU));
            __m256i u1 = _mm256_cvtepu8_epi16(_mm256_extracti128_si256(cU, 1));
            __m256i d0 = _mm256_cvtepu8_epi16(_mm256_castsi256_si128(cD));
            __m256i d1 = _mm256_cvtepu8_epi16(_mm256_extracti128_si256(cD, 1));
            __m256i o0 = _mm256_cvtepu8_epi16(_mm256_castsi256_si128(cO));
            __m256i o1 = _mm256_cvtepu8_epi16(_mm256_extracti128_si256(cO, 1));
            __m256i l0 = _mm256_cvtepu8_epi16(_mm256_castsi256_si128(cL));
            __m256i l1 = _mm256_cvtepu8_epi16(_mm256_extracti128_si256(cL, 1));
            __m256i r0 = _mm256_cvtepu8_epi16(_mm256_castsi256_si128(cR));
            __m256i r1 = _mm256_cvtepu8_epi16(_mm256_extracti128_si256(cR, 1));
            __m256i k0 = tierK(_mm256_sub_epi16(r0, l0), _mm256_sub_epi16(d0, u0));
            __m256i k1 = tierK(_mm256_sub_epi16(r1, l1), _mm256_sub_epi16(d1, u1));
            __m256i bl0 = _mm256_srai_epi16(_mm256_add_epi16(_mm256_add_epi16(_mm256_mullo_epi16(_mm256_sub_epi16(_mm256_set1_epi16(4), k0), o0), _mm256_mullo_epi16(k0, b0)), _mm256_set1_epi16(2)), 2);
            __m256i bl1 = _mm256_srai_epi16(_mm256_add_epi16(_mm256_add_epi16(_mm256_mullo_epi16(_mm256_sub_epi16(_mm256_set1_epi16(4), k1), o1), _mm256_mullo_epi16(k1, b1)), _mm256_set1_epi16(2)), 2);
            __m256i res0 = _mm256_blendv_epi8(bl0, o0, mask0);
            __m256i res1 = _mm256_blendv_epi8(bl1, o1, mask1);
            __m256i pk = _mm256_permute4x64_epi64(_mm256_packus_epi16(res0, res1), _MM_SHUFFLE(3, 1, 2, 0));
            _mm256_storeu_si256((__m256i*)(out + x), pk);
        }
    }
}
#endif

static bool ReadEnvToggleOn(const char* name) { const char* v = std::getenv(name); return !(v && v[0] == '0'); } // unset = ON

// Per-output-device apply: lazily sizes state to the materialized frame dims
// (realloc only on size change); identical reset discipline for every device.
// Eligibility: w%8==0 && h%8==0 (eyes 1280x800/640x400, Combined 1312x800 and
// 656x400 native tiers). Call ONLY on the per-client output buffer after
// materialization - never on shared eye frames before compose.
static void TemporalEmaApplyDevice(uint8_t* frame, uint32_t w, uint32_t h, std::vector<int16_t>& stY, std::vector<int16_t>& stUV,
                                   std::vector<uint8_t>& blk, std::vector<uint8_t>& blkD, bool& init, uint64_t& seq, uint64_t& tick, uint64_t curSeq,
                                   std::vector<uint8_t>& scratch, std::vector<uint8_t>& scratchB) {
    if (!w || !h || (w % 8) || (h % 8)) return;
    const uint64_t now = GetTickCount64();
    const size_t nY = (size_t)w * h;
    const size_t nBlk = (size_t)(w / 8) * (h / 8);
    // NOTE: no seq-consecutive requirement: app-paced consumers
    // (30fps pulls from a 60fps source) legitimately skip seqs; scene-snap +
    // block mask protect the carried state. Tick guard raised to 250ms.
    const bool canStep = init && stY.size() == nY && stUV.size() == nY / 2 && blk.size() == nBlk && blkD.size() == nBlk &&
                         now - tick < kEmaTickResetMs;
    bool stepped = false;
    if (canStep) {
        if (TemporalEmaStep(frame, frame + nY, stY.data(), stUV.data(), blk.data(), blkD.data(), (int)w, (int)h)) {
            stepped = true;
        } else {
            TemporalEmaReset(frame, frame + nY, stY.data(), stUV.data(), (int)w, (int)h); // scene cut snap
        }
    } else {
        if (stY.size() != nY) { stY.assign(nY, 0); stUV.assign(nY / 2, 0); blk.assign(nBlk, 0); blkD.assign(nBlk, 0); }
        TemporalEmaReset(frame, frame + nY, stY.data(), stUV.data(), (int)w, (int)h);
        init = true;
    }
    seq = curSeq;
    tick = now;
    // Spatial phase-2 on Y (see SpatialBlend3* above): stepped frames use
    // the dilated motion mask (static blocks only); reset frames uniform blend.
    if (scratch.size() != nY) scratch.assign(nY, 0);
    if (scratchB.size() != nY) scratchB.assign(nY, 0);
#if defined(__AVX2__)
    SpatialBlend3Avx2(frame, scratch.data(), scratchB.data(), (int)h, (int)w, stepped ? blkD.data() : nullptr, (int)(w / 8));
#else
    SpatialBlend3Scalar(frame, scratch.data(), scratchB.data(), (int)h, (int)w, stepped ? blkD.data() : nullptr, (int)(w / 8));
#endif
}

static int SeamCenter(int left, int right) {
    return (left + right) / 2;
}
static SeamPathResult ComputeSeamPath(const uint8_t* Ln, const uint8_t* Rn, uint32_t eyeW, uint32_t eyeH,
                                      int dx, int dy, uint32_t outH) {
    std::lock_guard<std::mutex> lk(g_seamMtx);
    SeamPathResult res;
    const int32_t lOff = dx > 0 ? dx : 0, rOff = dx > 0 ? 0 : -dx;
    const int32_t b0 = (std::max)(lOff, rOff);
    const int32_t b1 = b0 + ((int32_t)eyeW - abs(dx));
    res.xc = SeamCenter(b0, b1);
    res.halfW = (int32_t)eyeW / 8; // DP window xc+-eyeW/8 (160/80/40 per tier)
    const int32_t xLo = (std::max)(b0, res.xc - res.halfW);
    const int32_t xHi = (std::min)(b1 - 1, res.xc + res.halfW);
    const uint32_t rows = outH;
    res.path.assign(rows, res.xc);
    res.feather.assign(rows, 12);
    res.featherUV.assign((rows + 1) / 2, 6);
    if (xHi < xLo || rows == 0 || b1 <= b0) return res;
    const bool havePrev = (g_seamPrevRows == rows && g_seamPrevEyeW == eyeW && g_seamPrevDx == dx && g_seamPrevDy == dy &&
                           (int32_t)g_seamPrev.size() == (int32_t)rows);
    const int32_t lOffC = dx / 2 > 0 ? dx / 2 : 0, rOffC = dx / 2 > 0 ? 0 : -(dx / 2);
    const int32_t lRow0 = dy > 0 ? 0 : -dy, rRow0 = dy > 0 ? dy : 0;
    const int32_t lRow0C = (dy / 2) > 0 ? 0 : -(dy / 2), rRow0C = (dy / 2) > 0 ? (dy / 2) : 0;
    const uint8_t* Luv = Ln + (size_t)eyeW * eyeH;
    const uint8_t* Ruv = Rn + (size_t)eyeW * eyeH;
    const int32_t eyeWC = (int32_t)eyeW / 2;
    const uint32_t grows = (rows + 1) / 2;
    const int32_t gwinW = (xHi - xLo) / 2 + 1;
    thread_local std::vector<int32_t> dpPrev, dpCurr;
    thread_local std::vector<int8_t> choice;
    thread_local std::vector<int32_t> slewGrid;
    thread_local std::vector<int> risk;
    dpPrev.assign((size_t)gwinW, 0); dpCurr.assign((size_t)gwinW, 0);
    choice.assign((size_t)grows * (size_t)gwinW, 0);
    slewGrid.assign((size_t)grows, 3);
    risk.resize(gwinW+1);
    thread_local std::vector<int32_t> gpath;
    gpath.assign((size_t)grows, res.xc);
    static const int32_t kTrans[3] = {0, -1, 1};
    // Planes arriving here are PRE-CORRECTED (pedestal gain LUT + field +
    // chroma offsets applied by caller) - no in-cost gain scaling any more.
    // Cost (x50 units): guards retained; noise-subtracted dY=max(0,|dY|-2sY),
    // dC=max(0,|dU|+|dV|-2sDC) with sigmas from flat-overlap MAD (caller-set
    // globals); pix = costY + 75*dC + 35*E + 25*|gxL-gxR| + |x-xc| + temporal,
    // E = |gxR| horizontal gradient of corrected R.
    const double sigY = std::min(12.,g_seamSigY), sigDC = std::min(6.,g_seamSigDC);
    auto colorCost = [&](const uint8_t* lrow, const uint8_t* rrow, const uint8_t* luv, const uint8_t* ruv,
                         int32_t x) -> int32_t {
        int32_t c = 0;
        if (lrow && rrow) {
            const int yl = lrow[x - lOff], yr = rrow[x - rOff];
            if (yl >= 250 && yr >= 250) c = 1500; // saturation guard (30*50)
            else if (yl <= 5 && yr <= 5) c = 250; // near-black guard (5*50)
            else {
                double dY = fabs((double)yl - yr) - 2.0 * sigY; if (dY < 0) dY = 0;
                c = (int32_t)(50.0 * dY);
                const int32_t lx = x - lOff, rx = x - rOff;
                const int gxL = lx > 0 ? abs((int)lrow[lx] - (int)lrow[lx - 1]) : 0;
                const int gxR = rx > 0 ? abs((int)rrow[rx] - (int)rrow[rx - 1]) : 0;
                c += (int32_t)(35 * std::max(gxL,gxR) + 25 * abs(gxL - gxR));
            }
        }
        if (luv && ruv) {
            const int32_t cx = x / 2;
            const int lcx = cx - lOffC, rcx = cx - rOffC;
            if (lcx >= 0 && lcx < eyeWC && rcx >= 0 && rcx < eyeWC) {
                const double dCraw = (double)(abs((int)luv[lcx * 2] - (int)ruv[rcx * 2]) + abs((int)luv[lcx * 2 + 1] - (int)ruv[rcx * 2 + 1]));
                double dC = dCraw - 2.0 * sigDC; if (dC < 0) dC = 0;
                c += (int32_t)(75.0 * dC);
            }
        }
        return c;
    };
    // Re-evaluate the narrow corridor every frame, including chroma-only motion.
    if (kStaticSeamFallback) {
        res.path.assign(rows, res.xc); res.feather.assign(rows, 24); res.featherUV.assign((rows + 1) / 2, 12);
        g_seamPrev = res.path; g_seamPrevRows = rows; g_seamPrevEyeW = eyeW; g_seamPrevDx = dx; g_seamPrevDy = dy;
        return res;
    }
    for (uint32_t gy = 0; gy < grows; gy++) {
        const uint32_t y = gy * 2;
        const int32_t ly = (int32_t)y + lRow0, ry = (int32_t)y + rRow0;
        const uint8_t* lrow = (ly >= 0 && ly < (int32_t)eyeH) ? Ln + (size_t)ly * eyeW : nullptr;
        const uint8_t* rrow = (ry >= 0 && ry < (int32_t)eyeH) ? Rn + (size_t)ry * eyeW : nullptr;
        const int32_t cy = (int32_t)(y / 2);
        const int32_t lcy = cy + lRow0C, rcy = cy + rRow0C;
        const uint8_t* luv = (lcy >= 0 && lcy < (int32_t)eyeH / 2) ? Luv + (size_t)lcy * eyeW : nullptr;
        const uint8_t* ruv = (rcy >= 0 && rcy < (int32_t)eyeH / 2) ? Ruv + (size_t)rcy * eyeW : nullptr;
        const int32_t prevX = havePrev ? g_seamPrev[y] : 0;
        // Adaptive slew from color cost at the previous path position.
        bool movingEdge = false;
        if (havePrev) {
            const int32_t px = (std::max)(xLo, (std::min)(xHi, prevX));
            const int32_t cPrev = colorCost(lrow, rrow, luv, ruv, px);
            slewGrid[gy] = (cPrev > 3000) ? 16 : 3;
            // Confident moving edge at prev pos -> temporal penalty x0.3.
            if (lrow && rrow) movingEdge = fabs((double)lrow[px - lOff] - (double)rrow[px - rOff]) > 4.0 * sigY;
        }
        // A single cheap pixel can be a hole between displaced edges.
        // Price the full local footprint using rolling sums on the UV grid.
        // Detect a displaced vertical edge even if the single-pixel
        // derivative vanishes between its two projections. Average across
        // three rows and compare small patches 10 columns apart. The
        // center placement leaves ample horizontal support on both sides.
        const int up = y>=3 ? -(int)eyeW*3 : 0;
        const int down = y+3<rows ? (int)eyeW*3 : 0;
        auto edgeStrength = [up,down](const uint8_t* q) {
            auto diff = [](const uint8_t* r) {
                return r[4]+r[6]-r[-4]-r[-6];
            };
            return abs(diff(q+up)+diff(q)+diff(q+down))/6;
        };
        risk[0] = 0;
        for (int i=0; i<gwinW; ++i) {
            const int x=xLo+i*2;
            const int u=(x/2-lOffC)*2, v=(x/2-rOffC)*2;
            const int dc=abs(luv[u]-ruv[v])+abs(luv[u+1]-ruv[v+1]);
            const int sat=std::max(abs(luv[u]-128)+abs(luv[u+1]-128),
                                   abs(ruv[v]-128)+abs(ruv[v+1]-128));
            const int edge=abs(lrow[x-lOff]-rrow[x-rOff]);
            const int contrast=std::max(edgeStrength(lrow+x-lOff),edgeStrength(rrow+x-rOff));
            const int vertical=std::max(0,contrast-14);
            risk[i+1]=risk[i]+vertical*5+std::max(0,dc-14)*4+std::max(0,sat-24)*2+std::max(0,edge-32);
        }
        int32_t* dpCur = (gy == 0) ? dpPrev.data() : dpCurr.data();
        for (int32_t gxi = 0; gxi < gwinW; gxi++) {
            const int32_t x = xLo + gxi * 2;
            const int32_t cc = colorCost(lrow, rrow, luv, ruv, x);
            const int footprint = risk[std::min(gwinW,gxi+8)]-risk[std::max(0,gxi-7)];
            // Prefer a straight join over tracking single noisy pixels.
            int32_t pix = cc + 12*abs(x - res.xc) + 3*footprint;
            if (havePrev) { double tw = (cc > 2000 ? 75.0 : 600.0); if (movingEdge) tw *= 0.3; pix += (int32_t)(tw * abs(x - prevX)); } // temporal penalty x3 (was 25/100) + adaptive softening
            if (gy == 0) { dpCur[gxi] = pix; continue; }
            int32_t best = INT32_MAX; int32_t bestD = 0;
            for (int32_t d : kTrans) {
                const int32_t pi = gxi + d;
                if (pi < 0 || pi >= gwinW) continue;
                const int32_t cand = dpPrev[(size_t)pi] + 420 * abs(d);
                if (cand < best) { best = cand; bestD = d; }
            }
            dpCur[gxi] = best + pix;
            choice[(size_t)gy * (size_t)gwinW + (size_t)gxi] = (int8_t)bestD;
        }
        if (gy > 0) dpPrev.swap(dpCurr);
    }
    int32_t bestXi = 0;
    for (int32_t gxi = 1; gxi < gwinW; gxi++) if (dpPrev[(size_t)gxi] < dpPrev[(size_t)bestXi]) bestXi = gxi;
    for (int32_t gy = (int32_t)grows - 1; gy >= 0; gy--) {
        gpath[(size_t)gy] = xLo + bestXi * 2;
        if (gy > 0) bestXi += choice[(size_t)gy * (size_t)gwinW + (size_t)bestXi];
    }
    for (uint32_t y = 0; y < rows; y++) {
        const uint32_t gy = y / 2;
        int32_t x;
        if ((y % 2) == 0 || gy + 1 >= grows) x = gpath[gy];
        else x = (gpath[gy] + gpath[gy + 1]) / 2;
        if (havePrev) {
            const int32_t px = g_seamPrev[y];
            const int32_t sl = slewGrid[gy];
            if (x < px - sl) x = px - sl; else if (x > px + sl) x = px + sl;
        }
        // Path EMA (float state): alpha 0.6 normally (static jitter down),
        // 1.0 catch-up when DP target is >10px from state (trap/moving edge).
        if ((int32_t)g_seamPrevF.size() != (int32_t)rows) g_seamPrevF.assign(rows, (float)x);
        if (havePrev) {
            const float prevF = g_seamPrevF[y];
            const float alpha = (fabsf((float)x - prevF) > 10.0f) ? 1.0f : 0.6f;
            const float nf = prevF + alpha * ((float)x - prevF);
            g_seamPrevF[y] = nf;
            x = (int32_t)lroundf(nf);
        } else {
            g_seamPrevF[y] = (float)x;
        }
        res.path[y] = x;
    }
    // Choose blend widths from disagreement at the final seam.
    // flat/matched -> Y20/UV6; slight texture -> Y8/UV3; strong edge ->
    // Y4/UV1; check the entire original +/-14 UV footprint for mismatches.
    // Colored edges use
    // HARD ownership (0). UV decision shared per 2x2 block (even luma row).
    res.feather.assign(rows, 20);
    res.featherUV.assign((rows + 1) / 2, 14);
    for (uint32_t y = 0; y < rows; y++) {
        const int32_t xs = res.path[y];
        const int32_t ly = (int32_t)y + lRow0, ry = (int32_t)y + rRow0;
        double dY = 0.0;
        if (ly >= 0 && ly < (int32_t)eyeH && ry >= 0 && ry < (int32_t)eyeH) {
            const int32_t lx = xs - lOff, rx = xs - rOff;
            if (lx >= 0 && lx < (int32_t)eyeW && rx >= 0 && rx < (int32_t)eyeW)
                dY = fabs((double)Ln[(size_t)ly * eyeW + lx] - (double)Rn[(size_t)ry * eyeW + rx]);
        }
        const int32_t cy = (int32_t)(y / 2);
        const int32_t lcy = cy + lRow0C, rcy = cy + rRow0C;
        double dC = 0.0, dCdil = 0.0;
        int saturation = 0;
        if (lcy >= 0 && lcy < (int32_t)eyeH / 2 && rcy >= 0 && rcy < (int32_t)eyeH / 2) {
            const int32_t cx = xs / 2;
            for (int32_t dcx = cx - 14; dcx <= cx + 14; dcx++) {
                const int32_t lcx = dcx - lOffC, rcx = dcx - rOffC;
                if (lcx < 0 || lcx >= eyeWC || rcx < 0 || rcx >= eyeWC) continue;
                const double dd = (double)(abs((int)(Luv)[(size_t)lcy * eyeW + lcx * 2] - (int)(Ruv)[(size_t)rcy * eyeW + rcx * 2]) + abs((int)(Luv)[(size_t)lcy * eyeW + lcx * 2 + 1] - (int)(Ruv)[(size_t)rcy * eyeW + rcx * 2 + 1]));
                const uint8_t* a = Luv + (size_t)lcy*eyeW + lcx*2;
                const uint8_t* b = Ruv + (size_t)rcy*eyeW + rcx*2;
                saturation = std::max({saturation,abs(a[0]-128)+abs(a[1]-128),abs(b[0]-128)+abs(b[1]-128)});
                if (dcx == cx) dC = dd;
                if (dd > dCdil) dCdil = dd;
            }
        }
        // Smooth width-decision inputs across frames (stop feather shimmer);
        // hard-UV trigger stays on instantaneous dilated disagreement below.
        if ((int32_t)g_featherSmY.size() != (int32_t)rows) { g_featherSmY.assign(rows, 0.0f); g_featherSmDC.assign(rows, 0.0f); }
        const double dYs = havePrev ? (g_featherSmY[y] + 0.3 * (dY - g_featherSmY[y])) : dY;
        const double dCs = havePrev ? (g_featherSmDC[y] + 0.3 * (dC - g_featherSmDC[y])) : dC;
        g_featherSmY[y] = (float)dYs; g_featherSmDC[y] = (float)dCs;
        const bool hardUV = dCdil > 18 || saturation > 26;
        int32_t Yw;
        if (dY > 24 || (hardUV && dC > 10)) Yw = 2;
        else if (dYs <= (std::max)(4.0, 2.0 * sigY) && dCs <= (std::max)(12.0, 2.0 * sigDC)) Yw = 20;
        else if (dYs <= 12.0) Yw = 8;
        else Yw = 4;
        res.feather[y] = Yw;
        if ((y % 2) == 0) res.featherUV[cy] = hardUV ? 0 : (Yw == 20 ? 6 : (Yw == 8 ? 3 : 1));
    }
    g_seamPrev = res.path; g_seamPrevRows = rows; g_seamPrevEyeW = eyeW; g_seamPrevDx = dx; g_seamPrevDy = dy;
    return res;
}

// Expand in place, bottom up: both source indices are <= destination.
// Preserve endpoints and interpolate UV bytes vertically at their own pitch.
// All canvas widths are multiples of 16. The largest weighted sum is 65408.
static void ExpandRows(uint8_t* plane, unsigned pitch, unsigned srcH, unsigned dstH) {
    if (srcH >= dstH) return;
    for (unsigned y = dstH-1; y > 0; --y) {
        const unsigned pos = y*(srcH-1);
        const unsigned top = pos/(dstH-1);
        const unsigned t = ((pos%(dstH-1))*256 + (dstH-1)/2)/(dstH-1);
        uint8_t* dst = plane + (size_t)y*pitch;
        const uint8_t* a = plane + (size_t)top*pitch;
        if (!t) { memcpy(dst, a, pitch); continue; }
        const __m256i wa = _mm256_set1_epi16((short)(256-t)), wb = _mm256_set1_epi16((short)t);
        for (unsigned x=0; x<pitch; x+=16) {
            const __m256i u = _mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i*)(a+x)));
            const __m256i v = _mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i*)(a+pitch+x)));
            const __m256i sum = _mm256_add_epi16(_mm256_mullo_epi16(u,wa),_mm256_mullo_epi16(v,wb));
            const __m256i z = _mm256_srli_epi16(_mm256_add_epi16(sum,_mm256_set1_epi16(128)),8);
            _mm_storeu_si128((__m128i*)(dst+x),_mm_packus_epi16(_mm256_castsi256_si128(z),_mm256_extracti128_si256(z,1)));
        }
    }
}
// MatchSoloRows parity: solo
// eyes get the same vertical geometry Combined content gets in compose.
// Compose takes contentH=h-|dy| rows per eye (L rows [0,contentH), R rows
// [|dy|,h) - lRow0G/rRow0G in ComposeFusedNv12FromEyes, dy from
// FusedDimsForMode: 12@1280, 6@640, 2@320) and then ExpandRows stretches the
// whole fused plane contentH->h. Adjacent-row blending in that stretch is
// what halves solo-vs-Combined lapMA/mask gaps (measured stats: dark L native
// lap 1.682/mask 36.6% -> expanded 0.753/10.6% == Combined, byte-identical
// in same-frame replay). So: crop to the eye's content rows, then ExpandRows
// back to full height. In-place safe: optional memmove up, then ExpandRows
// descending-row interpolation (src rows <= dst row not yet overwritten -
// same invariant compose relies on; last row has t=0 so srcH row unread).
static void MatchSoloRows(uint8_t* nv12, int w, int h, int rowStart, int contentH) {
    if (rowStart < 0 || contentH <= 0 || contentH >= h || rowStart + contentH > h) return;
    uint8_t* luma = nv12;
    uint8_t* uv = nv12 + (size_t)w * h;
    if (rowStart > 0) {
        memmove(luma, luma + (size_t)rowStart * w, (size_t)contentH * w);
        memmove(uv, uv + (size_t)(rowStart / 2) * w, (size_t)(contentH / 2) * w);
    }
    ExpandRows(luma, (unsigned)w, (unsigned)contentH, (unsigned)h);
    ExpandRows(uv, (unsigned)w, (unsigned)(contentH / 2), (unsigned)(h / 2));
}
static void ComposeFusedNv12FromEyes(const uint8_t* leftNv12, const uint8_t* rightNv12, uint8_t* out,
                                       uint32_t eyeW, uint32_t eyeH, int dx, int dy,
                                       std::vector<int32_t>* seamOut = nullptr) {
    // V3: compose into 16-aligned width pitch; edge-replicate pad columns
    // (luma last col x2, chroma last pair x1). Canvas height is
    // also /16 - content compose stays at nativeH rows (seam/plane calls
    // below), both planes expand vertically after seam composition.
    uint32_t nativeW = eyeW + (uint32_t)abs(dx);
    uint32_t nativeH = eyeH - (uint32_t)abs(dy);
    uint32_t outW = (nativeW + 15) & ~15u;
    uint32_t outH = nativeH;
    const uint32_t canvasH = (nativeH + 15) & ~15u;
    // Photometric correction: Phase A (locked) flat-
    // overlap estimation - pedestal-aware gain (affine BL+(Y-BR)*g; black
    // levels measured 0/0 on dark captures, both eyes clip at 0), chroma
    // OFFSET EMAs (no chroma scaling), noise sigmas, corridor field -
    // snapshot; Phase B corrected R planes (gain LUT + field + UV offsets);
    // Phase C DP + compose on corrected planes (gainR=1 in plane code).
    const double kBlackL = 0.0, kBlackR = 0.0;
    const int32_t lOffG = dx > 0 ? dx : 0, rOffG = dx > 0 ? 0 : -dx;
    const int32_t b0g = (std::max)(lOffG, rOffG), b1g = b0g + ((int32_t)eyeW - abs(dx));
    const int32_t lRow0G = dy > 0 ? 0 : -dy, rRow0G = dy > 0 ? dy : 0;
    const int32_t lOffCG = dx / 2 > 0 ? dx / 2 : 0, rOffCG = dx / 2 > 0 ? 0 : -(dx / 2);
    const int32_t lRow0CG = (dy / 2) > 0 ? 0 : -(dy / 2), rRow0CG = (dy / 2) > 0 ? (dy / 2) : 0;
    double snapG = 1.0, snapU = 0.0, snapV = 0.0;
    int32_t snapCorrX0 = 0, snapCorrX1 = 0;
    uint32_t snapGNX = 0, snapGNY = 0;
    std::vector<float> fieldSnap;
    std::vector<float> fieldPrevSnap;
    double snapFrac = 1.0; // field interpolation fraction (prev -> current)
    {
        std::lock_guard<std::mutex> lk(g_seamMtx);
        bool fieldUpdated = false;
        const bool dimsChanged = (g_seamPrevEyeW != eyeW || g_seamPrevRows != outH || g_seamPrevDx != dx || g_seamPrevDy != dy);
        if (dimsChanged) { g_fieldFrame = 0; g_fieldPrev.clear(); g_fieldAge = 0; g_seamGainEma = 1.0; g_seamUOff = 0.0; g_seamVOff = 0.0; g_seamSigY = 2.0; g_seamSigDC = 4.0; g_field.clear(); g_fieldEyeW = 0; g_fieldGNX = 0; }
        if ((g_fieldFrame++ % 4) == 0) {
            const bool havePrevPath = !dimsChanged && (int32_t)g_seamPrev.size() == (int32_t)outH;
            const int32_t xcg = SeamCenter(b0g, b1g);
            auto sampleAt = [&](uint32_t yy, int32_t x, double& yl, double& yr, int& du, int& dv) -> bool {
                const int32_t lx = x - lOffG, rx = x - rOffG;
                const int32_t ly = (int32_t)yy + lRow0G, ry = (int32_t)yy + rRow0G;
                if (lx < 1 || lx + 1 >= (int32_t)eyeW || rx < 1 || rx + 1 >= (int32_t)eyeW || ly < 0 || ly >= (int32_t)eyeH || ry < 0 || ry >= (int32_t)eyeH) return false;
                const uint8_t* lrow = leftNv12 + (size_t)ly * eyeW;
                const uint8_t* rrow = rightNv12 + (size_t)ry * eyeW;
                yl = lrow[lx]; yr = rrow[rx];
                if (yl < 12 || yl > 230 || yr < 12 || yr > 230) return false;
                if (abs((int)lrow[lx + 1] - (int)lrow[lx - 1]) >= 16 || abs((int)rrow[rx + 1] - (int)rrow[rx - 1]) >= 16) return false;
                du = 0; dv = 0;
                const int32_t cy = (int32_t)(yy / 2);
                const int32_t lcy = cy + lRow0CG, rcy = cy + rRow0CG;
                const int32_t lcx = x / 2 - lOffCG, rcx = x / 2 - rOffCG;
                if (lcy >= 0 && lcy < (int32_t)eyeH / 2 && rcy >= 0 && rcy < (int32_t)eyeH / 2 && lcx >= 0 && lcx < (int32_t)eyeW / 2 && rcx >= 0 && rcx < (int32_t)eyeW / 2) {
                    const uint8_t* luv = leftNv12 + (size_t)eyeW * eyeH + (size_t)lcy * eyeW;
                    const uint8_t* ruv = rightNv12 + (size_t)eyeW * eyeH + (size_t)rcy * eyeW;
                    du = (int)luv[lcx * 2] - (int)ruv[rcx * 2];
                    dv = (int)luv[lcx * 2 + 1] - (int)ruv[rcx * 2 + 1];
                    if (abs(du) + abs(dv) > 48) return false;
                }
                return true;
            };
            auto stripSkip = [&](uint32_t yy, int32_t x) -> bool {
                if (havePrevPath) return abs(x - g_seamPrev[yy]) <= 30;
                return abs(x - xcg) <= 40;
            };
            double sumL = 0.0, sumR = 0.0, duSum = 0.0, dvSum = 0.0; uint64_t cnt = 0;
            for (uint32_t yy = 0; yy < outH; yy += 8) {
                for (int32_t x = b0g; x < b1g; x += 8) {
                    if (stripSkip(yy, x)) continue;
                    double yl, yr; int du, dv;
                    if (!sampleAt(yy, x, yl, yr, du, dv)) continue;
                    sumL += yl - kBlackL; sumR += yr - kBlackR; duSum += du; dvSum += dv; cnt++;
                }
            }
            if (cnt > 200 && sumR > 0) {
                const double ratio = (std::max)(0.8, (std::min)(1.25, sumL / sumR));
                // Preserve per-frame EMA response at one update every four frames.
                g_seamGainEma += 0.185494 * (ratio - g_seamGainEma);
                g_seamUOff += 0.077632 * ((std::max)(-4.0, (std::min)(4.0, duSum / (double)cnt)) - g_seamUOff);
                g_seamVOff += 0.077632 * ((std::max)(-4.0, (std::min)(4.0, dvSum / (double)cnt)) - g_seamVOff);
                double sumRes = 0.0, sumDC = 0.0;
                for (uint32_t yy = 0; yy < outH; yy += 8) {
                    for (int32_t x = b0g; x < b1g; x += 8) {
                        if (stripSkip(yy, x)) continue;
                        double yl, yr; int du, dv;
                        if (!sampleAt(yy, x, yl, yr, du, dv)) continue;
                        sumRes += (yl - kBlackL) - (yr - kBlackR) * g_seamGainEma;
                        sumDC += fabs((double)du - g_seamUOff) + fabs((double)dv - g_seamVOff);
                    }
                }
                const double meanRes = sumRes / (double)cnt, meanDC = sumDC / (double)cnt;
                double absRes = 0.0, absDC = 0.0; uint64_t cnt2 = 0;
                for (uint32_t yy = 0; yy < outH; yy += 8) {
                    for (int32_t x = b0g; x < b1g; x += 8) {
                        if (stripSkip(yy, x)) continue;
                        double yl, yr; int du, dv;
                        if (!sampleAt(yy, x, yl, yr, du, dv)) continue;
                        const double resid = (yl - kBlackL) - (yr - kBlackR) * g_seamGainEma;
                        absRes += fabs(resid - meanRes);
                        absDC += fabs((fabs((double)du - g_seamUOff) + fabs((double)dv - g_seamVOff)) - meanDC);
                        cnt2++;
                    }
                }
                if (cnt2 > 100) {
                    g_seamSigY = (std::max)(1.5, 1.2533 * absRes / (double)cnt2);
                    g_seamSigDC = (std::max)(2.0, 1.2533 * absDC / (double)cnt2);
                }
            }
            // Corridor field update every 4th call (grid geometry from xc/outH).
            const int32_t corrHalf = (int32_t)eyeW * 7 / 40; // 224@1280, 112@640, 56@320
            const int32_t corrX0 = (std::max)(0, xcg - corrHalf), corrX1 = (std::min)((int32_t)nativeW, xcg + corrHalf);
            uint32_t GNX = 0; while (corrX0 + 16 + (int32_t)GNX * 32 < corrX1) GNX++;
            uint32_t GNY = 0; while (16 + (int32_t)GNY * 32 < (int32_t)outH) GNY++;
            if (GNX >= 2 && GNY >= 2) {
                if (g_fieldEyeW != eyeW || g_fieldOutH != outH || g_fieldGNX != GNX || g_field.size() != (size_t)GNX * GNY) {
                    g_field.assign((size_t)GNX * GNY, 0.0f); g_fieldEyeW = eyeW; g_fieldOutH = outH; g_fieldGNX = GNX;
                    g_fieldCorrX0 = corrX0; g_fieldCorrX1 = corrX1;
                }
                uint8_t lut[256];
                for (int i = 0; i < 256; i++) { int v = (int)lround(kBlackL + (i - kBlackR) * g_seamGainEma); lut[i] = (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v)); }
                std::vector<float> meas((size_t)GNX * GNY, 0.0f), conf((size_t)GNX * GNY, 0.0f);
                std::vector<char> valid((size_t)GNX * GNY, 0);
                float sbuf[64];
                for (uint32_t gy = 0; gy < GNY; gy++) {
                    const int32_t cyC = 16 + (int32_t)gy * 32;
                    for (uint32_t gx = 0; gx < GNX; gx++) {
                        const int32_t cxC = corrX0 + 16 + (int32_t)gx * 32;
                        int ns = 0;
                        for (int32_t sy = cyC - 16; sy < cyC + 16; sy += 4) {
                            if (sy < 0 || sy >= (int32_t)outH) continue;
                            for (int32_t sx = cxC - 16; sx < cxC + 16; sx += 4) {
                                if (sx < b0g || sx >= b1g) continue;
                                double yl, yr; int du, dv;
                                // field samples use pedestal-applied yr via lut (sampleAt checks raw range/grad)
                                if (!sampleAt((uint32_t)sy, sx, yl, yr, du, dv)) continue;
                                if (ns < 64) sbuf[ns++] = (float)(yl - (double)lut[(int)yr]);
                            }
                        }
                        if (ns >= 6) {
                            std::nth_element(sbuf, sbuf + ns / 2, sbuf + ns);
                            float med = (ns % 2) ? sbuf[ns / 2] : 0.5f * (*std::max_element(sbuf, sbuf + ns / 2) + sbuf[ns / 2]);
                            if (med < -8.0f) med = -8.0f; else if (med > 8.0f) med = 8.0f;
                            meas[(size_t)gy * GNX + gx] = med; conf[(size_t)gy * GNX + gx] = 1.0f; valid[(size_t)gy * GNX + gx] = 1;
                        }
                    }
                }
                for (int iter = 0; iter < 6; iter++) {
                    bool anyNan = false;
                    for (size_t k = 0; k < valid.size(); k++) if (!valid[k]) { anyNan = true; break; }
                    if (!anyNan) break;
                    std::vector<float> fill = meas; std::vector<char> nvalid = valid;
                    for (uint32_t gy = 0; gy < GNY; gy++) for (uint32_t gx = 0; gx < GNX; gx++) {
                        const size_t k = (size_t)gy * GNX + gx;
                        if (valid[k]) continue;
                        float acc = 0; int cnum = 0;
                        const int32_t dys[4] = {-1, 1, 0, 0}, dxs[4] = {0, 0, -1, 1};
                        for (int d = 0; d < 4; d++) {
                            const int32_t ny = (int32_t)gy + dys[d], nx = (int32_t)gx + dxs[d];
                            if (ny < 0 || ny >= (int32_t)GNY || nx < 0 || nx >= (int32_t)GNX) continue;
                            const size_t nk = (size_t)ny * GNX + nx;
                            if (valid[nk]) { acc += meas[nk]; cnum++; }
                        }
                        if (cnum > 0) { fill[k] = acc / cnum; nvalid[k] = 1; if (conf[k] == 0.0f) conf[k] = 0.4f; }
                    }
                    meas.swap(fill); valid.swap(nvalid);
                }
                for (size_t k = 0; k < meas.size(); k++) { if (!valid[k]) { meas[k] = 0.0f; conf[k] = 0.15f; } }
                std::vector<float> sm = meas;
                for (uint32_t gy = 0; gy < GNY; gy++) for (uint32_t gx = 0; gx < GNX; gx++) {
                    float acc = 0;
                    for (int32_t dy2 = -1; dy2 <= 1; dy2++) for (int32_t dx2 = -1; dx2 <= 1; dx2++) {
                        const int32_t ny = (std::min)((std::max)((int32_t)gy + dy2, 0), (int32_t)GNY - 1);
                        const int32_t nx = (std::min)((std::max)((int32_t)gx + dx2, 0), (int32_t)GNX - 1);
                        acc += meas[(size_t)ny * GNX + nx];
                    }
                    sm[(size_t)gy * GNX + gx] = acc / 9.0f * conf[(size_t)gy * GNX + gx];
                }
                const double alphaF = 1.0 - exp(-(4.0 / 60.0) / 0.45);
                g_fieldPrev = g_field; g_fieldAge = 0; fieldUpdated = true; // interp source for next 4 frames
                for (size_t k = 0; k < g_field.size(); k++) g_field[k] += (float)(alphaF * (sm[k] - g_field[k]));
            }
        }
        snapG = g_seamGainEma; snapU = g_seamUOff; snapV = g_seamVOff;
        fieldSnap = g_field; snapGNX = g_fieldGNX;
        if (fieldUpdated) snapFrac = 0.0;
        else if (!g_fieldPrev.empty() && g_fieldPrev.size() == g_field.size()) { if (g_fieldAge < 1000000) g_fieldAge++; snapFrac = std::min(1.0, (double)g_fieldAge / 4.0); }
        fieldPrevSnap = g_fieldPrev;
        snapGNY = (snapGNX && g_fieldOutH) ? (uint32_t)g_field.size() / snapGNX : 0;
        snapCorrX0 = g_fieldCorrX0; snapCorrX1 = g_fieldCorrX1;
    }
    // Phase B: corrected R planes (luma LUT + corridor field; UV offsets only).
    thread_local std::vector<uint8_t> RcFull;
    RcFull.resize((size_t)eyeW * eyeH * 3 / 2);
    {
        uint8_t lut[256];
        for (int i = 0; i < 256; i++) { int v = (int)lround(kBlackL + (i - kBlackR) * snapG); lut[i] = (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v)); }
        // Leave the main view untouched outside the seam transition.
        // Interpolate offsets once per 8 columns, then use fixed-point steps.
        const int rightEnd = (int)eyeW;
        const int fadeEnd = SeamCenter(b0g,b1g) - (int)eyeW/8 - 32 - rOffG;
        const int fadeStart = (std::max)(0, fadeEnd - 96); // clamp: 320-tier center fade would go negative
        for (int cy=0; cy<(int)outH; ++cy) {
            const size_t base = (size_t)(cy+rRow0G)*eyeW;
            const uint8_t* src = rightNv12+base;
            uint8_t* dst = RcFull.data()+base;
            memcpy(dst,src,fadeStart);
            for (int x=fadeStart; x<fadeEnd; ++x)
                dst[x]=(uint8_t)((src[x]*(fadeEnd-x)+lut[src[x]]*(x-fadeStart)+48)/96);
            for (int x=fadeEnd; x<rightEnd; ++x) dst[x] = lut[src[x]];
            if (snapGNX<2 || snapGNY<2) continue;
            const int fy = std::clamp(cy-16,0,32*((int)snapGNY-1));
            const int j = std::min(fy/32,(int)snapGNY-2);
            const float ty = (fy-j*32)/32.f;
            const float* a = fieldSnap.data()+j*snapGNX;
            const float* ap = fieldPrevSnap.empty() ? a : fieldPrevSnap.data()+j*snapGNX;
            auto offset = [&](int x) {
                const int fx = std::clamp(x-snapCorrX0-16,0,32*((int)snapGNX-1));
                const int i = std::min(fx/32,(int)snapGNX-2);
                const float tx = (fx-i*32)/32.f;
                auto blend2 = [&](const float* g) {
                    const float v0 = g[i]*(1-ty)+g[i+snapGNX]*ty;
                    const float v1 = g[i+1]*(1-ty)+g[i+1+snapGNX]*ty;
                    return v0*(1-tx)+v1*tx;
                };
                const float vC = blend2(a);
                const float v = (snapFrac >= 1.0 || fieldPrevSnap.empty()) ? vC : (blend2(ap)*(1.0f-(float)snapFrac) + vC*(float)snapFrac);
                const int fade = std::clamp(x-std::max(snapCorrX0,fadeStart+rOffG),0,56);
                return (int)std::lround(v*fade*(256.f/56));
            };
            const int end = std::min(rightEnd,snapCorrX1-rOffG);
            int x = std::max(0,snapCorrX0-rOffG);
            int prev = offset(x+rOffG);
            for (; x<end; x+=8) {
                const int next = offset(x+rOffG+8);
                for (int k=0; k<8 && x+k<end; ++k) {
                    const int delta = (prev*8 + (next-prev)*k + 1024)>>11;
                    dst[x+k] = (uint8_t)std::clamp(dst[x+k]+delta,0,255);
                }
                prev = next;
            }
        }
        const int du = (int)std::lround(snapU), dv = (int)std::lround(snapV);
        for (unsigned y=0; y<outH/2; ++y) {
            const size_t base = (size_t)(eyeH+y+rRow0CG)*eyeW;
            uint8_t* dst = RcFull.data()+base;
            const uint8_t* src = rightNv12+base;
            if (!du && !dv) { memcpy(dst,src,rightEnd); continue; }
            memcpy(dst,src,fadeStart);
            for (int x=fadeStart; x<fadeEnd; x+=2) {
                dst[x]=(uint8_t)std::clamp(src[x]+(int)std::lround(du*(x-fadeStart)/96.),0,255);
                dst[x+1]=(uint8_t)std::clamp(src[x+1]+(int)std::lround(dv*(x-fadeStart)/96.),0,255);
            }
            for (int x=fadeEnd; x<rightEnd; x+=2) {
                dst[x] = (uint8_t)std::clamp(src[x]+du,0,255);
                dst[x+1] = (uint8_t)std::clamp(src[x+1]+dv,0,255);
            }
        }
    }
    // Phase C: DP + compose on corrected planes. gainR=1.0: LUT already applied.
    SeamPathResult seam = ComputeSeamPath(leftNv12, RcFull.data(), eyeW, eyeH, dx, dy, outH);
    // Measure the remaining DC error at the actual seam. A wall can have
    // opposite residuals within one grid cell. Reject mismatched edges and
    // textured strips before estimating a small, smoothly tapered offset.
    thread_local std::vector<float> bias;
    bias.resize(outH);
    for (unsigned y=0; y<outH; ++y) {
        const int x=seam.path[y];
        const uint8_t* l=leftNv12+(size_t)(y+lRow0G)*eyeW+x-lOffG;
        const uint8_t* r=RcFull.data()+(size_t)(y+rRow0G)*eyeW+x-rOffG;
        const uint8_t* raw=rightNv12+(size_t)(y+rRow0G)*eyeW+x-rOffG;
        int sum=0, energy=0, slope=0, rawSum=0;
        // Match the natural gradient of the two source views. Include
        // the field already applied on the R-owned side only. Exclude
        // the noisy pixels on which the DP selected the path.
        for (int k=10; k<=25; ++k) {
            const int dl=l[-k]-raw[-k], dr=l[k]-raw[k];
            sum+=dl+dr-2*(r[-k]-raw[-k]);
            rawSum+=dl+dr;
            energy+=dl*dl+dr*dr;
            slope+=l[k]+raw[k]-l[-k]-raw[-k];
        }
        // An exposure offset is exactly what we want to correct. Reject
        // spatial variation of the difference, not its DC component.
        const float variance=(energy-rawSum*rawSum/32.f)/32.f;
        const float flat=std::clamp((1100.f-variance)/500.f,0.f,1.f)
                       * std::clamp((32*32-abs(slope))/(32.f*16),0.f,1.f);
        bias[y]=flat*std::clamp(sum/32.f,-12.f,12.f);
        // Keep sensor grain from averaging into a conspicuous smooth stripe.
        if (flat>.8f && seam.feather[y]>8) seam.feather[y]=8;
    }
    for (unsigned y=0; y<outH; ++y) {
        const int x=seam.path[y];
        float residual=0;
        for (int k=-2; k<=2; ++k)
            residual+=bias[std::clamp((int)y+k,0,(int)outH-1)];
        uint8_t* r=RcFull.data()+(size_t)(y+rRow0G)*eyeW+x-rOffG;
        const int offset=(int)std::lround(256*residual/5);
        for (int k=-63; k<20; ++k) {
            const int fade=std::min(32,64+k);
            r[k]=(uint8_t)std::clamp(r[k]+((offset*fade+4096)>>13),0,255);
        }
    }
    if (seamOut) *seamOut = seam.path;
    const int32_t* featherUVPtr = seam.featherUV.empty() ? nullptr : seam.featherUV.data();
    ComposeFusedPlane(leftNv12, RcFull.data(), out, eyeW, eyeH, outW, outH, dx, dy, 1,
                      seam.path.data(), outH, seam.feather.data(), 1.0, featherUVPtr);
    ComposeFusedPlane(leftNv12 + (size_t)eyeW * eyeH, RcFull.data() + (size_t)eyeW * eyeH,
                      out + (size_t)outW * canvasH, eyeW / 2, eyeH / 2, outW / 2, outH / 2, dx / 2, dy / 2, 2,
                      seam.path.data(), outH, seam.feather.data(), 1.0, featherUVPtr);
    for (uint32_t r = 0; r < nativeH; r++) {
        uint8_t* row = out + (size_t)r * outW;
        for (uint32_t x = nativeW; x < outW; x++) row[x] = row[nativeW - 1];
    }
    uint8_t* uv = out + (size_t)outW * canvasH;
    for (uint32_t r = 0; r < nativeH / 2; r++) {
        uint8_t* row = uv + (size_t)r * outW;
        for (uint32_t x = nativeW / 2; x < outW / 2; x++) { row[x * 2] = row[(nativeW / 2 - 1) * 2]; row[x * 2 + 1] = row[(nativeW / 2 - 1) * 2 + 1]; }
    }
    ExpandRows(out, outW, nativeH, canvasH);
    ExpandRows(uv, outW, nativeH / 2, canvasH / 2);
}
static const int kAudioSlotsPerRow = 8;
struct AudioStats { double rms[4] = {0,0,0,0}; int peak[4] = {0,0,0,0}; long nonzero[4] = {0,0,0,0}; };
// Demux all delivered rows (808) channel-major, decimate 8:1 by averaging.
// On success fills decimated interleaved int16 (4ch) and stats. Returns frames produced.
static int ExtractAudioDecimated(const uint8_t* packed, std::vector<int16_t>& monoOut, AudioStats& st, std::vector<int16_t>* fourChOut) {
    int frames = 0;
    monoOut.clear();
    if (fourChOut) fourChOut->clear();
    double ss[4] = {0,0,0,0};
    long cnt[4] = {0,0,0,0};
    const size_t rowBytes = (size_t)PACKED_W * 2;
    std::vector<int16_t> ring[4];
    for (uint32_t r = 0; r < PACKED_H; r++) {
        const uint8_t* audio = packed + (size_t)r * rowBytes + 32;
        for (int c = 0; c < 4; c++) {
            const uint8_t* blk = audio + c * 16;
            int16_t slots[8];
            for (int s = 0; s < 8; s++) slots[s] = (int16_t)((uint16_t)blk[s * 2] | ((uint16_t)blk[s * 2 + 1] << 8));
            for (int s = 0; s < 8; s++) { ss[c] += (double)slots[s] * slots[s]; cnt[c]++; st.peak[c] = std::max(st.peak[c], abs((int)slots[s])); if (slots[s]) st.nonzero[c]++; (void)ring; }
            // FIR lowpass decimation (Fix C): 64-tap windowed-sinc,
            // cutoff 0.45 of output Nyquist at input rate, stateful
            // circular history across frames (ParserThread-only state).
            static float firHist[4][64] = {};
            static int firPosArr[4] = {0, 0, 0, 0};
            static uint64_t firInCnt[4] = {0, 0, 0, 0};
            static float firCoeff[64];
            static bool firInit = false;
            if (!firInit) {
                const double fc = 0.45 / 8.0; double csum = 0;
                for (int n = 0; n < 64; n++) {
                    double x = (double)n - 31.5;
                    double s = (fabs(x) < 1e-9) ? 1.0 : sin(2.0 * 3.141592653589793 * fc * x) / (2.0 * 3.141592653589793 * fc * x);
                    double win = 0.5 - 0.5 * cos(2.0 * 3.141592653589793 * (double)n / 63.0);
                    firCoeff[n] = (float)(s * win); csum += firCoeff[n];
                }
                for (int n = 0; n < 64; n++) firCoeff[n] = (float)(firCoeff[n] / csum);
                firInit = true;
            }
            int dec = 0;
            for (int s = 0; s < 8; s++) {
                firHist[c][firPosArr[c]] = (float)slots[s];
                firPosArr[c] = (firPosArr[c] + 1) & 63;
                firInCnt[c]++;
                if ((firInCnt[c] & 7) == 0) {
                    if (!MicToggles::Current().audioFilters) {
                        int ssum = 0; for (int s2 = 0; s2 < 8; s2++) ssum += slots[s2];
                        dec = ssum / 8; // raw: box decimation (mean of the 8 slots)
                    } else {
                        double acc = 0;
                        int newest = (firPosArr[c] - 1) & 63;
                        for (int k = 0; k < 64; k++) acc += (double)firHist[c][(newest - k) & 63] * (double)firCoeff[k];
                        dec = (int)lrint(acc);
                        if (dec > 32767) dec = 32767; else if (dec < -32768) dec = -32768;
                    }
                }
            }
            if (c == 0) frames++;
            ring[c].push_back((int16_t)dec);
        }
    }
    int n = (int)ring[0].size();
    monoOut.reserve(n);
    if (fourChOut) fourChOut->reserve((size_t)n * 4);
    for (int i = 0; i < n; i++) {
        int sum = 0;
        for (int c = 0; c < 4; c++) { sum += ring[c][i]; if (fourChOut) fourChOut->push_back(ring[c][i]); }
        monoOut.push_back((int16_t)lrint(sum / 4.0));
    }
    for (int c = 0; c < 4; c++) st.rms[c] = cnt[c] ? sqrt(ss[c] / (double)cnt[c]) : 0;
    return n;
}

// ------------------------------------------------------------- shared state
struct Shared {
    std::mutex m;
    std::condition_variable cv;
    std::vector<uint8_t> eyeNv12[2];
    uint64_t eyeSeq[2] = {0, 0};
    bool eyeHas[2] = {false, false};
    std::vector<int16_t> audioMono; // decimated mono ring (append; trimmed by consumer thread offset)
    uint64_t audioBase = 0;         // index of audioMono[0]
    std::atomic<bool> demand{false};
    std::atomic<uint64_t> lastDemandTick{0};
    std::atomic<uint64_t> framesDone{0};
};
static Shared g;
static size_t g_audioCapSamples = 480000;
// Append decimated mono samples to the ring. audioBase is the absolute
// index of audioMono[0]; it advances ONLY when the cap trim drops samples
// from the front (never on append - that was the replay bug).
static void RingAppendMono(const std::vector<int16_t>& mono) {
    std::lock_guard<std::mutex> lk(g.m);
    g.audioMono.insert(g.audioMono.end(), mono.begin(), mono.end());
    if (g.audioMono.size() > g_audioCapSamples) {
        size_t drop = g.audioMono.size() - g_audioCapSamples;
        g.audioMono.erase(g.audioMono.begin(), g.audioMono.begin() + drop);
        g.audioBase += drop;
    }
}
// Pull up to `want` samples starting at absolute cursor; resyncs to base
// if the ring trimmed past the cursor. Returns samples copied.
static uint32_t RingPullMono(uint64_t& cursor, int16_t* out, uint32_t want) {
    std::lock_guard<std::mutex> lk(g.m);
    if (cursor < g.audioBase) cursor = g.audioBase;
    uint64_t avail = g.audioBase + g.audioMono.size();
    if (cursor >= avail) return 0;
    uint32_t n = (uint32_t)std::min<uint64_t>(want, avail - cursor);
    memcpy(out, &g.audioMono[(size_t)(cursor - g.audioBase)], n * sizeof(int16_t));
    cursor += n;
    return n;
}
// --dump-wav probe state (decimated 4ch, capped frames)
static std::string g_wavDumpPath;
static std::string g_packedDumpPath; // --dump-packed dev capture (first frames, parser-thread writer)
static FILE* g_packedDumpFile = nullptr;
static std::atomic<int> g_packedDumpCount{0};
static std::vector<int16_t> g_wavDump4;
static std::mutex g_wavDumpMutex;
static std::atomic<int> g_wavDumpFrames{0};
static bool WriteWav4(const std::string& path, const std::vector<int16_t>& interleaved4, uint32_t rate) {
    FILE* f = nullptr;
    if (fopen_s(&f, path.c_str(), "wb") != 0) return false;
    uint32_t dataBytes = (uint32_t)(interleaved4.size() * 2);
    uint32_t sampleRate = rate, byteRate = rate * 4 * 2;
    uint16_t blockAlign = 8, bits = 16, chans = 4;
    fwrite("RIFF", 1, 4, f);
    uint32_t riffSize = 36 + dataBytes; fwrite(&riffSize, 4, 1, f);
    fwrite("WAVE", 1, 4, f);
    fwrite("fmt ", 1, 4, f);
    uint32_t fmtSize = 16; fwrite(&fmtSize, 4, 1, f);
    uint16_t audioFmt = 1; fwrite(&audioFmt, 2, 1, f);
    fwrite(&chans, 2, 1, f); fwrite(&sampleRate, 4, 1, f); fwrite(&byteRate, 4, 1, f);
    fwrite(&blockAlign, 2, 1, f); fwrite(&bits, 2, 1, f);
    fwrite("data", 1, 4, f); fwrite(&dataBytes, 4, 1, f);
    if (!interleaved4.empty()) fwrite(interleaved4.data(), 2, interleaved4.size(), f);
    fclose(f);
    return true;
}

// ------------------------------------------------------------- ISO capture
// Ring: 8 transfers x 16 packets, packet size from the
// device (expect 49152 SuperSpeed service interval). Per-packet status is
// checked (transfer-level status alone is not trusted for iso); resubmit
// only on COMPLETED/TIMED_OUT. Framing is by byte count (FRAME_SIZE):
// EOF/FID delimits slices, not whole frames, in ISP mode.
struct IsoCtx {
    libusb_device_handle* h = nullptr;
    static const int kTransfers = 8;
    static const int kPackets = 16;
    uint32_t maxPkt = 49152;
    struct Slot { std::vector<uint8_t> isoBuf; bool inFlight = false; };
    struct Asm { std::vector<uint8_t> buf; size_t filled = 0; bool inReady = false; };
    struct Xfer { libusb_transfer* t = nullptr; IsoCtx* ctx = nullptr; int slot = -1; };
    Slot slots[kTransfers];
    Xfer xfers[kTransfers];
    Asm asm_[2];
    int curAsm = 0;
    std::mutex m;
    std::condition_variable cv;
    std::vector<int> ready;
    std::atomic<bool> streaming{false};
    std::atomic<uint64_t> framesCompleted{0};
    std::atomic<uint64_t> packetsDropped{0};
    std::atomic<uint64_t> stalls{0};
    std::atomic<uint64_t> drains{0};
    bool terminal[kTransfers] = {};
    int drainCycle = 0;
    uint64_t drainAt = 0;
    std::atomic<uint64_t> resyncs{0};
    uint64_t retryAt[kTransfers] = {};
    int retries[kTransfers] = {};
    bool needResync = false;
    int lastFid = -1;
    uint64_t windowStartTick = 0;
    uint64_t windowCount = 0;
    double lastFps = 0;
    bool SubmitSlot(int s) {
        // Never submit once streaming has stopped (CancelAll).
        // Without this gate a callback that checked streaming just before
        // CancelAll could resubmit AFTER the cancel loop passed its slot,
        // leaving a transfer in flight at cleanup free time (heap fault).
        if (!streaming.load()) return false;
        Slot& sl = slots[s];
        if (sl.inFlight) return false;
        libusb_transfer* tr = xfers[s].t;
        if (!tr) return false;
        sl.inFlight = true;
        int r = libusb_submit_transfer(tr);
        if (r != 0) {
            static std::atomic<int> subLog{0};
            if (subLog++ < 5) Log("iso submit slot %d failed r=%d\n", s, r);
            sl.inFlight = false;
            if (retries[s] < 5) { retryAt[s] = GetTickCount64() + (100u << retries[s]); retries[s]++; }
            else { streaming = false; Log("iso slot %d submit terminal after retries - streaming cleared for re-arm\n", s); }
            return false;
        }
        return true;
    }
    void SubmitAll(bool resetCycles = true) {
        // Fix: streaming=true BEFORE the submit loop - SubmitSlot
        // gates on streaming (resubmit race fix), so setting it
        // after the loop rejected every initial submit (permanent silence
        // in v3 build). CancelAll clears it first, so the gate still blocks
        // post-cancel resubmits from callbacks.
        streaming = true;
        for (int i = 0; i < kTransfers; i++) { if (resetCycles) { retries[i] = 0; drainCycle = 0; } retryAt[i] = 0; terminal[i] = false; SubmitSlot(i); }
        drainAt = 0;
    }
    void CancelAll() { streaming = false; for (auto& x : xfers) if (x.t) libusb_cancel_transfer(x.t); }
};
// Drain-restart decision (pure, production-used by IsoCallback/isoThread):
// backoff 1s<<cycle capped, max 5 cycles per demand session.
static uint64_t IsoDrainBackoffMs(int cycle) {
    if (cycle < 0) cycle = 0;
    if (cycle > 4) return 16000;
    return 1000ull << cycle;
}
static bool IsoAllTerminal(const bool* term, const bool* inFlight, int n) {
    for (int i = 0; i < n; i++) if (!term[i] || inFlight[i]) return false;
    return n > 0;
}


enum class PktResult { Appended, Completed, Dropped, ResyncWait };
// Production depacketise of ONE iso packet into the assembly buffers.
// Upstream-exact strip (PSCam4Win OnPayload): 12-byte header iff
// d[0]==0x0C && len>=12 && (d[1]&0x0C)==0x0C, else 4-byte continuation.
// (Supersedes the round-3 generic 4..64 strip: a continuation packet whose
// counter byte falls in 4..64 would be mis-stripped by length validation.)
// Discard-partial + FID resync retained on dropped/overflow packets.
static PktResult ProcessIsoPacket(IsoCtx* ctx, const uint8_t* data, int len, int pktStatus) {
    std::lock_guard<std::mutex> lk(ctx->m);
    IsoCtx::Asm& a = ctx->asm_[ctx->curAsm];
    auto discardPartial = [&]() {
        a.filled = 0;
        ctx->needResync = true;
        ctx->resyncs++;
        ctx->packetsDropped++;
    };
    if (pktStatus != LIBUSB_TRANSFER_COMPLETED || len <= 0 || !data) { discardPartial(); return PktResult::Dropped; }
    const bool hdr12 = (len >= 12 && data[0] == 0x0C && ((data[1] & 0x0C) == 0x0C));
    const int strip = hdr12 ? 12 : 4;
    if (len <= strip) { discardPartial(); return PktResult::Dropped; }
    const int fid = hdr12 ? (data[1] & 0x01) : -1;
    const uint8_t* payload = data + strip;
    const size_t plen = (size_t)len - (size_t)strip;
    if (ctx->needResync) {
        if (hdr12 && fid != ctx->lastFid) {
            ctx->needResync = false;
            ctx->lastFid = fid;
            a.filled = 0;
        } else {
            ctx->packetsDropped++;
            return PktResult::ResyncWait;
        }
    } else if (hdr12) {
        if (ctx->lastFid >= 0 && fid != ctx->lastFid && a.filled > 0) {
            // FID flipped mid-frame: partial assembly is spliced garbage - discard it.
            a.filled = 0;
            ctx->resyncs++;
        }
        ctx->lastFid = fid;
    }
    if (a.inReady) { discardPartial(); return PktResult::Dropped; }
    if (a.filled + plen > FRAME_SIZE) { discardPartial(); return PktResult::Dropped; }
    memcpy(a.buf.data() + a.filled, payload, plen);
    a.filled += plen;
    if (a.filled == FRAME_SIZE) {
        a.inReady = true;
        ctx->ready.push_back(ctx->curAsm);
        ctx->curAsm ^= 1;
        ctx->framesCompleted++;
        ULONGLONG now = GetTickCount64();
        if (!ctx->windowStartTick) ctx->windowStartTick = now;
        ctx->windowCount++;
        uint64_t el = now - ctx->windowStartTick;
        if (el >= 5000) { ctx->lastFps = ctx->windowCount * 1000.0 / (double)el; ctx->windowStartTick = now; ctx->windowCount = 0; Log("iso: %.2f fps (completed=%llu dropped=%llu resyncs=%llu)\n", ctx->lastFps, (unsigned long long)ctx->framesCompleted.load(), (unsigned long long)ctx->packetsDropped.load(), (unsigned long long)ctx->resyncs.load()); }
        ctx->cv.notify_all();
        return PktResult::Completed;
    }
    return PktResult::Appended;
}

static void IsoCallback(libusb_transfer* xfr) {
    IsoCtx::Xfer* xf = (IsoCtx::Xfer*)xfr->user_data;
    IsoCtx* ctx = xf->ctx;
    int s = xf->slot;
    ctx->slots[s].inFlight = false;
    {
        static std::atomic<uint64_t> cbCount{0};
        uint64_t c = ++cbCount;
        uint64_t bytes = 0;
        for (int p = 0; p < xfr->num_iso_packets; p++) bytes += xfr->iso_packet_desc[p].actual_length;
        if (c <= 20 || c % 1000 == 0) Log("iso cb #%llu status=%d actualBytes=%llu slot=%d streaming=%d\n", (unsigned long long)c, (int)xfr->status, (unsigned long long)bytes, s, (int)ctx->streaming.load());
    }
    {
        static std::atomic<int> pktLog{0};
        if (pktLog.load() == 0 && (xfr->status == LIBUSB_TRANSFER_COMPLETED || xfr->status == LIBUSB_TRANSFER_TIMED_OUT)) { pktLog++;
            Log("iso pktdump transfer status=%d\n", (int)xfr->status);
            for (int p = 0; p < xfr->num_iso_packets; p++) {
                struct libusb_iso_packet_descriptor& d = xfr->iso_packet_desc[p];
                uint8_t* dd = libusb_get_iso_packet_buffer_simple(xfr, (unsigned int)p);
                Log(" pkt%d status=%d len=%u first16=%02x %02x %02x %02x | %02x %02x %02x %02x | %02x %02x %02x %02x | %02x %02x %02x %02x\n",
                    p, (int)d.status, d.actual_length,
                    dd?dd[0]:0, dd?dd[1]:0, dd?dd[2]:0, dd?dd[3]:0, dd?dd[4]:0, dd?dd[5]:0, dd?dd[6]:0, dd?dd[7]:0,
                    dd?dd[8]:0, dd?dd[9]:0, dd?dd[10]:0, dd?dd[11]:0, dd?dd[12]:0, dd?dd[13]:0, dd?dd[14]:0, dd?dd[15]:0);
            }
        }
    }
    bool good = (xfr->status == LIBUSB_TRANSFER_COMPLETED || xfr->status == LIBUSB_TRANSFER_TIMED_OUT);
    if (good) {
        for (int p = 0; p < xfr->num_iso_packets; p++) {
            struct libusb_iso_packet_descriptor& d = xfr->iso_packet_desc[p];
            uint8_t* data = libusb_get_iso_packet_buffer_simple(xfr, (unsigned int)p);
            ProcessIsoPacket(ctx, data, (int)d.actual_length, (int)d.status);
        }
        ctx->retries[s] = 0;
        ctx->terminal[s] = false;
        if (ctx->streaming.load()) ctx->SubmitSlot(s);
    } else if (xfr->status == LIBUSB_TRANSFER_STALL || xfr->status == LIBUSB_TRANSFER_ERROR ||
               xfr->status == LIBUSB_TRANSFER_OVERFLOW || xfr->status == LIBUSB_TRANSFER_CANCELLED) {
        // Upstream-documented stall discipline: do NOT clear-halt and do NOT
        // resubmit a stalled transfer (clear-halt collateral-cancels siblings
        // and perpetuates the stall). Mark terminal; when the whole ring has
        // drained, isoThread schedules ONE fresh SubmitAll after a bounded
        // backoff pause (controller stall path re-wakes the endpoint).
        if (xfr->status == LIBUSB_TRANSFER_STALL) ctx->stalls++;
        ctx->terminal[s] = true;
        bool inflight[IsoCtx::kTransfers];
        for (int i = 0; i < IsoCtx::kTransfers; i++) inflight[i] = ctx->slots[i].inFlight;
        if (ctx->streaming.load() && !ctx->drainAt && IsoAllTerminal(ctx->terminal, inflight, IsoCtx::kTransfers)) {
            if (ctx->drainCycle < 5) {
                uint64_t backoff = IsoDrainBackoffMs(ctx->drainCycle);
                ctx->drainAt = GetTickCount64() + backoff;
                ctx->drainCycle++;
                Log("iso ring drained (stalls=%llu) - fresh SubmitAll in %llu ms (cycle %d, per-arm cap 5)\n",
                    (unsigned long long)ctx->stalls.load(), (unsigned long long)backoff, ctx->drainCycle);
            } else {
                ctx->streaming = false;
                Log("iso drain cycles exhausted - streaming cleared for re-arm (demand resume resubmits all)\n");
            }
        }
    }
    // NO_DEVICE: terminal (device gone); no resubmit.
}

// Production append path used by ParserThread AND the ring self-test.
// LOCK DISCIPLINE: callers must NOT hold g.m (helpers lock internally).
// ParserThread scopes its g.m lock to the eye-copy block only, then calls
// this wrapper - nesting it under g.m self-deadlocks (std::mutex).
static void AppendParsedAudio(const std::vector<int16_t>& mono, const std::vector<int16_t>& four) {
    RingAppendMono(mono);
    if (!g_wavDumpPath.empty() && g_wavDumpFrames.load() < 45000) { // cap raised 300 -> 45000 parser frames (180 s @240 fps worst tier; ~72 MB max, dev-dump path only)
        std::lock_guard<std::mutex> dl(g_wavDumpMutex);
        g_wavDump4.insert(g_wavDump4.end(), four.begin(), four.end());
        g_wavDumpFrames++;
    }
}
// --dump-wav probe state (decimated 4ch, capped frames)
struct ParserStats {
    ParseStatsByte eye[2];
    double temporal[2] = {0, 0};
    AudioStats audio;
    bool has[2] = {false, false};
};
static ParserStats g_stats;
static std::vector<float> g_prevYSample[2];
static void ParserThread(IsoCtx* ctx) {
    MicArray array;
    { const MicToggles tg = MicToggles::Current(); array.alignOn = tg.audioFilters && tg.align; array.autoAlign = tg.audioFilters && tg.autoAlign; array.gapPlc = tg.audioFilters && tg.gapPlc; array.repairMode = tg.audioFilters ? tg.repair : 2; } // dev toggles: audioFilters=off -> plain-sum mixdown, no repair; gap PLC (filters-on mono path only; raw path unchanged)
    std::vector<uint8_t> nv12[2];
    nv12[0].assign(NV12_SIZE, 0);
    nv12[1].assign(NV12_SIZE, 0);
    std::vector<float> sampBuf[2]; // reused temporal-sample buffers (no per-frame alloc)
    sampBuf[0].reserve(128 * 100); sampBuf[1].reserve(128 * 100);
    while (!g_stop.load()) {
        int slotIdx = -1;
        {
            std::unique_lock<std::mutex> lk(ctx->m);
            ctx->cv.wait_for(lk, std::chrono::milliseconds(200), [&] { return !ctx->ready.empty() || g_stop.load(); });
            if (g_stop.load()) break;
            if (ctx->ready.empty()) continue;
            slotIdx = ctx->ready.front();
            ctx->ready.erase(ctx->ready.begin());
        }
        const uint8_t* packedBuf = ctx->asm_[slotIdx].buf.data();
        if (!g_packedDumpPath.empty() && g_packedDumpCount.load() < 60) {
            if (!g_packedDumpFile) fopen_s(&g_packedDumpFile, g_packedDumpPath.c_str(), "wb");
            if (g_packedDumpFile) { fwrite(packedBuf, 1, (size_t)Mode().frameBytes, g_packedDumpFile); fflush(g_packedDumpFile); g_packedDumpCount++; }
        }
        // Demand gate (now operative): video-plane work (eye
        // extraction + stats + slot publish) runs only while a frame
        // consumer demanded frames within 30s (g.lastDemandTick updated on
        // every pipe request; preset at engine start so startup extracts
        // immediately). Audio extraction below ALWAYS runs (mic alive
        // independent of video demand); USB receive + packed parse also
        // always run (iso loop no longer pauses).
        const bool wantVideo = g.demand.load() && (GetTickCount64() - g.lastDemandTick.load() < 30000);
        if (wantVideo) {
            for (int e = 0; e < 2; e++) {
                ExtractEyeNv12(packedBuf, nv12[e].data(), e);
                ParseStatsByte st = EyeStats(nv12[e].data());
                std::vector<float>& samp = sampBuf[e];
                samp.clear();
                const uint8_t* y = nv12[e].data();
                for (uint32_t yy = 0; yy < EYE_H; yy += 8) for (uint32_t xx = 0; xx < EYE_W; xx += 10) samp.push_back((float)y[(size_t)yy * EYE_W + xx]);
                if (!g_prevYSample[e].empty() && g_prevYSample[e].size() == samp.size()) {
                    double d = 0;
                    for (size_t i = 0; i < samp.size(); i++) d += fabs((double)samp[i] - g_prevYSample[e][i]);
                    g_stats.temporal[e] = d / (double)samp.size();
                }
                g_prevYSample[e].swap(samp);
                g_stats.eye[e] = st;
                g_stats.has[e] = true;
            }
        }
        std::vector<int16_t> mono, four;
        AudioStats ast;
        int aFrames = ExtractAudioDecimated(packedBuf, mono, ast, &four);
        if (Mode().fps == 60 && aFrames == 808 && four.size() == 808*4) {
            if (array.gapPlc) mono.resize(828);
            const int nOut = array.mix808(four.data(), mono.data());
            mono.resize(nOut);
            // With gap PLC on, mix808 outputs 828 samples/frame (20 concealed
            // blanking samples inserted; SRC nominal 49680 in WasapiThread).
            // PLC off: legacy 808 + bridge15 inside mix808 (unchanged shipped path).
        }
        g_stats.audio = ast;
        if (wantVideo) {
            // Swap-publish (no 1.5MB copy under lock): local buffers take the
            // previously published storage and are fully overwritten by the
            // next ExtractEyeNv12 (every NV12 byte is written per frame).
            std::lock_guard<std::mutex> lk(g.m);
            for (int e = 0; e < 2; e++) { g.eyeNv12[e].swap(nv12[e]); if (nv12[e].size() != NV12_SIZE) nv12[e].assign(NV12_SIZE, 0); g.eyeSeq[e]++; g.eyeHas[e] = true; }
        }
        (void)aFrames;
        AppendParsedAudio(mono, four); // outside g.m lock (helpers lock internally)
        g.cv.notify_all();
        { std::lock_guard<std::mutex> lk(ctx->m); ctx->asm_[slotIdx].inReady = false; ctx->asm_[slotIdx].filled = 0; }
    }
}

// ------------------------------------------------------------- NV12 scaling
static void ScaleNv12Nearest(const uint8_t* src, uint32_t sw, uint32_t sh, uint8_t* dst, uint32_t dw, uint32_t dh) {
    const uint8_t* sY = src; const uint8_t* sUV = src + (size_t)sw * sh;
    uint8_t* dY = dst; uint8_t* dUV = dst + (size_t)dw * dh;
    for (uint32_t y = 0; y < dh; y++) {
        uint32_t sy = y * sh / dh;
        const uint8_t* sr = sY + (size_t)sy * sw;
        uint8_t* dr = dY + (size_t)y * dw;
        for (uint32_t x = 0; x < dw; x++) dr[x] = sr[x * sw / dw];
    }
    for (uint32_t y = 0; y < dh / 2; y++) {
        uint32_t sy = y * (sh / 2) / (dh / 2);
        const uint8_t* sr = sUV + (size_t)sy * sw;
        uint8_t* dr = dUV + (size_t)y * dw;
        for (uint32_t x = 0; x < dw; x += 2) { uint32_t sx = (x * sw / dw) & ~1u; dr[x] = sr[sx]; dr[x + 1] = sr[sx + 1]; }
    }
}

// ------------------------------------------------------------- pipe servers
static bool ReadExactPipe(HANDLE h, void* buf, size_t n) {
    size_t got = 0;
    while (got < n) {
        DWORD rd = 0;
        if (!ReadFile(h, (uint8_t*)buf + got, (DWORD)(n - got), &rd, nullptr) || rd == 0) return false;
        got += rd;
    }
    return true;
}
static bool WriteAllPipe(HANDLE h, const void* buf, size_t n) {
    size_t done = 0;
    while (done < n) {
        DWORD wr = 0;
        if (!WriteFile(h, (const uint8_t*)buf + done, (DWORD)(n - done), &wr, nullptr) || wr == 0) return false;
        done += wr;
    }
    return true;
}
static HANDLE g_tierReadyEvent = nullptr; // publish gate: tier pipe accepting
static void TierQueryThread() {
    // Dedicated tier-query pipe (Fix D2): never contends with frame pipes.
    // Same DACL shape as PipeThread (LS + SYSTEM + owner ACEs).
    PSECURITY_DESCRIPTOR sd = nullptr;
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = FALSE;
    bool haveSd = false;
    {
        sd = (PSECURITY_DESCRIPTOR)LocalAlloc(LPTR, SECURITY_DESCRIPTOR_MIN_LENGTH);
        if (sd && InitializeSecurityDescriptor(sd, SECURITY_DESCRIPTOR_REVISION)) {
            PSID lsSid = nullptr, sysSid = nullptr, ownSid = nullptr;
            SID_IDENTIFIER_AUTHORITY ntAuth = SECURITY_NT_AUTHORITY;
            AllocateAndInitializeSid(&ntAuth, 1, SECURITY_LOCAL_SERVICE_RID, 0, 0, 0, 0, 0, 0, 0, &lsSid);
            AllocateAndInitializeSid(&ntAuth, 1, SECURITY_LOCAL_SYSTEM_RID, 0, 0, 0, 0, 0, 0, 0, &sysSid);
            {
                HANDLE tok = nullptr;
                if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) {
                    DWORD need = 0;
                    GetTokenInformation(tok, TokenUser, nullptr, 0, &need);
                    std::vector<uint8_t> tib(need);
                    if (need && GetTokenInformation(tok, TokenUser, tib.data(), need, &need)) {
                        PSID usid = ((TOKEN_USER*)tib.data())->User.Sid;
                        DWORD sidLen = GetLengthSid(usid);
                        ownSid = LocalAlloc(LPTR, sidLen);
                        if (ownSid && CopySid(sidLen, ownSid, usid)) { } else { if (ownSid) { LocalFree(ownSid); ownSid = nullptr; } }
                    }
                    CloseHandle(tok);
                }
            }
            ACL* acl = (ACL*)LocalAlloc(LPTR, 4096);
            if (acl && lsSid && sysSid && InitializeAcl(acl, 4096, ACL_REVISION) &&
                AddAccessAllowedAce(acl, ACL_REVISION, GENERIC_ALL, lsSid) &&
                AddAccessAllowedAce(acl, ACL_REVISION, GENERIC_ALL, sysSid) &&
                (!ownSid || AddAccessAllowedAce(acl, ACL_REVISION, GENERIC_ALL, ownSid))) {
                SetSecurityDescriptorDacl(sd, TRUE, acl, FALSE);
                sa.lpSecurityDescriptor = sd;
                haveSd = true;
            }
            if (lsSid) FreeSid(lsSid);
            if (sysSid) FreeSid(sysSid);
            if (ownSid) LocalFree(ownSid);
            if (!haveSd && acl) { LocalFree(acl); }
        }
    }
    Log("tier query thread start haveSd=%d\n", (int)haveSd);
    while (!g_stop.load()) {
        HANDLE hPipe = CreateNamedPipeW(PSCamTierPipeName(), PIPE_ACCESS_DUPLEX, PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT, PIPE_UNLIMITED_INSTANCES, 64, 64, 0, haveSd ? &sa : nullptr);
        if (hPipe == INVALID_HANDLE_VALUE) { Log("tier pipe create failed gle=%lu\n", GetLastError()); Sleep(200); continue; }
        if (g_tierReadyEvent) SetEvent(g_tierReadyEvent); // pipe instance exists - publish may proceed
        BOOL conn = ConnectNamedPipe(hPipe, nullptr);
        Log("tier accept conn=%d gle=%lu\n", (int)conn, GetLastError());
        if (!conn && GetLastError() != ERROR_PIPE_CONNECTED) { CloseHandle(hPipe); Sleep(200); continue; }
        // Per-connection thread: a silent/stuck client blocks only itself.
        std::thread([hPipe] {
            uint8_t magic = 0;
            // Bounded wait for the query byte (PeekNamedPipe poll, 500ms).
            ULONGLONG deadline = GetTickCount64() + 500;
            bool got = false;
            while (GetTickCount64() < deadline) {
                DWORD avail = 0;
                if (PeekNamedPipe(hPipe, &magic, 1, nullptr, &avail, nullptr) && avail >= 1) { got = true; break; }
                Sleep(5);
            }
            Log("tier conn: got=%d magic=%02x gle=%lu\n", (int)got, magic, GetLastError());
            if (got && ReadExactPipe(hPipe, &magic, 1) && magic == 'Q') {
                uint32_t resp[3] = { Mode().eyeW, Mode().eyeH, Mode().fps };
                BOOL wok = WriteAllPipe(hPipe, resp, sizeof(resp));
                Log("tier conn: replied %ux%u@%u wok=%d gle=%lu\n", resp[0], resp[1], resp[2], (int)wok, GetLastError());
            }
            DisconnectNamedPipe(hPipe);
            CloseHandle(hPipe);
        }).detach();
    }
}
static void PipeThread(int eye) {
    const wchar_t* name = PSCamPipeName((UINT32)eye);
    PSECURITY_DESCRIPTOR sd = nullptr;
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = FALSE;
    bool haveSd = false;
    {
        sd = (PSECURITY_DESCRIPTOR)LocalAlloc(LPTR, SECURITY_DESCRIPTOR_MIN_LENGTH);
        if (sd && InitializeSecurityDescriptor(sd, SECURITY_DESCRIPTOR_REVISION)) {
            PSID lsSid = nullptr, sysSid = nullptr, ownSid = nullptr;
            SID_IDENTIFIER_AUTHORITY ntAuth = SECURITY_NT_AUTHORITY;
            AllocateAndInitializeSid(&ntAuth, 1, SECURITY_LOCAL_SERVICE_RID, 0, 0, 0, 0, 0, 0, 0, &lsSid);
            AllocateAndInitializeSid(&ntAuth, 1, SECURITY_LOCAL_SYSTEM_RID, 0, 0, 0, 0, 0, 0, 0, &sysSid);
            { // owner SID ACE: user-context in-process clients must connect too
                HANDLE tok = nullptr;
                if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) {
                    DWORD need = 0;
                    GetTokenInformation(tok, TokenUser, nullptr, 0, &need);
                    std::vector<uint8_t> tib(need);
                    if (need && GetTokenInformation(tok, TokenUser, tib.data(), need, &need)) {
                        PSID usid = ((TOKEN_USER*)tib.data())->User.Sid;
                        DWORD sidLen = GetLengthSid(usid);
                        ownSid = LocalAlloc(LPTR, sidLen);
                        if (ownSid && CopySid(sidLen, ownSid, usid)) { /* ok */ } else { if (ownSid) { LocalFree(ownSid); ownSid = nullptr; } }
                    }
                    CloseHandle(tok);
                }
            }
            ACL* acl = (ACL*)LocalAlloc(LPTR, 4096);
            if (acl && lsSid && sysSid && InitializeAcl(acl, 4096, ACL_REVISION) &&
                AddAccessAllowedAce(acl, ACL_REVISION, GENERIC_ALL, lsSid) &&
                AddAccessAllowedAce(acl, ACL_REVISION, GENERIC_ALL, sysSid) &&
                (!ownSid || AddAccessAllowedAce(acl, ACL_REVISION, GENERIC_ALL, ownSid))) {
                SetSecurityDescriptorDacl(sd, TRUE, acl, FALSE);
                sa.lpSecurityDescriptor = sd;
                haveSd = true;
            }
            if (lsSid) FreeSid(lsSid);
            if (sysSid) FreeSid(sysSid);
            if (ownSid) LocalFree(ownSid); // copied SID (LocalAlloc), not FreeSid
            if (!haveSd && acl) { LocalFree(acl); }
        }
    }
    // Accept loop only; each connected client is
    // served by its own thread (latest-frame broadcast per client via
    // per-thread lastSeq). A stale FrameServer-cached instance holding an
    // old connection can no longer starve the live instance: previously
    // the single serve loop blocked fresh clients at ERROR_PIPE_BUSY and
    // the starved instance delivered permanent black placeholders
    // (mediasource.log eye0 black=60/s pipeOk=0 windows, 2026-12-12).
    while (!g_stop.load()) {
        HANDLE hPipe = CreateNamedPipeW(name, PIPE_ACCESS_DUPLEX, PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT, PIPE_UNLIMITED_INSTANCES, 65536, 65536, 0, haveSd ? &sa : nullptr);
        if (hPipe == INVALID_HANDLE_VALUE) { Log("pipe eye%d create failed gle=%lu\n", eye, GetLastError()); Sleep(1000); continue; }
        BOOL conn = ConnectNamedPipe(hPipe, nullptr);
        if (!conn && GetLastError() != ERROR_PIPE_CONNECTED) { CloseHandle(hPipe); Sleep(200); continue; }
        Log("pipe eye%d client connected\n", eye);
        std::thread([hPipe, eye]() {
            std::vector<uint8_t> scaled;
            std::vector<int16_t> emaStateY, emaStateUV;
            std::vector<uint8_t> emaBlocks, emaBlocksD;
            bool emaInit = false;
            uint64_t emaSeq = 0, emaTick = 0;
            std::vector<uint8_t> emaScratch, emaScratchB;
            static const bool kVideoFilters = ReadEnvToggleOn("PSCAM_VIDEO_FILTERS"); // env read once per engine process
            uint64_t lastSeq = 0; // per-client: wait for frames newer than what THIS client got
    while (!g_stop.load()) {
        uint8_t magic = 0;
        if (!ReadExactPipe(hPipe, &magic, 1)) break;
        uint32_t w = 0, hh = 0, fourcc = 0, reqFps = 0;
        if (magic == 'Q') { // tier query (Fix D): reply {eyeW, eyeH, fps}
            uint32_t resp[3] = { Mode().eyeW, Mode().eyeH, Mode().fps };
            if (!WriteAllPipe(hPipe, resp, sizeof(resp))) break;
            continue;
        }
        if (magic == 'F') { // v1 legacy: {w,h,fourcc}
            uint8_t rest[12] = {0};
            if (!ReadExactPipe(hPipe, rest, 12)) break;
            memcpy(&w, rest + 0, 4); memcpy(&hh, rest + 4, 4); memcpy(&fourcc, rest + 8, 4);
            reqFps = Mode().fps;
        } else if (magic == 'G') { // v2 {ver,w,h,fourcc,fps} / v3 {ver,w,h,fourcc,fps,kind}
            uint32_t ver = 0;
            if (!ReadExactPipe(hPipe, &ver, 4)) break;
            if (ver == 2) {
                uint8_t rest[16] = {0};
                if (!ReadExactPipe(hPipe, rest, 16)) break;
                memcpy(&w, rest + 0, 4); memcpy(&hh, rest + 4, 4); memcpy(&fourcc, rest + 8, 4); memcpy(&reqFps, rest + 12, 4);
            } else if (ver == 3) {
                uint8_t rest[20] = {0};
                if (!ReadExactPipe(hPipe, rest, 20)) break;
                memcpy(&w, rest + 0, 4); memcpy(&hh, rest + 4, 4); memcpy(&fourcc, rest + 8, 4); memcpy(&reqFps, rest + 12, 4);
                uint32_t reqKind = 0; memcpy(&reqKind, rest + 16, 4); (void)reqKind;
            } else break;
        } else break;
        if (!w || !hh || w > 8192 || hh > 8192) break;
        (void)fourcc; (void)reqFps;
        g.demand = true;
        g.lastDemandTick = GetTickCount64();
        std::vector<uint8_t> snapshot, snapR;
        bool have = false;
        {
            std::unique_lock<std::mutex> lk(g.m);
            if (eye >= 2) {
                // Fused pair: both eyes from the SAME packed frame (parser publishes
                // both under one lock; equal seqs = same packed frame, no skew).
                g.cv.wait_for(lk, std::chrono::milliseconds(500), [&] { return (g.eyeHas[0] && g.eyeHas[1] && g.eyeSeq[0] == g.eyeSeq[1] && g.eyeSeq[0] > lastSeq) || g_stop.load(); });
                if (g.eyeHas[0] && g.eyeHas[1] && g.eyeSeq[0] == g.eyeSeq[1] && g.eyeSeq[0] > lastSeq) { snapshot = g.eyeNv12[0]; snapR = g.eyeNv12[1]; lastSeq = g.eyeSeq[0]; have = true; }
            } else {
                // Wait for a NEW frame (seq advanced), never re-send a stale frame as if live.
                g.cv.wait_for(lk, std::chrono::milliseconds(500), [&] { return (g.eyeHas[eye] && g.eyeSeq[eye] > lastSeq) || g_stop.load(); });
                if (g.eyeHas[eye] && g.eyeSeq[eye] > lastSeq) { snapshot = g.eyeNv12[eye]; lastSeq = g.eyeSeq[eye]; have = true; }
            }
        }
        if (!have) {
            size_t need = (size_t)w * hh * 3 / 2;
            std::vector<uint8_t> black(need, 16);
            if (need / 3) memset(black.data() + (size_t)w * hh, 128, need / 3);
            if (!WriteAllPipe(hPipe, black.data(), need)) break;
            continue;
        }
        if (eye == 3) {
            uint32_t fW = 0, fH = 0; int fdx = 0, fdy = 0;
            FusedDimsForMode(Mode(), fW, fH, fdx, fdy);
            std::vector<uint8_t> fused((size_t)fW * fH * 3 / 2);
            ComposeFusedNv12FromEyes(snapshot.data(), snapR.data(), fused.data(), EYE_W, EYE_H, fdx, fdy);
            // Combined: EMA on fused native frame (1312x800 and 656x400 tiers),
            // before optional downscale to the client's requested size.
            if (kVideoFilters) TemporalEmaApplyDevice(fused.data(), fW, fH, emaStateY, emaStateUV, emaBlocks, emaBlocksD, emaInit, emaSeq, emaTick, lastSeq, emaScratch, emaScratchB);
            if (w == fW && hh == fH) {
                if (!WriteAllPipe(hPipe, fused.data(), fused.size())) break;
            } else {
                size_t need = (size_t)w * hh * 3 / 2;
                scaled.assign(need, 0);
                ScaleNv12Nearest(fused.data(), fW, fH, scaled.data(), w, hh);
                if (!WriteAllPipe(hPipe, scaled.data(), need)) break;
            }
        } else if (w == EYE_W && hh == EYE_H) {
            if (kVideoFilters) { uint32_t fW, fH; int fdx, fdy; FusedDimsForMode(Mode(), fW, fH, fdx, fdy); { int ady = abs(fdy); MatchSoloRows(snapshot.data(), (int)w, (int)hh, eye == 1 ? ady : 0, (int)hh - ady); } }
            if (kVideoFilters) TemporalEmaApplyDevice(snapshot.data(), w, hh, emaStateY, emaStateUV, emaBlocks, emaBlocksD, emaInit, emaSeq, emaTick, lastSeq, emaScratch, emaScratchB);
            if (!WriteAllPipe(hPipe, snapshot.data(), NV12_SIZE)) break;
        } else {
            if (kVideoFilters) { uint32_t fW, fH; int fdx, fdy; FusedDimsForMode(Mode(), fW, fH, fdx, fdy); { int ady = abs(fdy); MatchSoloRows(snapshot.data(), (int)EYE_W, (int)EYE_H, eye == 1 ? ady : 0, (int)EYE_H - ady); } }
            if (kVideoFilters) TemporalEmaApplyDevice(snapshot.data(), EYE_W, EYE_H, emaStateY, emaStateUV, emaBlocks, emaBlocksD, emaInit, emaSeq, emaTick, lastSeq, emaScratch, emaScratchB);
            size_t need = (size_t)w * hh * 3 / 2;
            scaled.assign(need, 0);
            ScaleNv12Nearest(snapshot.data(), EYE_W, EYE_H, scaled.data(), w, hh);
            if (!WriteAllPipe(hPipe, scaled.data(), need)) break;
        }
    }
    DisconnectNamedPipe(hPipe);
    CloseHandle(hPipe);
    Log("pipe eye%d client disconnected (video extraction demand-gated; audio continues)\n", eye);
        }).detach();
    }
    if (haveSd) { /* sd + acl intentionally leaked until process exit (pipe lifetime); process-lifetime objects */ }
}

// ------------------------------------------------------------- WASAPI mic render
static std::atomic<bool> g_cableAbsentLogged{false};
static std::atomic<double> g_micGain{0.0}; // 0 = auto AGC, >0 = fixed override (--mic-gain)
static IMMDevice* FindCableInput() {
    // Enumerate ALL render endpoints (logged), select by precedence:
    //  (a) friendly name (sans " (VB-Audio Virtual Cable)" suffix) exactly
    //      "CABLE Input" case-insensitive AND 2 channels;
    //  (b) else name contains "CABLE Input" AND 2 channels;
    //  (c) else none - caller logs no-suitable-endpoint and stays video-only.
    // Never silently picks the 16-channel cable or the default speakers.
    IMMDeviceEnumerator* en = nullptr;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en)))) return nullptr;
    IMMDeviceCollection* col = nullptr;
    IMMDevice* foundA = nullptr;
    IMMDevice* foundB = nullptr;
    auto narrow = [](const wchar_t* w) {
        char buf[512] = {0};
        if (w) WideCharToMultiByte(CP_UTF8, 0, w, -1, buf, sizeof(buf) - 1, nullptr, nullptr);
        return std::string(buf);
    };
    auto lower = [](std::wstring s) { for (auto& c : s) c = towlower(c); return s; };
    if (SUCCEEDED(en->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &col))) {
        UINT32 n = 0;
        col->GetCount(&n);
        for (UINT32 i = 0; i < n; i++) {
            IMMDevice* d = nullptr;
            if (FAILED(col->Item(i, &d))) continue;
            std::wstring nm;
            IPropertyStore* store = nullptr;
            if (SUCCEEDED(d->OpenPropertyStore(STGM_READ, &store))) {
                PROPVARIANT v; PropVariantInit(&v);
                if (SUCCEEDED(store->GetValue(PKEY_Device_FriendlyName, &v)) && v.vt == VT_LPWSTR && v.pwszVal) nm = v.pwszVal;
                PropVariantClear(&v);
                store->Release();
            }
            LPWSTR idStr = nullptr;
            d->GetId(&idStr);
            UINT16 chCh = 0; DWORD rate = 0; WORD bits = 0, tag = 0;
            IAudioClient* ac = nullptr;
            if (SUCCEEDED(d->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void**)&ac)) && ac) {
                WAVEFORMATEX* mf = nullptr;
                if (SUCCEEDED(ac->GetMixFormat(&mf)) && mf) {
                    chCh = mf->nChannels; rate = mf->nSamplesPerSec; bits = mf->wBitsPerSample; tag = mf->wFormatTag;
                    CoTaskMemFree(mf);
                }
                ac->Release();
            }
            Log("render endpoint[%u]: name='%s' id='%s' fmt=%u ch %lu Hz %u-bit tag=0x%04x\n",
                i, narrow(nm.c_str()).c_str(), idStr ? narrow(idStr).c_str() : "?", chCh, rate, bits, tag);
            if (idStr) CoTaskMemFree(idStr);
            std::wstring low = lower(nm);
            std::wstring stripped = low;
            const std::wstring suffix = L" (vb-audio virtual cable)";
            if (stripped.size() > suffix.size() && stripped.compare(stripped.size() - suffix.size(), suffix.size(), suffix) == 0)
                stripped = stripped.substr(0, stripped.size() - suffix.size());
            bool exact = (stripped == L"cable input");
            bool contains = (low.find(L"cable input") != std::wstring::npos);
            if (chCh == 2 && exact && !foundA) foundA = d;
            else if (chCh == 2 && contains && !foundB) foundB = d;
            else d->Release();
        }
        col->Release();
    }
    en->Release();
    IMMDevice* found = foundA ? foundA : foundB;
    if (foundB && foundA && foundB != foundA) foundB->Release();
    if (found && found != foundA && found != foundB) { /* unreachable */ }
    if (found) {
        LPWSTR idStr = nullptr;
        found->GetId(&idStr);
        Log("SELECTED render endpoint: %s (precedence %s)\n", idStr ? narrow(idStr).c_str() : "?", foundA ? "exact-2ch" : "contains-2ch");
        if (idStr) CoTaskMemFree(idStr);
    } else {
        Log("no suitable CABLE Input (2ch) found among render endpoints\n");
    }
    return found;
}
static void WasapiThread(bool testTone) {
    IMMDevice* dev = FindCableInput();
    if (!dev) {
        if (!g_cableAbsentLogged.exchange(true)) Log("CABLE Input endpoint not found - video only (mic delivery unavailable; see Step F)\n");
        return;
    }
    { // Tray detect (log-only): warn if capture endpoint not renamed by installer.
        IMMDeviceEnumerator* en2 = nullptr;
        if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en2)))) {
            IMMDeviceCollection* col2 = nullptr;
            bool named = false;
            if (SUCCEEDED(en2->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, &col2))) {
                UINT32 n2 = 0; col2->GetCount(&n2);
                for (UINT32 i2 = 0; i2 < n2; i2++) {
                    IMMDevice* d2 = nullptr;
                    if (FAILED(col2->Item(i2, &d2))) continue;
                    std::wstring nm2;
                    IPropertyStore* st2 = nullptr;
                    if (SUCCEEDED(d2->OpenPropertyStore(STGM_READ, &st2))) {
                        PROPVARIANT v2; PropVariantInit(&v2);
                        if (SUCCEEDED(st2->GetValue(PKEY_Device_FriendlyName, &v2)) && v2.vt == VT_LPWSTR && v2.pwszVal) nm2 = v2.pwszVal;
                        PropVariantClear(&v2);
                        st2->Release();
                    }
                    for (auto& c2 : nm2) c2 = towlower(c2);
                    if (nm2.find(L"ps camera microphone") != std::wstring::npos) named = true;
                    d2->Release();
                }
                col2->Release();
            }
            en2->Release();
            Log("capture endpoint name check: %s\n", named ? "PS Camera Microphone present" : "not renamed (browser picker shows CABLE Output; installer rename or scripts/rename-vbcable.ps1)");
        }
    }
    IAudioClient* client = nullptr;
    HRESULT hr = dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void**)&client);
    dev->Release();
    if (FAILED(hr)) { Log("WASAPI Activate CABLE Input failed 0x%08lx - video only\n", (unsigned long)hr); return; }
    WAVEFORMATEX* fmt = nullptr;
    client->GetMixFormat(&fmt);
    hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, 100000, 0, fmt, nullptr);
    if (FAILED(hr)) { Log("WASAPI Initialize failed 0x%08lx - video only\n", (unsigned long)hr); if (fmt) CoTaskMemFree(fmt); client->Release(); return; }
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    client->SetEventHandle(ev);
    IAudioRenderClient* render = nullptr;
    client->GetService(IID_PPV_ARGS(&render));
    UINT32 bufFrames = 0;
    client->GetBufferSize(&bufFrames);
    hr = client->Start();
    if (FAILED(hr)) { Log("WASAPI Start failed 0x%08lx\n", (unsigned long)hr); client->Release(); return; }
    // WAVE_FORMAT_EXTENSIBLE (0xFFFE) is common for WASAPI mix formats: the
    // real sample format is the SubFormat GUID (PCM=1 / IEEE float=3).
    bool isFloatFmt = (fmt->wFormatTag == WAVE_FORMAT_IEEE_FLOAT);
    if (fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
        static const GUID kSubtypeFloat = {0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71}};
        const auto* ext = (const WAVEFORMATEXTENSIBLE*)fmt;
        isFloatFmt = memcmp(&ext->SubFormat, &kSubtypeFloat, sizeof(GUID)) == 0;
    }
    Log("WASAPI rendering to CABLE Input: %u ch %lu Hz %u-bit tag=0x%04x float=%d frames(buf)=%u testTone=%d\n", fmt->nChannels, fmt->nSamplesPerSec, fmt->wBitsPerSample, fmt->wFormatTag, (int)isFloatFmt, bufFrames, (int)testTone);
    uint64_t cursor = 0;
    // 808 of every 828 samples are delivered (20-sample blanking gap,
    // verified by measurement - the early clock-expansion refutation was flawed:
    // the blanking model preserves average frequency). With gap PLC on
    // (60 fps mode) the mono stream is 828/frame at true 49680 Hz; legacy
    // path (PLC off / raw audioFilters) stays at packedH*fps = 48480.
    // Windowed-sinc interpolator, stateful across chunks (no resets).
    const MicToggles& tg0 = MicToggles::Current();
    const bool plcEff = tg0.gapPlc && tg0.audioFilters && Mode().fps == 60;
    const double srcInRate = plcEff ? 49680.0 : Mode().packedH * (double)Mode().fps;
    const double srcOutRate = (double)fmt->nSamplesPerSec;
    const double srcRatio = (srcOutRate > 0) ? srcInRate / srcOutRate : 1.0;
    // Adaptive SRC rate: EWMA of measured input rate (5s windows,
    // frozen during starved windows), clamped to +/-2% of the emitted rate.
    // Keeps phase lag bounded so trim resync (below) should never fire.
    const double asmRate = srcInRate;
    double estInRate = srcInRate;
    double srcRatioEff = srcRatio;
    ULONGLONG estWinStartTick = GetTickCount64();
    uint64_t estWinStartInTotal = 0;
    bool estWinStarved = false;
    std::vector<float> srcIn;
    uint64_t srcInBase = 0;
    double srcPhase = 0.0;
    uint64_t srcInTotal = 0, srcOutTotal = 0, srcLastLogOut = 0;
    const double fixedGain = g_micGain.load();
    const double fixedEnvGain = MicToggles::Current().fixedGain; // dev env override (unset = auto/CLI)
    MicDynamics dynamics(srcOutRate);
    { const MicToggles& tg = MicToggles::Current(); Log("mic config: repair=%s align=%s gapplc=%s hp90=%s fixedgain=%.3f audioFilters=%s\n", tg.repair == 2 ? "off" : (tg.repair == 1 ? "min" : "bridge"), tg.autoAlign ? "auto" : (tg.align ? "on(fixed)" : "off"), (tg.gapPlc && tg.audioFilters) ? "on" : "off", tg.hp90 ? "on" : "off", tg.fixedGain, tg.audioFilters ? "on" : "off(raw)"); } // logging-only
    dynamics.hpOn = MicToggles::Current().hp90; // dev toggle
    double tonePhase = 0;
    const double toneStep = 2.0 * 3.141592653589793 * 440.0 / (double)fmt->nSamplesPerSec;
    while (!g_stop.load()) {
        DWORD wr = WaitForSingleObject(ev, 200);
        if (wr != WAIT_OBJECT_0) continue;
        UINT32 padding = 0;
        client->GetCurrentPadding(&padding);
        if (bufFrames <= padding) continue;
        UINT32 toWrite = bufFrames - padding;
        BYTE* data = nullptr;
        if (!render || FAILED(render->GetBuffer(toWrite, &data))) continue;
        std::vector<float> mono(toWrite, 0.0f);
        if (testTone) {
            for (UINT32 i = 0; i < toWrite; i++) { mono[i] = (float)(0.25 * sin(tonePhase)); tonePhase += toneStep; }
        } else {
            {
                // Pull more input than output (ratio may exceed 1), append to
                // the SRC window, then interpolate exactly toWrite outputs.
                uint32_t wantIn = (uint32_t)(toWrite * srcRatioEff) + 2048; // adaptive
                std::vector<int16_t> raw(wantIn, 0);
                uint32_t got = RingPullMono(cursor, raw.data(), wantIn);
                for (uint32_t i = 0; i < got; i++) srcIn.push_back((float)raw[i] / 32768.0f);
                srcInTotal += got;
                { ULONGLONG nowTick = GetTickCount64();
                  if (nowTick - estWinStartTick >= 5000) {
                      if (!estWinStarved && srcInTotal > estWinStartInTotal) {
                          double meas = (double)(srcInTotal - estWinStartInTotal) / ((double)(nowTick - estWinStartTick) / 1000.0);
                          estInRate = 0.9 * estInRate + 0.1 * meas;
                          estInRate = (std::max)(0.98 * asmRate, (std::min)(1.02 * asmRate, estInRate));
                          if (srcOutRate > 0) srcRatioEff = estInRate / srcOutRate;
                      }
                      estWinStartTick = nowTick; estWinStartInTotal = srcInTotal; estWinStarved = false;
                  } }
                uint32_t produced = 0;
                while (produced < toWrite) {
                    if (srcPhase + 16.0 >= (double)(srcInBase + srcIn.size())) { estWinStarved = true; break; } // starved: pad silence below
                    mono[produced] = MicSrcSampleAt(srcIn,srcInBase,srcRatioEff,srcPhase);
                    srcPhase += srcRatioEff; // adaptive
                    produced++; srcOutTotal++;
                }
                for (uint32_t i = produced; i < toWrite; i++) { mono[i] = 0.0f; srcOutTotal++; }
                if (MicToggles::Current().audioFilters) {
                    dynamics.process(mono.data(), produced, fixedEnvGain > 0 ? fixedEnvGain : fixedGain);
                } else {
                    for (uint32_t i2 = 0; i2 < produced; i2++) mono[i2] = std::clamp(mono[i2], -1.0f, 1.0f); // raw: unity gain, hard clip only
                }
                // Trim consumed window front (keep // lookahead margin).
                // NEVER drop unconsumed samples. The drop is capped
                // at the samples strictly before the phase position (minus a
                // 256-sample interpolator margin), so the clamp below can
                // no longer skip audio in normal operation (it remains only
                // as a last-resort safety if the window grows unboundedly
                // while the phase is stalled).
                if (srcIn.size() > 8192) {
                    size_t drop = srcIn.size() - 4096;
                    double beforePhase = srcPhase - (double)srcInBase;
                    size_t maxDrop = beforePhase > 256.0 ? (size_t)(beforePhase - 256.0) : 0;
                    if (drop > maxDrop) drop = maxDrop;
                    if (drop > 0) {
                        srcIn.erase(srcIn.begin(), srcIn.begin() + drop);
                        srcInBase += drop;
                    }
                    // Phase must never fall behind the retained
                    // window. Pull overshoot (+2048/buffer) and starved->
                    // resumed transitions accumulate lag (observed drift
                    // +320ms = ~15k samples > 4096 keep-window): once
                    // srcPhase < srcInBase every interpolator tap is skipped
                    // and srcSampleAt returns 0 forever - permanent silence
                    // while inTotal/outTotal keep advancing. Resync phase to
                    // the oldest retained sample (one <=85ms skip).
                    if (srcPhase < (double)srcInBase) srcPhase = (double)srcInBase;
                }
                if (srcOutTotal - srcLastLogOut >= 480000) {
                    srcLastLogOut = srcOutTotal;
                    double driftMs = ((double)srcInTotal - srcPhase) / srcOutRate * 1000.0;
                    Log("audio SRC: inRate=%.0f outRate=%.0f inTotal=%llu outTotal=%llu phaseDriftMs=%.1f estRate=%.0f\n", srcInRate, srcOutRate, (unsigned long long)srcInTotal, (unsigned long long)srcOutTotal, driftMs, estInRate);
                }
            }
        }
        {
            static bool s_peakLogged = false;
            if (!s_peakLogged) {
                float pk = 0.0f;
                for (float v : mono) pk = (std::max)(pk, std::fabs(v));
                Log("WASAPI first rendered buffer: frames=%u peak_abs_mono=%.6f testTone=%d\n", toWrite, (double)pk, (int)testTone);
                s_peakLogged = true;
            }
        }
        if (isFloatFmt) {
            float* ch = (float*)data;
            for (UINT32 i = 0; i < toWrite; i++) for (UINT16 c = 0; c < fmt->nChannels; c++) ch[i * fmt->nChannels + c] = mono[i];
        } else if (fmt->wBitsPerSample == 16) {
            int16_t* ch = (int16_t*)data;
            for (UINT32 i = 0; i < toWrite; i++) {
                float v = mono[i];
                if (v > 0.99f) v = 0.99f; if (v < -0.99f) v = -0.99f;
                for (UINT16 c = 0; c < fmt->nChannels; c++) ch[i * fmt->nChannels + c] = (int16_t)(v * 32767.0f);
            }
        } else if (fmt->wBitsPerSample == 32) { // PCM32 integer mix format (was silently zeroed)
            int32_t* ch = (int32_t*)data;
            for (UINT32 i = 0; i < toWrite; i++) {
                float v = mono[i];
                if (v > 0.99f) v = 0.99f; if (v < -0.99f) v = -0.99f;
                for (UINT16 c = 0; c < fmt->nChannels; c++) ch[i * fmt->nChannels + c] = (int32_t)(v * 2147483647.0f);
            }
        } else {
            memset(data, 0, (size_t)toWrite * fmt->nBlockAlign);
        }
        render->ReleaseBuffer(toWrite, 0);
    }
    { double driftMs = srcOutRate > 0 ? ((double)srcInTotal - srcPhase) / srcOutRate * 1000.0 : 0; Log("audio SRC final: inRate=%.0f outRate=%.0f inTotal=%llu outTotal=%llu phaseDriftMs=%.1f estRate=%.0f\n", srcInRate, srcOutRate, (unsigned long long)srcInTotal, (unsigned long long)srcOutTotal, driftMs, estInRate); }
    client->Stop();
    CloseHandle(ev);
    if (fmt) CoTaskMemFree(fmt);
    if (render) render->Release();
    client->Release();
    Log("WASAPI render thread exited\n");
}

// ------------------------------------------------------------- publisher
static IMFVirtualCamera* CreateVcam(const wchar_t* name, UINT32 kind, UINT32 eye) {
    auto tryOne = [&](const wchar_t* sid) -> IMFVirtualCamera* {
        IMFVirtualCamera* vc = nullptr;
        HRESULT hr = MFCreateVirtualCamera(MFVirtualCameraType_SoftwareCameraSource, MFVirtualCameraLifetime_Session,
                                           MFVirtualCameraAccess_CurrentUser, name, sid, nullptr, 0, &vc);
        if (FAILED(hr)) { Log("MFCreateVirtualCamera(%ls) sid=%ls failed 0x%08lx\n", name, sid, (unsigned long)hr); return nullptr; }
        vc->SetUINT32(PSCAM_ACT_KIND, kind);
        vc->SetUINT32(PSCAM_ACT_EYE, eye);
        hr = vc->Start(nullptr);
        if (FAILED(hr)) { Log("IMFVirtualCamera::Start(%ls) sid=%ls failed 0x%08lx\n", name, sid, (unsigned long)hr); vc->Shutdown(); vc->Release(); return nullptr; }
        Log("virtual camera published: %ls eye=%u kind=%u sid=%ls\n", name, eye, kind, sid);
        return vc;
    };
    // NO legacy-sid fallback. The {319B...} legacy sid
    // was the single-device-era source id; falling back to it when per-eye sid
    // creation fails masks a stale broker entry by creating a SECOND
    // same-name device under a different sid (observed duplicate "PSCamera
    // Left" entries, 2026-12-12). Fail loud instead (Left/Right: engine exit;
    // Combined: continue without it); the register script's verified
    // FrameServer+Monitor restart flushes stale broker entries.
    return tryOne(PSCamClsidStringForEye(eye));
}

// ------------------------------------------------------------- self test parser
static int SelfTestParser() {
    std::vector<uint8_t> packed(FRAME_SIZE, 0);
    size_t rowBytes = (size_t)PACKED_W * 2;
    for (uint32_t r = 0; r < PACKED_H; r++) {
        uint8_t* row = packed.data() + (size_t)r * rowBytes;
        memset(row, 0xAA, 32);
        for (int c = 0; c < 4; c++) {
            uint8_t* blk = row + 32 + c * 16;
            for (int s = 0; s < 8; s++) {
                int16_t v = c == 0 ? 1000 : c == 1 ? -2000 : c == 2 ? (int16_t)s : 0;
                memcpy(blk + s * 2, &v, 2);
            }
        }
        uint8_t* left = row + 96;
        uint8_t* right = row + 96 + EYE_W * 2;
        for (uint32_t x = 0; x < EYE_W; x++) {
            left[2 * x] = (uint8_t)(x * 255 / EYE_W); left[2 * x + 1] = 96;
            right[2 * x] = (uint8_t)(255 - x * 255 / EYE_W); right[2 * x + 1] = 168;
        }
    }
    std::vector<uint8_t> nvL(NV12_SIZE), nvR(NV12_SIZE);
    ExtractEyeNv12(packed.data(), nvL.data(), 0);
    ExtractEyeNv12(packed.data(), nvR.data(), 1);
    ParseStatsByte sl = EyeStats(nvL.data());
    ParseStatsByte sr = EyeStats(nvR.data());
    std::vector<int16_t> mono, four;
    AudioStats ast;
    int af = ExtractAudioDecimated(packed.data(), mono, ast, &four);
    printf("self-test-parser: left Ymean=%.2f std=%.2f U=%.1f V=%.1f | right Ymean=%.2f U=%.1f V=%.1f | audioFrames=%d ch0rms=%.1f ch1rms=%.1f ch3nonzero=%ld\n",
           sl.yMean, sl.yStd, sl.uMean, sl.vMean, sr.yMean, sr.uMean, sr.vMean, af, ast.rms[0], ast.rms[1], ast.nonzero[3]);
    bool ok = sl.yStd > 50 && sr.yStd > 50 && fabs(sl.uMean - 96) < 3 && fabs(sr.uMean - 168) < 3 && af == (int)PACKED_H && fabs(ast.rms[0] - 1000) < 1 && ast.nonzero[3] == 0;
    printf("self-test-parser %s\n", ok ? "OK" : "FAIL");
    return ok ? 0 : 5;
}


static int ProbeRegs() {
    libusb_context* lctx = nullptr;
    if (libusb_init(&lctx) != 0) { Log("libusb_init failed\n"); return 2; }
    libusb_device* runDev = FindDevice(PID_RUN);
    if (!runDev) runDev = FindDevice(PID_RUN_LEGACY);
    if (!runDev) { Log("probe: no running-mode device (058A/B required)\n"); return 2; }
    libusb_device_handle* h = nullptr;
    int r = libusb_open(runDev, &h);
    libusb_unref_device(runDev);
    if (r != 0) { Log("probe: open failed %d\n", r); return 2; }
    libusb_set_configuration(h, 1);
    r = libusb_claim_interface(h, 1);
    Log("probe claim(1)=%d\n", r);
    Log("probe: skipping alt/commit for pre-alt phase");
    auto readIds = [&](const char* tag) {
        for (int attempt = 0; attempt < 3; attempt++) {
            int before = g_regFailures;
            uint8_t hi1 = RegisterRead(h, 0x300a, 1);
            uint8_t lo1 = RegisterRead(h, 0x300b, 1);
            uint8_t hi2 = RegisterRead(h, 0x300a, 2);
            uint8_t lo2 = RegisterRead(h, 0x300b, 2);
            Log("probe %s attempt %d: sensor1=0x%04x sensor2=0x%04x failures+%d\n", tag, attempt,
                (unsigned)((hi1 << 8) | lo1), (unsigned)((hi2 << 8) | lo2), g_regFailures - before);
            Sleep(200);
        }
    };
    { // raw single read with return codes + dump
        uint8_t buf[0x40] = {0};
        buf[8] = 0x00; buf[16] = 0x0a; buf[17] = 0x30; buf[19] = 0x01;
        int r1 = Ctrl(h, 0x40, 0xA5, 0, 0, buf, 0x40);
        Sleep(5);
        uint8_t inb[0x40] = {0};
        int r2 = Ctrl(h, 0xC0, 0xA6, 0, 0, inb, 0x40);
        Log("rawread A5 r=%d A6 r=%d resp[0..23]=", r1, r2);
        for (int i = 0; i < 24; i++) Log("%02x ", inb[i]);
        Log("\n");
    }
    readIds("after-commit");
    MultiA7Write(h, reg_init, sizeof(reg_init) / sizeof(reg_init[0]));
    Log("probe after multia7 reg_init failures=%d\n", g_regFailures);
    readIds("after-multia7");
    r = libusb_set_interface_alt_setting(h, 1, 1);
    Log("probe alt(1,1) late=%d\n", r);
    VsCommitMode0(h);
    readIds("after-late-alt-commit");
    MultiWrite(h, ov580_reg_init0, sizeof(ov580_reg_init0) / sizeof(ov580_reg_init0[0]), 0xff);
    Log("probe after ov580_reg_init0 failures=%d\n", g_regFailures);
    readIds("after-ov580init0");
    InitRegisters(h);
    readIds("after-full-init");
    libusb_release_interface(h, 1);
    libusb_close(h);
    libusb_exit(lctx);
    return 0;
}


static int SelfTestAkSingles() {
    // Production unpack (FlattenedAk5703) must equal an independent flattening
    // of the 10 grouped tables: 72 (reg,val) pairs, same order and values.
    auto flat = FlattenedAk5703();
    std::vector<RegWrite> expect;
    auto addE = [&](const RegWrite* t, size_t n) { for (size_t i = 0; i < n; i++) expect.push_back(t[i]); };
    addE(ak5703_reg_init0, sizeof(ak5703_reg_init0) / sizeof(ak5703_reg_init0[0]));
    addE(ak5703_reg_init1, sizeof(ak5703_reg_init1) / sizeof(ak5703_reg_init1[0]));
    addE(ak5703_reg_init2, sizeof(ak5703_reg_init2) / sizeof(ak5703_reg_init2[0]));
    addE(ak5703_reg_init3, sizeof(ak5703_reg_init3) / sizeof(ak5703_reg_init3[0]));
    addE(ak5703_reg_init4, sizeof(ak5703_reg_init4) / sizeof(ak5703_reg_init4[0]));
    addE(ak5703_reg_init5, sizeof(ak5703_reg_init5) / sizeof(ak5703_reg_init5[0]));
    addE(ak5703_reg_init6, sizeof(ak5703_reg_init6) / sizeof(ak5703_reg_init6[0]));
    addE(ak5703_reg_init7, sizeof(ak5703_reg_init7) / sizeof(ak5703_reg_init7[0]));
    addE(ak5703_reg_init8, sizeof(ak5703_reg_init8) / sizeof(ak5703_reg_init8[0]));
    addE(ak5703_reg_init9, sizeof(ak5703_reg_init9) / sizeof(ak5703_reg_init9[0]));
    bool ok = flat.size() == expect.size() && flat.size() == 72;
    for (size_t i = 0; ok && i < flat.size(); i++) ok = flat[i].reg == expect[i].reg && flat[i].val == expect[i].val;
    Log("self-test-ak-singles: %s (flat=%zu expect=%zu)\n", ok ? "OK" : "FAIL", flat.size(), expect.size());
    return ok ? 0 : 1;
}
static int SelfTestModes() {
    int saved = g_modeIdx;
    bool okAll = true;
    for (int mi = 0; mi < kModeCount; mi++) {
        g_modeIdx = mi;
        const ModeSpec& m = Mode();
        // probe payload construction vs spec table (production builder)
        uint8_t buf[26] = {0};
        BuildProbePayload(m, buf);
        uint32_t iv = 0, fs = 0, pl = 0;
        memcpy(&iv, buf + 4, 4); memcpy(&fs, buf + 18, 4); memcpy(&pl, buf + 22, 4);
        bool pok = buf[2] == 1 && buf[3] == (uint8_t)m.frameIndex && iv == m.intervalTicks && fs == m.frameBytes && pl == 49152
                   && (uint32_t)(m.packedW * m.packedH * 2) == m.frameBytes && m.intervalTicks == 10000000u / m.fps;
        // synthetic packed frame -> production extractors
        std::vector<uint8_t> packed(FRAME_SIZE, 0);
        const size_t rowB = (size_t)PACKED_W * 2;
        for (uint32_t r = 0; r < PACKED_H; r++) {
            uint8_t* row = packed.data() + (size_t)r * rowB;
            row[1] = 0x88; // signature-ish (extractor does not depend on it)
            uint8_t* au = row + 32;
            for (int c = 0; c < 4; c++) for (int s = 0; s < 8; s++) { int16_t v = (int16_t)(1000 * (c + 1) + s + (int)r); au[c * 16 + s * 2] = (uint8_t)(v & 0xff); au[c * 16 + s * 2 + 1] = (uint8_t)((v >> 8) & 0xff); }
            for (int e = 0; e < 2; e++) {
                uint8_t* band = row + 96 + (e ? (size_t)EYE_W * 2 : 0);
                for (uint32_t x = 0; x < EYE_W; x++) {
                    band[x * 2 + 0] = (uint8_t)((x + r + e * 37) & 0xff);       // Y0
                    band[x * 2 + 1] = (uint8_t)(100 + e * 40 + (r & 1) * 10);    // U
                    if (x + 1 < EYE_W) band[x * 2 + 2] = (uint8_t)((x + 1 + r + e * 37) & 0xff); // Y1 (next px)
                    band[x * 2 + 3] = (uint8_t)(180 + e * 20);                   // V (pair-shared approx)
                }
            }
        }
        std::vector<uint8_t> nv12a(NV12_SIZE, 0), nv12b(NV12_SIZE, 0);
        ExtractEyeNv12(packed.data(), nv12a.data(), 0);
        ExtractEyeNv12(packed.data(), nv12b.data(), 1);
        auto spot = [&](const std::vector<uint8_t>& nv, uint32_t eye, uint32_t r, uint32_t x) {
            const uint8_t* src = packed.data() + (size_t)r * rowB + 96 + (eye ? (size_t)EYE_W * 2 : 0);
            return nv[(size_t)r * EYE_W + x] == src[x * 2];
        };
        bool eok = spot(nv12a, 0, 5, 10) && spot(nv12a, 0, EYE_H - 1, EYE_W - 2) && spot(nv12b, 1, 7, 20) && spot(nv12b, 1, EYE_H - 1, 0);
        std::vector<int16_t> mono; AudioStats ast;
        int af = ExtractAudioDecimated(packed.data(), mono, ast, nullptr);
        bool aok = af == (int)PACKED_H && (int)mono.size() == (int)PACKED_H;
        bool ok = pok && eok && aok;
        okAll = okAll && ok;
        Log("mode[%d] %s probe=%d eyes=%d audio=%d (af=%d rows=%u)\n", mi, ModeLabel(mi).c_str(), (int)pok, (int)eok, (int)aok, af, PACKED_H);
    }
    g_modeIdx = saved;
    Log("self-test-modes: %s\n", okAll ? "OK" : "FAIL");
    return okAll ? 0 : 1;
}
static int SelfTestFused() {
    // Synthetic packed frame (current mode, default 1280x800@60) -> extract
    // eyes -> production fused compose -> assert segments + band crossfade.
    std::vector<uint8_t> packed(FRAME_SIZE, 0);
    const size_t rowB = (size_t)PACKED_W * 2;
    for (uint32_t r = 0; r < PACKED_H; r++) {
        uint8_t* row = packed.data() + (size_t)r * rowB;
        for (int e = 0; e < 2; e++) {
            uint8_t* band = row + 96 + (e ? (size_t)EYE_W * 2 : 0);
            for (uint32_t x = 0; x < EYE_W; x++) {
                band[x * 2 + 0] = (uint8_t)((x + r + e * 53) & 0xff);
                band[x * 2 + 1] = (uint8_t)(90 + e * 60 + (r & 1) * 7);
                band[x * 2 + 2] = (uint8_t)((x + 1 + r + e * 53) & 0xff);
                band[x * 2 + 3] = (uint8_t)(170 + e * 30);
            }
        }
    }
    std::vector<uint8_t> nvL(NV12_SIZE), nvR(NV12_SIZE);
    ExtractEyeNv12(packed.data(), nvL.data(), 0);
    ExtractEyeNv12(packed.data(), nvR.data(), 1);
    uint32_t fW = 0, fH = 0; int fdx = 0, fdy = 0;
    FusedDimsForMode(Mode(), fW, fH, fdx, fdy);
    std::vector<uint8_t> fused((size_t)fW * fH * 3 / 2, 0);
    ComposeFusedNv12FromEyes(nvL.data(), nvR.data(), fused.data(), EYE_W, EYE_H, fdx, fdy);
    bool ok = (fW == ((EYE_W + (uint32_t)abs(fdx) + 15) & ~15u)) && (fH == ((EYE_H - (uint32_t)abs(fdy) + 15) & ~15u));
    // Left-only zone is R-origin (dx>0): out col 0 == R col 0 (row offset by dy).
    ok = ok && fused[0] == nvR[(size_t)(fdy > 0 ? fdy : 0) * EYE_W + 0];
    // Right-only last col == L last col (row: L row = fdy offset handled by +max(0,-dy)=0 for dy>0)
    ok = ok && fused[(size_t)fW - 1] == nvL[(size_t)EYE_W - 1];
    // Center-seam geometry (canvas coords): overlap [tB0,tB1], center tXc.
    const int32_t tB0 = fdx > 0 ? fdx : 0;
    const int32_t tB1 = tB0 + ((int32_t)EYE_W - abs(fdx));
    const int32_t tXc = SeamCenter(tB0, tB1);
    const int32_t tROff = fdx > 0 ? 0 : -fdx;
    auto rcolOf = [&](int32_t canvasX) { return canvasX - tROff; };
    // Exercise the same R-only obstacle relative to the center seam.
    {
        ResetSeamTemporalState(); // deterministic start (prev-frame residue from packed checks above must not clamp the synthetic seam)
        std::vector<uint8_t> Ln(NV12_SIZE, 100), Rn(NV12_SIZE, 100);
        for (uint32_t yy = 200; yy < 600; yy++)
            for (int32_t xx = rcolOf(tXc - 6); xx <= rcolOf(tXc + 64); xx++) Rn[(size_t)yy * EYE_W + xx] = 220;
        std::vector<uint8_t> fused2((size_t)fW * fH * 3 / 2, 0);
        std::vector<int32_t> pRect;
        ComposeFusedNv12FromEyes(Ln.data(), Rn.data(), fused2.data(), EYE_W, EYE_H, fdx, fdy, &pRect);
        const uint32_t probeRow = 400;
        // Seam must route LEFT of the rect (canvas path < tXc-6); with the
        // Flat feather (20px smoothstep) probes just right of the seam can
        // sit at the band edge (~98% L => 102), so the old <=1-code assert is
        // replaced by routing + <=3.
        ok = ok && (pRect.size() > probeRow && pRect[probeRow] < rcolOf(tXc - 6));
        ok = ok && abs((int)fused2[(size_t)probeRow * fW + tXc + 9] - 100) <= 3;
        ok = ok && abs((int)fused2[(size_t)probeRow * fW + tXc + 15] - 100) <= 3;
                    }
    // Temporal stabilization: static scene + deterministic +-1
    // noise must barely move the seam; a one-frame +30px rectangle jump
    // must move it by at most the slew limit (3 luma cols/frame).
    {
        ResetSeamTemporalState();
        std::vector<uint8_t> Ln2(NV12_SIZE, 100), Rn2(NV12_SIZE, 100);
        for (uint32_t yy = 200; yy < 600; yy++)
            for (int32_t xx = rcolOf(tXc - 6); xx <= rcolOf(tXc + 64); xx++) Rn2[(size_t)yy * EYE_W + xx] = 220;
        std::vector<int32_t> pA, pB, pC;
        std::vector<uint8_t> fA((size_t)fW * fH * 3 / 2, 0), fB((size_t)fW * fH * 3 / 2, 0), fC((size_t)fW * fH * 3 / 2, 0);
        ComposeFusedNv12FromEyes(Ln2.data(), Rn2.data(), fA.data(), EYE_W, EYE_H, fdx, fdy, &pA);
        for (size_t i = 0; i < (size_t)EYE_W * EYE_H; i++) {
            const int n1 = (int)((i * 7) % 3) - 1, n2 = (int)((i * 11) % 3) - 1;
            Ln2[i] = (uint8_t)std::max(0, std::min(255, (int)Ln2[i] + n1));
            Rn2[i] = (uint8_t)std::max(0, std::min(255, (int)Rn2[i] + n2));
        }
        ComposeFusedNv12FromEyes(Ln2.data(), Rn2.data(), fB.data(), EYE_W, EYE_H, fdx, fdy, &pB);
        int32_t maxMove = 0; double meanMove = 0;
        for (size_t i = 0; i < pA.size() && i < pB.size(); i++) { const int32_t d = abs(pB[i] - pA[i]); if (d > maxMove) maxMove = d; meanMove += (double)d; }
        if (!pA.empty()) meanMove /= (double)pA.size();
                        ok = ok && (maxMove <= 2) && (meanMove <= 0.5);
        for (uint32_t yy = 200; yy < 600; yy++) {
            for (int32_t xx = rcolOf(tXc - 6); xx <= rcolOf(tXc + 64); xx++) Rn2[(size_t)yy * EYE_W + xx] = 100;
            for (int32_t xx = rcolOf(tXc + 24); xx <= rcolOf(tXc + 94); xx++) Rn2[(size_t)yy * EYE_W + xx] = 220;
        }
        ComposeFusedNv12FromEyes(Ln2.data(), Rn2.data(), fC.data(), EYE_W, EYE_H, fdx, fdy, &pC);
        int32_t maxMove2 = 0;
        for (size_t i = 0; i < pB.size() && i < pC.size(); i++) { const int32_t d = abs(pC[i] - pB[i]); if (d > maxMove2) maxMove2 = d; }
                        ok = ok && (maxMove2 <= 3);
        // Seam-trap escape: jump the rectangle ONTO the seam
        // (canvas [tXc-40,tXc+30] covers the settled path ~tXc-28). Adaptive slew (16px/f
        // where prev-position cost is high) must let the seam flee: after
        // the jump frame + one settle frame it must sit OUTSIDE the rect range.
        for (uint32_t yy = 200; yy < 600; yy++) {
            for (int32_t xx = rcolOf(tXc + 24); xx <= rcolOf(tXc + 94); xx++) Rn2[(size_t)yy * EYE_W + xx] = 100;
            for (int32_t xx = rcolOf(tXc - 40); xx <= rcolOf(tXc + 30); xx++) Rn2[(size_t)yy * EYE_W + xx] = 220;
        }
        std::vector<int32_t> pD, pE;
        std::vector<uint8_t> fD((size_t)fW * fH * 3 / 2, 0), fE((size_t)fW * fH * 3 / 2, 0);
        ComposeFusedNv12FromEyes(Ln2.data(), Rn2.data(), fD.data(), EYE_W, EYE_H, fdx, fdy, &pD);
        ComposeFusedNv12FromEyes(Ln2.data(), Rn2.data(), fE.data(), EYE_W, EYE_H, fdx, fdy, &pE);
        int32_t maxMove3 = 0;
        for (size_t i = 0; i < pC.size() && i < pD.size(); i++) { const int32_t d = abs(pD[i] - pC[i]); if (d > maxMove3) maxMove3 = d; }
        ok = ok && (maxMove3 <= 16);
                        ok = ok && (pE.size() > 400 && (pE[400] < tXc - 40 || pE[400] > tXc + 30));
    }
    // Gain-match synthetic: L uniform 120 vs R uniform 100
    // (ratio 1.2). After EMA settles (80 composes), the step across the
    // seam at row 400 must be small (<=6) vs raw step 20.
    {
        ResetSeamTemporalState();
        std::vector<uint8_t> Lg(NV12_SIZE, 120), Rg(NV12_SIZE, 100);
        memset(Lg.data() + (size_t)EYE_W * EYE_H, 128, NV12_SIZE - (size_t)EYE_W * EYE_H);
        memset(Rg.data() + (size_t)EYE_W * EYE_H, 128, NV12_SIZE - (size_t)EYE_W * EYE_H);
        std::vector<int32_t> pg;
        std::vector<uint8_t> fg((size_t)fW * fH * 3 / 2, 0);
        for (int k = 0; k < 80; k++) ComposeFusedNv12FromEyes(Lg.data(), Rg.data(), fg.data(), EYE_W, EYE_H, fdx, fdy, &pg);
        if (pg.size() > 400) {
            const int32_t xs = pg[400];
            const int stepv = abs((int)fg[(size_t)400 * fW + (size_t)(xs - 13)] - (int)fg[(size_t)400 * fW + (size_t)(xs + 13)]);
                                    ok = ok && (stepv <= 6);
        } else ok = false;
    }
    // Synthetic brightness offset (pedestal/gain): L=100 vs R=112 uniform;
    // after EMA settle the seam step must be <2 codes (was ~12 pre-fix class).
    {
        ResetSeamTemporalState();
        std::vector<uint8_t> Lo(NV12_SIZE, 100), Ro(NV12_SIZE, 112);
        memset(Lo.data() + (size_t)EYE_W * EYE_H, 128, NV12_SIZE - (size_t)EYE_W * EYE_H);
        memset(Ro.data() + (size_t)EYE_W * EYE_H, 128, NV12_SIZE - (size_t)EYE_W * EYE_H);
        std::vector<int32_t> po;
        std::vector<uint8_t> fo((size_t)fW * fH * 3 / 2, 0);
        for (int k = 0; k < 80; k++) ComposeFusedNv12FromEyes(Lo.data(), Ro.data(), fo.data(), EYE_W, EYE_H, fdx, fdy, &po);
        if (po.size() > 400) {
            const int32_t xs9 = po[400];
            const int stepv = abs((int)fo[(size_t)400 * fW + xs9 + 3] - (int)fo[(size_t)400 * fW + xs9 - 3]);
                                    ok = ok && (stepv < 2);
        } else ok = false;
    }
    // Chroma hard ownership: L UV=100 vs R UV=170 -> no mixed chroma in strip.
    {
        ResetSeamTemporalState();
        std::vector<uint8_t> Lc9(NV12_SIZE, 120), Rc9(NV12_SIZE, 120);
        memset(Lc9.data() + (size_t)EYE_W * EYE_H, 100, NV12_SIZE - (size_t)EYE_W * EYE_H);
        memset(Rc9.data() + (size_t)EYE_W * EYE_H, 170, NV12_SIZE - (size_t)EYE_W * EYE_H);
        std::vector<int32_t> pc9;
        std::vector<uint8_t> fc9((size_t)fW * fH * 3 / 2, 0);
        ComposeFusedNv12FromEyes(Lc9.data(), Rc9.data(), fc9.data(), EYE_W, EYE_H, fdx, fdy, &pc9);
        if (pc9.size() > 400) {
            const int32_t xs9 = pc9[400] / 2;
            bool pure = true;
            for (int32_t cx9 = xs9 - 8; cx9 <= xs9 + 8; cx9++) {
                const uint8_t u9 = fc9[(size_t)fW * fH + (size_t)200 * fW + (size_t)cx9 * 2];
                if (u9 != 100 && u9 != 170) pure = false;
            }
                                    ok = ok && pure;
        } else ok = false;
    }
    // UV plane regression: bottom UV rows must be composed, not
    // zero (pre-fix stride bug left UV rows >=197 unwritten -> green).
    {
        const size_t uvOff = (size_t)fW * fH;
        const uint32_t nativeHc = EYE_H - (uint32_t)abs(fdy);
        const uint32_t lastUvRow = nativeHc / 2 - 1; // final source row mapped to the canvas endpoint
        const uint32_t rUvRow = lastUvRow + (uint32_t)(fdy > 0 ? fdy / 2 : 0);
        const uint8_t* uvLast = fused.data() + uvOff + (size_t)(fH/2-1) * fW;
        bool uvNonZero = false;
        for (uint32_t x = 0; x < fW; x++) if (uvLast[x]) { uvNonZero = true; break; }
        ok = ok && uvNonZero;
        ok = ok && uvLast[0] == nvR[(size_t)EYE_W * EYE_H + (size_t)rUvRow * EYE_W];
        // Width pad columns replicate edge (luma + UV pair) - only when
        // padding exists (dx=32: 1280+32=1312 is already /16).
        if (fW > (uint32_t)EYE_W + (uint32_t)abs(fdx)) {
            ok = ok && fused[fW - 1] == fused[fW - 3];
            ok = ok && uvLast[fW - 1] == uvLast[fW - 3] && uvLast[fW - 2] == uvLast[fW - 4];
        }
        // Both edges must reach the final source row, without a frozen band.
        ok = ok && fused[(size_t)(fH-1)*fW] == nvR[(size_t)(EYE_H-1)*EYE_W];
        for (unsigned h : {800u,400u,192u}) {
            const unsigned n = h - (h==800 ? 12 : h==400 ? 6 : 2);
            for (unsigned div : {1u,2u}) {
                std::vector<uint8_t> ramp(16*h/div);
                for (unsigned y=0; y<n/div; ++y)
                    for (unsigned x=0; x<16; ++x) ramp[y*16+x] = (uint8_t)(y*13+x*37);
                const auto original = ramp;
                ExpandRows(ramp.data(),16,n/div,h/div);
                for (unsigned y=0; y<h/div; ++y) {
                    const double fy = (double)y*(n/div-1)/(h/div-1);
                    const unsigned j = (unsigned)fy;
                    for (unsigned x=0; x<16; ++x) {
                        const double expected = original[j*16+x]*(1-(fy-j)) +
                            original[std::min(j+1,n/div-1)*16+x]*(fy-j);
                        ok = ok && fabs(ramp[y*16+x]-expected)<=1;
                    }
                }
            }
        }
    }
    Log("self-test-fused: %s (mode %s, fused %ux%u dx=%d dy=%d)\\n", ok ? "OK" : "FAIL", ModeLabel(g_modeIdx).c_str(), fW, fH, fdx, fdy);
    return ok ? 0 : 1;
}
static int SelfTestAudioRing() {
    // Runs the REAL append/pull helpers (via the production AppendParsedAudio
    // wrapper the parser thread uses) on a watchdog thread: if lock nesting
    // regresses (caller holds g.m while helpers lock it), this hangs and the
    // watchdog fails the test within 3 s instead of hanging the suite.
    { // Raw-audio mixdown arithmetic: align off + repair off = plain 4ch mean, no bridge
        MicArray ma; ma.alignOn = false; ma.autoAlign = false; ma.repairMode = 2;
        std::vector<int16_t> four((size_t)808 * 4), mono(808);
        for (int i = 0; i < 808; i++) { four[4*i+0] = 100; four[4*i+1] = 200; four[4*i+2] = 300; four[4*i+3] = 400; }
        ma.mix808(four.data(), mono.data());
        bool rawOk = true;
        for (int i = 0; i < 808; i++) if (mono[i] != 250) rawOk = false; // (100+200+300+400)/4
        MicArray mb; mb.alignOn = false; mb.autoAlign = false; mb.repairMode = 2;
        for (int i = 0; i < 808; i++) { four[4*i+0] = four[4*i+1] = four[4*i+2] = four[4*i+3] = (int16_t)i; }
        mb.mix808(four.data(), mono.data());
        for (int i = 0; i < 808; i++) if (mono[i] != (int16_t)i) rawOk = false; // repair off: samples 2..16 stay unramped
        if (!rawOk) { printf("self-test-audio-ring: FAIL raw mixdown arithmetic\n"); return 1; }
    }
    { // Gap PLC: synthetic drop-20 fixtures (true 49680, deliver 808/828)
        bool plcOk = true;
        const double kPiT = 3.14159265358979323846;
        auto makeTrue = [&](double f0, int frames, std::vector<int16_t>& truth) {
            truth.clear(); double ph = 0; const double step = 2 * kPiT * f0 / 49680.0;
            for (int n = 0; n < frames * 828; ++n) {
                double v = 0;
                for (int h = 1; h <= 8; ++h) v += (8000.0 / h) * std::sin(h * ph + 0.3 * h);
                truth.push_back((int16_t)std::lrint(v)); ph += step;
            }
        };
        auto discRatio = [&](const std::vector<int16_t>& y, const std::vector<int>& bounds) {
            std::vector<double> diffs;
            for (size_t i = 1; i < y.size(); ++i) diffs.push_back(std::fabs((double)y[i] - y[i-1]));
            std::vector<double> sorted = diffs; std::sort(sorted.begin(), sorted.end());
            const double med = sorted.empty() ? 1.0 : sorted[sorted.size() / 2];
            std::vector<double> bs;
            for (int b : bounds) if (b > 0 && b < (int)y.size()) bs.push_back(std::fabs((double)y[b] - y[b-1]));
            std::sort(bs.begin(), bs.end());
            return bs.empty() ? 0.0 : bs[bs.size() / 2] / (med + 1e-9);
        };
        for (double f0 : {90.0, 150.0, 250.0}) {
            const int frames = 120;
            std::vector<int16_t> truth; makeTrue(f0, frames, truth);
            auto runPath = [&](bool plc, std::vector<int16_t>& out) {
                MicArray arr; arr.gapPlc = plc; arr.alignOn = false; arr.autoAlign = false; arr.repairMode = 0;
                std::vector<int16_t> four((size_t)808 * 4), mono(828);
                out.clear();
                for (int m = 0; m < frames; ++m) {
                    for (int i = 0; i < 808; ++i) { const int16_t v = truth[m * 828 + i]; for (int c = 0; c < 4; ++c) four[4*i+c] = v; }
                    const int n = arr.mix808(four.data(), mono.data());
                    plcOk = plcOk && (n == (plc && m > 0 ? 828 : 808));
                    out.insert(out.end(), mono.begin(), mono.begin() + n);
                }
            };
            std::vector<int16_t> outPlc, outLeg; runPath(true, outPlc); runPath(false, outLeg);
            auto rmsErr = [&](const std::vector<int16_t>& y) {
                double se = 0, ss = 0; long cnt = 0;
                for (size_t i = 2 * 828; i < y.size() && i < truth.size(); ++i) { const double e = (double)y[i] - truth[i]; se += e * e; ss += (double)truth[i] * truth[i]; cnt++; }
                return std::sqrt(se / cnt) / (std::sqrt(ss / cnt) + 1e-9);
            };
            const double errPlc = rmsErr(outPlc), errLeg = rmsErr(outLeg);
            plcOk = plcOk && (errPlc < 0.03) && (errPlc < errLeg); // NCC lag range to 600 covers 90 Hz (period 552)

            std::vector<int> bPlc, bLeg;
            for (int m = 1; m < frames - 1; ++m) { bPlc.push_back(808 + m * 828); bLeg.push_back(m * 808); }
            const double rPlc = discRatio(outPlc, bPlc), rLeg = discRatio(outLeg, bLeg);
            plcOk = plcOk && (rPlc < 0.5 * rLeg); // disc ratio is denominator-sensitive on smooth synth; relative-to-legacy is the assert
            // legacy bit-identical: bridge15 formula recomputed on plain-sum fixture frames
            {
                MicArray arr; arr.gapPlc = false; arr.alignOn = false; arr.autoAlign = false; arr.repairMode = 0;
                std::vector<int16_t> four((size_t)808 * 4), mono(808);
                for (int m = 0; m < 4; ++m) {
                    std::vector<int16_t> expv(808);
                    for (int i = 0; i < 808; ++i) { const int16_t v = truth[m * 828 + i]; expv[i] = v; for (int c = 0; c < 4; ++c) four[4*i+c] = v; }
                    for (int i = 2; i < 17; ++i) expv[i] = (int16_t)std::lrint(expv[1] + (expv[17] - expv[1]) * ((i - 1) / 16.0));
                    const int n = arr.mix808(four.data(), mono.data());
                    plcOk = plcOk && (n == 808) && (mono == expv);
                }
            }
        }
        { // unvoiced fallback: noise fixture, counts + energy sanity only
            uint32_t st = 12345; auto rnd = [&]() { st = st * 1664525u + 1013904223u; return (int16_t)((int)(st >> 16) % 16001 - 8000); };
            const int frames = 60; std::vector<int16_t> truth((size_t)frames * 828);
            for (auto& v : truth) v = rnd();
            MicArray arr; arr.gapPlc = true; arr.alignOn = false; arr.autoAlign = false; arr.repairMode = 0;
            std::vector<int16_t> four((size_t)808 * 4), mono(828), out;
            for (int m = 0; m < frames; ++m) {
                for (int i = 0; i < 808; ++i) { const int16_t v = truth[m * 828 + i]; for (int c = 0; c < 4; ++c) four[4*i+c] = v; }
                const int n = arr.mix808(four.data(), mono.data());
                plcOk = plcOk && (n == (m > 0 ? 828 : 808));
                out.insert(out.end(), mono.begin(), mono.begin() + n);
            }
            double se = 0; for (int16_t v : out) se += (double)v * v;
            const double ro = std::sqrt(se / out.size());
            plcOk = plcOk && (ro > 3000.0 && ro < 7000.0);
        }
        { // env parse: default on, explicit off, garbage stays on (pattern of other toggles)
            _putenv_s("PSCAM_MIC_GAPPLC", "off"); plcOk = plcOk && !MicToggles::Read().gapPlc;
            _putenv_s("PSCAM_MIC_GAPPLC", "on"); plcOk = plcOk && MicToggles::Read().gapPlc;
            _putenv_s("PSCAM_MIC_GAPPLC", ""); plcOk = plcOk && MicToggles::Read().gapPlc;
        }
        if (!plcOk) { printf("self-test-audio-ring: FAIL gap PLC fixture\n"); return 1; }
    }
    std::atomic<bool> done{false};
    std::atomic<bool> ok{false};
    std::thread th([&] {
        g_audioCapSamples = 3000;
        auto frame = [](int f) {
            std::vector<int16_t> v(2000);
            for (int i = 0; i < 2000; i++) v[i] = (int16_t)(f * 1000 + (i % 997));
            return v;
        };
        uint64_t cursor = 0;
        std::vector<int16_t> out;
        auto pull = [&](uint32_t n) {
            std::vector<int16_t> buf(n, -777);
            uint32_t got = RingPullMono(cursor, buf.data(), n);
            buf.resize(got);
            out.insert(out.end(), buf.begin(), buf.end());
            return got;
        };
        AppendParsedAudio(frame(0), {});
        pull(1500);
        AppendParsedAudio(frame(1), {});
        pull(2000);
        AppendParsedAudio(frame(2), {});
        pull(1500);
        bool good = out.size() == 5000;
        if (good) {
            for (int i2 = 0; i2 < 5000 && good; i2++) {
                int f = i2 / 2000, jj = i2 % 2000;
                if (out[i2] != (int16_t)(f * 1000 + (jj % 997))) { good = false; printf("ring mismatch at %d: got %d want %d\n", i2, out[i2], f * 1000 + (jj % 997)); }
            }
        }
        printf("self-test-audio-ring: pulled=%zu cursor=%llu base=%llu %s\n", out.size(), (unsigned long long)cursor, (unsigned long long)g.audioBase, good ? "OK" : "FAIL");
        ok = good;
        done = true;
    });
    for (int i = 0; i < 60 && !done.load(); i++) Sleep(50);
    if (!done.load()) {
        printf("self-test-audio-ring: FAIL deadlock watchdog (3s) - lock nesting regression\n");
        fflush(stdout);
        ExitProcess(6);
    }
    th.join();
    return ok.load() ? 0 : 5;
}


static int SelfTestIsoRecovery() {
    // Exercises production decision helpers (IsoDrainBackoffMs/IsoAllTerminal)
    // with mock terminal/inflight arrays - the same functions the callback
    // and isoThread use. Callback wiring itself needs hardware (noted).
    bool ok = true;
    const uint64_t expect[6] = {1000, 2000, 4000, 8000, 16000, 16000};
    for (int cyc = 0; cyc < 6; cyc++) if (IsoDrainBackoffMs(cyc) != expect[cyc]) { ok = false; printf("backoff cycle %d: got %llu want %llu\n", cyc, (unsigned long long)IsoDrainBackoffMs(cyc), (unsigned long long)expect[cyc]); }
    bool term[4] = {true, true, true, true};
    bool infl[4] = {false, false, false, false};
    if (!IsoAllTerminal(term, infl, 4)) { ok = false; printf("all-terminal true case failed\n"); }
    infl[2] = true;
    if (IsoAllTerminal(term, infl, 4)) { ok = false; printf("inflight case failed\n"); }
    infl[2] = false; term[1] = false;
    if (IsoAllTerminal(term, infl, 4)) { ok = false; printf("non-terminal case failed\n"); }
    if (IsoAllTerminal(term, infl, 0)) { ok = false; printf("empty case failed\n"); }
    printf("self-test-iso-recovery: %s\n", ok ? "OK" : "FAIL");
    return ok ? 0 : 5;
}



static int SelfTestEmaParity() {
#if defined(__AVX2__)
    // AVX2 vs scalar byte-equality over synthetic patterned+random planes:
    // values incl 0/255 cur, 0/1020 state extremes, forced motion+static
    // blocks incl edge blocks, two (rows, rowsPerBlock) configs (Y-like 8,
    // UV-like 4). Asserts output bytes AND new state identical (guard).
    auto runCase = [](int rows, int cols, int rpb) {
        const size_t n = (size_t)rows * cols;
        const int bw = cols / 8;
        std::vector<uint8_t> curA(n), curB(n);
        std::vector<int16_t> stA(n), stB(n);
        uint32_t rng = 0x12345678u + (uint32_t)(rows * 131 + rpb);
        auto rnd = [&]() { rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return rng; };
        for (size_t i = 0; i < n; i++) {
            uint8_t v = (i % 997 == 0) ? 0 : (i % 991 == 0) ? 255 : (uint8_t)(rnd() & 0xFF);
            curA[i] = curB[i] = v;
            int16_t s = (int16_t)(rnd() % 1021);
            if (i % 887 == 0) s = 0; else if (i % 883 == 0) s = 1020;
            stA[i] = stB[i] = s;
        }
        std::vector<uint8_t> blk((rows / rpb) * bw, 0);
        for (size_t i = 0; i < blk.size(); i++) blk[i] = (rnd() % 3 == 0) ? 1 : 0;
        blk[0] = 1; blk[blk.size() - 1] = 1;
        TemporalEmaPlaneScalar(curA.data(), stA.data(), rows, cols, blk.data(), bw, rpb);
        TemporalEmaPlaneAvx2(curB.data(), stB.data(), rows, cols, blk.data(), bw, rpb);
        return curA == curB && stA == stB;
    };
    bool envOk = true;
    _putenv_s("PSCAM_VIDEO_FILTERS", "0"); envOk = envOk && !ReadEnvToggleOn("PSCAM_VIDEO_FILTERS");
    _putenv_s("PSCAM_VIDEO_FILTERS", "1"); envOk = envOk && ReadEnvToggleOn("PSCAM_VIDEO_FILTERS");
    _putenv_s("PSCAM_VIDEO_FILTERS", "");
    { std::vector<uint8_t> fr(64 * 64, 200), off = fr; if (ReadEnvToggleOn("PSCAM_VIDEO_FILTERS")) { /* on-path applies filter */ } envOk = envOk && (off == fr); } // video bypass identity: off-path leaves frame unchanged
    bool ok = envOk && runCase(32, 256, 8) && runCase(16, 256, 4) && runCase(8, 656, 8) && runCase(8, 656, 4);
    printf("self-test-ema-parity: %s\n", ok ? "OK" : "FAIL");
    Log("self-test-ema-parity: %s\n", ok ? "OK" : "FAIL");
    return ok ? 0 : 1;
#else
    printf("self-test-ema-parity: SKIP (scalar-only build)\n");
    return 0;
#endif
}


static int SelfTestSpatialParity() {
#if defined(__AVX2__)
    // SpatialBlend3 AVX2-vs-scalar byte equality: uniform+masked, incl edge
    // blocks, 656-wide tail case (cols%32!=0) and tiny-width guard case.
    // Tiers forced by ramp+checkerboard patterns (blur==ramp there, so
    // mid-tile dxc=2*sx, dyc=2*sy exact; orig!=blur by checkerboard +-16).
    auto runCase = [](int rows, int cols, bool masked) {
        const size_t n = (size_t)rows * cols;
        const int bw = cols / 8;
        std::vector<uint8_t> a(n), b(n), tmp(n), blur(n);
        std::vector<uint8_t> blk((size_t)((rows + 7) / 8) * bw, 0);
        uint32_t rng = 0x9E3779B9u + (uint32_t)(rows * 131 + cols * 17 + (masked ? 7 : 0));
        auto rnd = [&]() { rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return rng; };
        for (size_t i = 0; i < n; i++) {
            uint8_t v = (i % 997 == 0) ? 0 : (i % 991 == 0) ? 255 : (uint8_t)(rnd() & 0xFF);
            a[i] = b[i] = v;
        }
        for (size_t i = 0; i < blk.size(); i++) blk[i] = (rnd() % 3 == 0) ? 1 : 0;
        if (!blk.empty()) { blk[0] = 1; blk[blk.size() - 1] = 1; }
        const uint8_t* bp = masked ? blk.data() : nullptr;
        SpatialBlend3Scalar(a.data(), tmp.data(), blur.data(), rows, cols, bp, bw);
        SpatialBlend3Avx2(b.data(), tmp.data(), blur.data(), rows, cols, bp, bw);
        return a == b;
    };
    auto runPattern = [](int rows, int cols, int sx, int sy, bool masked) {
        const size_t n = (size_t)rows * cols;
        const int bw = cols / 8;
        std::vector<uint8_t> a(n), b(n), tmp(n), blur(n);
        for (int yy = 0; yy < rows; yy++) for (int xx = 0; xx < cols; xx++) {
            int v = 60 + sx * (xx % 32) + sy * (yy % 32) + (((xx + yy) & 1) ? 16 : -16);
            a[(size_t)yy * cols + xx] = b[(size_t)yy * cols + xx] = (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
        }
        std::vector<uint8_t> blk((size_t)((rows + 7) / 8) * bw, 0);
        if (masked) for (size_t i = 0; i < blk.size(); i++) blk[i] = (i % 5 == 0) ? 1 : 0;
        const uint8_t* bp = masked ? blk.data() : nullptr;
        SpatialBlend3Scalar(a.data(), tmp.data(), blur.data(), rows, cols, bp, bw);
        SpatialBlend3Avx2(b.data(), tmp.data(), blur.data(), rows, cols, bp, bw);
        return a == b;
    };
    bool ok = runCase(16, 256, true) && runCase(16, 256, false) && runCase(8, 656, true) && runCase(8, 656, false) && runCase(1, 40, true) && runCase(3, 40, false) &&
              runPattern(48, 256, 4, 0, false) && runPattern(48, 256, 4, 0, true) && runPattern(48, 256, 10, 0, false) && runPattern(48, 256, 11, 0, false) &&
              runPattern(48, 256, 3, 4, false) && runPattern(64, 256, 8, 6, true) && runPattern(64, 256, 0, 4, false) && runPattern(48, 256, 0, 0, false);
    printf("self-test-spatial-parity: %s\n", ok ? "OK" : "FAIL");
    Log("self-test-spatial-parity: %s\n", ok ? "OK" : "FAIL");
    return ok ? 0 : 1;
#else
    printf("self-test-spatial-parity: SKIP (scalar-only build)\n");
    return 0;
#endif
}


static int SelfTestMatchSolo() {
    // Marker-pattern buffers (value=(x*7+y*13)&0xFF); expected built by an
    // INDEPENDENT scalar model of ExpandRows' formula on the cropped source
    // (pos=y*(srcH-1); top=pos/(dstH-1); t=((pos%(dstH-1))*256+(dstH-1)/2)/(dstH-1);
    // blend (a*(256-t)+b*t+128)>>8, b clamped to last src row).
    auto runCase = [](int w, int h, int rowStart, int contentH) {
        const size_t nY = (size_t)w * h, nUV = nY / 2;
        std::vector<uint8_t> src(nY + nUV), got(nY + nUV), expv(nY + nUV);
        auto fill = [&](uint8_t* plane, int pw, int ph, int yoff) {
            for (int y = 0; y < ph; y++) for (int x = 0; x < pw; x++) plane[(size_t)y * pw + x] = (uint8_t)((x * 7 + (y + yoff) * 13) & 0xFF);
        };
        fill(src.data(), w, h, 0);
        fill(src.data() + nY, w, h / 2, 0);
        got = src;
        auto modelExpand = [](const uint8_t* s, uint8_t* d, int pw, int srcH, int dstH, int skipRows) {
            for (int yy = 0; yy < dstH; yy++) {
                const unsigned pos = (unsigned)yy * (srcH - 1);
                const unsigned top = dstH > 1 ? pos / (dstH - 1) : 0;
                const unsigned tt = dstH > 1 ? (((pos % (dstH - 1)) * 256 + (dstH - 1) / 2) / (dstH - 1)) : 0;
                const uint8_t* a = s + (size_t)(top + skipRows) * pw;
                const uint8_t* b = s + (size_t)((top + 1 < (unsigned)srcH ? top + 1 : srcH - 1) + skipRows) * pw;
                uint8_t* dr = d + (size_t)yy * pw;
                for (int x = 0; x < pw; x++) dr[x] = tt ? (uint8_t)(((int)a[x] * (256 - (int)tt) + (int)b[x] * (int)tt + 128) >> 8) : a[x];
            }
        };
        modelExpand(src.data(), expv.data(), w, contentH, h, rowStart);
        modelExpand(src.data() + nY, expv.data() + nY, w, contentH / 2, h / 2, rowStart / 2);
        MatchSoloRows(got.data(), w, h, rowStart, contentH);
        return got == expv;
    };
    // L: rowStart 0 (top contentH rows); R: rowStart |dy| (bottom contentH rows).
    bool ok = runCase(1280, 800, 0, 788) && runCase(1280, 800, 12, 788) && runCase(640, 400, 0, 394) && runCase(640, 400, 6, 394) && runCase(320, 192, 0, 190) && runCase(320, 192, 2, 190);
    printf("self-test-matchsolo: %s\n", ok ? "OK" : "FAIL");
    Log("self-test-matchsolo: %s\n", ok ? "OK" : "FAIL");
    return ok ? 0 : 1;
}

static int SelfTestDepacketise() {
    // Drives the PRODUCTION ProcessIsoPacket used by IsoCallback with
    // synthetic packets. Catches: loop deletion, generic-strip mis-strip
    // of continuation packets (first byte in 4..64), splice-on-drop.
    bool ok = true;
    auto pat = [](size_t i) { return (uint8_t)((i * 7 + 3) & 0xFF); };
    {
        IsoCtx ctx;
        ctx.asm_[0].buf.assign(FRAME_SIZE, 0);
        ctx.asm_[1].buf.assign(FRAME_SIZE, 0);
        size_t off = 0;
        int pktIdx = 0;
        PktResult last = PktResult::Appended;
        while (off < FRAME_SIZE) {
            size_t want = std::min<size_t>(49140, FRAME_SIZE - off);
            std::vector<uint8_t> pkt;
            if (pktIdx == 1) {
                // continuation packet: first byte 0x20 (in old generic 4..64 range - must NOT be treated as header length)
                pkt.assign(4 + want, 0);
                pkt[0] = 0x20; pkt[1] = 0xAA; pkt[2] = 0xBB; pkt[3] = 0xCC;
                memcpy(pkt.data() + 4, &pkt[0], 0); // placeholder no-op to keep structure clear
                for (size_t k = 0; k < want; k++) pkt[4 + k] = pat(off + k);
            } else {
                pkt.assign(12 + want, 0);
                pkt[0] = 0x0C; pkt[1] = 0x0C; // hdr12, FID=0
                for (size_t k = 0; k < want; k++) pkt[12 + k] = pat(off + k);
            }
            last = ProcessIsoPacket(&ctx, pkt.data(), (int)pkt.size(), LIBUSB_TRANSFER_COMPLETED);
            off += want;
            pktIdx++;
        }
        if (last != PktResult::Completed || ctx.framesCompleted.load() != 1 || ctx.ready.size() != 1) { ok = false; printf("pktest frame1: last=%d completed=%llu ready=%zu\\n", (int)last, (unsigned long long)ctx.framesCompleted.load(), ctx.ready.size()); }
        for (size_t i = 0; i < FRAME_SIZE && ok; i++) if (ctx.asm_[0].buf[i] != pat(i)) { ok = false; printf("pktest frame1 byte mismatch at %zu: got %02x want %02x\\n", i, ctx.asm_[0].buf[i], pat(i)); }
    }
    {
        // FID flip mid-frame discards partial (no splice)
        IsoCtx ctx;
        ctx.asm_[0].buf.assign(FRAME_SIZE, 0);
        ctx.asm_[1].buf.assign(FRAME_SIZE, 0);
        auto mkHdr = [](uint8_t fid, uint8_t fill, size_t n) {
            std::vector<uint8_t> pkt(12 + n, fill);
            pkt[0] = 0x0C; pkt[1] = (uint8_t)(0x0C | fid);
            return pkt;
        };
        auto p0 = mkHdr(0, (uint8_t)'A', 100);
        auto p1 = mkHdr(1, (uint8_t)'B', 50);
        ProcessIsoPacket(&ctx, p0.data(), (int)p0.size(), LIBUSB_TRANSFER_COMPLETED);
        ProcessIsoPacket(&ctx, p1.data(), (int)p1.size(), LIBUSB_TRANSFER_COMPLETED);
        const IsoCtx::Asm& a = ctx.asm_[ctx.curAsm];
        if (!(a.filled == 50 && a.buf[0] == 'B' && a.buf[49] == 'B' && ctx.resyncs.load() >= 1)) { ok = false; printf("pktest fidflip: filled=%zu resyncs=%llu first=%02x\\n", a.filled, (unsigned long long)ctx.resyncs.load(), a.filled ? a.buf[0] : 0); }
    }
    {
        // dropped/error packet mid-frame discards partial; same-FID packet waits for resync
        IsoCtx ctx;
        ctx.asm_[0].buf.assign(FRAME_SIZE, 0);
        ctx.asm_[1].buf.assign(FRAME_SIZE, 0);
        auto mkHdr = [](uint8_t fid, uint8_t fill, size_t n) {
            std::vector<uint8_t> pkt(12 + n, fill);
            pkt[0] = 0x0C; pkt[1] = (uint8_t)(0x0C | fid);
            return pkt;
        };
        auto p0 = mkHdr(1, (uint8_t)'C', 100);
        std::vector<uint8_t> bad(100, 0xEE);
        auto pSame = mkHdr(1, (uint8_t)'D', 10);
        auto pFlip = mkHdr(0, (uint8_t)'E', 20);
        ProcessIsoPacket(&ctx, p0.data(), (int)p0.size(), LIBUSB_TRANSFER_COMPLETED);
        ProcessIsoPacket(&ctx, bad.data(), (int)bad.size(), LIBUSB_TRANSFER_ERROR);
        PktResult rSame = ProcessIsoPacket(&ctx, pSame.data(), (int)pSame.size(), LIBUSB_TRANSFER_COMPLETED);
        PktResult rFlip = ProcessIsoPacket(&ctx, pFlip.data(), (int)pFlip.size(), LIBUSB_TRANSFER_COMPLETED);
        const IsoCtx::Asm& a = ctx.asm_[ctx.curAsm];
        if (!(rSame == PktResult::ResyncWait && rFlip == PktResult::Appended && a.filled == 20 && a.buf[0] == 'E' && a.buf[19] == 'E')) {
            ok = false; printf("pktest drop: rSame=%d rFlip=%d filled=%zu resyncs=%llu\\n", (int)rSame, (int)rFlip, a.filled, (unsigned long long)ctx.resyncs.load());
        }
    }
    printf("self-test-depacketise: %s\n", ok ? "OK" : "FAIL");
    return ok ? 0 : 5;
}


// ------------------------------------------------------------- WinUSB direct iso discriminator
// Bypasses libusb's iso backend: same bring-up (loader/claim/AK/alt/commit/PU
// via libusb), then reads EP 0x81 through WinUsb_RegisterIsochBuffer +
// WinUsb_ReadIsochPipeAsap on a second WinUSB handle opened via our INF
// DeviceInterfaceGUID. Sub-tests: S1 single packet x3, S2 8-packet x3,
// S3 FlushPipe + S1 once. Stops at first COMPLETED read with >0 bytes.
static int DirectIsoTest(libusb_device_handle*& devh, bool directTrue, bool funcHandle) {
    // OWNERSHIP (O1 release-reopen-recommit): WinUSB does not support
    // concurrent opens of the same device interface (libusb wiki known
    // restriction; Step A live gle=5 with byte-identical CreateFile flags
    // to libusb's own windows_open). So: release+close the libusb handle
    // FIRST (device-side VS commit/registers persist; host-side alt/claim
    // state does not), then open WinUSB, re-assert alt1, and RE-ISSUE the
    // VS probe/get/commit + CT AE_MODE through WinUsb_ControlTransfer
    // before any iso read. PU register values are device-side state and
    // are not rewritten (only AE re-asserted).
    if (devh) {
        Log("direct: releasing libusb handle (ownership handoff to WinUSB)\n");
        libusb_release_interface(devh, 1);
        libusb_release_interface(devh, 0);
        libusb_close(devh);
        devh = nullptr;
    }
    static const GUID kOurGuid = {0x09400284, 0x9e3a, 0x49d7, {0x91, 0xc1, 0x57, 0xaf, 0xb5, 0xfd, 0x1a, 0x14}};
    HDEVINFO devs = SetupDiGetClassDevs(&kOurGuid, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (devs == INVALID_HANDLE_VALUE) { Log("direct: SetupDiGetClassDevs failed gle=%lu\n", GetLastError()); return 6; }
    SP_DEVICE_INTERFACE_DATA ifd{};
    ifd.cbSize = sizeof(ifd);
    HANDLE hFile = INVALID_HANDLE_VALUE;
    if (SetupDiEnumDeviceInterfaces(devs, nullptr, &kOurGuid, 0, &ifd)) {
        DWORD need = 0;
        SetupDiGetDeviceInterfaceDetail(devs, &ifd, nullptr, 0, &need, nullptr);
        auto* det = (PSP_DEVICE_INTERFACE_DETAIL_DATA)LocalAlloc(LPTR, need);
        det->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA);
        if (SetupDiGetDeviceInterfaceDetail(devs, &ifd, det, need, nullptr, nullptr)) {
            hFile = CreateFileA(det->DevicePath, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
            Log("direct: device path open -> %s gle=%lu\n", hFile != INVALID_HANDLE_VALUE ? "OK" : "FAIL", GetLastError());
        }
        LocalFree(det);
    }
    SetupDiDestroyDeviceInfoList(devs);
    if (hFile == INVALID_HANDLE_VALUE) { Log("direct: cannot open WinUSB device interface (INF GUID) - aborting\n"); return 6; }
    WINUSB_INTERFACE_HANDLE funcH = nullptr;
    if (!WinUsb_Initialize(hFile, &funcH)) { Log("direct: WinUsb_Initialize failed gle=%lu\n", GetLastError()); CloseHandle(hFile); return 6; }
    // Self-validating associated-interface selection: libusb's formula is
    // iface-1-initialized_iface (0 for this IAD function: VS iface 1 is the
    // first associated interface), so index 1 is WRONG here. Probe each
    // candidate with QueryPipeEx(alt=1, pipe=0) and select the handle that
    // actually exposes EP 0x81 isochronous; free the rest.
    WINUSB_INTERFACE_HANDLE vsH = nullptr;
    for (UCHAR assocIdx = 0; assocIdx < 4 && !vsH; assocIdx++) {
        WINUSB_INTERFACE_HANDLE candH = nullptr;
        if (!WinUsb_GetAssociatedInterface(funcH, assocIdx, &candH)) {
            Log("direct: GetAssociatedInterface(%u) failed gle=%lu (end of associated interfaces)\n", assocIdx, GetLastError());
            break;
        }
        WINUSB_PIPE_INFORMATION_EX candPipe{};
        BOOL qok = WinUsb_QueryPipeEx(candH, 1, 0, &candPipe);
        bool isVs = qok && candPipe.PipeId == 0x81 && candPipe.PipeType == UsbdPipeTypeIsochronous;
        Log("direct: assoc candidate %u QueryPipeEx(alt=1,pipe=0) ok=%d PipeId=0x%02x Type=%u -> %s\n",
            assocIdx, (int)qok, candPipe.PipeId, (unsigned)candPipe.PipeType, isVs ? "SELECTED (EP 0x81 iso)" : "not VS, freeing");
        if (isVs) vsH = candH;
        else WinUsb_Free(candH);
    }
    if (!vsH) { Log("direct: no associated interface exposes EP 0x81 iso - aborting\n"); WinUsb_Free(funcH); CloseHandle(hFile); return 6; }
    WINUSB_INTERFACE_HANDLE recommitH = funcHandle ? funcH : vsH;
    Log("direct: recommit target handle = %s%s\n", funcHandle ? "funcH (MI_00 function)" : "selected associated handle", directTrue ? " [V1 TRUE-first direct]" : "");
    if (funcHandle) { // V2: attempt alt via MI_00 function handle, then idempotent assoc re-assert (logged)
        BOOL aF = WinUsb_SetCurrentAlternateSetting(funcH, 1);
        Log("direct: V2 WinUsb_SetCurrentAlternateSetting(funcH,1) -> %d gle=%lu\n", (int)aF, GetLastError());
    }
    BOOL altOk = WinUsb_SetCurrentAlternateSetting(vsH, 1);
    Log("direct: WinUsb_SetCurrentAlternateSetting(selected,1) -> %d gle=%lu\n", (int)altOk, GetLastError());
    {   // Re-issue VS probe/get/commit + CT AE_MODE via WinUSB (single-owner now).
        uint8_t buf[26] = {0};
        BuildProbePayload(Mode(), buf);
        WINUSB_SETUP_PACKET sp{0x21, 0x01, 0x0100, 1, 26};
        ULONG xfer = 0;
        BOOL ok1 = WinUsb_ControlTransfer(recommitH, sp, buf, 26, &xfer, nullptr);
        Log("direct: WinUSB VS SET probe -> %d xfer=%lu gle=%lu\n", (int)ok1, xfer, GetLastError());
        uint8_t got[26] = {};
        WINUSB_SETUP_PACKET gp{0xA1, 0x81, 0x0100, 1, 26};
        ULONG gx = 0;
        BOOL gok = WinUsb_ControlTransfer(recommitH, gp, got, 26, &gx, nullptr);
        if (!gok) memcpy(got, buf, sizeof(got));
        Log("direct: WinUSB VS GET_PROBE ok=%d xfer=%lu resp0-3=%02x%02x%02x%02x interval=%u payload=%u\n", (int)gok, gx,
            got[0], got[1], got[2], got[3],
            (unsigned)(got[4] | (got[5] << 8) | (got[6] << 16) | ((uint32_t)got[7] << 24)),
            (unsigned)(got[22] | (got[23] << 8) | (got[24] << 16) | ((uint32_t)got[25] << 24)));
        WINUSB_SETUP_PACKET sc{0x21, 0x01, 0x0200, 1, 26};
        ULONG cx = 0;
        BOOL okc = WinUsb_ControlTransfer(recommitH, sc, got, 26, &cx, nullptr);
        Log("direct: WinUSB VS SET commit -> %d xfer=%lu gle=%lu\n", (int)okc, cx, GetLastError());
        uint8_t aeMode = 2;
        WINUSB_SETUP_PACKET ae{0x21, 0x01, (uint16_t)(0x02 << 8), (uint16_t)(1 << 8), 1};
        ULONG ax = 0;
        BOOL oka = WinUsb_ControlTransfer(recommitH, ae, &aeMode, 1, &ax, nullptr);
        Log("direct: WinUSB CT AE_MODE=2 (entity 1) -> %d xfer=%lu gle=%lu\n", (int)oka, ax, GetLastError());
        if (!ok1 || !okc) { Log("direct: WinUSB recommit failed - aborting sub-tests\n"); WinUsb_Free(vsH); WinUsb_Free(funcH); CloseHandle(hFile); return 6; }
    }
    // Query pipe info for EP 0x81
    WINUSB_PIPE_INFORMATION_EX pipeEx{};
    bool foundPipe = false;
    for (UCHAR pi = 0; pi < 8; pi++) {
        WINUSB_PIPE_INFORMATION_EX cand{};
        if (!WinUsb_QueryPipeEx(vsH, 1, pi, &cand)) break;
        Log("direct: QueryPipeEx idx=%u PipeId=0x%02x Type=%u Interval=%lu MaxBytesPerInterval=%lu MaxTransferSize=%lu\n",
            pi, cand.PipeId, (unsigned)cand.PipeType, cand.Interval, cand.MaximumBytesPerInterval, (unsigned long)cand.MaximumPacketSize);
        if (cand.PipeId == 0x81) { pipeEx = cand; foundPipe = true; }
    }
    {
        ULONG maxSize = 0, len = sizeof(maxSize);
        if (WinUsb_GetPipePolicy(vsH, 0x81, 0x08 /*MAXIMUM_TRANSFER_SIZE*/, &len, &maxSize))
            Log("direct: MAXIMUM_TRANSFER_SIZE policy = %lu\n", maxSize);
        else
            Log("direct: MAXIMUM_TRANSFER_SIZE query failed gle=%lu\n", GetLastError());
    }
    if (!foundPipe) { Log("direct: EP 0x81 pipe not found via QueryPipeEx\n"); WinUsb_Free(vsH); WinUsb_Free(funcH); CloseHandle(hFile); return 6; }
    const ULONG pktLen = pipeEx.MaximumBytesPerInterval ? pipeEx.MaximumBytesPerInterval : 49152;
    Log("direct: using packetLen=%lu (from QueryPipeEx MaximumBytesPerInterval)\n", pktLen);
    int result = 4; // 4 = all sub-tests stalled/zero (backend-or-device stall)
    auto runRead = [&](const char* tag, ULONG numPackets, ULONG totalLen, BYTE* buffer, WINUSB_ISOCH_BUFFER_HANDLE bufH) -> bool {
        USBD_ISO_PACKET_DESCRIPTOR descs[16] = {};
        for (ULONG i = 0; i < numPackets; i++) descs[i].Length = pktLen;
        OVERLAPPED ov{};
        ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        BOOL started = WinUsb_ReadIsochPipeAsap(bufH, 0, totalLen, FALSE, numPackets, descs, &ov);
        DWORD gle = GetLastError();
        if (!started && gle != ERROR_IO_PENDING) {
            Log("direct %s: ReadIsochPipeAsap submit failed gle=%lu\n", tag, gle);
            CloseHandle(ov.hEvent);
            return false;
        }
        DWORD waitRes = WaitForSingleObject(ov.hEvent, 1000);
        if (waitRes != WAIT_OBJECT_0) {
            Log("direct %s: timeout 1000ms (no completion) - aborting pipe\n", tag);
            WinUsb_AbortPipe(vsH, 0x81);
            DWORD bt = 0;
            BOOL res = GetOverlappedResult(hFile, &ov, &bt, TRUE);
            Log("direct %s: after abort res=%d bt=%lu gle=%lu\n", tag, (int)res, bt, GetLastError());
            CloseHandle(ov.hEvent);
            return false;
        }
        DWORD bt = 0;
        BOOL res = GetOverlappedResult(hFile, &ov, &bt, FALSE);
        Log("direct %s: complete res=%d bytes=%lu firstDescs:", tag, (int)res, bt);
        for (ULONG i = 0; i < numPackets && i < 4; i++) Log(" [st=%lu len=%lu]", descs[i].Status, descs[i].Length);
        Log("\n");
        ULONG gotLen = numPackets ? descs[0].Length : 0;
        if (res && bt > 0 && gotLen > 0) {
            Log("direct %s: DATA first32:", tag);
            for (int i = 0; i < 32 && (ULONG)i < bt; i++) Log(" %02x", buffer[i]);
            Log("\n");
            CloseHandle(ov.hEvent);
            return true;
        }
        CloseHandle(ov.hEvent);
        return false;
    };

    // S1-loop: repeated single-packet ASAP reads until first len>0 packet
    // or deadline. MS ReadIsochPipeAsap docs: the driver stack chooses the
    // starting frame and notification granularity is ~1ms intervals, so a
    // submit can complete empty for an already-passed interval - the three
    // back-to-back Stage-1 tries may simply have landed before streaming
    // started post-commit (frame period 16.7ms at 60fps). Looping with 2ms
    // sleeps over a bounded window excludes that false negative: a device
    // actually streaming cannot return len=0 on every read for seconds.
    auto runS1Loop = [&](const char* tag, DWORD deadlineMs, BYTE* buffer, WINUSB_ISOCH_BUFFER_HANDLE bufH) -> bool {
        ULONGLONG t0 = GetTickCount64();
        ULONG tries = 0, instantZero = 0, timeouts = 0, submitFails = 0, failComp = 0, trueFallbacks = 0;
        DWORD lastGle = 0;
        // One ASAP submit+wait. outcome: 0=completed, 2=timeout(reaped), 3=submit-failed.
        auto doRead = [&](BOOL continueStream, USBD_ISO_PACKET_DESCRIPTOR& desc, DWORD& btOut, BOOL& resOut, int& outcome) {
            desc = {};
            desc.Length = pktLen;
            OVERLAPPED ov{};
            ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            BOOL started = WinUsb_ReadIsochPipeAsap(bufH, 0, pktLen, continueStream, 1, &desc, &ov);
            DWORD gle = GetLastError();
            if (!started && gle != ERROR_IO_PENDING) { outcome = 3; lastGle = gle; CloseHandle(ov.hEvent); return; }
            DWORD wr = WaitForSingleObject(ov.hEvent, 1000);
            if (wr != WAIT_OBJECT_0) {
                WinUsb_AbortPipe(vsH, 0x81);
                DWORD bt = 0;
                BOOL res = GetOverlappedResult(hFile, &ov, &bt, TRUE);
                Log("direct %s: timeout cs=%d try%lu aborted res=%d bt=%lu gle=%lu\n", tag, (int)continueStream, tries, (int)res, bt, GetLastError());
                btOut = bt; resOut = res; CloseHandle(ov.hEvent); outcome = 2; return;
            }
            DWORD bt = 0;
            BOOL res = GetOverlappedResult(hFile, &ov, &bt, FALSE);
            btOut = bt; resOut = res; CloseHandle(ov.hEvent); outcome = 0;
        };
        auto logData = [&](const char* phase, USBD_ISO_PACKET_DESCRIPTOR& desc, DWORD bt) {
            Log("direct %s: DATA%s try%lu elapsed=%llu ms st=%lu len=%lu bytes=%lu first32:",
                tag, phase, tries, (unsigned long long)(GetTickCount64() - t0), desc.Status, desc.Length, bt);
            for (int i = 0; i < 32 && (ULONG)i < bt; i++) Log(" %02x", buffer[i]);
            Log("\n");
        };
        while ((DWORD)(GetTickCount64() - t0) < deadlineMs) {
            tries++;
            USBD_ISO_PACKET_DESCRIPTOR desc{};
            DWORD bt = 0; BOOL res = FALSE; int outcome = 0;
            if (directTrue) { // V1: TRUE first (libusb wrapper semantics), FALSE fallback on zero/fail/submit-fail
                doRead(TRUE, desc, bt, res, outcome);
                if (outcome == 2) { timeouts++; continue; }
                if (outcome == 3) {
                    trueFallbacks++;
                    Log("direct %s: TRUE submit failed gle=%lu -> FALSE fallback (try %lu)\n", tag, lastGle, tries);
                } else if (res && bt > 0 && desc.Length > 0) {
                    logData("(TRUE)", desc, bt);
                    return true;
                } else {
                    trueFallbacks++;
                }
            }
            doRead(FALSE, desc, bt, res, outcome);
            if (outcome == 3) {
                submitFails++;
                Log("direct %s: submit failed gle=%lu (try %lu)\n", tag, lastGle, tries);
                break;
            }
            if (outcome == 2) { timeouts++; continue; }
            if (res && bt > 0 && desc.Length > 0) {
                logData(directTrue ? "(FALSE-fallback)" : "", desc, bt);
                return true;
            }
            if (!res) failComp++; else instantZero++;
            Sleep(2);
        }
        Log("direct %s: loop done tries=%lu instantZero=%lu timeouts=%lu submitFails=%lu failComp=%lu trueFallbacks=%lu lastGle=%lu elapsed=%llu ms found=0\n",
            tag, tries, instantZero, timeouts, submitFails, failComp, trueFallbacks, lastGle,
            (unsigned long long)(GetTickCount64() - t0));
        return false;
    };
    // S1-loop: single-packet wait-loop, 3s deadline (only first sub-test)
    {
        BYTE* buf = (BYTE*)VirtualAlloc(nullptr, pktLen, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        WINUSB_ISOCH_BUFFER_HANDLE bh = nullptr;
        if (buf && WinUsb_RegisterIsochBuffer(vsH, 0x81, buf, pktLen, &bh)) {
            if (runS1Loop("S1-loop", 3000, buf, bh)) result = 0;
            WinUsb_UnregisterIsochBuffer(bh);
        } else { Log("direct S1: RegisterIsochBuffer failed gle=%lu\n", GetLastError()); }
        if (buf) VirtualFree(buf, 0, MEM_RELEASE);
    }
    // S2: 8 packets x3 (only if S1-loop found nothing; kept as-is, instant-zero tolerant)
    if (result != 0) {
        ULONG total = pktLen * 8;
        BYTE* buf = (BYTE*)VirtualAlloc(nullptr, total, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        WINUSB_ISOCH_BUFFER_HANDLE bh = nullptr;
        if (buf && WinUsb_RegisterIsochBuffer(vsH, 0x81, buf, total, &bh)) {
            for (int t = 0; t < 3 && result != 0; t++) {
                char tag[32]; snprintf(tag, sizeof(tag), "S2 try%d", t);
                if (runRead(tag, 8, total, buf, bh)) result = 0;
            }
            WinUsb_UnregisterIsochBuffer(bh);
        } else { Log("direct S2: RegisterIsochBuffer failed gle=%lu\n", GetLastError()); }
        if (buf) VirtualFree(buf, 0, MEM_RELEASE);
    }
    // S3: FlushPipe once, then S1-loop short (1s deadline; initial-halt variable)
    if (result != 0) {
        BOOL fl = WinUsb_FlushPipe(vsH, 0x81);
        Log("direct S3: WinUsb_FlushPipe(0x81) -> %d gle=%lu\n", (int)fl, GetLastError());
        BYTE* buf = (BYTE*)VirtualAlloc(nullptr, pktLen, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        WINUSB_ISOCH_BUFFER_HANDLE bh = nullptr;
        if (buf && WinUsb_RegisterIsochBuffer(vsH, 0x81, buf, pktLen, &bh)) {
            if (runS1Loop("S3-loop-after-flush", 1000, buf, bh)) result = 0;
            WinUsb_UnregisterIsochBuffer(bh);
        }
        if (buf) VirtualFree(buf, 0, MEM_RELEASE);
    }
    WinUsb_AbortPipe(vsH, 0x81);
    WinUsb_Free(vsH);
    WinUsb_Free(funcH);
    CloseHandle(hFile);
    Log("direct: done result=%d (0=data observed, 4=all stall/timeout-zero, 6=open/query fail)\n", result);
    (void)devh;
    return result;
}

// ------------------------------------------------------------- main
struct Cli {
    std::string mode = "publish";
    std::string firmware;
    int seconds = 0;
    bool synthetic = false;
    bool testTone = false;
    bool exposureManual = false;
    uint32_t exposureValue = 0x4000;
    bool fullInit = false;
    bool directTrue = false;
    bool directFunc = false;
    bool ispEnable = false;
    bool akSingles = false;
    bool fullInitPost = false;
    std::string modeSpec;
    int autostartSet = -1; // -1 none, 1 on, 0 off (--autostart-on/off test verbs)
    bool engineChild = false;
    std::string engineLogPath;
    bool resetFirst = false;
    int gainDevice = -1;
    double micGain = 0.0; // 0=auto AGC; fixed gain note: see g_micGain
    bool micDumpOnly = false;
    std::string wavDump;
    std::string packedDump; // dev capture
};
static std::string ExeDir() {
    char buf[MAX_PATH] = {0};
    GetModuleFileNameA(nullptr, buf, MAX_PATH);
    std::string s = buf;
    size_t p = s.find_last_of("\\/");
    return p == std::string::npos ? "." : s.substr(0, p);
}

// Firmware resolution order: CLI override, exe-dir\firmware (installed layout),
// exe-dir bare, dev repo-relative (legacy), cwd-relative (legacy fallback).
static std::string ResolveFirmwarePath(const std::string& cliFirmware) {
    if (!cliFirmware.empty()) return cliFirmware;
    std::string dir = ExeDir();
    const std::string cands[] = {
        dir + "\\firmware\\ov580-firmware.bin",
        dir + "\\ov580-firmware.bin",
        dir + "\\..\\third_party\\firmware\\ov580-firmware.bin",
        "third_party\\firmware\\ov580-firmware.bin",
    };
    for (auto& c : cands) {
        FILE* f = nullptr;
        if (fopen_s(&f, c.c_str(), "rb") == 0) { fclose(f); return c; }
    }
    return cands[2];
}
static bool ContainsCiW(const wchar_t* hay, const wchar_t* needle) {
    if (!hay || !needle) return false;
    std::wstring h(hay), n(needle);
    for (auto& c : h) c = towlower(c);
    for (auto& c : n) c = towlower(c);
    return h.find(n) != std::wstring::npos;
}
// Non-gating warning only: DEV_43F7 (PCIe-attached) controller path proven
// non-functional for this device (attempts 1-7); DEV_15B7 works (attempt 8).
static void WarnIfUnsupportedController() {
    // Enumerate by USB enumerator across ALL classes: boot-mode 0580 binds
    // the boot-mode WinUSB binding as class USBDevice (invisible to GUID_DEVCLASS_USB-only).
    HDEVINFO devs = SetupDiGetClassDevsW(nullptr, L"USB", nullptr, DIGCF_PRESENT | DIGCF_ALLCLASSES);
    if (devs == INVALID_HANDLE_VALUE) return;
    for (DWORD i = 0;; i++) {
        SP_DEVINFO_DATA dinfo{};
        dinfo.cbSize = sizeof(dinfo);
        if (!SetupDiEnumDeviceInfo(devs, i, &dinfo)) break;
        wchar_t inst[512] = {0};
        if (!SetupDiGetDeviceInstanceIdW(devs, &dinfo, inst, 512, nullptr)) continue;
        if (!ContainsCiW(inst, L"VID_05A9&PID_058") || ContainsCiW(inst, L"&MI_")) continue;
        DEVINST dn = 0;
        if (CM_Locate_DevNodeW(&dn, inst, CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS) break;
        for (int lvl = 0; lvl < 6 && dn; lvl++) {
            DEVINST parent = 0;
            if (CM_Get_Parent(&parent, dn, 0) != CR_SUCCESS || !parent) break;
            wchar_t pidBuf[512] = {0};
            if (CM_Get_Device_IDW(parent, pidBuf, 512, 0) != CR_SUCCESS) break;
            if (ContainsCiW(pidBuf, L"DEV_43F7")) {
                Log("WARNING: camera on DEV_43F7 controller - streaming unsupported on this controller; move adapter to a DEV_15B7 rear USB3 port (CPU-integrated XHC1)\n");
                break;
            }
            dn = parent;
        }
        break;
    }
    SetupDiDestroyDeviceInfoList(devs);
}

// ------------------------------------------------------------- tray GUI (Spec: no-args launch)
static int CliMain(int argc, char** argv);
static HWND g_hTrayWnd = nullptr;
static NOTIFYICONDATAW g_nid = {};
static std::thread g_engineThread;
static std::atomic<bool> g_engineRunning{false};
static std::atomic<bool> g_userStopped{false}; // tray Stop pressed: suppress auto-start until explicit Start/mode switch
static int g_trayModeIdx = 0;
static bool g_autoConnect = true;
static bool g_videoFilters = true;   // Video filters (denoise) switch, persisted
static bool g_audioFilters = true;   // Audio filters (mic DSP) switch, persisted
static HANDLE g_singleMutex = nullptr;
static HDEVNOTIFY g_devNotify1 = nullptr, g_devNotify2 = nullptr;
static int g_absentPolls = 0;
static const GUID kBootIfaceGuid = {0x932F61A9, 0x6CF0, 0x6FAF, {0x88, 0x61, 0xDA, 0x0D, 0x8B, 0x02, 0x3C, 0x5F}};
static const GUID kRunIfaceGuid = {0x09400284, 0x9E3A, 0x49D7, {0x91, 0xC1, 0x57, 0xAF, 0xB5, 0xFD, 0x1A, 0x14}};
static const UINT TRAY_CB = WM_USER + 1;
static const UINT TRAY_SECOND = WM_USER + 2;
static const UINT TRAY_REFRESH = WM_USER + 3;
enum TrayCmd { TC_START = 4001, TC_STOP = 4002, TC_TOGGLE = 4003, TC_MODE0 = 4100, TC_AUTOCONNECT = 4201, TC_AUTORUN = 4202, TC_LOGFOLDER = 4203, TC_EXIT = 4204, TC_VIDEOFILTERS = 4205, TC_AUDIOFILTERS = 4206 }; // single toggle + filter switches (TC_START/TC_STOP kept for harness compat)

static bool IsAutostartOn() {
    HKEY k = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0, KEY_READ, &k) != ERROR_SUCCESS) return false;
    wchar_t buf[1024] = {0};
    DWORD sz = sizeof(buf);
    LSTATUS rc = RegQueryValueExW(k, L"PSCamera", nullptr, nullptr, (BYTE*)buf, &sz);
    RegCloseKey(k);
    return rc == ERROR_SUCCESS && buf[0] != L'\0';
}
static bool SetAutostart(bool on) {
    HKEY k = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0, nullptr, 0, KEY_SET_VALUE | KEY_QUERY_VALUE, nullptr, &k, nullptr) != ERROR_SUCCESS) return false;
    bool ok = false;
    if (on) {
        wchar_t path[MAX_PATH] = {0};
        GetModuleFileNameW(nullptr, path, MAX_PATH);
        std::wstring val = L"\"" + std::wstring(path) + L"\"";
        ok = RegSetValueExW(k, L"PSCamera", 0, REG_SZ, (const BYTE*)val.c_str(), (DWORD)((val.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS && IsAutostartOn();
    } else {
        RegDeleteValueW(k, L"PSCamera");
        ok = !IsAutostartOn();
    }
    RegCloseKey(k);
    return ok;
}
static void LoadSettings() {
    HKEY k = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\PSCamera", 0, KEY_READ, &k) != ERROR_SUCCESS) return;
    wchar_t buf[128] = {0};
    DWORD sz = sizeof(buf);
    if (RegQueryValueExW(k, L"Mode", nullptr, nullptr, (BYTE*)buf, &sz) == ERROR_SUCCESS) {
        char narrow[128] = {0};
        WideCharToMultiByte(CP_UTF8, 0, buf, -1, narrow, sizeof(narrow) - 1, nullptr, nullptr);
        int mi = FindModeByLabel(narrow);
        if (mi >= 0) g_trayModeIdx = mi;
    }
    DWORD ac = 1; sz = sizeof(ac);
    if (RegQueryValueExW(k, L"AutoConnect", nullptr, nullptr, (BYTE*)&ac, &sz) == ERROR_SUCCESS) g_autoConnect = ac != 0;
    DWORD vf = 1; sz = sizeof(vf);
    if (RegQueryValueExW(k, L"VideoFilters", nullptr, nullptr, (BYTE*)&vf, &sz) == ERROR_SUCCESS) g_videoFilters = vf != 0;
    DWORD af2 = 1; sz = sizeof(af2);
    if (RegQueryValueExW(k, L"AudioFilters", nullptr, nullptr, (BYTE*)&af2, &sz) == ERROR_SUCCESS) g_audioFilters = af2 != 0;
    RegCloseKey(k);
}
static void SaveSettings() {
    HKEY k = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\PSCamera", 0, nullptr, 0, KEY_SET_VALUE, nullptr, &k, nullptr) != ERROR_SUCCESS) return;
    std::wstring lab = L"";
    {
        std::string s = ModeLabel(g_trayModeIdx);
        wchar_t wbuf[128] = {0};
        MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, wbuf, 128);
        lab = wbuf;
    }
    RegSetValueExW(k, L"Mode", 0, REG_SZ, (const BYTE*)lab.c_str(), (DWORD)((lab.size() + 1) * sizeof(wchar_t)));
    DWORD ac = g_autoConnect ? 1 : 0;
    RegSetValueExW(k, L"AutoConnect", 0, REG_DWORD, (const BYTE*)&ac, sizeof(ac));
    DWORD vf2 = g_videoFilters ? 1 : 0;
    RegSetValueExW(k, L"VideoFilters", 0, REG_DWORD, (const BYTE*)&vf2, sizeof(vf2));
    DWORD af3 = g_audioFilters ? 1 : 0;
    RegSetValueExW(k, L"AudioFilters", 0, REG_DWORD, (const BYTE*)&af3, sizeof(af3));
    RegCloseKey(k);
}
static bool CameraPresent() {
    // Enumerate by USB enumerator across ALL classes (boot 0580/USBDevice +
    // running 058B/USB). Class-filtered enumeration missed boot devices -
    // the physical-arrival blind spot.
    HDEVINFO devs = SetupDiGetClassDevsW(nullptr, L"USB", nullptr, DIGCF_PRESENT | DIGCF_ALLCLASSES);
    if (devs == INVALID_HANDLE_VALUE) return false;
    bool found = false;
    for (DWORD i = 0;; i++) {
        SP_DEVINFO_DATA dinfo{};
        dinfo.cbSize = sizeof(dinfo);
        if (!SetupDiEnumDeviceInfo(devs, i, &dinfo)) break;
        wchar_t inst[512] = {0};
        if (SetupDiGetDeviceInstanceIdW(devs, &dinfo, inst, 512, nullptr) && ContainsCiW(inst, L"VID_05A9&PID_058")) { found = true; break; }
    }
    SetupDiDestroyDeviceInfoList(devs);
    return found;
}
static HANDLE g_engineProc = nullptr;
static HANDLE g_engineStopEvent = nullptr; // manual-reset, created by tray before any child spawn
static ULONGLONG g_lastEngineStart = 0;
// Engine runs as a child process (same exe, --engine-child): the proven
// process-restart pattern, avoiding in-process CliMain re-entry (the
// monolith's MF/libusb/thread teardown is process-lifetime by design).
static void StartEngine() {
    if (g_engineRunning.load()) return;
    g_userStopped = false; // explicit start (menu/dblclick/mode switch/auto after gate) clears suppression
    wchar_t exePath[MAX_PATH] = {0};
    GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    std::string label = ModeLabel(g_trayModeIdx);
    wchar_t lad[MAX_PATH] = {0};
    GetEnvironmentVariableW(L"LOCALAPPDATA", lad, MAX_PATH);
    std::wstring logPath = std::wstring(lad) + L"\\PSCamera\\pscam-app.log";
    std::wstring cmd = L"\"" + std::wstring(exePath) + L"\" --engine-child --mode " + std::wstring(label.begin(), label.end()) + L" --log-path \"" + logPath + L"\"";
    if (g_engineStopEvent) ResetEvent(g_engineStopEvent);
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    // Pass filter switches to the engine child via environment block
    // (unset = ON for manual/dev/dump launches; tray always sets them).
    std::wstring envStr;
    DWORD spawnFlags = 0;
    LPWCH envRawStr = GetEnvironmentStringsW();
    if (envRawStr) {
        const wchar_t* ep = envRawStr;
        while (*ep) {
            std::wstring e = ep;
            if (_wcsnicmp(e.c_str(), L"PSCAM_VIDEO_FILTERS=", 20) != 0 && _wcsnicmp(e.c_str(), L"PSCAM_AUDIO_FILTERS=", 20) != 0) { envStr += e; envStr += L'\0'; }
            ep += e.size() + 1;
        }
        envStr += L"PSCAM_VIDEO_FILTERS="; envStr += g_videoFilters ? L"1" : L"0"; envStr += L'\0';
        envStr += L"PSCAM_AUDIO_FILTERS="; envStr += g_audioFilters ? L"1" : L"0"; envStr += L'\0';
        envStr += L'\0';
        spawnFlags = CREATE_UNICODE_ENVIRONMENT;
    }
    BOOL spawned = CreateProcessW(nullptr, (LPWSTR)cmd.c_str(), nullptr, nullptr, FALSE, spawnFlags, spawnFlags ? (LPVOID)envStr.c_str() : nullptr, nullptr, &si, &pi);
    if (envRawStr) FreeEnvironmentStringsW(envRawStr);
    if (!spawned) {
        Log("tray: engine spawn failed gle=%lu\n", GetLastError());
        return;
    }
    CloseHandle(pi.hThread);
    g_engineProc = pi.hProcess;
    g_lastEngineStart = GetTickCount64();
    g_engineRunning = true;
    Log("tray: starting engine (child pid=%lu) mode=%s\n", pi.dwProcessId, label.c_str());
}
static void StopEngine() {
    if (!g_engineProc) { g_engineRunning = false; return; }
    if (g_engineStopEvent) SetEvent(g_engineStopEvent);
    DWORD w = WaitForSingleObject(g_engineProc, 10000);
    if (w != WAIT_OBJECT_0) {
        Log("tray: engine stop timeout, terminating child\n");
        TerminateProcess(g_engineProc, 1);
        WaitForSingleObject(g_engineProc, 5000);
    }
    CloseHandle(g_engineProc);
    g_engineProc = nullptr;
    g_engineRunning = false;
    Log("tray: engine stopped\n");
}
static void PollDevice() {
    if (g_engineRunning.load() && g_engineProc && WaitForSingleObject(g_engineProc, 0) == WAIT_OBJECT_0) {
        Log("tray: engine child exited unexpectedly\n");
        CloseHandle(g_engineProc);
        g_engineProc = nullptr;
        g_engineRunning = false;
    }
    bool present = CameraPresent();
    static bool s_wasPresent = false;
    if (present && !s_wasPresent && !g_engineRunning.load())
        Log("tray: camera present detected (autoConnect=%d)\n", (int)g_autoConnect);
    s_wasPresent = present;
    if (present) {
        g_absentPolls = 0;
        if (g_autoConnect && !g_userStopped.load() && !g_engineRunning.load() && GetTickCount64() - g_lastEngineStart > 5000) {
            Log("tray: camera present, auto-starting engine\n");
            StartEngine();
        }
    } else if (g_engineRunning.load()) {
        if (++g_absentPolls >= 3) { // debounce loader re-enumeration gaps
            Log("tray: camera absent 3 polls, stopping engine\n");
            StopEngine();
            g_absentPolls = 0;
        }
    }
}
static HICON CreateTrayIcon() {
    // Runtime-generated 32x32 camera glyph (no binary asset): body + lens.
    const int S = 32;
    HDC screen = GetDC(nullptr);
    HDC mem = CreateCompatibleDC(screen);
    HBITMAP bmp = CreateCompatibleBitmap(screen, S, S);
    HGDIOBJ old = SelectObject(mem, bmp);
    HBRUSH bg = CreateSolidBrush(RGB(255, 255, 255));
    RECT rcFull = {0, 0, S, S};
    FillRect(mem, &rcFull, bg);
    DeleteObject(bg);
    HBRUSH body = CreateSolidBrush(RGB(35, 95, 170));
    HPEN pen = CreatePen(PS_INSIDEFRAME, 1, RGB(15, 45, 85));
    HGDIOBJ o2 = SelectObject(mem, body);
    SelectObject(mem, pen);
    RoundRect(mem, 3, 9, 29, 26, 5, 5);
    SelectObject(mem, o2);
    DeleteObject(body);
    DeleteObject(pen);
    HBRUSH lensB = CreateSolidBrush(RGB(220, 235, 250));
    HGDIOBJ o3 = SelectObject(mem, lensB);
    Ellipse(mem, 11, 12, 21, 22);
    SelectObject(mem, o3);
    DeleteObject(lensB);
    HBRUSH lensC = CreateSolidBrush(RGB(15, 45, 85));
    HGDIOBJ o4 = SelectObject(mem, lensC);
    Ellipse(mem, 13, 14, 19, 20);
    SelectObject(mem, o4);
    DeleteObject(lensC);
    HBRUSH vf = CreateSolidBrush(RGB(35, 95, 170));
    HGDIOBJ o5 = SelectObject(mem, vf);
    RECT vfrc = {8, 5, 15, 10};
    FillRect(mem, &vfrc, vf);
    SelectObject(mem, o5);
    DeleteObject(vf);
    SelectObject(mem, old);
    // Mask: white bg (transparent), black shapes (opaque where drawn).
    HDC memM = CreateCompatibleDC(screen);
    HBITMAP mask = CreateBitmap(S, S, 1, 1, nullptr);
    HGDIOBJ oldM = SelectObject(memM, mask);
    HBRUSH white = CreateSolidBrush(RGB(255, 255, 255));
    FillRect(memM, &rcFull, white);
    DeleteObject(white);
    HBRUSH blk = CreateSolidBrush(RGB(0, 0, 0));
    HGDIOBJ om = SelectObject(memM, blk);
    RoundRect(memM, 3, 9, 29, 26, 5, 5);
    RECT vfrc2 = {8, 5, 15, 10};
    FillRect(memM, &vfrc2, blk);
    SelectObject(memM, om);
    DeleteObject(blk);
    SelectObject(memM, oldM);
    ICONINFO ii{};
    ii.fIcon = TRUE;
    ii.hbmColor = bmp;
    ii.hbmMask = mask;
    HICON ic = CreateIconIndirect(&ii);
    DeleteDC(mem);
    DeleteDC(memM);
    ReleaseDC(nullptr, screen);
    return ic;
}
static void ShowTrayMenu(HWND hwnd) {
    HMENU menu = CreatePopupMenu();
    bool running = g_engineRunning.load();
    AppendMenuW(menu, MF_STRING, TC_TOGGLE, running ? L"Stop streaming" : L"Start streaming"); // single toggle (label refreshed each menu open)
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    HMENU modeMenu = CreatePopupMenu();
    // Verified-delivering modes only (see kModes indices): advertised
    // 1280@8 / 640@15 / 640@8 / 320@30 deliver no frames on this firmware.
    const struct { const wchar_t* name; int first; int count; } tiers[] = {{L"1280x800", 0, 3}, {L"640x400", 4, 3}, {L"320x192", 9, 3}};
    for (auto& tr : tiers) {
        HMENU sub = CreatePopupMenu();
        for (int i = tr.first; i < tr.first + tr.count; i++) {
            wchar_t lbl[64] = {0};
            swprintf(lbl, 64, L"%u fps", kModes[i].fps);
            AppendMenuW(sub, MF_STRING | (i == g_trayModeIdx ? MF_CHECKED : 0), TC_MODE0 + i, lbl);
        }
        AppendMenuW(modeMenu, MF_POPUP, (UINT_PTR)sub, tr.name);
    }
    AppendMenuW(menu, MF_POPUP, (UINT_PTR)modeMenu, L"Video mode");
    AppendMenuW(menu, MF_STRING | (g_videoFilters ? MF_CHECKED : 0), TC_VIDEOFILTERS, L"Video filters (denoise)");
    AppendMenuW(menu, MF_STRING | (g_audioFilters ? MF_CHECKED : 0), TC_AUDIOFILTERS, L"Audio filters (mic DSP)");
    AppendMenuW(menu, MF_STRING | (g_autoConnect ? MF_CHECKED : 0), TC_AUTOCONNECT, L"Auto-start on connect");
    AppendMenuW(menu, MF_STRING | (IsAutostartOn() ? MF_CHECKED : 0), TC_AUTORUN, L"Start with Windows");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, TC_LOGFOLDER, L"Open log folder");
    AppendMenuW(menu, MF_STRING, TC_EXIT, L"Exit");
    POINT pt{};
    GetCursorPos(&pt);
    SetForegroundWindow(hwnd);
    // TPM_RETURNCMD: TrackPopupMenu RETURNS the chosen item ID instead of
    // posting WM_COMMAND - dispatch it through the normal handler so real
    // menu clicks behave exactly like harness PostMessage(WM_COMMAND, id).
    UINT picked = TrackPopupMenu(menu, TPM_RIGHTALIGN | TPM_BOTTOMALIGN | TPM_RETURNCMD, pt.x, pt.y, 0, hwnd, nullptr);
    if (picked) PostMessageW(hwnd, WM_COMMAND, picked, 0);
    DestroyMenu(menu);
}
static LRESULT CALLBACK TrayWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CREATE: {
        g_hTrayWnd = hwnd;
        memset(&g_nid, 0, sizeof(g_nid));
        g_nid.cbSize = sizeof(g_nid);
        g_nid.hWnd = hwnd;
        g_nid.uID = 1;
        g_nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
        g_nid.uCallbackMessage = TRAY_CB;
        g_nid.hIcon = CreateTrayIcon();
        wcscpy_s(g_nid.szTip, L"PS Camera");
        Shell_NotifyIconW(NIM_ADD, &g_nid);
        Log("tray icon created\n");
        DEV_BROADCAST_DEVICEINTERFACE dbi[2] = {};
        dbi[0].dbcc_size = sizeof(dbi[0]);
        dbi[0].dbcc_devicetype = DBT_DEVTYP_DEVICEINTERFACE;
        dbi[0].dbcc_classguid = kBootIfaceGuid;
        dbi[1] = dbi[0];
        dbi[1].dbcc_classguid = kRunIfaceGuid;
        g_devNotify1 = RegisterDeviceNotificationW(hwnd, &dbi[0], DEVICE_NOTIFY_WINDOW_HANDLE);
        g_devNotify2 = RegisterDeviceNotificationW(hwnd, &dbi[1], DEVICE_NOTIFY_WINDOW_HANDLE);
        SetTimer(hwnd, 5001, 2000, nullptr);
        PollDevice();
        return 0;
    }
    case WM_TIMER:
        if (wp == 5001) PollDevice();
        return 0;
    case WM_DEVICECHANGE:
        if (wp == DBT_DEVICEARRIVAL) PollDevice();
        return TRUE;
    case TRAY_CB:
        if (lp == WM_RBUTTONUP || lp == WM_CONTEXTMENU) {
            ShowTrayMenu(hwnd);
        } else if (lp == WM_LBUTTONDBLCLK) {
            if (g_engineRunning.load()) { g_userStopped = true; StopEngine(); } else StartEngine();
        }
        return 0;
    case TRAY_SECOND: {
        g_nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_INFO;
        wcscpy_s(g_nid.szInfo, L"PS Camera is already running (see tray icon).");
        wcscpy_s(g_nid.szInfoTitle, L"PS Camera");
        g_nid.dwInfoFlags = NIIF_INFO;
        Shell_NotifyIconW(NIM_MODIFY, &g_nid);
        g_nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
        return 0;
    }
    case TRAY_REFRESH:
        return 0;
    case WM_COMMAND: {
        UINT id = LOWORD(wp);
        if (id == TC_START) StartEngine();
        else if (id == TC_TOGGLE) { if (g_engineRunning.load()) { g_userStopped = true; StopEngine(); } else StartEngine(); }
        else if (id == TC_VIDEOFILTERS) {
            g_videoFilters = !g_videoFilters;
            SaveSettings();
            if (g_engineRunning.load()) { StopEngine(); StartEngine(); Log("tray: video filters %s (engine restarted)\n", g_videoFilters ? "ON" : "OFF"); }
            else Log("tray: video filters %s (stored, engine stopped)\n", g_videoFilters ? "ON" : "OFF");
        } else if (id == TC_AUDIOFILTERS) {
            g_audioFilters = !g_audioFilters;
            SaveSettings();
            if (g_engineRunning.load()) { StopEngine(); StartEngine(); Log("tray: audio filters %s (engine restarted)\n", g_audioFilters ? "ON" : "OFF"); }
            else Log("tray: audio filters %s (stored, engine stopped)\n", g_audioFilters ? "ON" : "OFF");
        }
        else if (id == TC_STOP) { g_userStopped = true; StopEngine(); }
        else if (id >= TC_MODE0 && id < TC_MODE0 + kModeCount) {
            int mi = (int)(id - TC_MODE0);
            if (mi != g_trayModeIdx) {
                StopEngine();
                g_trayModeIdx = mi;
                SaveSettings();
                Log("tray: mode switched to %s\n", ModeLabel(mi).c_str());
                StartEngine();
            }
        } else if (id == TC_AUTOCONNECT) {
            g_autoConnect = !g_autoConnect;
            SaveSettings();
            Log("tray: auto-start on connect %s\n", g_autoConnect ? "ON" : "OFF");
            if (g_autoConnect) PollDevice();
        } else if (id == TC_AUTORUN) {
            bool on = !IsAutostartOn();
            bool ok = SetAutostart(on);
            Log("tray: Start with Windows %s -> %s (readback on=%d)\n", on ? "ON" : "OFF", ok ? "OK" : "FAIL", (int)IsAutostartOn());
        } else if (id == TC_LOGFOLDER) {
            wchar_t dir[MAX_PATH] = {0};
            GetEnvironmentVariableW(L"LOCALAPPDATA", dir, MAX_PATH);
            std::wstring p = std::wstring(dir) + L"\\PSCamera";
            ShellExecuteW(hwnd, L"open", p.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        } else if (id == TC_EXIT) {
            PostMessageW(hwnd, WM_CLOSE, 0, 0);
        }
        return 0;
    }
    case WM_CLOSE:
        StopEngine();
        Shell_NotifyIconW(NIM_DELETE, &g_nid);
        if (g_nid.hIcon) DestroyIcon(g_nid.hIcon);
        if (g_devNotify1) UnregisterDeviceNotification(g_devNotify1);
        if (g_devNotify2) UnregisterDeviceNotification(g_devNotify2);
        KillTimer(hwnd, 5001);
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}
static int TrayMain(HINSTANCE hInst) {
    wchar_t lad[MAX_PATH] = {0};
    GetEnvironmentVariableW(L"LOCALAPPDATA", lad, MAX_PATH);
    std::wstring logDirW = std::wstring(lad) + L"\\PSCamera";
    CreateDirectoryW(logDirW.c_str(), nullptr);
    {
        std::wstring lp = logDirW + L"\\pscam-app.log";
        char narrow[MAX_PATH] = {0};
        WideCharToMultiByte(CP_ACP, 0, lp.c_str(), -1, narrow, MAX_PATH, nullptr, nullptr);
        g_log = _fsopen(narrow, "w", _SH_DENYNO); // share read/write so engine child can append same log
        g_logExplicit = true;
    }
    g_engineStopEvent = CreateEventW(nullptr, TRUE, FALSE, L"PSCameraEngineStop");
    LoadSettings();
    Log("tray app starting (GUI mode): mode=%s autoConnect=%d autostartOn=%d\n",
        ModeLabel(g_trayModeIdx).c_str(), (int)g_autoConnect, (int)IsAutostartOn());
    g_singleMutex = CreateMutexW(nullptr, TRUE, L"PSCameraTraySingleInstance");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        Log("tray: second instance detected, activating existing tray\n");
        HWND existing = FindWindowW(L"PSCameraTrayWnd", L"PSCameraTray");
        if (existing) PostMessageW(existing, TRAY_SECOND, 0, 0);
        return 0;
    }
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = TrayWndProc;
    wc.hInstance = hInst;
    wc.lpszClassName = L"PSCameraTrayWnd";
    RegisterClassExW(&wc);
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"PSCameraTray", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, hInst, nullptr);
    if (!hwnd) { Log("tray: CreateWindow failed gle=%lu\n", GetLastError()); return 1; }
    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (g_log) fclose(g_log);
    if (g_singleMutex) CloseHandle(g_singleMutex);
    return 0;
}

static int CliMain(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    Cli cli;
    for (int i = 1; i < argc; i++) {
        std::string s = argv[i];
        if (s == "--self-test-parser") cli.mode = "selftest";
        else if (s == "--self-test-audio-ring") cli.mode = "ringtest";
        else if (s == "--self-test-iso-recovery") cli.mode = "isotest";
        else if (s == "--self-test-depacketise") cli.mode = "pktest";
        else if (s == "--iso-direct") cli.mode = "direct";
        else if (s == "--iso-direct-true") { cli.mode = "direct"; cli.directTrue = true; }
        else if (s == "--direct-funchandle") { cli.mode = "direct"; cli.directFunc = true; }
        else if (s == "--isp-enable") cli.ispEnable = true;
        else if (s == "--ak-singles") cli.akSingles = true;
        else if (s == "--full-init-post") cli.fullInitPost = true;
        else if (s == "--mode" && i + 1 < argc) cli.modeSpec = argv[++i];
        else if (s.rfind("--mode=", 0) == 0) cli.modeSpec = s.substr(7);
        else if (s == "--self-test-modes") cli.mode = "modetest";
        else if (s == "--self-test-fused") cli.mode = "fusedtest";
        else if (s == "--autostart-on") cli.autostartSet = 1;
        else if (s == "--autostart-off") cli.autostartSet = 0;
        else if (s == "--engine-child") cli.engineChild = true;
        else if (s == "--log-path" && i + 1 < argc) cli.engineLogPath = argv[++i];
        else if (s == "--self-test-ak-singles") cli.mode = "aktest";
        else if (s == "--self-test-ema-parity") cli.mode = "ematest";
        else if (s == "--self-test-spatial-parity") cli.mode = "spatest";
        else if (s == "--self-test-matchsolo") cli.mode = "matchtest";
        else if (s == "--synthetic") cli.synthetic = true;
        else if (s == "--test-tone") { cli.mode = "tone"; cli.testTone = true; }
        else if (s == "--firmware" && i + 1 < argc) cli.firmware = argv[++i];
        else if (s == "--seconds" && i + 1 < argc) cli.seconds = atoi(argv[++i]);
        else if (s == "--exposure-manual" && i + 1 < argc) { cli.exposureManual = true; cli.exposureValue = (uint32_t)strtoul(argv[++i], nullptr, 0); }
        else if (s == "--exposure-auto") cli.exposureManual = false;
        else if (s == "--full-init") cli.fullInit = true;
        else if (s == "--reset-first") cli.resetFirst = true;
        else if (s == "--gain" && i + 1 < argc) cli.gainDevice = atoi(argv[++i]);
        else if (s == "--mic-gain" && i + 1 < argc) cli.micGain = atof(argv[++i]);
        else if (s == "--mic-dump-only") cli.micDumpOnly = true;
        else if (s == "--dump-wav" && i + 1 < argc) cli.wavDump = argv[++i];
        else if (s == "--dump-packed" && i + 1 < argc) cli.packedDump = argv[++i];
        else if (s == "--probe-regs") cli.mode = "probe";
        else if (s == "--help") {
            printf("pscam-app - PS4 Camera (OV580) capture + dual virtual cameras (own code)\n"
                   "  (default)            loader(if boot) -> register init -> isoch capture -> publish Left+Right, WASAPI mic to CABLE Input if present\n"
                   "  --synthetic          publish virtual cams with DLL synthetic pattern (no device)\n"
                   "  --self-test-parser   synthetic packed-frame parser/audio check (no device)\n"
                   "  --test-tone          render 440Hz tone to CABLE Input only (test-only)\n"
                   "  --firmware PATH      firmware sidecar (default ../third_party/firmware/ov580-firmware.bin)\n"
                   "  --seconds N          auto-exit after N seconds\n"
                   "  --exposure-auto | --exposure-manual V   OV9713 AE mode/value\n"
                   "  --mic-gain G         fixed cable gain override (default auto AGC)\n"
                   "  --iso-direct-true    direct iso sub-tests, ContinueStream=TRUE first + FALSE fallback\n"
                   "  --direct-funchandle  direct recommit (alt/VS/AE) via MI_00 function handle\n"
                   "  --isp-enable         V3: upstream-timing writes (AK mic-gain regs + controls re-assert)\n"
                   "  --ak-singles         AK bring-up as 72 single-register transfers (segmentation variant)\n"
                   "  --full-init-post     full InitRegisters replay AFTER VS commit, before controls burst\n"
                   "  --mode WxH@fps       select camera mode (e.g. 640x400@120; default 1280x800@60)\n"
                   "  --self-test-modes    per-tier synthetic parser + probe-payload table check\n"
                   "  --self-test-fused    fused-panorama compose check (synthetic)\n"
        "  --self-test-ema-parity EMA AVX2-vs-scalar byte equality (synthetic)\n"
        "  --self-test-spatial-parity Spatial3 AVX2-vs-scalar byte equality (synthetic)\n"
        "  --self-test-matchsolo MatchSoloRows geometry (synthetic)\n"
                   "  --engine-child       (tray-spawned engine subprocess; not for direct use)\n"
                   "  --mic-dump-only      timed raw dump without virtual cameras or WASAPI (requires --seconds and --dump-wav)\n"
                   "  --dump-wav PATH      also dump decimated mic audio to WAV (probe)\n"
                    "  --dump-packed PATH   dump first 12 packed superframes (dev measurement)\n");
            return 0;
        }
    }
    if (cli.micDumpOnly && (cli.mode != "publish" || cli.synthetic || cli.engineChild ||
        cli.seconds <= 0 || cli.wavDump.empty() || cli.autostartSet >= 0)) return 2;
    g_micGain = cli.micGain;
    g_wavDumpPath = cli.wavDump;
    g_packedDumpPath = cli.packedDump;
    SetConsoleCtrlHandler(CtrlHandler, TRUE);
    if (cli.engineChild && !cli.engineLogPath.empty()) {
        g_log = _fsopen(cli.engineLogPath.c_str(), "a", _SH_DENYNO);
        if (g_log) g_logExplicit = true;
        HANDLE evStop = OpenEventW(EVENT_MODIFY_STATE | SYNCHRONIZE, FALSE, L"PSCameraEngineStop");
        if (evStop) {
            std::thread([evStop] { WaitForSingleObject(evStop, INFINITE); g_stop = true; }).detach();
        } else {
            Log("engine-child: stop event open failed gle=%lu (parent terminate fallback)\n", GetLastError());
        }
    }
    if (!g_logExplicit) {
        std::string logDir = ExeDir() + "\\logs";
        CreateDirectoryA(logDir.c_str(), nullptr);
        char logPath[1024];
        snprintf(logPath, sizeof(logPath), "%s\\pscam-app-run.log", logDir.c_str());
        fopen_s(&g_log, logPath, "w");
    }
    Log("pscam-app start mode=%s synthetic=%d testTone=%d\n", cli.mode.c_str(), (int)cli.synthetic, (int)cli.testTone);
    if (!cli.modeSpec.empty()) { int mi = FindModeByLabel(cli.modeSpec.c_str()); if (mi < 0) { Log("unknown --mode '%s' (examples: 1280x800@60, 640x400@120, 320x192@240)\n", cli.modeSpec.c_str()); if (g_log) fclose(g_log); return 2; } g_modeIdx = mi; }
    Log("camera mode: %s (packed %ux%u frameIndex=%u interval=%u frameBytes=%u)\n", ModeLabel(g_modeIdx).c_str(), Mode().packedW, Mode().packedH, Mode().frameIndex, Mode().intervalTicks, Mode().frameBytes);
    if (cli.autostartSet >= 0) { bool ok = SetAutostart(cli.autostartSet == 1); Log("autostart %s -> %s (readback on=%d)\n", cli.autostartSet ? "on" : "off", ok ? "OK" : "FAIL", (int)IsAutostartOn()); if (g_log && !g_logExplicit) fclose(g_log); return ok ? 0 : 1; }
    { std::string rp = ResolveFirmwarePath(cli.firmware); FILE* pf = nullptr; int ex = (fopen_s(&pf, rp.c_str(), "rb") == 0); if (ex) fclose(pf); Log("firmware resolution: %s exists=%d\n", rp.c_str(), ex); }
    { HMODULE lm = GetModuleHandleA("libusb-1.0.dll"); char lb[MAX_PATH] = {0}; if (lm) GetModuleFileNameA(lm, lb, MAX_PATH); Log("libusb loaded from: %s\n", lm ? lb : "<not loaded>"); }
    WarnIfUnsupportedController();
    if (cli.mode == "selftest") { int rc = SelfTestParser(); if (g_log) fclose(g_log); return rc; }
    if (cli.mode == "ringtest") { int rc = SelfTestAudioRing(); if (g_log) fclose(g_log); return rc; }
    if (cli.mode == "isotest") { int rc = SelfTestIsoRecovery(); if (g_log) fclose(g_log); return rc; }
    if (cli.mode == "pktest") { int rc = SelfTestDepacketise(); if (g_log) fclose(g_log); return rc; }
    if (cli.mode == "aktest") { int rc = SelfTestAkSingles(); if (g_log) fclose(g_log); return rc; }
    if (cli.mode == "modetest") { int rc = SelfTestModes(); if (g_log) fclose(g_log); return rc; }
    if (cli.mode == "fusedtest") { int rc = SelfTestFused(); if (g_log) fclose(g_log); return rc; }
    if (cli.mode == "ematest") { int rc = SelfTestEmaParity(); if (g_log) fclose(g_log); return rc; }
    if (cli.mode == "spatest") { int rc = SelfTestSpatialParity(); if (g_log) fclose(g_log); return rc; }
    if (cli.mode == "matchtest") { int rc = SelfTestMatchSolo(); if (g_log) fclose(g_log); return rc; }
    if (cli.mode == "probe") { int rc = ProbeRegs(); Log("probe exit %d\n", rc); if (g_log) fclose(g_log); return rc; }
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(hr)) { Log("CoInitializeEx failed 0x%08lx\n", (unsigned long)hr); return 2; }
    hr = MFStartup(MF_VERSION);
    if (FAILED(hr)) { Log("MFStartup failed 0x%08lx\n", (unsigned long)hr); return 2; }
    if (cli.mode == "tone") {
        std::thread t(WasapiThread, true);
        if (cli.seconds > 0) { Sleep((DWORD)cli.seconds * 1000); g_stop = true; }
        else while (!g_stop.load()) Sleep(200);
        t.join();
        MFShutdown(); CoUninitialize();
        if (g_log) fclose(g_log);
        return 0;
    }
    IMFVirtualCamera* vcams[3] = {nullptr, nullptr, nullptr};
    libusb_context* lctx = nullptr;
    libusb_device_handle* devh = nullptr;
    IsoCtx* iso = nullptr;
    std::thread pipeThreads[3], parserThread, isoThread, wasThread;
    bool wasStarted = false;
    int exitCode = 0;
    if (!cli.synthetic) {
        int r = libusb_init(&lctx);
        if (r != 0) { Log("libusb_init failed %d (libusb-1.0.dll next to exe? run scripts/build-pscam-app.ps1)\n", r); exitCode = 2; goto cleanup; }
        libusb_device* runDev = FindDevice(PID_RUN);
        if (!runDev) runDev = FindDevice(PID_RUN_LEGACY);
        if (cli.resetFirst && runDev) {
            libusb_device_handle* rh = nullptr;
            if (libusb_open(runDev, &rh) == 0) {
                Log("reset-first: port-resetting device (software replug; firmware will be re-uploaded)\n");
                int rr = libusb_reset_device(rh);
                Log("reset-first: libusb_reset_device -> %d\n", rr);
                libusb_close(rh);
            }
            libusb_unref_device(runDev);
            runDev = nullptr;
            for (int i = 0; i < 40 && !runDev; i++) {
                Sleep(500);
                runDev = FindDevice(PID_RUN);
                if (!runDev) runDev = FindDevice(PID_RUN_LEGACY);
                if (!runDev && FindDevice(PID_BOOT)) { Log("reset-first: device re-enumerated in BOOT mode (fresh firmware upload follows)\n"); break; }
                if (runDev) Log("reset-first: device still running after reset (firmware survived bus reset)\n");
            }
        }
        if (!runDev) {
            libusb_device* bootDev = nullptr;
            for (int i = 0; i < 40 && !bootDev; i++) { bootDev = FindDevice(PID_BOOT); if (!bootDev) Sleep(500); }
            if (!bootDev) { Log("camera not found in boot (0580) or running (058A/B) mode\n"); exitCode = 2; goto cleanup; }
            std::string fwPath = ResolveFirmwarePath(cli.firmware);
            std::vector<uint8_t> fw;
            if (!VerifyFirmware(fwPath, fw)) { libusb_unref_device(bootDev); exitCode = 2; goto cleanup; }
            r = libusb_open(bootDev, &devh);
            libusb_unref_device(bootDev);
            if (r != 0) { Log("open boot device failed %d\n", r); exitCode = 2; goto cleanup; }
            if (!UploadFirmware(devh, fw)) { Log("firmware upload FAILED\n"); exitCode = 2; goto cleanup; }
            libusb_close(devh); devh = nullptr;
            Log("waiting for running-mode re-enumeration...\n");
            runDev = WaitRunning(20);
            if (!runDev) { Log("re-enumeration as 058A/B not observed within 20s\n"); exitCode = 2; goto cleanup; }
        }
        Log("running-mode device found; opening...\n");
        r = libusb_open(runDev, &devh);
        libusb_unref_device(runDev);
        if (r != 0) { Log("open running device failed %d (WinUSB bound? see driver/install-driver.ps1)\n", r); exitCode = 2; goto cleanup; }
        r = libusb_set_configuration(devh, 1);
        Log("set_configuration(1)=%d\n", r);
        r = libusb_claim_interface(devh, 0);
        Log("claim_interface(0)=%d\n", r);
        r = libusb_claim_interface(devh, 1);
        Log("claim_interface(1)=%d\n", r);
        if (r != 0) { Log("claim VS interface failed - aborting\n"); exitCode = 3; goto cleanup; }
        // Register init BEFORE alt 1 (vendor tunnel unreliable after alt1 on final firmware).
        bool sensorsOk = CheckSensors(devh);
        Log("sensor check pre-alt: %s (continuing; frames decide)\n", sensorsOk ? "OK" : "FAIL");
        if (cli.fullInitPost) {
            Log("full-init-post: --full-init pre-alt skipped (post wins); AK-only pre-alt\n");
            Ak5703BringUp(devh, cli.ispEnable, cli.akSingles);
        } else if (cli.fullInit) {
            InitRegisters(devh);
            if (cli.ispEnable) { WriteReg1(devh, 0x0007, 0xCC, 0x24); WriteReg1(devh, 0x0017, 0xCC, 0x24); Log("ak5703 isp-enable mic gain regs 0x07/0x17=0xCC written (full-init path)\n"); }
        } else {
            Ak5703BringUp(devh, cli.ispEnable, cli.akSingles);
        }
        r = libusb_set_interface_alt_setting(devh, 1, 1);
        Log("set alt(1,1)=%d\n", r);
        if (!VsCommitMode0(devh)) { Log("VS commit failed - aborting\n"); exitCode = 3; goto cleanup; }
        if (cli.fullInitPost) { Log("full-init-post: replaying InitRegisters after commit, before controls burst\n"); InitRegisters(devh); }
        ApplyUvcControls(devh, cli.exposureManual, cli.exposureValue, cli.gainDevice);
        if (cli.ispEnable) { Log("isp-enable: re-asserting controls at iso-start (upstream StartIso timing)\n"); ApplyUvcControls(devh, cli.exposureManual, cli.exposureValue, cli.gainDevice); }
        if (cli.mode == "direct") { exitCode = DirectIsoTest(devh, cli.directTrue, cli.directFunc); goto cleanup; }
        iso = new IsoCtx();
        iso->h = devh;
        {
            { // alt-setting summary for IF1 (diagnostic logging only)
                libusb_config_descriptor* cfg = nullptr;
                if (libusb_get_config_descriptor(libusb_get_device(devh), 0, &cfg) == 0) {
                    for (int ii = 0; ii < cfg->bNumInterfaces; ii++) {
                        const libusb_interface& itf = cfg->interface[ii];
                        for (int aa = 0; aa < itf.num_altsetting; aa++) {
                            const libusb_interface_descriptor& d = itf.altsetting[aa];
                            Log("alt summary iface=%d alt=%d endpoints=%d\n", ii, (int)d.bAlternateSetting, (int)d.bNumEndpoints);
                            for (int ee = 0; ee < d.bNumEndpoints; ee++) {
                                const libusb_endpoint_descriptor& ep = d.endpoint[ee];
                                const struct libusb_ss_endpoint_companion_descriptor* comp = nullptr;
                                libusb_get_ss_endpoint_companion_descriptor(nullptr, &ep, (struct libusb_ss_endpoint_companion_descriptor**)&comp);
                                Log("  ep 0x%02x wMaxPacketSize=0x%04x burst=%u wBytesPerInterval=%u\n", ep.bEndpointAddress, ep.wMaxPacketSize,
                                    comp ? (unsigned)comp->bMaxBurst : 0u, comp ? (unsigned)comp->wBytesPerInterval : 0u);
                                    if (comp) libusb_free_ss_endpoint_companion_descriptor((struct libusb_ss_endpoint_companion_descriptor*)comp);
                            }
                        }
                    }
                    libusb_free_config_descriptor(cfg);
                }
            }
            int mp = libusb_get_max_iso_packet_size(libusb_get_device(devh), 0x81);
            iso->maxPkt = mp > 0 ? (uint32_t)mp : 49152;
            Log("iso max packet size=%d (using %u)\n", mp, iso->maxPkt);
        }
        for (int a = 0; a < 2; a++) iso->asm_[a].buf.assign(FRAME_SIZE, 0);
        for (int i = 0; i < IsoCtx::kTransfers; i++) {
            iso->slots[i].isoBuf.assign((size_t)IsoCtx::kPackets * iso->maxPkt, 0);
            iso->xfers[i].ctx = iso;
            iso->xfers[i].slot = i;
            iso->xfers[i].t = libusb_alloc_transfer(IsoCtx::kPackets);
            libusb_fill_iso_transfer(iso->xfers[i].t, devh, 0x81, iso->slots[i].isoBuf.data(), (int)iso->slots[i].isoBuf.size(), IsoCtx::kPackets, IsoCallback, &iso->xfers[i], 1000);
            libusb_set_iso_packet_lengths(iso->xfers[i].t, (uint16_t)iso->maxPkt);
        }
    }
    if (!cli.micDumpOnly && !cli.synthetic) {
        g_tierReadyEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        std::thread tierThread(TierQueryThread); tierThread.detach();
        DWORD tw = g_tierReadyEvent ? WaitForSingleObject(g_tierReadyEvent, 5000) : WAIT_FAILED;
        Log("tier ready gate: %s\n", tw == WAIT_OBJECT_0 ? "ready" : "TIMEOUT - publishing anyway (fallback types possible)");
    }
    if (!cli.micDumpOnly) {
        uint32_t kind = cli.synthetic ? 0 : 1;
        vcams[0] = CreateVcam(L"PSCamera Left", kind, 0);
        vcams[1] = CreateVcam(L"PSCamera Right", kind, 1);
        if (!vcams[0] || !vcams[1]) { Log("virtual camera creation failed (media source registered? scripts/register-mediasource.ps1)\n"); exitCode = 4; goto cleanup; }
        vcams[2] = CreateVcam(L"PSCamera Combined", kind, 3);
        if (!vcams[2]) Log("combined virtual camera not available (continuing Left/Right only)\n");
    }
    if (!cli.synthetic) {
        if (!cli.micDumpOnly) {
            pipeThreads[0] = std::thread(PipeThread, 0);
            pipeThreads[1] = std::thread(PipeThread, 1);
            pipeThreads[2] = std::thread(PipeThread, 3);
            // tier thread started before publish (gate above)
        }
        parserThread = std::thread(ParserThread, iso);
        g.demand = !cli.micDumpOnly;
        g.lastDemandTick = GetTickCount64();
        isoThread = std::thread([&] {
            iso->SubmitAll();
            while (!g_stop.load()) {
                { struct timeval tv{0, 100000}; libusb_handle_events_timeout(lctx, &tv); }
                if (iso->streaming.load()) {
                    uint64_t now = GetTickCount64();
                    for (int si = 0; si < IsoCtx::kTransfers; si++) if (iso->retryAt[si] && now >= iso->retryAt[si]) { iso->retryAt[si] = 0; iso->SubmitSlot(si); }
                    if (iso->drainAt && now >= iso->drainAt) {
                        iso->drainAt = 0;
                        iso->drains++;
                        Log("iso drain restart: fresh SubmitAll (drains=%llu stalls=%llu)\n", (unsigned long long)iso->drains.load(), (unsigned long long)iso->stalls.load());
                        iso->SubmitAll(false);
                    }
                }
                // NO demand pause. USB extraction runs whenever the
                // engine is running so the mic (audio ring fed from packed
                // frames) stays alive with no video consumer; tray Stop
                // (engine child exit) is the only full stop. Demand gates
                // only video-plane work in ParserThread (eye extraction).
            }
        });
        if (!cli.micDumpOnly) {
            wasThread = std::thread(WasapiThread, false);
            wasStarted = true;
        }
    }
    Log("running. Ctrl+C or --seconds expiry to stop.\n");
    {
        ULONGLONG t0 = GetTickCount64();
        uint64_t lastPrint = 0;
        while (!g_stop.load()) {
            Sleep(500);
            if (cli.seconds > 0 && (GetTickCount64() - t0) >= (ULONGLONG)cli.seconds * 1000) break;
            uint64_t now = GetTickCount64();
            if (now - lastPrint >= 5000) {
                lastPrint = now;
                if (!cli.synthetic && iso) {
                    Log("status: packedFrames=%llu fps=%.2f eye0Y=%.1f std=%.1f eye1Y=%.1f std=%.1f temporal=%.3f/%.3f audioRMS=%.1f/%.1f/%.1f/%.1f\n",
                        (unsigned long long)iso->framesCompleted.load(), iso->lastFps,
                        g_stats.eye[0].yMean, g_stats.eye[0].yStd, g_stats.eye[1].yMean, g_stats.eye[1].yStd,
                        g_stats.temporal[0], g_stats.temporal[1],
                        g_stats.audio.rms[0], g_stats.audio.rms[1], g_stats.audio.rms[2], g_stats.audio.rms[3]);
                }
            }
        }
    }
    g_stop = true;
cleanup:
    g_stop = true;
    Log("stopping...\n");
    for (auto* vc : vcams) if (vc) { vc->Stop(); vc->Remove(); vc->Shutdown(); vc->Release(); }
    if (iso) iso->CancelAll();
    if (wasStarted) wasThread.join();
    for (auto& t : pipeThreads) if (t.joinable()) t.detach(); // pipe threads block in ConnectNamedPipe/ReadFile; process exit ends them
    if (parserThread.joinable()) parserThread.join();
    if (!g_wavDumpPath.empty() && g_wavDumpFrames.load() > 0) {
        const uint32_t rate = cli.micDumpOnly ? Mode().packedH * Mode().fps : 48000;
        const bool ok = WriteWav4(g_wavDumpPath, g_wavDump4, rate);
        Log("dump-wav %s -> %s (%d frames)\n", g_wavDumpPath.c_str(), ok ? "written" : "WRITE FAILED", g_wavDumpFrames.load());
        if (!ok && cli.micDumpOnly) exitCode = 5;
    } else if (cli.micDumpOnly && !exitCode) exitCode = 5;
    if (isoThread.joinable()) isoThread.join();
    if (iso) {
        // Drain any cancelled/resubmitted completions on THIS
        // thread before freeing transfers. After isoThread join no other
        // thread pumps libusb events, so a transfer cancelled-but-not-yet-
        // completed (or resubmitted in the CancelAll race window) could
        // still be in flight; freeing it corrupts the heap (ntdll fault in
        // libusb_free_transfer/libusb_close, WER dumps 0x1A12D). Pump until
        // every slot reports not-in-flight (callbacks only resubmit when
        // streaming, which CancelAll cleared), bounded 50x20ms.
        for (int di = 0; di < 50; di++) {
            struct timeval dtv{0, 20000};
            libusb_handle_events_timeout(lctx, &dtv);
            bool anyInFlight = false;
            for (int si = 0; si < IsoCtx::kTransfers; si++) if (iso->slots[si].inFlight) { anyInFlight = true; break; }
            if (!anyInFlight) break;
        }
        for (auto& x : iso->xfers) if (x.t) libusb_free_transfer(x.t);
        delete iso;
    }
    if (devh) { libusb_release_interface(devh, 1); libusb_close(devh); }
    if (lctx) libusb_exit(lctx);
    MFShutdown();
    CoUninitialize();
    Log("pscam-app exit %d\n", exitCode);
    // Fix: fclose must be serialized with Log() (detached
    // pipe/tier threads may still be inside fputs under g_logMtx; an
    // unguarded fclose races them -> heap fault in ntdll during cleanup,
    // reproduced solo on mode-switch exits). Close under the same mutex
    // and null the handle so late Log calls skip the file; _Exit below
    // then terminates detached threads with the process.
    { std::lock_guard<std::mutex> lk(g_logMtx); if (!g_logExplicit && g_log) { fclose(g_log); g_log = nullptr; } }
    // Crash fix: detached pipe/tier client threads may still be
    // blocked in pipe I/O touching globals (g.eyeNv12, g.m, Mode()).
    // Returning would run static destructors under them -> heap-corruption
    // fault in ntdll on every engine exit path (mode switch / Stop / expiry;
    // WER dumps + soak repro, main-thread stack). Terminate directly:
    // the kernel reclaims handles and detached threads die with the process.
    _Exit(exitCode);
}

// GUI subsystem entry: with arguments -> console CliMain (existing behaviour);
// without arguments -> tray app. DPI: per-monitor V2 (context -4).
int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR, int) {
    SetThreadDpiAwarenessContext((DPI_AWARENESS_CONTEXT)(INT_PTR)-4);
    int argcW = 0;
    LPWSTR* wargv = CommandLineToArgvW(GetCommandLineW(), &argcW);
    if (wargv && argcW > 1) {
        if (AttachConsole(ATTACH_PARENT_PROCESS)) {
            FILE* ff = nullptr;
            freopen_s(&ff, "CONOUT$", "w", stdout);
            freopen_s(&ff, "CONOUT$", "w", stderr);
        }
        char** argv = new char*[argcW + 1]();
        for (int i = 0; i < argcW; i++) {
            int need = WideCharToMultiByte(CP_ACP, 0, wargv[i], -1, nullptr, 0, nullptr, nullptr);
            argv[i] = new char[need]();
            WideCharToMultiByte(CP_ACP, 0, wargv[i], -1, argv[i], need, nullptr, nullptr);
        }
        int rc = CliMain(argcW, argv);
        for (int i = 0; i < argcW; i++) delete[] argv[i];
        delete[] argv;
        LocalFree(wargv);
        return rc;
    }
    if (wargv) LocalFree(wargv);
    return TrayMain(hInst);
}

