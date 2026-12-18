// Shared IDs/contracts for the PSCamera virtual-camera media source.
// Our own code. GUIDs generated fresh for this project.
#pragma once
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <guiddef.h>

// CLSID of our custom media source activate factory (registered HKLM by
// scripts/register-mediasource.ps1; Frame Server CoCreates it on activation).
inline const GUID CLSID_PSCAM_MEDIASOURCE = {0x319b5368, 0x213f, 0x47ff, {0x8c, 0xda, 0x83, 0xce, 0x6c, 0x69, 0xc5, 0x09}};
inline const wchar_t* PSCAM_MEDIASOURCE_CLSID_STR = L"{319B5368-213F-47FF-8CDA-83CE6C69C509}";
// Frozen per-eye CLSIDs (two named cameras, two CLSIDs).
// Left = eye 0, Right = eye 1. Generated 2026-12-11, never reuse/change after install.
inline const GUID CLSID_PSCAM_LEFT = {0x682b42e3, 0x9ae4, 0x4524, {0xa6, 0x59, 0x77, 0xb7, 0x27, 0x8d, 0x27, 0xbc}};
inline const GUID CLSID_PSCAM_RIGHT = {0xbd03724c, 0x7878, 0x4046, {0x95, 0x3d, 0x33, 0xdd, 0x02, 0x3d, 0x5e, 0x4c}};
inline const wchar_t* PSCAM_CLSID_LEFT_STR = L"{682B42E3-9AE4-4524-A659-77B7278D27BC}";
inline const wchar_t* PSCAM_CLSID_RIGHT_STR = L"{BD03724C-7878-4046-953D-33DD023D5E4C}";
// Frozen combined CLSID (single merged eye-size view, eye attribute = 3).
// Generated 2026-12-12, never reuse/change after install.
inline const GUID CLSID_PSCAM_COMBINED = {0x93de04bf, 0xc6b6, 0x429e, {0x93, 0x5b, 0x7d, 0xb0, 0x44, 0xa5, 0x85, 0xff}};
inline const wchar_t* PSCAM_CLSID_COMBINED_STR = L"{93DE04BF-C6B6-429E-935B-7DB044A585FF}";
inline const wchar_t* PSCamClsidStringForEye(UINT32 eye) { return eye == 3 ? PSCAM_CLSID_COMBINED_STR : (eye ? PSCAM_CLSID_RIGHT_STR : PSCAM_CLSID_LEFT_STR); }

// Activation attribute keys (set on IMFVirtualCamera object; forwarded to
// the activate object / media source by Frame Server).
// PSCam activation kind: UINT32 0 = synthetic test pattern generated in the
// media source DLL, 1 = live frames pulled from the app over named pipe.
inline const GUID PSCAM_ACT_KIND = {0xe6eed4f0, 0x11a5, 0x40c3, {0x8c, 0x80, 0xe4, 0x2e, 0xef, 0x24, 0x12, 0xa5}};
// PSCam eye index: UINT32 0 = Left, 1 = Right.
inline const GUID PSCAM_ACT_EYE = {0xf5f15a5c, 0xd667, 0x449d, {0x80, 0x84, 0x44, 0xfa, 0x08, 0xc0, 0xe3, 0xbf}};

// Named-pipe contract (live kind): per-device pipe, app is server.
// DLL (Frame Server process) connects as client and reads exactly
// width*height*3/2 bytes of NV12 for the negotiated geometry (DLL converts
// to the negotiated subtype). Short/timeout reads fall back to synthetic.
// Request versions (app accepts all, DLL sends newest it supports):
//   v1: 'F' + {w,h,fourcc} (13 B total)
//   v2: 'G' + {ver=2,w,h,fourcc,fps} (21 B total)
//   v3: 'G' + {ver=3,w,h,fourcc,fps,kind} (25 B total; kind 0=Left,1=Right,3=Combined)
// App always replies NV12 in the requested geometry (native, or scaled
// from the current mode's eyes / composed fused view for combined).
inline const wchar_t* PSCAM_PIPE_EYE0 = L"\\\\.\\pipe\\PSCameraEye0";
inline const wchar_t* PSCAM_PIPE_EYE1 = L"\\\\.\\pipe\\PSCameraEye1";
inline const wchar_t* PSCAM_PIPE_COMBINED = L"\\\\.\\pipe\\PSCameraCombined";

inline const wchar_t* PSCAM_PIPE_TIERQUERY = L"\\\\.\\pipe\\PSCameraTierQuery";
inline const wchar_t* PSCamTierPipeName() { return PSCAM_PIPE_TIERQUERY; }
inline const wchar_t* PSCamPipeName(UINT32 eye) { return eye == 3 ? PSCAM_PIPE_COMBINED : (eye ? PSCAM_PIPE_EYE1 : PSCAM_PIPE_EYE0); }
