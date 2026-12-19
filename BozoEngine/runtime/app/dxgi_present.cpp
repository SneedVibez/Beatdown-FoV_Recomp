// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The Bozos (boubou666 and Arzaroth). MIT licence (see LICENSE at the repository root).

#include "dxgi_present.h"

#ifdef _WIN32
#include "bozo/render/gl.h"

#include <SDL3/SDL.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_6.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <string>

namespace bozo::app
{
    namespace
    {
        namespace gl = render::gl;

        // WGL_NV_DX_interop / WGL_NV_DX_interop2 (Direct3D 11 resources).
        constexpr gl::GLenum kWglAccessWriteDiscard = 0x0002;
        using OpenDevice = HANDLE(WINAPI *)(void *device);
        using CloseDevice = BOOL(WINAPI *)(HANDLE device);
        using RegisterObject = HANDLE(WINAPI *)(HANDLE device, void *object, gl::GLuint name, gl::GLenum type, gl::GLenum access);
        using UnregisterObject = BOOL(WINAPI *)(HANDLE device, HANDLE object);
        using LockObjects = BOOL(WINAPI *)(HANDLE device, gl::GLint count, HANDLE *objects);
        using GetExtensionsString = const char *(WINAPI *)(HDC dc);
        using CreateDevice = decltype(&D3D11CreateDevice);
        using CreateFactory = HRESULT(WINAPI *)(REFIID, void **);

        template <class T> void release(T *&p)
        {
            if (p)
                p->Release();
            p = nullptr;
        }

        std::string lower(std::string s)
        {
            for (char &c : s)
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            return s;
        }

        std::string narrow(const wchar_t *w)
        {
            std::string s;
            for (; *w; ++w)
                s += *w < 128 ? static_cast<char>(*w) : '?';
            return s;
        }
    }

    struct DxgiPresenter::Impl
    {
        HMODULE d3d11 = nullptr, dxgi = nullptr;
        OpenDevice openDevice = nullptr;
        CloseDevice closeDevice = nullptr;
        RegisterObject registerObject = nullptr;
        UnregisterObject unregisterObject = nullptr;
        LockObjects lockObjects = nullptr, unlockObjects = nullptr;
        ID3D11Device *device = nullptr;
        ID3D11DeviceContext *context = nullptr;
        IDXGISwapChain2 *swapChain = nullptr;
        HANDLE waitable = nullptr;
        HANDLE interopDevice = nullptr;
        ID3D11Texture2D *picture = nullptr; // OpenGL's picture, copied into the swap chain's current buffer
        HANDLE interopBuffer = nullptr;
        gl::GLuint renderbuffer = 0, framebuffer = 0;
        int width = 0, height = 0;
        bool tearing = false, locked = false;
        UINT flags = 0;

        void dropBuffer()
        {
            const gl::Api &g = gl::api();
            if (locked)
            {
                unlockObjects(interopDevice, 1, &interopBuffer);
                locked = false;
            }
            if (interopBuffer)
                unregisterObject(interopDevice, interopBuffer);
            interopBuffer = nullptr;
            release(picture);
            if (framebuffer)
                g.DeleteFramebuffers(1, &framebuffer);
            if (renderbuffer)
                g.DeleteRenderbuffers(1, &renderbuffer);
            framebuffer = renderbuffer = 0;
        }

        // The picture's texture (the swap chain's size) shared with OpenGL as a renderbuffer, in a framebuffer of its
        // own. Not the swap chain's buffer itself: Direct3D 11 rotates the flip model's buffers behind buffer 0, and a
        // renderbuffer shared with it stays on one of them (OpenGL's pictures reached every other present, or none).
        // Null, or what failed.
        const char *takeBuffer()
        {
            const gl::Api &g = gl::api();
            D3D11_TEXTURE2D_DESC desc{};
            desc.Width = static_cast<UINT>(width);
            desc.Height = static_cast<UINT>(height);
            desc.MipLevels = 1;
            desc.ArraySize = 1;
            desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            desc.SampleDesc.Count = 1;
            desc.Usage = D3D11_USAGE_DEFAULT;
            desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
            if (FAILED(device->CreateTexture2D(&desc, nullptr, &picture)))
                return "CreateTexture2D";
            g.GenRenderbuffers(1, &renderbuffer);
            g.BindRenderbuffer(gl::kRenderbuffer, renderbuffer); // (a name is an object once bound)
            g.BindRenderbuffer(gl::kRenderbuffer, 0);
            interopBuffer = registerObject(interopDevice, picture, renderbuffer, gl::kRenderbuffer, kWglAccessWriteDiscard);
            if (!interopBuffer)
                return "wglDXRegisterObjectNV";
            g.GenFramebuffers(1, &framebuffer);
            if (!lockObjects(interopDevice, 1, &interopBuffer))
                return "wglDXLockObjectsNV";
            locked = true;
            g.BindFramebuffer(gl::kFramebuffer, framebuffer);
            g.FramebufferRenderbuffer(gl::kFramebuffer, gl::kColorAttachment0, gl::kRenderbuffer, renderbuffer);
            const gl::GLenum status = g.CheckFramebufferStatus(gl::kFramebuffer);
            g.BindFramebuffer(gl::kFramebuffer, 0);
            if (status != gl::kFramebufferComplete)
            {
                static char text[48];
                std::snprintf(text, sizeof(text), "framebuffer status 0x%04x", status);
                return text;
            }
            return nullptr;
        }
    };

    bool DxgiPresenter::start(SDL_Window *window, const char *renderer)
    {
        shutdown();
        const auto fail = [&](const char *what, long code = 0)
        {
            std::fprintf(stderr, "[window] DXGI present unavailable (%s%s): OpenGL's own swap\n", what,
                         code ? (" " + std::to_string(code)).c_str() : "");
            shutdown();
            return false;
        };
        HWND hwnd = static_cast<HWND>(SDL_GetPointerProperty(SDL_GetWindowProperties(window), SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
        if (!hwnd)
            return fail("no window handle");
        m_impl = new Impl;
        Impl &d = *m_impl;

        // The extension (WGL_NV_DX_interop2: Direct3D 11 resources) and its functions.
        const auto wglGetCurrentDCFn = reinterpret_cast<HDC(WINAPI *)()>(
            reinterpret_cast<void *>(GetProcAddress(GetModuleHandleW(L"opengl32.dll"), "wglGetCurrentDC")));
        const auto extensions = reinterpret_cast<GetExtensionsString>(SDL_GL_GetProcAddress("wglGetExtensionsStringARB"));
        const char *list = extensions && wglGetCurrentDCFn ? extensions(wglGetCurrentDCFn()) : nullptr;
        if (!list || !std::strstr(list, "WGL_NV_DX_interop2"))
            return fail("no WGL_NV_DX_interop2");
        d.openDevice = reinterpret_cast<OpenDevice>(SDL_GL_GetProcAddress("wglDXOpenDeviceNV"));
        d.closeDevice = reinterpret_cast<CloseDevice>(SDL_GL_GetProcAddress("wglDXCloseDeviceNV"));
        d.registerObject = reinterpret_cast<RegisterObject>(SDL_GL_GetProcAddress("wglDXRegisterObjectNV"));
        d.unregisterObject = reinterpret_cast<UnregisterObject>(SDL_GL_GetProcAddress("wglDXUnregisterObjectNV"));
        d.lockObjects = reinterpret_cast<LockObjects>(SDL_GL_GetProcAddress("wglDXLockObjectsNV"));
        d.unlockObjects = reinterpret_cast<LockObjects>(SDL_GL_GetProcAddress("wglDXUnlockObjectsNV"));
        if (!d.openDevice || !d.closeDevice || !d.registerObject || !d.unregisterObject || !d.lockObjects || !d.unlockObjects)
            return fail("WGL_NV_DX_interop functions missing");

        // Direct3D 11 on OpenGL's own adapter (the one named as GL_RENDERER names it: NVIDIA's "NVIDIA GeForce RTX 5080/
        // PCIe/SSE2" holds DXGI's "NVIDIA GeForce RTX 5080"); else the default one.
        d.d3d11 = LoadLibraryW(L"d3d11.dll");
        d.dxgi = LoadLibraryW(L"dxgi.dll");
        const auto createDevice = d.d3d11 ? reinterpret_cast<CreateDevice>(reinterpret_cast<void *>(GetProcAddress(d.d3d11, "D3D11CreateDevice"))) : nullptr;
        const auto createFactory = d.dxgi ? reinterpret_cast<CreateFactory>(reinterpret_cast<void *>(GetProcAddress(d.dxgi, "CreateDXGIFactory1"))) : nullptr;
        if (!createDevice || !createFactory)
            return fail("no Direct3D 11");
        IDXGIFactory2 *factory = nullptr;
        if (FAILED(createFactory(__uuidof(IDXGIFactory2), reinterpret_cast<void **>(&factory))))
            return fail("no DXGI 1.2 factory");
        IDXGIAdapter1 *adapter = nullptr;
        const std::string glName = lower(renderer ? renderer : "");
        for (UINT i = 0;; ++i)
        {
            IDXGIAdapter1 *a = nullptr;
            if (factory->EnumAdapters1(i, &a) != S_OK)
                break;
            DXGI_ADAPTER_DESC1 desc{};
            a->GetDesc1(&desc);
            const std::string name = lower(narrow(desc.Description));
            if (!adapter && !name.empty() && !(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) && glName.find(name) != std::string::npos)
                adapter = a;
            else
                a->Release();
        }
        const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
        const HRESULT made = createDevice(adapter, adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                          D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, 3, D3D11_SDK_VERSION, &d.device, nullptr, &d.context);
        release(adapter);
        if (FAILED(made))
        {
            release(factory);
            return fail("D3D11CreateDevice", made);
        }

        // Tearing allowed (presents without vsync at once, in a window too) where the system has it.
        BOOL tearing = FALSE;
        if (IDXGIFactory5 *f5 = nullptr; SUCCEEDED(factory->QueryInterface(__uuidof(IDXGIFactory5), reinterpret_cast<void **>(&f5))))
        {
            if (FAILED(f5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearing, sizeof(tearing))))
                tearing = FALSE;
            f5->Release();
        }
        d.tearing = tearing != FALSE;
        d.flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT | (d.tearing ? static_cast<UINT>(DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) : 0u);

        // The window's size now (begin() follows it); SDR sRGB pictures, two buffers.
        int w = 0, h = 0;
        SDL_GetWindowSizeInPixels(window, &w, &h);
        DXGI_SWAP_CHAIN_DESC1 desc{};
        desc.Width = static_cast<UINT>(std::max(w, 1));
        desc.Height = static_cast<UINT>(std::max(h, 1));
        desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        desc.BufferCount = 2;
        desc.Scaling = DXGI_SCALING_NONE;
        desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
        desc.Flags = d.flags;
        IDXGISwapChain1 *chain = nullptr;
        HRESULT hr = factory->CreateSwapChainForHwnd(d.device, hwnd, &desc, nullptr, nullptr, &chain);
        if (FAILED(hr))
        {
            desc.Scaling = DXGI_SCALING_STRETCH; // (Windows 7's DXGI: no SCALING_NONE)
            hr = factory->CreateSwapChainForHwnd(d.device, hwnd, &desc, nullptr, nullptr, &chain);
        }
        if (SUCCEEDED(hr))
            factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER | DXGI_MWA_NO_WINDOW_CHANGES); // SDL keeps the modes
        release(factory);
        if (FAILED(hr))
            return fail("CreateSwapChainForHwnd", hr);
        hr = chain->QueryInterface(__uuidof(IDXGISwapChain2), reinterpret_cast<void **>(&d.swapChain));
        chain->Release();
        if (FAILED(hr))
            return fail("no IDXGISwapChain2", hr);
        // One present queued at most: the one after waits until the monitor took this one (OpenGL's swap and glFinish).
        d.swapChain->SetMaximumFrameLatency(1);
        d.waitable = d.swapChain->GetFrameLatencyWaitableObject();
        if (IDXGISwapChain3 *c3 = nullptr; SUCCEEDED(d.swapChain->QueryInterface(__uuidof(IDXGISwapChain3), reinterpret_cast<void **>(&c3))))
        {
            c3->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709); // SDR sRGB: Windows maps it on an HDR desktop
            c3->Release();
        }

        d.interopDevice = d.openDevice(d.device);
        if (!d.interopDevice)
            return fail("wglDXOpenDeviceNV");
        d.width = static_cast<int>(desc.Width);
        d.height = static_cast<int>(desc.Height);
        if (const char *failed = d.takeBuffer())
            return fail(failed);
        std::fprintf(stderr, "[window] presents through DXGI (flip model%s)\n", d.tearing ? ", tearing allowed without vsync" : "");
        return true;
    }

    unsigned DxgiPresenter::begin(int width, int height)
    {
        if (!m_impl)
            return 0;
        Impl &d = *m_impl;
        width = std::max(width, 1);
        height = std::max(height, 1);
        if (width != d.width || height != d.height)
        {
            // Every reference to the old buffers given up first (OpenGL's included: unregistered), then resized.
            d.dropBuffer();
            d.context->ClearState();
            d.context->Flush();
            const HRESULT hr = d.swapChain->ResizeBuffers(0, static_cast<UINT>(width), static_cast<UINT>(height), DXGI_FORMAT_UNKNOWN, d.flags);
            d.width = width;
            d.height = height;
            const char *failed = FAILED(hr) ? "ResizeBuffers" : d.takeBuffer();
            if (failed)
            {
                std::fprintf(stderr, "[window] DXGI present: the %dx%d buffers failed (%s, %08lx): OpenGL's own swap from now on\n", width,
                             height, failed, static_cast<unsigned long>(hr));
                shutdown();
                return 0;
            }
        }
        if (!d.locked)
        {
            if (!d.lockObjects(d.interopDevice, 1, &d.interopBuffer))
            {
                std::fprintf(stderr, "[window] DXGI present: the back buffer could not be locked: OpenGL's own swap from now on\n");
                shutdown();
                return 0;
            }
            d.locked = true;
        }
        return d.framebuffer;
    }

    bool DxgiPresenter::present(int interval)
    {
        if (!m_impl)
            return false;
        Impl &d = *m_impl;
        if (d.locked)
        {
            d.unlockObjects(d.interopDevice, 1, &d.interopBuffer); // (OpenGL's commands on it flushed before Direct3D's)
            d.locked = false;
        }
        // The picture into the swap chain's current buffer.
        ID3D11Texture2D *buffer = nullptr;
        if (SUCCEEDED(d.swapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void **>(&buffer))))
        {
            d.context->CopyResource(buffer, d.picture);
            buffer->Release();
        }
        const UINT flags = interval == 0 && d.tearing ? DXGI_PRESENT_ALLOW_TEARING : 0u;
        const HRESULT hr = d.swapChain->Present(interval > 0 ? 1u : 0u, flags);
        if (FAILED(hr))
        {
            std::fprintf(stderr, "[window] DXGI present failed (%08lx%s): OpenGL's own swap from now on\n", static_cast<unsigned long>(hr),
                         hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET ? ", the device was removed" : "");
            shutdown();
            return false;
        }
        if (interval > 0 && d.waitable)
            WaitForSingleObjectEx(d.waitable, 100, FALSE);
        return true;
    }

    void DxgiPresenter::shutdown()
    {
        if (!m_impl)
            return;
        Impl &d = *m_impl;
        if (d.interopDevice)
        {
            d.dropBuffer();
            d.closeDevice(d.interopDevice);
        }
        if (d.waitable)
            CloseHandle(d.waitable);
        release(d.swapChain);
        if (d.context)
        {
            d.context->ClearState();
            d.context->Flush();
        }
        release(d.context);
        release(d.device);
        if (d.d3d11)
            FreeLibrary(d.d3d11);
        if (d.dxgi)
            FreeLibrary(d.dxgi);
        delete m_impl;
        m_impl = nullptr;
    }
}
#else
namespace bozo::app
{
    struct DxgiPresenter::Impl
    {
    };
    bool DxgiPresenter::start(SDL_Window *, const char *) { return false; }
    unsigned DxgiPresenter::begin(int, int) { return 0; }
    bool DxgiPresenter::present(int) { return false; }
    void DxgiPresenter::shutdown() {}
}
#endif
