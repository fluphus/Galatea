// Classic-COM declarations for the Windows.Graphics.Capture interop surface.
//
// WHY THIS FILE EXISTS
//   A non-packaged Win32 host needs three interop entry points that are not
//   part of the base C++/WinRT projection:
//     * IGraphicsCaptureItemInterop          (HWND -> GraphicsCaptureItem)
//     * IDirect3DDxgiInterfaceAccess         (IDirect3DSurface -> ID3D11Texture2D)
//     * CreateDirect3D11DeviceFromDXGIDevice (IDXGIDevice -> IDirect3DDevice)
//   Upstream these are declared in <windows.graphics.capture.interop.h> and
//   <windows.graphics.directx.direct3d11.interop.h>. The Windows SDK
//   10.0.26100 C++/WinRT projection installed on this machine does NOT ship
//   those interop headers (verified: cppwinrt/winrt only carries the xaml/web
//   interop projections), so the interfaces are re-declared here exactly as the
//   official headers do: same GUIDs, same vtable order.
//
//   If a future SDK/toolchain provides the official headers, delete this file
//   and swap the two includes - nothing else changes.
#pragma once

#include <windows.h>

#include <dxgi.h>
#include <inspectable.h>
#include <unknwn.h>

namespace wp::wgc_interop {

// IID {3628E81B-3CAC-4C60-B7F4-23CE0E0C3356}
MIDL_INTERFACE("3628E81B-3CAC-4C60-B7F4-23CE0E0C3356")
IGraphicsCaptureItemInterop : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE CreateForWindow(HWND window, REFIID iid, void** result) = 0;
    virtual HRESULT STDMETHODCALLTYPE CreateForMonitor(HMONITOR monitor, REFIID iid,
                                                       void** result) = 0;
};

// IID {A9B3D012-3DF2-4EE3-B8D1-8695F457D3C1}
MIDL_INTERFACE("A9B3D012-3DF2-4EE3-B8D1-8695F457D3C1")
IDirect3DDxgiInterfaceAccess : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE GetInterface(REFIID iid, void** object) = 0;
};

}  // namespace wp::wgc_interop

// IDXGIDevice -> WinRT IDirect3DDevice. Exported by d3d11.dll
// (verified on this machine with dumpbin: ordinal 16,
// CreateDirect3D11DeviceFromDXGIDevice).
extern "C" HRESULT WINAPI CreateDirect3D11DeviceFromDXGIDevice(
    ::IDXGIDevice* dxgi_device, ::IInspectable** graphics_device);
