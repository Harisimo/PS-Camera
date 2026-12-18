// PSCamera custom media source DLL (loaded by Windows Frame Server).
// Own minimal implementation of the IMFVirtualCamera software-source contract:
//   activate factory (IClassFactory -> IMFActivate) -> EyeMediaSource
//   (IMFMediaSourceEx + IMFMediaEventGenerator + IMFGetService + IKsControl)
//   -> EyeStream (IMFMediaStream2 + IMFMediaEventGenerator).
// Kind 0 (synthetic): moving test pattern generated in-process.
// Kind 1 (live): frames pulled from the PSCamera app over a named pipe
// (NV12 at negotiated geometry; synthetic fallback if the app is absent).
// No third-party code. Pattern follows Microsoft's documented custom
// media source contract.
#include "pscam_vcam.h"
#include <mfapi.h>
#include <mfidl.h>
#include <mferror.h>
#include <mfreadwrite.h>
#include <dmksctrl.h>
// PINNAME_VIDEO_CAPTURE (standard DirectShow pin-name GUID, uuids.h value):
static const GUID kPinnameVideoCapture = {0xfb6c4281, 0x0353, 0x11d1, {0x90, 0x5f, 0x00, 0x00, 0xc0, 0xcc, 0x16, 0xba}};
#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <string>

static HMODULE g_hInst = nullptr;
extern "C" BOOL WINAPI DllMain(HMODULE h, DWORD why, LPVOID) { if (why == DLL_PROCESS_ATTACH) g_hInst = h; return TRUE; }
#include <cstring>
#include <vector>
#include <mutex>

static std::atomic<long> g_objects{0};
static std::atomic<long> g_locks{0};

static void Log(const char* fmt, ...) {
    char buf[1024];
    va_list ap; va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    OutputDebugStringA(buf);
}

// ---------------------------------------------------------------- utilities
#ifdef PSCAM_MEDIASOURCE_LOG
static std::mutex g_logMutex;
static void MediaLog(const char* fmt, ...) {
    char buf[1024];
    va_list ap; va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    SYSTEMTIME st; GetLocalTime(&st);
    char line[1200];
    snprintf(line, sizeof(line), "%02d:%02d:%02d.%03d [tid%lu] %s\n", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, GetCurrentThreadId(), buf);
    std::lock_guard<std::mutex> lk(g_logMutex);
    HANDLE hf = CreateFileW(L"C:\\ProgramData\\PSCamera\\mediasource.log", FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hf != INVALID_HANDLE_VALUE) { DWORD wr = 0; WriteFile(hf, line, (DWORD)strlen(line), &wr, nullptr); CloseHandle(hf); }
}
#define MLOG(...) MediaLog(__VA_ARGS__)
#else
#define MLOG(...) ((void)0)
#endif

static HRESULT CopyAttributes(IMFAttributes* src, IMFAttributes** out) {
    if (!src) return E_INVALIDARG;
    IMFAttributes* dst = nullptr;
    HRESULT hr = MFCreateAttributes(&dst, 16);
    if (FAILED(hr)) return hr;
    UINT32 n = 0;
    src->GetCount(&n);
    for (UINT32 i = 0; i < n; i++) {
        GUID key{};
        PROPVARIANT v;
        PropVariantInit(&v);
        if (SUCCEEDED(src->GetItemByIndex(i, &key, &v))) {
            dst->SetItem(key, v);
            PropVariantClear(&v);
        }
    }
    *out = dst;
    return S_OK;
}

static void FillNv12Synthetic(BYTE* nv12, UINT32 w, UINT32 h, UINT32 eye, UINT64 frame) {
    BYTE* y = nv12;
    BYTE* uv = nv12 + (size_t)w * h;
    const UINT32 boxW = 220, boxH = 140;
    UINT32 boxX = (UINT32)((frame * 9) % (w > boxW ? (w - boxW) : 1));
    UINT32 boxY = eye ? (h - boxH - 90) : 90;
    const BYTE baseU = eye ? 168 : 96;
    const BYTE baseV = eye ? 88 : 160;
    for (UINT32 row = 0; row < h; row++) {
        BYTE* yr = y + (size_t)row * w;
        bool inBoxY = (row >= boxY && row < boxY + boxH);
        for (UINT32 x = 0; x < w; x++) {
            BYTE v = (BYTE)(x * 255 / (w ? w : 1));
            if (inBoxY && x >= boxX && x < boxX + boxW) v = 235;
            // frame counter blocks along the bottom 16 rows
            if (row >= h - 16 && ((frame >> ((x / 16) % 8)) & 1)) v = (x % 32 < 16) ? 255 : 0;
            yr[x] = v;
        }
    }
    for (UINT32 row = 0; row < h / 2; row++) {
        BYTE* uvr = uv + (size_t)row * w;
        UINT32 y0 = row * 2;
        bool inBoxY = (y0 >= boxY && y0 < boxY + boxH);
        for (UINT32 x = 0; x < w; x += 2) {
            bool inBox = inBoxY && (x >= boxX && x < boxX + boxW);
            uvr[x] = inBox ? (BYTE)(255 - baseU) : baseU;
            uvr[x + 1] = inBox ? (BYTE)(255 - baseV) : baseV;
        }
    }
}

static void ConvertNv12ToYuy2(const BYTE* nv12, BYTE* yuy2, UINT32 w, UINT32 h) {
    const BYTE* y = nv12;
    const BYTE* uv = nv12 + (size_t)w * h;
    for (UINT32 row = 0; row < h; row++) {
        const BYTE* yr = y + (size_t)row * w;
        const BYTE* uvr = uv + (size_t)(row / 2) * w;
        BYTE* out = yuy2 + (size_t)row * w * 2;
        for (UINT32 x = 0; x + 1 < w; x += 2) {
            out[0] = yr[x];
            out[1] = uvr[x];
            out[2] = yr[x + 1];
            out[3] = uvr[x + 1];
        }
    }
}

// Tier-query resolver: process-static cache of the last
// successful engine tier. FrameServer stream instances are created at
// unpredictable moments and CACHED for the FrameServer process lifetime; an
// instance whose Initialize query failed (engine starting / tier pipe busy)
// otherwise offers the fallback type list forever (observed in user windows:
// Right negotiated 30/1, Combined 336x190, both engineTier=0x0@0). The query
// is ALWAYS attempted first; the cache (<=120s old) is consulted only on
// failure, bounding wrong-tier exposure after a tray mode switch. A
// FrameServer restart clears the cache (process static).
static std::mutex g_tierCacheMtx;
static UINT32 g_tierCacheW = 0, g_tierCacheH = 0, g_tierCacheFps = 0;
static ULONGLONG g_tierCacheTick = 0;
static bool QueryTierDedicated(UINT32& w, UINT32& h, UINT32& fps, DWORD& gle) {
    // Dedicated tier-query pipe (Fix D2): never contends with frame pipes.
    // Bounded retry <=1.5s absorbs engine startup races.
    ULONGLONG qDeadline = GetTickCount64() + 3000; // Extended from 1500ms - engine startup (firmware upload before pipe threads) left the tier pipe absent during first post-restart enumerations (gle=2), pinning cached instances to fallback types
    for (;;) {
        HANDLE qp = CreateFileW(PSCamTierPipeName(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        if (qp == INVALID_HANDLE_VALUE) {
            gle = GetLastError();
            if (GetTickCount64() >= qDeadline) return false;
            WaitNamedPipeW(PSCamTierPipeName(), 100);
            Sleep(50);
            continue;
        }
        BYTE q = 'Q'; DWORD wr = 0;
        bool ok = false;
        if (WriteFile(qp, &q, 1, &wr, nullptr)) {
            UINT32 resp[3] = {0, 0, 0}; size_t got = 0;
            while (got < sizeof(resp)) { DWORD r = 0; if (!ReadFile(qp, (BYTE*)resp + got, (DWORD)(sizeof(resp) - got), &r, nullptr) || r == 0) break; got += r; }
            if (got == sizeof(resp) && resp[0] && resp[1] && resp[2]) { w = resp[0]; h = resp[1]; fps = resp[2]; ok = true; }
        } else { gle = GetLastError(); }
        CloseHandle(qp);
        return ok;
    }
}
static bool ResolveTier(UINT32& w, UINT32& h, UINT32& fps, const char*& why, DWORD& gle) {
    w = h = fps = 0;
    if (QueryTierDedicated(w, h, fps, gle)) {
        std::lock_guard<std::mutex> lk(g_tierCacheMtx);
        g_tierCacheW = w; g_tierCacheH = h; g_tierCacheFps = fps; g_tierCacheTick = GetTickCount64();
        why = "ok";
        return true;
    }
    {
        std::lock_guard<std::mutex> lk(g_tierCacheMtx);
        if (g_tierCacheW && GetTickCount64() - g_tierCacheTick <= 120000) {
            w = g_tierCacheW; h = g_tierCacheH; fps = g_tierCacheFps;
            why = "cache";
            return true;
        }
    }
    why = "connect-fail";
    return false;
}

// ---------------------------------------------------------------- EyeStream
class EyeStream final : public IMFMediaStream2 {
public:
    EyeStream(UINT32 kind, UINT32 eye) : m_kind(kind), m_eye(eye) { g_objects++; }
    ~EyeStream() { if (m_pipe != INVALID_HANDLE_VALUE) CloseHandle(m_pipe); g_objects--; }

    HRESULT Initialize() {
        HRESULT hr = MFCreateEventQueue(&m_queue);
        if (FAILED(hr)) return hr;
        // Media types: NV12@60, YUY2@60, NV12@30 (all 1280x800), NV12 640x400@60.
        struct Spec { const GUID* sub; UINT32 w, h, fps; UINT32 rangeMin = 0, rangeMax = 0, avgFps = 0; };
        static const GUID kNv12 = MFVideoFormat_NV12;
        static const GUID kYuy2 = {0x32595559, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71}};
        // All advertised camera modes (NV12 only - see tier branch note);
        // index 0 stays the
        // 1280x800@60 NV12 default current type.
        std::vector<Spec> specs;
        const bool fused = (m_eye == 3);
        auto fusedW = [](UINT32 eyeW) -> UINT32 { return eyeW == 1280 ? 1312U : (eyeW == 640 ? 656U : 336U); }; // recalibrated (dx 32/16/8 + pad16)
        auto fusedH = [](UINT32 eyeH) -> UINT32 { return eyeH == 800 ? 800U : (eyeH == 400 ? 400U : 192U); }; // /16 heights (engine canvas pad-replicates to match)
        // Tier sync (Fix D): query the running engine's current tier over
        // the pipe ('Q' -> {eyeW, eyeH, fps}). Offer ONLY that tier's types
        // (NV12 only) when answered; fall back to the full static list when
        // the app is absent/stale (old apps disconnect on unknown magic -
        // also a safe fallback). Re-activation after a tray mode change
        // picks the new tier up; no device re-registration occurs.
        UINT32 tierW = 0, tierH = 0, tierFps = 0;
        const char* tierWhy = "connect-fail";
        DWORD tierGle = 0;
        ResolveTier(tierW, tierH, tierFps, tierWhy, tierGle);
        m_tierW = tierW; m_tierH = tierH; m_tierFps = tierFps;
        MLOG("EyeStream eye=%u kind=%u Initialize tierQuery=%s gle=%lu tier=%ux%u@%u", m_eye, m_kind, tierWhy, tierGle, tierW, tierH, tierFps);
        if (tierW) {
            UINT32 tw = fused ? fusedW(tierW) : tierW;
            UINT32 th = fused ? fusedH(tierH) : tierH;
            // ONE ranged-fps type (supersedes the earlier {tier,30,15}
            // variants, which fixed record but made photo pick 30). A single
            // type with FRAME_RATE_RANGE [min(15,tier)..tier] + AVG=tier +
            // FRAME_RATE=tier lets CaptureEngine select concrete fps within
            // range per stream (preview/photo up to tier, record <=30).
            // Fallback list below unchanged (verified by early measurements).
            specs.push_back({&kNv12, tw, th, tierFps, (std::min)(15u, tierFps), tierFps, tierFps});
            // NO separate discrete padded type any more. Measurements: with
            // {ranged788 + discrete800@30} offered, the app
            // picked the discrete 800@30 for PREVIEW too (Combined stuck
            // at 30 fps photo+video, solos 60). Combined record rejection
            // is size-driven (height%16), so the single ranged type
            // itself is now at the /16 height via fusedH (800/400/192) and
            // the engine canvas pad-replicates to that height. One type
            // per device again; range selection serves preview vs record.
            // YUY2 NOT offered (design decision): FrameServer reader-side
            // NV12->YUY2 conversion delivers sparse first-pair-only frames
            // regardless of our stride/sample-size metadata (Left aligned
            // control fails too); NV12 delivery is proven perfect and MF
            // apps convert client-side when they need YUY2.
        } else {
        specs.push_back({&kNv12, fused ? fusedW(1280) : 1280U, fused ? fusedH(800) : 800U, 60});
        // Hardware-verified modes only (upstream kIspGeometries set): the
        // additional advertised rates (1280@8, 640@15/8, 320@30) deliver no
        // frames on this firmware (attempt-7/8 matrix runs), so do not offer them.
        static const struct { UINT32 w, h, fps; } kModeList[] = {
            {1280, 800, 60}, {1280, 800, 30}, {1280, 800, 15},
            {640, 400, 120}, {640, 400, 60}, {640, 400, 30},
            {320, 192, 240}, {320, 192, 120}, {320, 192, 60}};
        for (auto& mm : kModeList) {
            UINT32 w = fused ? fusedW(mm.w) : mm.w;
            UINT32 h = fused ? fusedH(mm.h) : mm.h;
            if (!(mm.w == 1280 && mm.h == 800 && mm.fps == 60)) specs.push_back({&kNv12, w, h, mm.fps});
            // YUY2 not offered (see tier branch comment).
        }
        // No separate padded fallback types - fusedH above now
        // returns the /16 heights (800/400/192) for the mode list.
        } // tier-query fallback list end
        const UINT32 n = (UINT32)specs.size();
        std::vector<IMFMediaType*> types;
        for (UINT32 i = 0; i < n; i++) {
            IMFMediaType* t = nullptr;
            hr = MFCreateMediaType(&t);
            if (FAILED(hr)) return hr;
            t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            t->SetGUID(MF_MT_SUBTYPE, *specs[i].sub);
            t->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
            t->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT, TRUE);
            MFSetAttributeSize(t, MF_MT_FRAME_SIZE, specs[i].w, specs[i].h);
            MFSetAttributeRatio(t, MF_MT_FRAME_RATE, specs[i].fps, 1);
            if (specs[i].rangeMax > 0) {
                MFSetAttributeRatio(t, MF_MT_FRAME_RATE_RANGE_MIN, specs[i].rangeMin, 1);
                MFSetAttributeRatio(t, MF_MT_FRAME_RATE_RANGE_MAX, specs[i].rangeMax, 1);
                // NOTE: no MF_MT_AVG_FRAME_RATE symbol in this SDK's mfapi.h
                // (26100) - omitted; MF_MT_FRAME_RATE=tier remains the nominal.
            }
            MFSetAttributeRatio(t, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
            UINT32 bppBits = (*specs[i].sub == kNv12) ? 12 : 16;
            { HRESULT _hr = t->SetUINT32(MF_MT_AVG_BITRATE, specs[i].w * specs[i].h * bppBits * specs[i].fps); if (FAILED(_hr)) MLOG("EyeStream eye=%u MF_MT_AVG_BITRATE set failed 0x%08lx se:%ux%u@%u", m_eye, (unsigned long)_hr, specs[i].w, specs[i].h, specs[i].fps); }
            // Pitch of first plane: NV12 = w bytes/row (NOT w*12/8 - the old
            // 1.5*w stride misled FrameServer pitch handling, breaking
            // odd-width/YUY2 delivery); YUY2 = 2*w.
            LONG stride = (*specs[i].sub == kNv12) ? (LONG)specs[i].w : (LONG)specs[i].w * 2;
            t->SetUINT32(MF_MT_DEFAULT_STRIDE, (UINT32)stride);
            // MF_MT_SAMPLE_SIZE is a UINT32 attribute -
            // the old SetUINT64 stored it with the wrong VT type. NV12:
            // w*h*3/2 (formula below = w*h*(bpp/8) + (bpp12 ? w*h/2 : 0)).
            { const UINT32 _ss = (UINT32)((ULONGLONG)specs[i].w * specs[i].h * (bppBits / 8) + ((bppBits == 12) ? ((ULONGLONG)specs[i].w * specs[i].h / 2) : 0)); HRESULT _hr = t->SetUINT32(MF_MT_SAMPLE_SIZE, _ss); if (FAILED(_hr)) MLOG("EyeStream eye=%u MF_MT_SAMPLE_SIZE set failed 0x%08lx se:%ux%u@%u", m_eye, (unsigned long)_hr, specs[i].w, specs[i].h, specs[i].fps); }
            { HRESULT _hr = t->SetUINT32(MF_MT_FIXED_SIZE_SAMPLES, TRUE); if (FAILED(_hr)) MLOG("EyeStream eye=%u MF_MT_FIXED_SIZE_SAMPLES set failed 0x%08lx se:%ux%u@%u", m_eye, (unsigned long)_hr, specs[i].w, specs[i].h, specs[i].fps); }
            types.push_back(t);
        }
        hr = MFCreateStreamDescriptor(0, n, types.data(), &m_desc);
        for (auto* t : types) t->Release();
        if (FAILED(hr)) return hr;
        IMFMediaTypeHandler* handler = nullptr;
        hr = m_desc->GetMediaTypeHandler(&handler);
        if (FAILED(hr)) return hr;
        IMFMediaType* first = nullptr;
        hr = handler->GetMediaTypeByIndex(0, &first);
        if (SUCCEEDED(hr)) { handler->SetCurrentMediaType(first); first->Release(); }
        handler->Release();
        m_desc->SetString(MF_SD_STREAM_NAME, L"VideoCapture");
        m_desc->SetGUID(MF_DEVICESTREAM_STREAM_CATEGORY, kPinnameVideoCapture);
        m_desc->SetUINT32(MF_DEVICESTREAM_STREAM_ID, 0);
        m_desc->SetUINT32(MF_DEVICESTREAM_FRAMESERVER_SHARED, 1);
        m_desc->SetUINT32(MF_DEVICESTREAM_ATTRIBUTE_FRAMESOURCE_TYPES, 1); // MFFrameSourceTypes_Color
        return S_OK;
    }

    // IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (riid == IID_IUnknown || riid == IID_IMFMediaStream || riid == IID_IMFMediaStream2) *ppv = static_cast<IMFMediaStream2*>(this);
        else if (riid == IID_IMFMediaEventGenerator) *ppv = static_cast<IMFMediaEventGenerator*>(this);
        else return E_NOINTERFACE;
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)(m_ref.fetch_add(1) + 1); }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = (ULONG)(m_ref.fetch_sub(1) - 1);
        if (r == 0) delete this;
        return r;
    }

    // IMFMediaEventGenerator
    HRESULT STDMETHODCALLTYPE GetEvent(DWORD flags, IMFMediaEvent** ppEvent) override { return m_queue->GetEvent(flags, ppEvent); }
    HRESULT STDMETHODCALLTYPE BeginGetEvent(IMFAsyncCallback* cb, IUnknown* st) override { return m_queue->BeginGetEvent(cb, st); }
    HRESULT STDMETHODCALLTYPE EndGetEvent(IMFAsyncResult* r, IMFMediaEvent** ppEvent) override { return m_queue->EndGetEvent(r, ppEvent); }

    // IMFMediaStream
    HRESULT STDMETHODCALLTYPE GetStreamDescriptor(IMFStreamDescriptor** pp) override { *pp = m_desc; m_desc->AddRef(); return S_OK; }
    HRESULT STDMETHODCALLTYPE GetMediaSource(IMFMediaSource** pp) override { if (!m_parent) return E_NOTIMPL; *pp = m_parent; m_parent->AddRef(); return S_OK; }
    void SetParent(IMFMediaSource* p) { m_parent = p; }
    void QueueSimpleEvent(MediaEventType et) { if (m_queue) m_queue->QueueEventParamVar(et, GUID_NULL, S_OK, nullptr); }
    HRESULT STDMETHODCALLTYPE QueueEvent(MediaEventType et, REFGUID g, HRESULT hr, const PROPVARIANT* v) override { return m_queue->QueueEventParamVar(et, g, hr, v); }
    HRESULT STDMETHODCALLTYPE RequestSample(IUnknown* token) override {
        if (m_shutdown) return MF_E_SHUTDOWN;
        if (m_state != MF_STREAM_STATE_RUNNING) return MF_E_INVALIDREQUEST;
        IMFMediaTypeHandler* handler = nullptr;
        HRESULT hr = m_desc->GetMediaTypeHandler(&handler);
        if (FAILED(hr)) return hr;
        IMFMediaType* mt = nullptr;
        hr = handler->GetCurrentMediaType(&mt);
        handler->Release();
        if (FAILED(hr)) return hr;
        GUID sub{}; mt->GetGUID(MF_MT_SUBTYPE, &sub);
        UINT32 w = 0, h = 0, fpsNum = 30, fpsDen = 1;
        MFGetAttributeSize(mt, MF_MT_FRAME_SIZE, &w, &h);
        MFGetAttributeRatio(mt, MF_MT_FRAME_RATE, &fpsNum, &fpsDen);
#ifdef PSCAM_MEDIASOURCE_LOG
        if (sub.Data1 != m_logLastSub || w != m_logLastW || h != m_logLastH || fpsNum != m_logLastFpsN || fpsDen != m_logLastFpsD) {
            m_logLastSub = sub.Data1; m_logLastW = w; m_logLastH = h; m_logLastFpsN = fpsNum; m_logLastFpsD = fpsDen;
            UINT32 stride = 0; mt->GetUINT32(MF_MT_DEFAULT_STRIDE, &stride);
            UINT32 sampSize = 0; bool hasSampSize = SUCCEEDED(mt->GetUINT32(MF_MT_SAMPLE_SIZE, &sampSize)); // UINT32 attribute
            UINT32 rMinN = 0, rMinD = 0, rMaxN = 0, rMaxD = 0;
            MFGetAttributeRatio(mt, MF_MT_FRAME_RATE_RANGE_MIN, &rMinN, &rMinD);
            MFGetAttributeRatio(mt, MF_MT_FRAME_RATE_RANGE_MAX, &rMaxN, &rMaxD);
            MLOG("EyeStream eye=%u TYPE sub=%08lx %ux%u fps=%u/%u stride=%u sampleSize=%s%llu interlace-set engineTier=%ux%u@%u range=%u/%u-%u/%u", m_eye, (unsigned long)sub.Data1, w, h, fpsNum, fpsDen, stride, hasSampSize ? "" : "(unset)", (unsigned long long)sampSize, m_tierW, m_tierH, m_tierFps, rMinN, rMinD, rMaxN, rMaxD);
        }
        if (!m_logWinStart) { m_logWinStart = GetTickCount64(); m_logFirstTs = -1; }
#endif
        const bool isNv12 = (sub == MFVideoFormat_NV12);
        const size_t nv12Size = (size_t)w * h * 3 / 2;
        const size_t outSize = isNv12 ? nv12Size : (size_t)w * h * 2;
        std::vector<BYTE> nv12;
        bool haveLive = false;
        SetRequestGeometry(w, h, sub.Data1, fpsDen ? (UINT32)(fpsNum / fpsDen) : 60, m_eye);
        // Pacing (Fix 2): wait until this sample's negotiated-fps deadline
        // (wall clock from stream start), then fetch-or-duplicate.
        const double negFpsD = (fpsDen && fpsNum) ? (double)fpsNum / (double)fpsDen : 60.0;
        const double engFpsD = m_tierFps ? (double)m_tierFps : negFpsD;
        if (m_startTickMs) {
            double deadlineMs = (double)m_paceIdx * 1000.0 / negFpsD;
            for (;;) {
                double nowMs = (double)(GetTickCount64() - m_startTickMs);
                if (nowMs >= deadlineMs) break;
                Sleep(1);
            }
        }
        if (m_kind == 1 && EnsurePipe()) {
            ULONGLONG nowMs = m_startTickMs ? (GetTickCount64() - m_startTickMs) : 0;
            double engIntervalMs = engFpsD > 0 ? 1000.0 / engFpsD : 16.7;
            bool cacheUsable = !m_lastFrame.empty() && m_lastFrameW == w && m_lastFrameH == h && m_lastFrame.size() == nv12Size;
            // Duplicate ONLY on genuine upconvert (negotiated > 1.2x engine
            // tier fps). At matched rates always read a fresh pipe frame.
            // engFpsD source: m_tierFps from the tier query at Initialize;
            // when the query failed (fallback list) engFpsD == negFpsD above,
            // so the gate can never fire - safe direction (always fresh).
            bool genuineUpconvert = engFpsD > 0 && negFpsD > engFpsD * 1.2;
            if (genuineUpconvert && cacheUsable && m_lastPipeTickMs && (double)(nowMs - m_lastPipeTickMs) < engIntervalMs) {
                nv12 = m_lastFrame; // upconvert duplicate (latest frame, documented)
                haveLive = true;
#ifdef PSCAM_MEDIASOURCE_LOG
                m_logDup++;
#endif
            } else {
                nv12.assign(nv12Size, 0);
                haveLive = ReadExact(nv12.data(), nv12Size);
#ifdef PSCAM_MEDIASOURCE_LOG
                if (haveLive) m_logPipeOk++; else m_logPipeFail++;
#endif
                if (haveLive) { m_lastFrame = nv12; m_lastFrameW = w; m_lastFrameH = h; m_lastPipeTickMs = nowMs; }
                else { CloseHandle(m_pipe); m_pipe = INVALID_HANDLE_VALUE; m_lastPipeTry = GetTickCount64(); }
            }
        }
        if (!haveLive) {
            nv12.assign(nv12Size, 0);
            if (m_kind == 1) {
                // Live kind with no app frame: black placeholder (never synthetic pattern -
                // synthetic must not masquerade as live camera content).
                memset(nv12.data(), 16, (size_t)w * h);
                memset(nv12.data() + (size_t)w * h, 128, nv12Size / 3);
            } else {
                FillNv12Synthetic(nv12.data(), w, h, m_eye, m_frame);
            }
        }
        IMFSample* sample = nullptr;
        hr = MFCreateSample(&sample);
        if (FAILED(hr)) { mt->Release(); return hr; }
        IMFMediaBuffer* buf = nullptr;
        hr = MFCreateMemoryBuffer((DWORD)outSize, &buf);
        if (FAILED(hr)) { sample->Release(); mt->Release(); return hr; }
        BYTE* dst = nullptr;
        hr = buf->Lock(&dst, nullptr, nullptr);
        if (SUCCEEDED(hr)) {
#ifdef PSCAM_MEDIASOURCE_LOG
            if (haveLive) { if (isNv12) m_logNative++; else m_logConvert++; } else m_logBlack++;
#endif
            if (isNv12) memcpy(dst, nv12.data(), nv12Size);
            else ConvertNv12ToYuy2(nv12.data(), dst, w, h);
            buf->Unlock();
            buf->SetCurrentLength((DWORD)outSize);
            sample->AddBuffer(buf);
        }
        buf->Release();
        if (FAILED(hr)) { sample->Release(); mt->Release(); return hr; }
        LONGLONG dur = fpsNum ? (LONGLONG)((10000000LL * fpsDen + fpsNum / 2) / fpsNum) : 333333; // 166667 ticks @60fps
        LONGLONG tsNow;
        if (m_qpcFreq > 0) {
            LARGE_INTEGER qpc{}; QueryPerformanceCounter(&qpc);
            { LONGLONG elapsed = qpc.QuadPart - m_qpcStart; LONGLONG sec = elapsed / m_qpcFreq; LONGLONG rem = elapsed % m_qpcFreq; tsNow = sec * 10000000LL + rem * 10000000LL / m_qpcFreq; } // overflow-safe split (no __int128 on x64 MSVC)
            if (tsNow <= m_prevTs) tsNow = m_prevTs + 1; // strict monotonic clamp (120fps < GT64 quantum-safe)
            m_prevTs = tsNow;
        } else {
            tsNow = (LONGLONG)m_frame * dur;
        }
        sample->SetSampleTime(m_baseTs + tsNow);
#ifdef PSCAM_MEDIASOURCE_LOG
        {
            LONGLONG thisTs = m_baseTs + tsNow;
            if (m_logFirstTs < 0) m_logFirstTs = thisTs;
            m_logLastTs = thisTs;
            m_logDelivered++;
            ULONGLONG nowTick = GetTickCount64();
            if (nowTick - m_logWinStart >= 1000) {
                double wallMs = (double)(nowTick - m_logWinStart);
                double tsMs = m_logPrevTs >= 0 ? (double)(m_logLastTs - m_logFirstTs) / 10000.0 : 0;
                MLOG("EyeStream eye=%u WIN delivered=%llu pipeOk=%llu pipeFail=%llu dup=%llu native=%llu convert=%llu black=%llu tsSpanMs=%.0f wallMs=%.0f negFps=%u/%u engTier=%ux%u@%u firstTs=%lld lastTs=%lld", m_eye, (unsigned long long)m_logDelivered, (unsigned long long)m_logPipeOk, (unsigned long long)m_logPipeFail, (unsigned long long)m_logDup, (unsigned long long)m_logNative, (unsigned long long)m_logConvert, (unsigned long long)m_logBlack, tsMs, wallMs, fpsNum, fpsDen, m_tierW, m_tierH, m_tierFps, m_logFirstTs, m_logLastTs);
                m_logWinStart = nowTick; m_logDelivered = m_logPipeOk = m_logPipeFail = m_logDup = m_logNative = m_logConvert = m_logBlack = 0; m_logFirstTs = -1; m_logPrevTs = m_logLastTs;
            }
        }
#endif
        sample->SetSampleDuration(dur);
        if (token) sample->SetUnknown(MFSampleExtension_Token, token);
        m_queue->QueueEventParamUnk(MEMediaSample, GUID_NULL, S_OK, sample);
        sample->Release();
        mt->Release();
        m_frame++;
        m_paceIdx++;
        return S_OK;
    }

    // IMFMediaStream2
    HRESULT STDMETHODCALLTYPE SetStreamState(MF_STREAM_STATE v) override {
        MLOG("EyeStream eye=%u SetStreamState %d->%d", m_eye, (int)m_state, (int)v);
        if (v == MF_STREAM_STATE_RUNNING && m_state != MF_STREAM_STATE_RUNNING) {
            if (!m_tierW) {
                // Cached instance that initialized during engine startup
                // (tier=0, fallback types): recover the pacing tier lazily.
                // Specs already built are unchanged (FrameServer may or may
                // not re-enumerate); FrameServer restart + F1 cache is the
                // cure for the offered list itself.
                UINT32 tw = 0, th = 0, tfps = 0; const char* why = "connect-fail"; DWORD gle = 0;
                if (ResolveTier(tw, th, tfps, why, gle)) { m_tierW = tw; m_tierH = th; m_tierFps = tfps; }
                MLOG("EyeStream eye=%u Start tierRequery=%s gle=%lu tier=%ux%u@%u", m_eye, why, gle, m_tierW, m_tierH, m_tierFps);
            }
            m_baseTs = MFGetSystemTime();
            m_frame = 0;
            m_startTickMs = GetTickCount64();
            m_paceIdx = 0;
            m_lastPipeTickMs = 0;
            m_lastFrame.clear(); m_lastFrameW = m_lastFrameH = 0;
            { LARGE_INTEGER f{}; QueryPerformanceFrequency(&f); m_qpcFreq = f.QuadPart; LARGE_INTEGER q{}; QueryPerformanceCounter(&q); m_qpcStart = q.QuadPart; m_prevTs = -1; }
        }
        m_state = v;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetStreamState(MF_STREAM_STATE* v) override { *v = m_state; return S_OK; }

    void Shutdown() { m_shutdown = true; m_state = MF_STREAM_STATE_STOPPED; }

private:
    bool EnsurePipe() {
        if (m_pipe != INVALID_HANDLE_VALUE) return true;
        ULONGLONG now = GetTickCount64();
        if (now - m_lastPipeTry < 1000) return false;
        m_lastPipeTry = now;
        m_pipe = CreateFileW(PSCamPipeName(m_eye), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        if (m_pipe == INVALID_HANDLE_VALUE && GetLastError() == ERROR_PIPE_BUSY) {
            // Instances exist but all busy (legacy single-threaded engine
            // serving a stale cached client): bounded wait for a free one.
            WaitNamedPipeW(PSCamPipeName(m_eye), 500);
            m_pipe = CreateFileW(PSCamPipeName(m_eye), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        }
        return m_pipe != INVALID_HANDLE_VALUE;
    }
    bool ReadExact(BYTE* dst, size_t want) {
        // Request echoes negotiated geometry; app replies NV12 bytes.
        DWORD mode = PIPE_READMODE_BYTE;
        SetNamedPipeHandleState(m_pipe, &mode, nullptr, nullptr);
        BYTE req[25];
        req[0] = 'G';
        UINT32 ver = 3;
        memcpy(req + 1, &ver, 4); memcpy(req + 5, &m_reqW, 4); memcpy(req + 9, &m_reqH, 4);
        memcpy(req + 13, &m_reqFourcc, 4); memcpy(req + 17, &m_reqFps, 4); memcpy(req + 21, &m_reqKind, 4);
        DWORD written = 0;
        if (!WriteFile(m_pipe, req, 25, &written, nullptr)) return false;
        size_t got = 0;
        while (got < want) {
            DWORD rd = 0;
            if (!ReadFile(m_pipe, dst + got, (DWORD)(want - got), &rd, nullptr) || rd == 0) return false;
            got += rd;
        }
        return true;
    }
    // Set by RequestSample before ReadExact via friend-free members:
    UINT32 m_reqW = 1280, m_reqH = 800, m_reqFourcc = 0, m_reqFps = 60, m_reqKind = 0;
    UINT32 m_tierW = 0, m_tierH = 0, m_tierFps = 0;
    // Wall-clock pacing (Fix 2): start tick, delivered-sample index for
    // deadline pacing, last pipe-read tick + cached frame for upconvert dup.
    ULONGLONG m_startTickMs = 0;
    UINT64 m_paceIdx = 0;
    ULONGLONG m_lastPipeTickMs = 0;
    LONGLONG m_qpcStart = 0;
    LONGLONG m_qpcFreq = 0;
    LONGLONG m_prevTs = -1;
    std::vector<BYTE> m_lastFrame;
    UINT32 m_lastFrameW = 0, m_lastFrameH = 0;
#ifdef PSCAM_MEDIASOURCE_LOG
    // 1s-window delivery counters (logging build only)
    ULONGLONG m_logWinStart = 0;
    UINT64 m_logDelivered = 0, m_logPipeOk = 0, m_logPipeFail = 0, m_logDup = 0, m_logConvert = 0, m_logNative = 0, m_logBlack = 0;
    LONGLONG m_logFirstTs = -1, m_logLastTs = -1, m_logPrevTs = -1;
    UINT32 m_logLastSub = 0, m_logLastW = 0, m_logLastH = 0, m_logLastFpsN = 0, m_logLastFpsD = 0;
#endif

public:
    void SetRequestGeometry(UINT32 w, UINT32 h, UINT32 fourcc, UINT32 fps = 60, UINT32 kind = 0) { m_reqW = w; m_reqH = h; m_reqFourcc = fourcc; m_reqFps = fps ? fps : 60; m_reqKind = kind; }

private:
    std::atomic<long> m_ref{1};
    IMFMediaEventQueue* m_queue = nullptr;
    IMFStreamDescriptor* m_desc = nullptr;
    MF_STREAM_STATE m_state = MF_STREAM_STATE_STOPPED;
    bool m_shutdown = false;
    UINT32 m_kind = 0, m_eye = 0;
    UINT64 m_frame = 0;
    LONGLONG m_baseTs = 0;
    IMFMediaSource* m_parent = nullptr;
    HANDLE m_pipe = INVALID_HANDLE_VALUE;
    ULONGLONG m_lastPipeTry = 0;
    friend class EyeSource;
};

// ---------------------------------------------------------------- EyeSource
class EyeSource final : public IMFMediaSourceEx, public IMFGetService, public IKsControl {
public:
    EyeSource(IMFAttributes* attrs, long eyeFromClsid = -1) {
        g_objects++;
        m_attrs = attrs; // owned by caller transfer
        UINT32 v = 0;
        if (attrs && SUCCEEDED(attrs->GetUINT32(PSCAM_ACT_EYE, &v))) m_eye = v;
        if (attrs && SUCCEEDED(attrs->GetUINT32(PSCAM_ACT_KIND, &v))) m_kind = v;
        if (eyeFromClsid >= 0) m_eye = (UINT32)eyeFromClsid; // frozen per-eye CLSID wins
    }
    ~EyeSource() {
        if (m_stream) m_stream->Release();
        if (m_pd) m_pd->Release();
        if (m_queue) m_queue->Release();
        if (m_attrs) m_attrs->Release();
        g_objects--;
    }
    static const GUID& IID_IKsControl_Local() { static const GUID g = {0x28F54685, 0x06FD, 0x11D2, {0xB2, 0x7A, 0x00, 0xA0, 0xC9, 0x22, 0x31, 0x96}}; return g; }
    static const GUID& PSCam_ACT_EYE() { return PSCAM_ACT_EYE; }
    static const GUID& PSCam_ACT_KIND() { return PSCAM_ACT_KIND; }

    HRESULT Initialize() {
        if (m_attrs) { GUID t{}; if (FAILED(m_attrs->GetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, &t))) m_attrs->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID); }
        HRESULT hr = MFCreateEventQueue(&m_queue);
        if (FAILED(hr)) return hr;
        m_stream = new EyeStream(m_kind, m_eye);
        m_stream->SetParent(static_cast<IMFMediaSource*>(this));
        hr = m_stream->Initialize();
        if (FAILED(hr)) return hr;
        IMFStreamDescriptor* sd = nullptr;
        hr = m_stream->GetStreamDescriptor(&sd);
        if (FAILED(hr)) return hr;
        IMFStreamDescriptor* arr[1] = {sd};
        hr = MFCreatePresentationDescriptor(1, arr, &m_pd);
        sd->Release();
        if (FAILED(hr)) return hr;
        m_pd->SelectStream(0);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (riid == IID_IUnknown || riid == IID_IMFMediaSource || riid == IID_IMFMediaSourceEx) *ppv = static_cast<IMFMediaSourceEx*>(this);
        else if (riid == IID_IMFMediaEventGenerator) *ppv = static_cast<IMFMediaEventGenerator*>(this);
        else if (riid == IID_IMFGetService) *ppv = static_cast<IMFGetService*>(this);
        else if (riid == IID_IKsControl_Local()) *ppv = static_cast<IKsControl*>(this);
        else return E_NOINTERFACE;
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)(m_ref.fetch_add(1) + 1); }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = (ULONG)(m_ref.fetch_sub(1) - 1);
        if (r == 0) delete this;
        return r;
    }

    // IMFMediaEventGenerator
    HRESULT STDMETHODCALLTYPE GetEvent(DWORD f, IMFMediaEvent** pp) override { return m_queue->GetEvent(f, pp); }
    HRESULT STDMETHODCALLTYPE BeginGetEvent(IMFAsyncCallback* cb, IUnknown* st) override { return m_queue->BeginGetEvent(cb, st); }
    HRESULT STDMETHODCALLTYPE EndGetEvent(IMFAsyncResult* r, IMFMediaEvent** pp) override { return m_queue->EndGetEvent(r, pp); }
    HRESULT STDMETHODCALLTYPE QueueEvent(MediaEventType et, REFGUID g, HRESULT hr, const PROPVARIANT* v) override { return m_queue->QueueEventParamVar(et, g, hr, v); }

    // IMFMediaSource
    HRESULT STDMETHODCALLTYPE GetCharacteristics(DWORD* p) override { *p = 0; return S_OK; }
    HRESULT STDMETHODCALLTYPE GetSourceAttributes(IMFAttributes** pp) override { if (!m_attrs) return E_NOTIMPL; *pp = m_attrs; m_attrs->AddRef(); return S_OK; }
    HRESULT STDMETHODCALLTYPE GetStreamAttributes(DWORD id, IMFAttributes** pp) override { if (id != 0 || !m_stream) return E_INVALIDARG; IMFStreamDescriptor* sd = nullptr; m_stream->GetStreamDescriptor(&sd); HRESULT hr = sd->QueryInterface(IID_PPV_ARGS(pp)); sd->Release(); return hr; }
    HRESULT STDMETHODCALLTYPE SetD3DManager(IUnknown*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE CreatePresentationDescriptor(IMFPresentationDescriptor** pp) override {
        if (m_shutdown) return MF_E_SHUTDOWN;
        *pp = m_pd; m_pd->AddRef(); return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Start(IMFPresentationDescriptor* pd, const GUID* t, const PROPVARIANT* v) override {
        (void)t; (void)v;
        if (m_shutdown) return MF_E_SHUTDOWN;
        if (!pd) return E_INVALIDARG;
        BOOL sel = FALSE;
        pd->GetStreamDescriptorByIndex(0, &sel, nullptr);
        (void)sel; // single-stream source: always start stream 0
        m_running = true;
        MLOG("EyeSource eye=%u kind=%u Start", m_eye, m_kind);
        m_stream->SetStreamState(MF_STREAM_STATE_RUNNING);
        m_queue->QueueEventParamUnk(MENewStream, GUID_NULL, S_OK, m_stream);
        m_stream->QueueSimpleEvent(MEStreamStarted);
        { PROPVARIANT st; PropVariantInit(&st); st.vt = VT_I8; st.hVal.QuadPart = (LONGLONG)MFGetSystemTime(); m_queue->QueueEventParamVar(MESourceStarted, GUID_NULL, S_OK, &st); PropVariantClear(&st); }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Stop() override {
        m_stream->SetStreamState(MF_STREAM_STATE_STOPPED);
        m_stream->QueueSimpleEvent(MEStreamStopped);
        m_running = false;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Pause() override {
        m_stream->SetStreamState(MF_STREAM_STATE_PAUSED);
        m_running = false;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Shutdown() override {
        m_shutdown = true;
        if (m_stream) m_stream->Shutdown();
        m_running = false;
        return S_OK;
    }
    // IMFGetService
    HRESULT STDMETHODCALLTYPE GetService(REFGUID, REFIID, void**) override { return E_NOTIMPL; }
    // IKsControl (no custom Ks properties exposed)
    HRESULT STDMETHODCALLTYPE KsProperty(PKSPROPERTY, ULONG, LPVOID, ULONG, ULONG*) override { return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND); }
    HRESULT STDMETHODCALLTYPE KsEvent(PKSEVENT, ULONG, LPVOID, ULONG, ULONG*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE KsMethod(PKSMETHOD, ULONG, LPVOID, ULONG, ULONG*) override { return E_NOTIMPL; }

private:
    std::atomic<long> m_ref{1};
    IMFAttributes* m_attrs = nullptr;
    IMFMediaEventQueue* m_queue = nullptr;
    EyeStream* m_stream = nullptr;
    IMFPresentationDescriptor* m_pd = nullptr;
    bool m_running = false;
    bool m_shutdown = false;
    UINT32 m_kind = 0, m_eye = 0;
};

// ---------------------------------------------------------------- ActivateObj (IMFActivate)
class ActivateObj final : public IMFActivate {
public:
    explicit ActivateObj(long eyeHint = -1) : m_eyeHint(eyeHint) { g_objects++; MFCreateAttributes(&m_attrs, 16); }
    ~ActivateObj() {
        if (m_source) m_source->Release();
        if (m_attrs) m_attrs->Release();
        g_objects--;
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (riid == IID_IUnknown || riid == IID_IMFActivate) *ppv = static_cast<IMFActivate*>(this);
        else if (riid == IID_IMFAttributes) *ppv = static_cast<IMFAttributes*>(this);
        else return E_NOINTERFACE;
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)(m_ref.fetch_add(1) + 1); }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = (ULONG)(m_ref.fetch_sub(1) - 1);
        if (r == 0) delete this;
        return r;
    }
    // IMFAttributes -> delegate
    HRESULT STDMETHODCALLTYPE GetItem(REFGUID k, PROPVARIANT* v) override { return m_attrs->GetItem(k, v); }
    HRESULT STDMETHODCALLTYPE GetItemType(REFGUID k, MF_ATTRIBUTE_TYPE* t) override { return m_attrs->GetItemType(k, t); }
    HRESULT STDMETHODCALLTYPE CompareItem(REFGUID k, const PROPVARIANT& v, BOOL* b) override { return m_attrs->CompareItem(k, v, b); }
    HRESULT STDMETHODCALLTYPE Compare(IMFAttributes* o, MF_ATTRIBUTES_MATCH_TYPE m, BOOL* b) override { return m_attrs->Compare(o, m, b); }
    HRESULT STDMETHODCALLTYPE GetUINT32(REFGUID k, UINT32* v) override { return m_attrs->GetUINT32(k, v); }
    HRESULT STDMETHODCALLTYPE GetUINT64(REFGUID k, UINT64* v) override { return m_attrs->GetUINT64(k, v); }
    HRESULT STDMETHODCALLTYPE GetDouble(REFGUID k, double* v) override { return m_attrs->GetDouble(k, v); }
    HRESULT STDMETHODCALLTYPE GetGUID(REFGUID k, GUID* v) override { return m_attrs->GetGUID(k, v); }
    HRESULT STDMETHODCALLTYPE GetStringLength(REFGUID k, UINT32* l) override { return m_attrs->GetStringLength(k, l); }
    HRESULT STDMETHODCALLTYPE GetString(REFGUID k, LPWSTR b, UINT32 n, UINT32* c) override { return m_attrs->GetString(k, b, n, c); }
    HRESULT STDMETHODCALLTYPE GetAllocatedString(REFGUID k, LPWSTR* b, UINT32* c) override { return m_attrs->GetAllocatedString(k, b, c); }
    HRESULT STDMETHODCALLTYPE GetBlobSize(REFGUID k, UINT32* n) override { return m_attrs->GetBlobSize(k, n); }
    HRESULT STDMETHODCALLTYPE GetBlob(REFGUID k, UINT8* b, UINT32 n, UINT32* c) override { return m_attrs->GetBlob(k, b, n, c); }
    HRESULT STDMETHODCALLTYPE GetAllocatedBlob(REFGUID k, UINT8** b, UINT32* n) override { return m_attrs->GetAllocatedBlob(k, b, n); }
    HRESULT STDMETHODCALLTYPE GetUnknown(REFGUID k, REFIID iid, void** ppv) override { return m_attrs->GetUnknown(k, iid, ppv); }
    HRESULT STDMETHODCALLTYPE SetItem(REFGUID k, const PROPVARIANT& v) override { return m_attrs->SetItem(k, v); }
    HRESULT STDMETHODCALLTYPE SetUINT32(REFGUID k, UINT32 v) override { return m_attrs->SetUINT32(k, v); }
    HRESULT STDMETHODCALLTYPE SetUINT64(REFGUID k, UINT64 v) override { return m_attrs->SetUINT64(k, v); }
    HRESULT STDMETHODCALLTYPE SetDouble(REFGUID k, double v) override { return m_attrs->SetDouble(k, v); }
    HRESULT STDMETHODCALLTYPE SetGUID(REFGUID k, REFGUID v) override { return m_attrs->SetGUID(k, v); }
    HRESULT STDMETHODCALLTYPE SetString(REFGUID k, LPCWSTR v) override { return m_attrs->SetString(k, v); }
    HRESULT STDMETHODCALLTYPE SetBlob(REFGUID k, const UINT8* b, UINT32 n) override { return m_attrs->SetBlob(k, b, n); }
    HRESULT STDMETHODCALLTYPE SetUnknown(REFGUID k, IUnknown* v) override { return m_attrs->SetUnknown(k, v); }
    HRESULT STDMETHODCALLTYPE DeleteItem(REFGUID k) override { return m_attrs->DeleteItem(k); }
    HRESULT STDMETHODCALLTYPE DeleteAllItems() override { return m_attrs->DeleteAllItems(); }
    HRESULT STDMETHODCALLTYPE GetCount(UINT32* n) override { return m_attrs->GetCount(n); }
    HRESULT STDMETHODCALLTYPE GetItemByIndex(UINT32 i, GUID* k, PROPVARIANT* v) override { return m_attrs->GetItemByIndex(i, k, v); }
    HRESULT STDMETHODCALLTYPE LockStore() override { return m_attrs->LockStore(); }
    HRESULT STDMETHODCALLTYPE UnlockStore() override { return m_attrs->UnlockStore(); }
    HRESULT STDMETHODCALLTYPE CopyAllItems(IMFAttributes* dest) override { return m_attrs->CopyAllItems(dest); }
    // IMFActivate
    HRESULT STDMETHODCALLTYPE ActivateObject(REFIID riid, void** ppv) override {
        if (riid != IID_IMFMediaSource && riid != IID_IMFMediaSourceEx && riid != IID_IUnknown) return E_NOINTERFACE;
        IMFAttributes* copy = nullptr;
        HRESULT hr = CopyAttributes(m_attrs, &copy);
        if (FAILED(hr)) return hr;
        auto* src = new EyeSource(copy, m_eyeHint);
        hr = src->Initialize();
        if (FAILED(hr)) { delete src; return hr; }
        m_source = src;
        return src->QueryInterface(riid == IID_IUnknown ? IID_IMFMediaSourceEx : riid, ppv);
    }
    HRESULT STDMETHODCALLTYPE DetachObject() override {
        if (m_source) { m_source->Release(); m_source = nullptr; }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE ShutdownObject() override { return S_OK; }

private:
    std::atomic<long> m_ref{1};
    IMFAttributes* m_attrs = nullptr;
    EyeSource* m_source = nullptr;
    long m_eyeHint = -1;
};

// ---------------------------------------------------------------- Factory
class Factory final : public IClassFactory {
public:
    explicit Factory(long eyeHint = -1) : m_eyeHint(eyeHint) { g_objects++; }
    ~Factory() { g_objects--; }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (riid == IID_IUnknown || riid == IID_IClassFactory) *ppv = static_cast<IClassFactory*>(this);
        else return E_NOINTERFACE;
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)(m_ref.fetch_add(1) + 1); }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = (ULONG)(m_ref.fetch_sub(1) - 1);
        if (r == 0) delete this;
        return r;
    }
    HRESULT STDMETHODCALLTYPE CreateInstance(IUnknown* outer, REFIID riid, void** ppv) override {
        if (outer) return CLASS_E_NOAGGREGATION;
        auto* act = new ActivateObj(m_eyeHint);
        HRESULT hr;
        if (riid == IID_IMFMediaSource || riid == IID_IMFMediaSourceEx) hr = act->ActivateObject(riid, ppv);
        else hr = act->QueryInterface(riid, ppv);
        act->Release();
        return hr;
    }
    HRESULT STDMETHODCALLTYPE LockServer(BOOL lock) override {
        if (lock) g_locks++; else g_locks--;
        return S_OK;
    }
private:
    std::atomic<long> m_ref{1};
    long m_eyeHint = -1;
};

// ---------------------------------------------------------------- exports
extern "C" HRESULT __stdcall DllGetClassObject(REFGUID clsid, REFIID riid, void** ppv) {
    long eyeHint = -1;
    if (clsid == CLSID_PSCAM_LEFT) eyeHint = 0;
    else if (clsid == CLSID_PSCAM_RIGHT) eyeHint = 1;
    else if (clsid == CLSID_PSCAM_COMBINED) eyeHint = 3;
    else if (clsid != CLSID_PSCAM_MEDIASOURCE) return CLASS_E_CLASSNOTAVAILABLE;
    auto* f = new Factory(eyeHint);
    HRESULT hr = f->QueryInterface(riid, ppv);
    f->Release();
    return hr;
}
extern "C" HRESULT __stdcall DllCanUnloadNow() {
    return (g_objects.load() == 0 && g_locks.load() == 0) ? S_OK : S_FALSE;
}
extern "C" HRESULT __stdcall DllRegisterServer() {
    wchar_t path[MAX_PATH];
    if (!GetModuleFileNameW(g_hInst, path, MAX_PATH)) return E_FAIL;
    const wchar_t* clsidStrs[4] = {L"{319B5368-213F-47FF-8CDA-83CE6C69C509}", PSCAM_CLSID_LEFT_STR, PSCAM_CLSID_RIGHT_STR, PSCAM_CLSID_COMBINED_STR};
    for (int k = 0; k < 4; k++) {
        std::wstring clsidKey = std::wstring(L"CLSID\\") + clsidStrs[k];
        HKEY hk = nullptr;
        LONG r = RegCreateKeyExW(HKEY_CLASSES_ROOT, clsidKey.c_str(), 0, nullptr, 0, KEY_WRITE, nullptr, &hk, nullptr);
        if (r != ERROR_SUCCESS) return HRESULT_FROM_WIN32(r);
        RegSetValueExW(hk, nullptr, 0, REG_SZ, (const BYTE*)L"PSCamera Media Source", sizeof(L"PSCamera Media Source") - sizeof(wchar_t));
        HKEY sub = nullptr;
        r = RegCreateKeyExW(hk, L"InprocServer32", 0, nullptr, 0, KEY_WRITE, nullptr, &sub, nullptr);
        if (r == ERROR_SUCCESS) {
            RegSetValueExW(sub, nullptr, 0, REG_SZ, (const BYTE*)path, (DWORD)((wcslen(path) + 1) * sizeof(wchar_t)));
            RegSetValueExW(sub, L"ThreadingModel", 0, REG_SZ, (const BYTE*)L"Both", sizeof(L"Both") - sizeof(wchar_t));
            RegCloseKey(sub);
        }
        RegCloseKey(hk);
        if (r != ERROR_SUCCESS) return HRESULT_FROM_WIN32(r);
    }
    return S_OK;
}
extern "C" HRESULT __stdcall DllUnregisterServer() {
    const wchar_t* clsidStrs[4] = {L"{319B5368-213F-47FF-8CDA-83CE6C69C509}", PSCAM_CLSID_LEFT_STR, PSCAM_CLSID_RIGHT_STR, PSCAM_CLSID_COMBINED_STR};
    LONG last = ERROR_SUCCESS;
    for (int k = 0; k < 4; k++) {
        std::wstring clsidKey = std::wstring(L"CLSID\\") + clsidStrs[k];
        LONG r = RegDeleteTreeW(HKEY_CLASSES_ROOT, clsidKey.c_str());
        if (r == ERROR_SUCCESS || r == ERROR_FILE_NOT_FOUND) last = ERROR_SUCCESS;
        else last = r;
    }
    return HRESULT_FROM_WIN32(last);
}