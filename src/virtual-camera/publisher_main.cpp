// PSCamera virtual-camera publisher host (synthetic self-test source;
// later merged into the pscam-app product exe).
// Modes:
//   --selftest   In-process test of the media source DLL (no registration,
//                no Frame Server): activate source via DllGetClassObject,
//                read samples with SourceReader, print stats, save frame.
//   --publish    MFCreateVirtualCamera x2 (Left/Right, Session/CurrentUser),
//                Start, hold for --seconds, then Stop/Remove/Shutdown.
//   --supported  Report MFIsVirtualCameraTypeSupported.
#include "pscam_vcam.h"
#include <mfapi.h>
#include <mfidl.h>
#include <mferror.h>
#include <mfreadwrite.h>
#include <mfvirtualcamera.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#pragma comment(lib, "mf.lib")
#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfreadwrite.lib")
#pragma comment(lib, "mfsensorgroup.lib")

static void Hr(const char* what, HRESULT hr) {
    char buf[512];
    FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM, nullptr, (DWORD)hr, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT), buf, sizeof(buf), nullptr);
    printf("%s: HRESULT=0x%08lx %s", what, (unsigned long)hr, buf);
}

struct Args {
    std::string mode = "--supported";
    std::string dll = "build/pscam-mediasource.dll";
    std::string out = "artifacts/selftest/selftest-frame.nv12";
    int seconds = 30;
    UINT32 kind = 0; // 0 synthetic, 1 pipe-live
    int count = 10;
    int eyeSel = -1; // -1 = eyes 0,1 (legacy behaviour); 0/1/3 single eye via per-eye CLSID
};

static bool ParseArgs(int argc, char** argv, Args& a) {
    for (int i = 1; i < argc; i++) {
        std::string s = argv[i];
        if (s == "--selftest" || s == "--publish" || s == "--supported" || s == "--direct" || s == "--activate-test") a.mode = s;
        else if (s == "--dll" && i + 1 < argc) a.dll = argv[++i];
        else if (s == "--out" && i + 1 < argc) a.out = argv[++i];
        else if (s == "--seconds" && i + 1 < argc) a.seconds = atoi(argv[++i]);
        else if (s == "--count" && i + 1 < argc) a.count = atoi(argv[++i]);
        else if (s == "--eye" && i + 1 < argc) a.eyeSel = atoi(argv[++i]);
        else if (s == "--kind" && i + 1 < argc) a.kind = (UINT32)atol(argv[++i]);
    }
    return true;
}

static int SelfTest(const Args& a) {
    HMODULE dll = LoadLibraryA(a.dll.c_str());
    if (!dll) { printf("LoadLibrary(%s) failed gle=%lu\n", a.dll.c_str(), GetLastError()); return 2; }
    auto getClass = (HRESULT(__stdcall*)(REFGUID, REFIID, void**))GetProcAddress(dll, "DllGetClassObject");
    if (!getClass) { printf("DllGetClassObject not exported\n"); return 2; }
    int rc = 0;
    const UINT32 eyeListDefault[2] = {0, 1};
    const UINT32 eyeListOne[1] = {0};
    const UINT32* eyeList = eyeListDefault; int eyeCount = 2;
    UINT32 singleEye = 0;
    if (a.eyeSel >= 0) { singleEye = (UINT32)a.eyeSel; eyeList = &singleEye; eyeCount = 1; }
    (void)eyeListOne;
    for (int ei = 0; ei < eyeCount && rc == 0; ei++) {
        UINT32 eye = eyeList[ei];
        const GUID& eyeClsid = eye == 3 ? CLSID_PSCAM_COMBINED : (eye ? CLSID_PSCAM_RIGHT : CLSID_PSCAM_LEFT);
        IClassFactory* factory = nullptr;
        HRESULT hr = getClass(eyeClsid, IID_IClassFactory, (void**)&factory);
        if (FAILED(hr)) { Hr("DllGetClassObject(per-eye)", hr); return 2; }
        IMFActivate* act = nullptr;
        hr = factory->CreateInstance(nullptr, IID_IMFActivate, (void**)&act);
        if (FAILED(hr)) { Hr("CreateInstance(IMFActivate)", hr); rc = 2; break; }
        act->SetUINT32(PSCAM_ACT_KIND, a.kind);
        act->SetUINT32(PSCAM_ACT_EYE, eye);
        IMFMediaSource* src = nullptr;
        hr = act->ActivateObject(IID_IMFMediaSource, (void**)&src);
        if (FAILED(hr)) { Hr("ActivateObject", hr); act->Release(); rc = 2; break; }
        IMFPresentationDescriptor* pd = nullptr;
        hr = src->CreatePresentationDescriptor(&pd);
        if (FAILED(hr)) { Hr("CreatePresentationDescriptor", hr); src->Release(); act->Release(); rc = 2; break; }
        IMFStreamDescriptor* sd = nullptr; BOOL sel = FALSE;
        pd->GetStreamDescriptorByIndex(0, &sel, &sd);
        IMFMediaTypeHandler* handler = nullptr;
        sd->GetMediaTypeHandler(&handler);
        DWORD tc = 0; handler->GetMediaTypeCount(&tc);
        printf("eye=%u media types=%lu selected=%d\n", eye, (unsigned long)tc, (int)sel);
        IMFMediaType* mt = nullptr;
        handler->GetMediaTypeByIndex(0, &mt); // NV12 1280x800@60
        IMFSourceReader* reader = nullptr;
        hr = MFCreateSourceReaderFromMediaSource(src, nullptr, &reader);
        if (FAILED(hr)) { Hr("MFCreateSourceReaderFromMediaSource", hr); rc = 2; }
        if (rc == 0) {
            hr = reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, mt);
            if (FAILED(hr)) { Hr("SetCurrentMediaType", hr); rc = 2; }
        }
        if (rc == 0) {
            for (int i = 0; i < a.count; i++) {
                DWORD flags = 0; LONGLONG ts = 0; IMFSample* sample = nullptr;
                hr = reader->ReadSample(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, nullptr, &flags, &ts, &sample);
                if (FAILED(hr)) { Hr("ReadSample", hr); rc = 3; break; }
                if (!sample) { printf("eye=%u read %d: null sample\n", eye, i); continue; }
                IMFMediaBuffer* buf = nullptr;
                sample->ConvertToContiguousBuffer(&buf);
                BYTE* data = nullptr; DWORD len = 0;
                buf->Lock(&data, nullptr, &len);
                uint64_t sum = 0; BYTE mn = 255, mx = 0;
                for (DWORD k = 0; k < len; k++) { sum += data[k]; mn = data[k] < mn ? data[k] : mn; mx = data[k] > mx ? data[k] : mx; }
                printf("eye=%u sample %d ts=%lld len=%lu mean=%.3f min=%u max=%u\n", eye, i, (long long)ts,
                       (unsigned long)len, len ? (double)sum / len : 0.0, mn, mx);
                if (i == 0) {
                    // save first frame next to requested out path
                    char pathbuf[1024];
                    snprintf(pathbuf, sizeof(pathbuf), "%s", a.out.c_str());
                    FILE* f = nullptr;
                    fopen_s(&f, pathbuf, "wb");
                    if (f) { fwrite(data, 1, len, f); fclose(f); printf("saved %s\n", pathbuf); }
                }
                buf->Unlock(); buf->Release(); sample->Release();
            }
        }
        if (mt) mt->Release();
        if (handler) handler->Release();
        if (sd) sd->Release();
        if (reader) reader->Release();
        if (pd) pd->Release();
        if (src) src->Release();
        act->Release();
        if (factory) factory->Release();
    }
    FreeLibrary(dll);
    printf("selftest %s\n", rc == 0 ? "OK" : "FAILED");
    return rc;
}


static int DirectTest(const Args& a) {
    HMODULE dll = LoadLibraryA(a.dll.c_str());
    if (!dll) { printf("LoadLibrary failed gle=%lu\n", GetLastError()); return 2; }
    auto getClass = (HRESULT(__stdcall*)(REFGUID, REFIID, void**))GetProcAddress(dll, "DllGetClassObject");
    IClassFactory* factory = nullptr;
    HRESULT hr = getClass(CLSID_PSCAM_MEDIASOURCE, IID_IClassFactory, (void**)&factory);
    if (FAILED(hr)) { Hr("DllGetClassObject", hr); return 2; }
    IMFActivate* act = nullptr;
    hr = factory->CreateInstance(nullptr, IID_IMFActivate, (void**)&act);
    if (FAILED(hr)) { Hr("CreateInstance", hr); return 2; }
    act->SetUINT32(PSCAM_ACT_KIND, a.kind);
    act->SetUINT32(PSCAM_ACT_EYE, 0);
    IMFMediaSource* src = nullptr;
    hr = act->ActivateObject(IID_IMFMediaSource, (void**)&src);
    if (FAILED(hr)) { Hr("ActivateObject", hr); return 2; }
    IMFPresentationDescriptor* pd = nullptr;
    hr = src->CreatePresentationDescriptor(&pd);
    if (FAILED(hr)) { Hr("CreatePresentationDescriptor", hr); return 2; }
    PROPVARIANT startPos; PropVariantInit(&startPos);
    printf("calling source Start...\n");
    hr = src->Start(pd, &GUID_NULL, &startPos);
    printf("Start returned 0x%08lx\n", (unsigned long)hr);
    if (FAILED(hr)) return 3;
    IMFMediaStream* stream = nullptr;
    for (int poll = 0; poll < 40 && !stream; poll++) {
        IMFMediaEvent* ev = nullptr;
        hr = src->GetEvent(MF_EVENT_FLAG_NO_WAIT, &ev);
        if (SUCCEEDED(hr) && ev) {
            MediaEventType et = MEUnknown; ev->GetType(&et);
            printf("source event type=%ld\n", (long)et);
            if (et == MENewStream) {
                PROPVARIANT v; PropVariantInit(&v);
                if (SUCCEEDED(ev->GetValue(&v)) && v.vt == VT_UNKNOWN && v.punkVal) {
                    stream = (IMFMediaStream*)v.punkVal;
                    v.punkVal->AddRef();
                }
                PropVariantClear(&v);
            }
            ev->Release();
        }
        if (!stream) Sleep(50);
    }
    if (!stream) { printf("no MENewStream received\n"); return 3; }
    printf("got stream via MENewStream\n");
    printf("calling RequestSample...\n");
    hr = stream->RequestSample(nullptr);
    printf("RequestSample returned 0x%08lx\n", (unsigned long)hr);
    if (FAILED(hr)) return 3;
    for (int poll = 0; poll < 40; poll++) {
        IMFMediaEvent* ev = nullptr;
        hr = stream->GetEvent(MF_EVENT_FLAG_NO_WAIT, &ev);
        if (SUCCEEDED(hr) && ev) {
            MediaEventType et = MEUnknown;
            ev->GetType(&et);
            printf("stream event poll %d type=%ld status=0x%08lx\n", poll, (long)et, (unsigned long)0);
            if (et == MEMediaSample) {
                PROPVARIANT v; PropVariantInit(&v);
                ev->GetValue(&v);
                printf("  MEMediaSample value vt=%d\n", (int)v.vt);
                IMFSample* sample = (v.vt == VT_UNKNOWN && v.punkVal) ? (IMFSample*)v.punkVal : nullptr;
                if (sample) {
                    IMFMediaBuffer* buf = nullptr;
                    sample->ConvertToContiguousBuffer(&buf);
                    BYTE* data = nullptr; DWORD len = 0;
                    buf->Lock(&data, nullptr, &len);
                    uint64_t sum = 0; for (DWORD k = 0; k < len; k++) sum += data[k];
                    printf("  sample len=%lu mean=%.3f\n", (unsigned long)len, len ? (double)sum / len : 0.0);
                    buf->Unlock(); buf->Release();
                }
                PropVariantClear(&v);
                ev->Release();
                printf("direct OK\n");
                return 0;
            }
            ev->Release();
        }
        Sleep(50);
    }
    printf("direct: no MEMediaSample within 2s\n");
    return 5;
}


static int ActivateTest(const Args& a) {
    IMFActivate* act = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_PSCAM_MEDIASOURCE, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&act));
    printf("CoCreateInstance(IMFActivate) hr=0x%08lx act=%p\n", (unsigned long)hr, (void*)act);
    if (FAILED(hr)) { Hr("CoCreateInstance", hr); return 3; }
    act->SetUINT32(PSCAM_ACT_KIND, a.kind);
    act->SetUINT32(PSCAM_ACT_EYE, 1);
    IMFMediaSource* src = nullptr;
    hr = act->ActivateObject(IID_IMFMediaSource, (void**)&src);
    printf("ActivateObject hr=0x%08lx\n", (unsigned long)hr);
    if (FAILED(hr)) { Hr("ActivateObject", hr); act->Release(); return 4; }
    IMFPresentationDescriptor* pd = nullptr;
    hr = src->CreatePresentationDescriptor(&pd);
    printf("CreatePresentationDescriptor hr=0x%08lx\n", (unsigned long)hr);
    if (FAILED(hr)) return 5;
    IMFSourceReader* reader = nullptr;
    hr = MFCreateSourceReaderFromMediaSource(src, nullptr, &reader);
    printf("CreateSourceReader hr=0x%08lx\n", (unsigned long)hr);
    if (FAILED(hr)) return 6;
    IMFStreamDescriptor* sd = nullptr; BOOL sel = FALSE;
    pd->GetStreamDescriptorByIndex(0, &sel, &sd);
    IMFMediaTypeHandler* handler = nullptr; sd->GetMediaTypeHandler(&handler);
    IMFMediaType* mt = nullptr; handler->GetMediaTypeByIndex(0, &mt);
    hr = reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, mt);
    printf("SetCurrentMediaType hr=0x%08lx\n", (unsigned long)hr);
    if (FAILED(hr)) return 7;
    DWORD flags = 0; LONGLONG ts = 0; IMFSample* sample = nullptr;
    hr = reader->ReadSample(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, nullptr, &flags, &ts, &sample);
    printf("ReadSample hr=0x%08lx sample=%p flags=%lu\n", (unsigned long)hr, (void*)sample, (unsigned long)flags);
    if (sample) sample->Release();
    return SUCCEEDED(hr) ? 0 : 8;
}

static int Publish(const Args& a) {
    BOOL supported = FALSE;
    HRESULT hr = MFIsVirtualCameraTypeSupported(MFVirtualCameraType_SoftwareCameraSource, &supported);
    printf("MFIsVirtualCameraTypeSupported hr=0x%08lx supported=%d\n", (unsigned long)hr, (int)supported);
    if (FAILED(hr) || !supported) { Hr("virtual camera type unsupported", hr); return 4; }
    IMFVirtualCamera* cams[2] = {nullptr, nullptr};
    LPCWSTR names[2] = {L"PSCamera Left", L"PSCamera Right"};
    for (UINT32 eye = 0; eye < 2; eye++) {
        for (int attempt = 0; attempt < 2 && !cams[eye]; attempt++) {
            const wchar_t* sid = attempt == 0 ? PSCamClsidStringForEye(eye) : PSCAM_MEDIASOURCE_CLSID_STR;
            hr = MFCreateVirtualCamera(MFVirtualCameraType_SoftwareCameraSource,
                                       MFVirtualCameraLifetime_Session,
                                       MFVirtualCameraAccess_CurrentUser,
                                       names[eye], sid,
                                       nullptr, 0, &cams[eye]);
            if (FAILED(hr)) { printf("MFCreateVirtualCamera attempt %d sid=%ls failed 0x%08lx\n", attempt, sid, (unsigned long)hr); continue; }
            cams[eye]->SetUINT32(PSCAM_ACT_KIND, a.kind);
            cams[eye]->SetUINT32(PSCAM_ACT_EYE, eye);
            hr = cams[eye]->Start(nullptr);
            if (FAILED(hr)) { printf("Start attempt %d sid=%ls failed 0x%08lx - retrying legacy\n", attempt, sid, (unsigned long)hr); cams[eye]->Shutdown(); cams[eye]->Release(); cams[eye] = nullptr; }
        }
        if (!cams[eye]) hr = E_FAIL;
        if (FAILED(hr)) {
            Hr(eye == 0 ? "MFCreateVirtualCamera(Left)" : "MFCreateVirtualCamera(Right)", hr);
            printf("hint: media source CLSID must be registered (scripts/register-mediasource.ps1, elevated)\n");
            for (auto* c : cams) if (c) c->Release();
            return 5;
        }
        if (FAILED(hr)) { Hr("IMFVirtualCamera::Start", hr); for (auto* c : cams) if (c) c->Release(); return 6; }
        printf("published eye=%u name=PSCamera %s (session/current-user)\n", eye, eye ? "Right" : "Left");
    }
    printf("holding %d seconds (virtual cams enumerable)...\n", a.seconds);
    for (int i = 0; i < a.seconds; i++) Sleep(1000);
    for (auto* c : cams) {
        if (c) { c->Stop(); c->Remove(); c->Shutdown(); c->Release(); }
    }
    printf("publish done (stopped/removed/shutdown)\n");
    return 0;
}

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    Args a;
    ParseArgs(argc, argv, a);
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(hr)) { Hr("CoInitializeEx", hr); return 2; }
    hr = MFStartup(MF_VERSION);
    if (FAILED(hr)) { Hr("MFStartup", hr); return 2; }
    int rc = 4;
    if (a.mode == "--selftest") rc = SelfTest(a);
    else if (a.mode == "--publish") rc = Publish(a);
    else if (a.mode == "--direct") rc = DirectTest(a);
    else if (a.mode == "--activate-test") rc = ActivateTest(a);
    else if (a.mode == "--supported") {
        BOOL s = FALSE;
        hr = MFIsVirtualCameraTypeSupported(MFVirtualCameraType_SoftwareCameraSource, &s);
        printf("supported hr=0x%08lx supported=%d\n", (unsigned long)hr, (int)s);
        rc = (SUCCEEDED(hr) && s) ? 0 : 4;
    }
    MFShutdown();
    CoUninitialize();
    return rc;
}