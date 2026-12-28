#ifndef COBJMACROS
#define COBJMACROS
#endif
#include "../shared/transport.h"
#include "../shared/video.h"
#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <d3d10_1.h>
#include <wchar.h>
#include <d3d11.h>
#include <dxgi1_3.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <mferror.h>
#include <objbase.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "devices.h"
#include "audio.h"

#define SAFE_RELEASE(p) do { if(p) { (p)->lpVtbl->Release(p); (p)=NULL; } } while(0)
static FILE *diagnostics;
static const char *lastStage = "startup";
static HRESULT lastResult = S_OK;
static void trace_failure(const char *stage, HRESULT hr) {
    lastStage = stage;
    lastResult = hr;
    if (diagnostics) {
        fprintf(diagnostics, "%s: 0x%08lx\n", stage, (unsigned long)(uint32_t)hr);
        fflush(diagnostics);
    }
}
#define CHECK(x) do { hr=(x); if(FAILED(hr)) {trace_failure(#x,hr);goto fail;} } while(0)
#define APP_END (WM_APP+1)
#define APP_READY (WM_APP+2)
#define APP_CLIP (WM_APP+3)
#define APP_RTT (WM_APP+4)
#define APP_MODE (WM_APP+5)
#define APP_NOTICE (WM_APP+6)
#define APP_KEY (WM_APP+7)
#define APP_KEYRESET (WM_APP+8)
#define KEYBOARD_TIMER 2
static HWND window, ipEdit, keyEdit, connectButton, hint, safeCheck, savedList, savedTitle, forgetButton;
static BOOL savedConnection;
static uint8_t expectedID[32];
static int discover_address(const uint8_t *wanted, char out[64]);
static void refresh_saved(void);
static BOOL safeMode;
static wchar_t failureText[512];
static SRWLOCK imageLock = SRWLOCK_INIT;
static uint32_t *latestImage;
static unsigned latestWidth, latestHeight;
static LONG softwarePresent;
static LONG presentationMode;
static HANDLE worker;
static SRWLOCK wireLock = SRWLOCK_INIT;
static cn_session wire;
static cn_socket active = CN_BAD;
static LONG connected, closing, frameWidth, frameHeight;
static uint32_t portNumber, maxRecord;
static uint8_t pairingKey[32];
static char address[64];
static LARGE_INTEGER clockFreq;
static LONG mouseButtons;
static HHOOK keyboardHook;
static BOOL keyboardReady, keyboardActive;
static BYTE capturedKeys[768], virtualKeys[256], macKeys[128];
static BOOL capsLocked, nativeDeadKey;
static uint32_t keyboardLayout;
static uint16_t keyboardEpoch;

static int lastX = -1, lastY = -1;

// Video decoding and presentation.
typedef struct {
    ID3D11Device *device;
    ID3D11DeviceContext *ctx;
    ID3D11VideoDevice *video;
    ID3D11VideoContext *vctx;
    IDXGISwapChain2 *swap;
    ID3D11VideoProcessorEnumerator *enumerator;
    ID3D11VideoProcessor *processor;
    ID3D11VideoProcessorOutputView *out;
    ID3D11Texture2D *upload, *intermediate, *back;
    IMFDXGIDeviceManager *manager;
    IMFTransform *decoder;
    UINT width, height, codedWidth, codedHeight, cropX, cropY, sw, sh, stride, resetToken, fps;
    BOOL gpu, decoderOwnsSamples, gdi, firstFrame, waitingForIDR;
    LONGLONG pts;
} Render;

static RECT content_rect(int cw, int ch, int w, int h) {
    RECT r = {0, 0, cw, ch};
    if (cw < 1 || ch < 1 || w < 1 || h < 1) return r;
    int dw = cw, dh = (int)((int64_t)cw*h / w);
    if (dh > ch) {
        dh = ch;
        dw = (int)((int64_t)ch*w / h);
    }
    r.left = (cw - dw) / 2;
    r.top = (ch - dh) / 2;
    r.right = r.left + dw;
    r.bottom = r.top + dh;
    return r;
}

static void release_views(Render *r) {
    SAFE_RELEASE(r->out);
    SAFE_RELEASE(r->intermediate);
    SAFE_RELEASE(r->back);
    SAFE_RELEASE(r->processor);
    SAFE_RELEASE(r->enumerator);
}

static void decoder_free(Render *r) {
    if (r->decoder) {
        IMFTransform_ProcessMessage(r->decoder, MFT_MESSAGE_COMMAND_FLUSH, 0);
        IMFTransform_ProcessMessage(r->decoder, MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
    }
    SAFE_RELEASE(r->decoder);
    SAFE_RELEASE(r->manager);
    r->gpu = FALSE;
}

static void graphics_free(Render *r) {
    release_views(r);
    SAFE_RELEASE(r->upload);
    SAFE_RELEASE(r->swap);
    SAFE_RELEASE(r->vctx);
    SAFE_RELEASE(r->video);
    SAFE_RELEASE(r->ctx);
    SAFE_RELEASE(r->device);
}

static void render_free(Render *r) {
    decoder_free(r);
    graphics_free(r);
}

static void reset_image(void) {
    AcquireSRWLockExclusive(&imageLock);
    free(latestImage);
    latestImage = NULL;
    latestWidth = latestHeight = 0;
    ReleaseSRWLockExclusive(&imageLock);
    InterlockedExchange(&softwarePresent, 0);
}

static HRESULT render_init(Render *r) {
    HRESULT hr;
    IDXGIDevice *dxgi = NULL;
    IDXGIAdapter *adapter = NULL;
    IDXGIFactory2 *factory = NULL;
    IDXGISwapChain1 *swap1 = NULL;
    ID3D10Multithread *multi = NULL;
    RECT rect;
    GetClientRect(window, &rect);
    r->sw = (UINT)max(1, rect.right);
    r->sh = (UINT)max(1, rect.bottom);
    CHECK(D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, D3D11_CREATE_DEVICE_BGRA_SUPPORT |
        D3D11_CREATE_DEVICE_VIDEO_SUPPORT, NULL, 0, D3D11_SDK_VERSION, &r->device, NULL, &r->ctx));
    CHECK(ID3D11Device_QueryInterface(r->device, &IID_ID3D11VideoDevice, (void**)&r->video));
    CHECK(ID3D11DeviceContext_QueryInterface(r->ctx, &IID_ID3D11VideoContext, (void**)&r->vctx));
    if (SUCCEEDED(ID3D11DeviceContext_QueryInterface(r->ctx, &IID_ID3D10Multithread, (void**)&multi))) {
        ID3D10Multithread_SetMultithreadProtected(multi, TRUE);
        SAFE_RELEASE(multi);
    }
    CHECK(ID3D11Device_QueryInterface(r->device, &IID_IDXGIDevice, (void**)&dxgi));
    CHECK(IDXGIDevice_GetAdapter(dxgi, &adapter));
    CHECK(IDXGIAdapter_GetParent(adapter, &IID_IDXGIFactory2, (void**)&factory));
    DXGI_SWAP_CHAIN_DESC1 desc = {0};
    desc.Width = r->sw;
    desc.Height = r->sh;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 2;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    desc.Scaling = DXGI_SCALING_STRETCH;
    desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    desc.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
    CHECK(IDXGIFactory2_CreateSwapChainForHwnd(factory, (IUnknown*)r->device, window, &desc, NULL, NULL, &swap1));
    CHECK(IDXGISwapChain1_QueryInterface(swap1, &IID_IDXGISwapChain2, (void**)&r->swap));
    CHECK(IDXGISwapChain2_SetMaximumFrameLatency(r->swap, 1));
    IDXGIFactory2_MakeWindowAssociation(factory, window, DXGI_MWA_NO_ALT_ENTER);
    hr = S_OK;
fail:
    SAFE_RELEASE(swap1);
    SAFE_RELEASE(factory);
    SAFE_RELEASE(adapter);
    SAFE_RELEASE(dxgi);
    SAFE_RELEASE(multi);
    return hr;
}

static HRESULT prepare_views(Render *r) {
    RECT rc;
    GetClientRect(window, &rc);
    if (rc.right < 1 || rc.bottom < 1) return S_FALSE;
    HRESULT hr;
    ID3D11Texture2D *back = NULL;
    if ((UINT)rc.right != r->sw || (UINT)rc.bottom != r->sh) {
        release_views(r);
        r->sw = (UINT)rc.right;
        r->sh = (UINT)rc.bottom;
        CHECK(IDXGISwapChain2_ResizeBuffers(r->swap, 0, r->sw, r->sh, DXGI_FORMAT_UNKNOWN, DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT));
    }
    if (!r->processor) {
        D3D11_VIDEO_PROCESSOR_CONTENT_DESC d = {0};
        d.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        d.InputFrameRate.Numerator = r->fps;
        d.InputFrameRate.Denominator = 1;
        d.InputWidth = r->codedWidth;
        d.InputHeight = r->codedHeight;
        d.OutputWidth = r->sw;
        d.OutputHeight = r->sh;
        d.OutputFrameRate = d.InputFrameRate;
        d.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
        CHECK(ID3D11VideoDevice_CreateVideoProcessorEnumerator(r->video, &d, &r->enumerator));
        CHECK(ID3D11VideoDevice_CreateVideoProcessor(r->video, r->enumerator, 0, &r->processor));
        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC od = {0};
        od.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        CHECK(IDXGISwapChain2_GetBuffer(r->swap, 0, &IID_ID3D11Texture2D, (void**)&back));
        hr = ID3D11VideoDevice_CreateVideoProcessorOutputView(r->video, (ID3D11Resource*)back, r->enumerator, &od, &r->out);
        if (FAILED(hr)) {
            trace_failure("Direct swapchain video output view; using intermediate target", hr);
            D3D11_TEXTURE2D_DESC td = {0};
            td.Width = r->sw;
            td.Height = r->sh;
            td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            td.MipLevels = 1;
            td.ArraySize = 1;
            td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_DEFAULT;
            td.BindFlags = D3D11_BIND_RENDER_TARGET;
            CHECK(ID3D11Device_CreateTexture2D(r->device, &td, NULL, &r->intermediate));
            CHECK(ID3D11VideoDevice_CreateVideoProcessorOutputView(r->video, (ID3D11Resource*)r->intermediate, r->enumerator, &od, &r->out));
            r->back = back;
            back = NULL;
        }
        RECT src = {(LONG)r->cropX, (LONG)r->cropY, (LONG)(r->cropX + r->width), (LONG)(r->cropY + r->height)};
        RECT dst = content_rect((int)r->sw, (int)r->sh, (int)r->width, (int)r->height);
        RECT full = {0, 0, (LONG)r->sw, (LONG)r->sh};
        D3D11_VIDEO_COLOR black = {0};
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE inputColor = {0}, outputColor = {0};
        inputColor.YCbCr_Matrix = 1;
        inputColor.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
        outputColor.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
        ID3D11VideoContext_VideoProcessorSetStreamColorSpace(r->vctx, r->processor, 0, &inputColor);
        ID3D11VideoContext_VideoProcessorSetOutputColorSpace(r->vctx, r->processor, &outputColor);
        ID3D11VideoContext_VideoProcessorSetStreamFrameFormat(r->vctx, r->processor, 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
        ID3D11VideoContext_VideoProcessorSetStreamSourceRect(r->vctx, r->processor, 0, TRUE, &src);
        ID3D11VideoContext_VideoProcessorSetStreamDestRect(r->vctx, r->processor, 0, TRUE, &dst);
        ID3D11VideoContext_VideoProcessorSetOutputTargetRect(r->vctx, r->processor, TRUE, &full);
        ID3D11VideoContext_VideoProcessorSetOutputBackgroundColor(r->vctx, r->processor, FALSE, &black);
    }
    hr = S_OK;
fail:
    SAFE_RELEASE(back);
    return hr;
}

static HRESULT show_gpu(Render *r, IMFSample *sample) {
    HRESULT hr = prepare_views(r);
    if (hr != S_OK) return hr;
    IMFMediaBuffer *buffer = NULL;
    IMFDXGIBuffer *dxgb = NULL;
    ID3D11Texture2D *texture = NULL;
    ID3D11VideoProcessorInputView *view = NULL;
    UINT sub = 0;
    BYTE *bytes = NULL;
    DWORD len = 0;
    CHECK(IMFSample_GetBufferByIndex(sample, 0, &buffer));
    if (SUCCEEDED(IMFMediaBuffer_QueryInterface(buffer, &IID_IMFDXGIBuffer, (void**)&dxgb))) {
        CHECK(IMFDXGIBuffer_GetResource(dxgb, &IID_ID3D11Texture2D, (void**)&texture));
        CHECK(IMFDXGIBuffer_GetSubresourceIndex(dxgb, &sub));
    } else {
        SAFE_RELEASE(buffer);
        CHECK(IMFSample_ConvertToContiguousBuffer(sample, &buffer));
        CHECK(IMFMediaBuffer_Lock(buffer, &bytes, NULL, &len));
        if ((uint64_t)len < (uint64_t)r->stride * r->codedHeight * 3 / 2) {
            hr = E_FAIL;
            trace_failure("NV12 buffer too short", hr);
            goto fail;
        }
        if (!r->upload) {
            D3D11_TEXTURE2D_DESC d = {0};
            d.Width = r->codedWidth;
            d.Height = r->codedHeight;
            d.MipLevels = 1;
            d.ArraySize = 1;
            d.Format = DXGI_FORMAT_NV12;
            d.SampleDesc.Count = 1;
            d.Usage = D3D11_USAGE_DEFAULT;
            CHECK(ID3D11Device_CreateTexture2D(r->device, &d, NULL, &r->upload));
        }
        ID3D11DeviceContext_UpdateSubresource(r->ctx, (ID3D11Resource*)r->upload, 0, NULL, bytes, r->stride, 0);
        IMFMediaBuffer_Unlock(buffer);
        bytes = NULL;
        texture = r->upload;
        ID3D11Texture2D_AddRef(texture);
    }
    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC id = {0};
    id.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    id.Texture2D.ArraySlice = sub;
    CHECK(ID3D11VideoDevice_CreateVideoProcessorInputView(r->video, (ID3D11Resource*)texture, r->enumerator, &id, &view));
    D3D11_VIDEO_PROCESSOR_STREAM stream = {0};
    stream.Enable = TRUE;
    stream.pInputSurface = view;
    CHECK(ID3D11VideoContext_VideoProcessorBlt(r->vctx, r->processor, r->out, 0, 1, &stream));
    if (r->intermediate) ID3D11DeviceContext_CopyResource(r->ctx, (ID3D11Resource*)r->back, (ID3D11Resource*)r->intermediate);
    // Keep at most one queued frame. A congested compositor is a drop, not a growing queue.
    hr = IDXGISwapChain2_Present(r->swap, 0, DXGI_PRESENT_DO_NOT_WAIT);
    if (hr == DXGI_ERROR_WAS_STILL_DRAWING || hr == DXGI_STATUS_OCCLUDED) hr = S_OK;
    if (FAILED(hr)) trace_failure("IDXGISwapChain2_Present", hr);
fail:
    if (bytes) IMFMediaBuffer_Unlock(buffer);
    SAFE_RELEASE(view);
    SAFE_RELEASE(texture);
    SAFE_RELEASE(dxgb);
    SAFE_RELEASE(buffer);
    return hr;
}

// A driver-independent last resort; retain only the latest converted image.
static HRESULT show_gdi(Render *r, IMFSample *sample) {
    HRESULT hr = E_FAIL;
    IMFMediaBuffer *buffer = NULL;
    IMF2DBuffer2 *two = NULL;
    BYTE *data = NULL, *base = NULL;
    DWORD len = 0;
    LONG pitch = (LONG)r->stride;
    BOOL locked = FALSE, locked2 = FALSE;
    CHECK(IMFSample_ConvertToContiguousBuffer(sample, &buffer));
    if (SUCCEEDED(IMFMediaBuffer_QueryInterface(buffer, &IID_IMF2DBuffer2, (void**)&two)) &&
        SUCCEEDED(IMF2DBuffer2_Lock2DSize(two, MF2DBuffer_LockFlags_Read, &data, &pitch, &base, &len))) {
        locked2 = TRUE;
        if (!data || !base || data < base || (size_t)(data - base) > len || pitch <= 0) {
            hr = E_FAIL;
            trace_failure("Invalid two-dimensional NV12 layout", hr);
            goto fail;
        }
        len -= (DWORD)(data - base);
    } else {
        CHECK(IMFMediaBuffer_Lock(buffer, &data, NULL, &len));
        locked = TRUE;
    }
    if (!locked2 && (uint64_t)len == (uint64_t)r->codedWidth * r->codedHeight * 3 / 2) pitch = (LONG)r->codedWidth;
    AcquireSRWLockExclusive(&imageLock);
    if (!latestImage || latestWidth != r->width || latestHeight != r->height) {
        uint32_t *next = realloc(latestImage, (size_t)r->width * r->height * 4);
        if (!next) {
            ReleaseSRWLockExclusive(&imageLock);
            hr = E_OUTOFMEMORY;
            trace_failure("BGRA allocation", hr);
            goto fail;
        }
        latestImage = next;
        latestWidth = r->width;
        latestHeight = r->height;
    }
    int ok = pitch > 0 && cn_nv12_bgra(data, len, (unsigned)pitch, r->codedHeight, r->cropX, r->cropY, r->width, r->height, latestImage);
    ReleaseSRWLockExclusive(&imageLock);
    if (!ok) {
        hr = E_FAIL;
        trace_failure("NV12 image layout", hr);
        goto fail;
    }
    InterlockedExchange(&softwarePresent, 1);
    InvalidateRect(window, NULL, FALSE);
    hr = S_OK;
fail:
    if (locked2) IMF2DBuffer2_Unlock2D(two);
    if (locked) IMFMediaBuffer_Unlock(buffer);
    SAFE_RELEASE(two);
    SAFE_RELEASE(buffer);
    return hr;
}

static HRESULT show_sample(Render *r, IMFSample *sample) {
    HRESULT hr = r->gdi ? show_gdi(r, sample) : show_gpu(r, sample);
    if (hr == S_OK && !r->firstFrame) {
        r->firstFrame = TRUE;
        InterlockedExchange(&connected, 1);
        PostMessageW(window, APP_READY, r->gpu ? 2 : r->gdi ? 0 : 1, 0);
        if (diagnostics) {
            fprintf(diagnostics, "First frame presented, DXVA=%d, GDI=%d\n", r->gpu, r->gdi);
            fflush(diagnostics);
        }
    }
    return hr;
}

static HRESULT output_type(Render *r) {
    HRESULT hr = E_FAIL;
    IMFMediaType *type = NULL;
    for (DWORD i = 0;; i++) {
        hr = IMFTransform_GetOutputAvailableType(r->decoder, 0, i, &type);
        if (FAILED(hr)) break;
        GUID subtype;
        if (SUCCEEDED(IMFMediaType_GetGUID(type, &MF_MT_SUBTYPE, &subtype)) && IsEqualGUID(&subtype, &MFVideoFormat_NV12)) {
            UINT64 size = 0;
            UINT32 w = r->width, h = r->height, stride = 0, x = 0, y = 0;
            if (SUCCEEDED(IMFMediaType_GetUINT64(type, &MF_MT_FRAME_SIZE, &size))) {
                w = (UINT32)(size >> 32);
                h = (UINT32)size;
            }
            MFVideoArea aperture = {0};
            UINT32 actual = 0;
            if (SUCCEEDED(IMFMediaType_GetBlob(type, &MF_MT_MINIMUM_DISPLAY_APERTURE, (UINT8*)&aperture, sizeof(aperture), &actual)) &&
               actual == sizeof(aperture) && aperture.OffsetX.value >= 0 && aperture.OffsetY.value >= 0 &&
               aperture.Area.cx == (LONG)r->width && aperture.Area.cy == (LONG)r->height) {
                x = (UINT32)aperture.OffsetX.value;
                y = (UINT32)aperture.OffsetY.value;
            }
            if ((w | h | x | y)&1u || w > 4096 || h > 2304 || x > w || y > h || r->width > w - x || r->height > h - y) {
                SAFE_RELEASE(type);
                continue;
            }
            if (FAILED(IMFMediaType_GetUINT32(type, &MF_MT_DEFAULT_STRIDE, &stride))) stride = w;
            if (stride < w || stride > w + 4096 || stride & 1u) {
                SAFE_RELEASE(type);
                continue;
            }
            hr = IMFTransform_SetOutputType(r->decoder, 0, type, 0);
            if (SUCCEEDED(hr)) {
                if (r->codedWidth != w || r->codedHeight != h || r->cropX != x || r->cropY != y) {
                    release_views(r);
                    SAFE_RELEASE(r->upload);
                }
                r->codedWidth = w;
                r->codedHeight = h;
                r->cropX = x;
                r->cropY = y;
                r->stride = stride;
                MFT_OUTPUT_STREAM_INFO info;
                hr = IMFTransform_GetOutputStreamInfo(r->decoder, 0, &info);
                if (SUCCEEDED(hr)) {
                    r->decoderOwnsSamples = (info.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;
                    if (diagnostics) {
                        fprintf(diagnostics, "NV12 coded=%ux%u visible=%ux%u crop=%u,%u stride=%u flags=0x%lx size=%lu alignment=%lu\n", w, h, r->width, r->height, x, y, stride, (unsigned long)info.dwFlags, (unsigned long)info.cbSize, (unsigned long)info.cbAlignment);
                        fflush(diagnostics);
                    }
                } else trace_failure("GetOutputStreamInfo", hr);
                SAFE_RELEASE(type);
                return hr;
            }
            trace_failure("SetOutputType NV12", hr);
        }
        SAFE_RELEASE(type);
    }
    SAFE_RELEASE(type);
    trace_failure("Negotiate NV12 output type", hr);
    return hr;
}
// Microsoft inbox H.264 decoder. Give it a DXGI manager to enable DXVA when the driver supports it.
static const GUID decoderClass = {0x62ce7e72, 0x4c71, 0x4d20, {0xb1, 0x5d, 0x45, 0x28, 0x31, 0xa8, 0x7d, 0x9d} };
static HRESULT decoder_init(Render *r, BOOL accelerate) {
    HRESULT hr;
    IMFMediaType *type = NULL;
    IMFAttributes *attrs = NULL;
    CHECK(CoCreateInstance(&decoderClass, NULL, CLSCTX_INPROC_SERVER, &IID_IMFTransform, (void**)&r->decoder));
    if (SUCCEEDED(IMFTransform_GetAttributes(r->decoder, &attrs))) {
        IMFAttributes_SetUINT32(attrs, &MF_LOW_LATENCY, TRUE);
        UINT32 aware = 0;
        if (accelerate && SUCCEEDED(IMFAttributes_GetUINT32(attrs, &MF_SA_D3D11_AWARE, &aware)) && aware) {
            if (SUCCEEDED(MFCreateDXGIDeviceManager(&r->resetToken, &r->manager)) &&
               SUCCEEDED(IMFDXGIDeviceManager_ResetDevice(r->manager, (IUnknown*)r->device, r->resetToken)) &&
               SUCCEEDED(IMFTransform_ProcessMessage(r->decoder, MFT_MESSAGE_SET_D3D_MANAGER, (ULONG_PTR)r->manager))) r->gpu = TRUE;
            else SAFE_RELEASE(r->manager);
        }
    }
    CHECK(MFCreateMediaType(&type));
    CHECK(IMFMediaType_SetGUID(type, &MF_MT_MAJOR_TYPE, &MFMediaType_Video));
    CHECK(IMFMediaType_SetGUID(type, &MF_MT_SUBTYPE, &MFVideoFormat_H264));
    CHECK(IMFMediaType_SetUINT64(type, &MF_MT_FRAME_SIZE, ((UINT64)r->width << 32) | r->height));
    CHECK(IMFMediaType_SetUINT64(type, &MF_MT_FRAME_RATE, ((UINT64)r->fps << 32) | 1));
    CHECK(IMFMediaType_SetUINT32(type, &MF_MT_INTERLACE_MODE, MFVideoInterlace_MixedInterlaceOrProgressive));
    CHECK(IMFMediaType_SetUINT64(type, &MF_MT_PIXEL_ASPECT_RATIO, ((UINT64)1 << 32) | 1));
    CHECK(IMFTransform_SetInputType(r->decoder, 0, type, 0));
    CHECK(output_type(r));
    CHECK(IMFTransform_ProcessMessage(r->decoder, MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0));
    CHECK(IMFTransform_ProcessMessage(r->decoder, MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0));
    hr = S_OK;
fail:
    SAFE_RELEASE(type);
    SAFE_RELEASE(attrs);
    return hr;
}

static HRESULT drain(Render *r) {
    for (;;) {
        HRESULT hr;
        IMFSample *owned = NULL;
        IMFMediaBuffer *buffer = NULL;
        MFT_OUTPUT_DATA_BUFFER out = {0};
        DWORD status = 0;
        if (!r->decoderOwnsSamples) {
            MFT_OUTPUT_STREAM_INFO info;
            CHECK(IMFTransform_GetOutputStreamInfo(r->decoder, 0, &info));
            CHECK(MFCreateSample(&owned));
            DWORD n = r->stride * r->codedHeight * 3 / 2;
            if (info.cbSize > n) n = info.cbSize;
            DWORD alignment = info.cbAlignment;
            if (alignment && (alignment & (alignment - 1)) == 0) alignment--;
            if (alignment < MF_16_BYTE_ALIGNMENT) alignment = MF_16_BYTE_ALIGNMENT;
            CHECK(MFCreateAlignedMemoryBuffer(n, alignment, &buffer));
            CHECK(IMFSample_AddBuffer(owned, buffer));
            SAFE_RELEASE(buffer);
            out.pSample = owned;
        }
        hr = IMFTransform_ProcessOutput(r->decoder, 0, 1, &out, &status);
        SAFE_RELEASE(out.pEvents);
        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
            if (out.pSample != owned) SAFE_RELEASE(out.pSample);
            SAFE_RELEASE(owned);
            return S_OK;
        }
        if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
            if (diagnostics) {
                fprintf(diagnostics, "Decoder signaled stream format change\n");
                fflush(diagnostics);
            }
            if (out.pSample != owned) SAFE_RELEASE(out.pSample);
            SAFE_RELEASE(owned);
            hr = output_type(r);
            if (FAILED(hr)) return hr;
            continue;
        }
        if (FAILED(hr)) trace_failure("IMFTransform_ProcessOutput", hr);
        if (SUCCEEDED(hr) && out.pSample && (out.dwStatus & MFT_OUTPUT_DATA_BUFFER_NO_SAMPLE) != MFT_OUTPUT_DATA_BUFFER_NO_SAMPLE) hr = show_sample(r, out.pSample);
        BOOL noSample = !out.pSample || (out.dwStatus & MFT_OUTPUT_DATA_BUFFER_NO_SAMPLE) == MFT_OUTPUT_DATA_BUFFER_NO_SAMPLE;
        if (out.pSample != owned) SAFE_RELEASE(out.pSample);
        if (SUCCEEDED(hr) && noSample) {
            SAFE_RELEASE(owned);
            return S_OK;
        }
fail:
        SAFE_RELEASE(buffer);
        SAFE_RELEASE(owned);
        if (FAILED(hr)) return hr;
    }
}

static HRESULT decode(Render *r, const uint8_t *data, DWORD n) {
    HRESULT hr;
    IMFSample *sample = NULL;
    IMFMediaBuffer *buffer = NULL;
    BYTE *ptr = NULL;
    CHECK(MFCreateSample(&sample));
    CHECK(MFCreateMemoryBuffer(n, &buffer));
    CHECK(IMFMediaBuffer_Lock(buffer, &ptr, NULL, NULL));
    memcpy(ptr, data, n);
    IMFMediaBuffer_Unlock(buffer);
    CHECK(IMFMediaBuffer_SetCurrentLength(buffer, n));
    CHECK(IMFSample_AddBuffer(sample, buffer));
    CHECK(IMFSample_SetSampleTime(sample, r->pts));
    CHECK(IMFSample_SetSampleDuration(sample, 10000000 / r->fps));
    r->pts += 10000000 / r->fps;
    hr = IMFTransform_ProcessInput(r->decoder, 0, sample, 0);
    if (hr == MF_E_NOTACCEPTING) {
        CHECK(drain(r));
        hr = IMFTransform_ProcessInput(r->decoder, 0, sample, 0);
    }
    if (FAILED(hr)) trace_failure("IMFTransform_ProcessInput", hr);
    else hr = drain(r);
fail:
    SAFE_RELEASE(sample);
    SAFE_RELEASE(buffer);
    return hr;
}

// Session, clipboard and diagnostics.
static int send_ui(uint8_t kind, const void *data, uint32_t n) {
    AcquireSRWLockExclusive(&wireLock);
    int ok = InterlockedCompareExchange(&connected, 0, 0) && cn_send(&wire, kind, data, n);
    if (!ok && active != CN_BAD) cn_interrupt(active);
    ReleaseSRWLockExclusive(&wireLock);
    return ok;
}

static void clipboard_from_mac(const uint8_t *p, uint32_t n) {
    if (!n || n > 65536) return;
    int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char*)p, (int)n, NULL, 0);
    if (count <= 0) return;
    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, ((size_t)count + 1)*sizeof(wchar_t));
    if (!h) return;
    wchar_t *s = GlobalLock(h);
    if (!s) {
        GlobalFree(h);
        return;
    }
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char*)p, (int)n, s, count);
    s[count] = 0;
    GlobalUnlock(h);
    if (!PostMessageW(window, APP_CLIP, 0, (LPARAM)h)) GlobalFree(h);
}

static void open_diagnostics(void) {
    wchar_t path[MAX_PATH];
    DWORD n = GetTempPathW(MAX_PATH, path);
    if (n && n < MAX_PATH-24) {
        wcscat(path, L"CapillaryNetwork.log");
        diagnostics = _wfopen(path, L"w");
    }
}

static const wchar_t *failure_detail(void) {
    swprintf(failureText, sizeof(failureText) / sizeof(failureText[0]),
        L"Video failed (0x%08lX). See %%TEMP%%\\CapillaryNetwork.log; enable compatibility mode to retry.",
        (unsigned long)(uint32_t)lastResult);
    return failureText;
}

static void report_mode(Render *r) {
    if (r->firstFrame) PostMessageW(window, APP_MODE, r->gpu ? 2 : r->gdi ? 0 : 1, 0);
}

static HRESULT recover_decoder(Render *r) {
    // Drop the decoder's reference history and resume on a fresh IDR.
    if (r->gpu) {
        decoder_free(r);
        r->waitingForIDR = TRUE;
        HRESULT hr = decoder_init(r, FALSE);
        if (SUCCEEDED(hr)) {
            report_mode(r);
            return hr;
        }
    }
    if (!r->gdi) {
        decoder_free(r);
        graphics_free(r);
        r->gdi = TRUE;
        r->waitingForIDR = TRUE;
        HRESULT hr = decoder_init(r, FALSE);
        if (SUCCEEDED(hr)) report_mode(r);
        return hr;
    }
    return FAILED(lastResult) ? lastResult : E_FAIL;
}

static DWORD WINAPI run_client(void *arg) {
    (void)arg;
    const wchar_t *failure = L"Connection closed.";
    open_diagnostics();
    lastStage = "startup";
    lastResult = S_OK;
    SavedMac device = {0};
    memcpy(device.key, pairingKey, 32);
    memcpy(device.id, expectedID, 32);
    if (savedConnection) {
        char resolved[64];
        if (discover_address(expectedID, resolved)) memcpy(address, resolved, 64);
    }
    cn_socket sock = cn_connect(address, (uint16_t)portNumber);
    if (sock == CN_BAD) {
        failure = L"Could not connect to Mac. Check the IP and firewall.";
        goto end_early;
    }
    AcquireSRWLockExclusive(&wireLock);
    active = sock;
    BOOL stop = InterlockedCompareExchange(&closing, 0, 0);
    ReleaseSRWLockExclusive(&wireLock);
    if (stop || !cn_session_open(&wire, sock, pairingKey, 0, maxRecord)) {
        failure = L"Pairing failed. Verify the key and Mac permissions.";
        goto end_socket;
    }
    cn_zero(pairingKey, 32);
    AudioPlayer *audio = calloc(1, sizeof(AudioPlayer));
    HRESULT co = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    HRESULT mf = FAILED(co) ? co : MFStartup(MF_VERSION, MFSTARTUP_LITE);
    Render r = {0};
    uint8_t *data = malloc(maxRecord + 32);
    uint8_t kind;
    uint32_t n;
    HRESULT hr;
    if (FAILED(mf) || !data) {
        trace_failure("Initialize Media Foundation", FAILED(mf) ? mf : E_OUTOFMEMORY);
        failure = failure_detail();
        goto end_render;
    }
    if (!cn_recv(&wire, &kind, data, maxRecord + 32, &n) || kind != CN_CONFIG || n != 12) {
        failure = L"Mac closed before sending video configuration.";
        goto end_render;
    }
    r.width = cn_get32(data);
    r.height = cn_get32(data + 4);
    r.fps = cn_get32(data + 8);
    if (!cn_recv(&wire, &kind, data, maxRecord + 32, &n) || kind != CN_HOSTINFO || n < 32 || n > 287 || !cn_equal(data, expectedID, 32)) {
        failure = L"Host identity did not match the pairing key. Update both apps.";
        goto end_render;
    }
    int nameLen = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (char*)data + 32, (int)n - 32, device.name, 127);
    if (nameLen <= 0) wcscpy(device.name, L"Mac");
    else device.name[nameLen] = 0;
    memcpy(device.ip, address, sizeof(device.ip));
    device.compatibility = safeMode;
    if (!save_mac(&device) && diagnostics) fprintf(diagnostics, "Could not save encrypted device profile.\n");
    cn_zero(&device, sizeof(device));
    if (r.width < 2 || r.width > 3840 || r.height < 2 || r.height > 2160 || (r.width & 1) || (r.height & 1) || !r.fps || r.fps > 120) {
        failure = L"Invalid remote video configuration.";
        goto end_render;
    }
    if (diagnostics) {
        fprintf(diagnostics, "Authenticated; video %ux%u @ %u FPS\n", r.width, r.height, r.fps);
        fflush(diagnostics);
    }
    r.codedWidth = r.width;
    r.codedHeight = r.height;
    r.stride = r.width;
    r.waitingForIDR = TRUE;
    r.gdi = safeMode;
    if (!r.gdi && FAILED(render_init(&r))) {
        graphics_free(&r);
        r.gdi = TRUE;
    }
    hr = decoder_init(&r, !r.gdi);
    if (FAILED(hr) && !r.gdi) {
        decoder_free(&r);
        hr = decoder_init(&r, FALSE);
        if (FAILED(hr)) {
            decoder_free(&r);
            graphics_free(&r);
            r.gdi = TRUE;
            hr = decoder_init(&r, FALSE);
        }
    }
    if (FAILED(hr)) {
        failure = failure_detail();
        goto end_render;
    }
    InterlockedExchange(&frameWidth, (LONG)r.width);
    InterlockedExchange(&frameHeight, (LONG)r.height);
    uint8_t audioReady = audio && audio_open(audio) ? 1 : 0;
    if (diagnostics) fprintf(diagnostics, "Windows audio playback %s\n", audioReady ? "ready" : "unavailable");
    if (!cn_send(&wire, CN_AUDIO_STATE, &audioReady, 1)) goto end_render;
    while (!InterlockedCompareExchange(&closing, 0, 0) && cn_recv(&wire, &kind, data, maxRecord + 32, &n)) {
        if (kind == CN_VIDEO && n > 8) {
            BOOL idr = cn_h264_idr(data + 8, n - 8);
            if (r.waitingForIDR && !idr) continue;
            if (r.waitingForIDR && diagnostics) {
                fprintf(diagnostics, "Received IDR access unit (%u bytes)\n", n - 8);
                fflush(diagnostics);
            }
            r.waitingForIDR = FALSE;
            hr = decode(&r, data + 8, n - 8);
            for (int retries = 0; FAILED(hr) && retries < 2; retries++) {
                if (diagnostics) {
                    fprintf(diagnostics, "Recovering from %s (0x%08lx); DXVA=%d, GDI=%d\n", lastStage, (unsigned long)(uint32_t)hr, r.gpu, r.gdi);
                    fflush(diagnostics);
                }
                if (FAILED(recover_decoder(&r))) break;
                if (!idr) {
                    hr = S_OK;
                    break;
                }
                r.waitingForIDR = FALSE;
                hr = decode(&r, data + 8, n - 8);
            }
            if (FAILED(hr)) {
                failure = failure_detail();
                break;
            }
        } else if (kind == CN_AUDIO && n > 0 && n <= CN_AUDIO_MAX && n % 4 == 0) {
            if (audioReady && !audio_play(audio, data, n)) {
                audioReady = 0;
                audio_close(audio);
                AcquireSRWLockExclusive(&wireLock);
                cn_send(&wire, CN_AUDIO_STATE, &audioReady, 1);
                ReleaseSRWLockExclusive(&wireLock);
            }
        } else if (kind == CN_NOTICE && n > 0 && n <= 512) {
            wchar_t *message = calloc(514, sizeof(wchar_t));
            if (message) {
                int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (char*)data, n, message, 513);
                if (count <= 0 || !PostMessageW(window, APP_NOTICE, 0, (LPARAM)message)) free(message);
            }
        } else if (kind == CN_CLIP && n <= 65536) clipboard_from_mac(data, n);
        else if (kind == CN_PONG && n == 8) {
            LARGE_INTEGER now;
            QueryPerformanceCounter(&now);
            uint64_t start = cn_get64(data);
            if (start <= (uint64_t)now.QuadPart)
                PostMessageW(window, APP_RTT, (WPARAM)((now.QuadPart-start)*1000 / clockFreq.QuadPart), 0);
        } else break;
    }
end_render:
    InterlockedExchange(&connected, 0);
    render_free(&r);
    reset_image();
    free(data);
    if (audio) {
        audio_close(audio);
        free(audio);
    }
    if (SUCCEEDED(mf)) MFShutdown();
    if (SUCCEEDED(co)) CoUninitialize();
end_socket:
    AcquireSRWLockExclusive(&wireLock);
    cn_interrupt(sock);
    cn_close(sock);
    active = CN_BAD;
    cn_session_free(&wire);
    ReleaseSRWLockExclusive(&wireLock);
end_early:
    cn_zero(&device, sizeof(device));
    cn_zero(pairingKey, 32);
    if (diagnostics) {
        fprintf(diagnostics, "Session ended.\n");
        fclose(diagnostics);
        diagnostics = NULL;
    }
    PostMessageW(window, APP_END, 0, (LPARAM)failure);
    return 0;
}

// Keyboard and mouse forwarding.
static uint32_t modifiers(void) {
    return ((macKeys[56] || macKeys[60]) ? 1u : 0u) |
           ((macKeys[59] || macKeys[62]) ? 2u : 0u) |
           ((macKeys[58] || macKeys[61]) ? 4u : 0u) |
           ((macKeys[55] || macKeys[54]) ? 8u : 0u) |
           (capsLocked ? 16u : 0u);
}

static void send_input(uint32_t type, uint32_t a, uint32_t b, uint32_t c) {
    uint8_t p[CN_INPUT_SIZE];
    cn_put32(p, type);
    cn_put32(p + 4, a);
    cn_put32(p + 8, b);
    cn_put32(p + 12, c);
    cn_put32(p + 16, modifiers());
    send_ui(CN_INPUT, p, sizeof(p));
}

static int mac_key(DWORD vk, DWORD scan, BOOL ex) {
    // Set-1 scan codes -> Apple virtual key codes (ANSI, ISO and JIS).
    static const int extraFunctionKeys[] = {105, 107, 113, 106, 64, 79, 80, 90};
    if (vk >= VK_F13 && vk <= VK_F20) return extraFunctionKeys[vk - VK_F13];
    if (vk == VK_SNAPSHOT) return 105;
    if (vk == VK_PAUSE) return 113;
    if (vk == VK_SCROLL) return 107;
    if (vk == VK_LWIN) return 55;
    if (vk == VK_RWIN) return 54;
    if (scan == 0x70 || scan == 0x79) return 104; // JIS Kana / Convert
    if (scan == 0x7b) return 102; // JIS Eisu / Nonconvert
    if (scan == 0x7d) return 93;  // JIS Yen
    if (scan == 0x73) return 94;  // JIS underscore
    if (ex) {
        switch (scan) {
        case 0x1c: return 76;
        case 0x1d: return 62;
        case 0x35: return 75;
        case 0x38: return 61;
        case 0x47: return 115;
        case 0x48: return 126;
        case 0x49: return 116;
        case 0x4b: return 123;
        case 0x4d: return 124;
        case 0x4f: return 119;
        case 0x50: return 125;
        case 0x51: return 121;
        case 0x52: return 114;
        case 0x53: return 117;
        case 0x5b: return 55;
        case 0x5c: return 54;
        default: return -1;
        }
    }
    static const int map[89] = {
        -1, 53, 18, 19, 20, 21, 23, 22, 26, 28, 25, 29, 27, 24, 51, 48,
        12, 13, 14, 15, 17, 16, 32, 34, 31, 35, 33, 30, 36, 59, 0, 1,
        2, 3, 5, 4, 38, 40, 37, 41, 39, 50, 56, 42, 6, 7, 8, 9,
        11, 45, 46, 43, 47, 44, 60, 67, 58, 49, 57, 122, 120, 99, 118, 96,
        97, 98, 100, 101, 109, 71, 107, 89, 91, 92, 78, 86, 87, 88, 69, 83,
        84, 85, 82, 65, -1, -1, 10, 103, 111};
    return scan < 89 ? map[scan] : -1;
}

static void mouse_record(int x, int y, int button, int down, int clicks) {
    RECT rc;
    GetClientRect(window, &rc);
    RECT r = content_rect(rc.right, rc.bottom, frameWidth, frameHeight);
    if (r.right <= r.left || r.bottom <= r.top) return;
    if (x < r.left) x = r.left;
    if (x >= r.right) x = r.right - 1;
    if (y < r.top) y = r.top;
    if (y >= r.bottom) y = r.bottom - 1;
    uint32_t a = (uint32_t)((int64_t)(x - r.left)*65535 / max(1, r.right - r.left - 1));
    uint32_t b = (uint32_t)((int64_t)(y - r.top)*65535 / max(1, r.bottom - r.top - 1));
    if (button < 0) {
        if (x == lastX && y == lastY) return;
        lastX = x;
        lastY = y;
        send_input(1, a, b, 0);
    } else send_input(2, a, b, (uint32_t)button | ((uint32_t)down << 8) | ((uint32_t)clicks << 16));
}

static void upload_clip(void) {
    if (!OpenClipboard(window)) return;
    HANDLE h = GetClipboardData(CF_UNICODETEXT);
    wchar_t *w = h ? GlobalLock(h) : NULL;
    if (w) {
        int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
        if (n > 1 && n <= 65537) {
            char *p = malloc(n);
            if (p) {
                WideCharToMultiByte(CP_UTF8, 0, w, -1, p, n, NULL, NULL);
                send_ui(CN_CLIP, p, (uint32_t)n - 1);
                free(p);
            }
        }
        GlobalUnlock(h);
    }
    CloseClipboard();
}

// The local desktop keeps its keyboard whenever the pointer leaves the remote window.
static BOOL keyboard_inside(void) {
    POINT pt;
    RECT rect;
    if (!keyboardReady || !InterlockedCompareExchange(&connected, 0, 0) ||
        GetForegroundWindow() != window || GetFocus() != window ||
        !GetCursorPos(&pt) || WindowFromPoint(pt) != window ||
        !ScreenToClient(window, &pt) || !GetClientRect(window, &rect)) return FALSE;
    return PtInRect(&rect, pt);
}

static void keyboard_reset(void) {
    if (keyboardActive || mouseButtons) {
        keyboardActive = FALSE;
        keyboardEpoch++;
        nativeDeadKey = FALSE;
        memset(macKeys, 0, sizeof(macKeys));
        memset(virtualKeys, 0, sizeof(virtualKeys));
        mouseButtons = 0;
        if (GetCapture() == window) ReleaseCapture();
        if (connected) send_input(5, 0, 0, 0);
    }
}

static void keyboard_sync_layout(void) {
    wchar_t name[KL_NAMELENGTH];
    uint32_t id = (uint32_t)(uintptr_t)GetKeyboardLayout(0) & 0xffffu;
    if (GetKeyboardLayoutNameW(name)) id = (uint32_t)wcstoul(name, NULL, 16);
    if (id != keyboardLayout) {
        keyboardLayout = id;
        send_input(CN_INPUT_LAYOUT, id, 0, 0);
    }
}

static void keyboard_refresh(void) {
    if (!keyboard_inside()) {
        keyboard_reset();
        return;
    }
    if (!keyboardActive) {
        keyboardActive = TRUE;
        capsLocked = (GetKeyState(VK_CAPITAL) & 1) != 0;
        keyboardLayout = UINT32_MAX;
        keyboard_sync_layout();
    }
}

static unsigned key_slot(DWORD vk, DWORD scan, BOOL extended) {
    return scan && scan < 256 ? scan + (extended ? 256u : 0u) : 512u + (vk & 255u);
}

static LRESULT CALLBACK keyboard_proc(int code, WPARAM w, LPARAM l) {
    if (code != HC_ACTION) return CallNextHookEx(keyboardHook, code, w, l);
    const KBDLLHOOKSTRUCT *key = (const KBDLLHOOKSTRUCT*)l;
    BOOL up = (key->flags & LLKHF_UP) != 0;
    BOOL extended = (key->flags & LLKHF_EXTENDED) != 0;
    unsigned slot = key_slot(key->vkCode, key->scanCode, extended);
    BOOL inside = keyboard_inside();

    // Never capture input intended for another window or the secure desktop.
    // Finish suppressing keys whose down event we consumed, even if the pointer left.
    if (!inside) {
        if (keyboardActive) PostMessageW(window, APP_KEYRESET, keyboardEpoch, 0);
        if (capturedKeys[slot]) {
            if (up) capturedKeys[slot] = 0;
            return 1;
        }
        return CallNextHookEx(keyboardHook, code, w, l);
    }
    // A key held before capture began belongs to the local desktop.
    if (up && !capturedKeys[slot]) return CallNextHookEx(keyboardHook, code, w, l);

    LPARAM event = (LPARAM)((key->scanCode & 255u) | (extended ? 256u : 0u) |
                           (up ? 512u : 0u) | ((uint32_t)keyboardEpoch << 16));
    if (!PostMessageW(window, APP_KEY, key->vkCode, event))
        return CallNextHookEx(keyboardHook, code, w, l);
    capturedKeys[slot] = !up;
    return 1;
}

static void keyboard_event(DWORD vk, DWORD scan, BOOL extended, BOOL down) {
    keyboard_refresh();
    if (!keyboardActive) return;
    keyboard_sync_layout();
    int key = mac_key(vk, scan, extended);
    if (key < 0 || vk > 255 || (!down && !macKeys[key])) return;
    BOOL repeat = down && macKeys[key];
    if (vk == VK_CAPITAL && down && !repeat) capsLocked = !capsLocked;
    virtualKeys[vk] = down ? 0x80 : 0;
    macKeys[key] = (BYTE)down;
    if (!down) {
        send_input(4, (uint32_t)key, 0, 0);
        return;
    }
    // Exact printable characters use the Windows layout (including AltGr).
    // Physical keys remain intact for shortcuts, games and native dead-key composition.
    BOOL altGr = macKeys[61] && macKeys[59] && !macKeys[58];
    BOOL text = !macKeys[55] && !macKeys[54] &&
                ((!macKeys[59] && !macKeys[62] && !macKeys[58] && !macKeys[61]) || altGr);
    if (text && !(key >= 54 && key <= 62)) {
        BYTE state[256];
        memcpy(state, virtualKeys, sizeof(state));
        state[VK_SHIFT] = (macKeys[56] || macKeys[60]) ? 0x80 : 0;
        state[VK_CONTROL] = altGr ? 0x80 : 0;
        state[VK_MENU] = altGr ? 0x80 : 0;
        state[VK_CAPITAL] = capsLocked ? 1 : 0;
        state[VK_NUMLOCK] = (BYTE)(GetKeyState(VK_NUMLOCK) & 1);
        WCHAR chars[8];
        // Bit 2 prevents modifying Windows' own dead-key state.
        int n = ToUnicodeEx(vk, scan, state, chars, 8, 4, GetKeyboardLayout(0));
        if (n < 0) nativeDeadKey = TRUE;
        else if (nativeDeadKey) nativeDeadKey = FALSE; // Let the Apple layout finish composing.
        else if (n > 0 && n <= 2 && chars[0] >= 32 && chars[0] != 127) {
            uint32_t utf16 = chars[0] | (n == 2 ? (uint32_t)chars[1] << 16 : 0);
            send_input(4, (uint32_t)key, 1, utf16);
            return;
        }
    }
    send_input(4, (uint32_t)key, 1, (uint32_t)repeat);
}

// Connection setup and saved Mac discovery.
static void start_connection(void) {
    if (worker) return;
    char key[80];
    GetWindowTextA(ipEdit, address, sizeof(address));
    GetWindowTextA(keyEdit, key, sizeof(key));
    if (!cn_unhex(key, pairingKey)) {
        MessageBoxW(window, L"Paste the 64-character pairing key shown on your Mac.", L"CapillaryNetwork", MB_OK | MB_ICONINFORMATION);
        cn_zero(key, sizeof(key));
        return;
    }
    cn_zero(key, sizeof(key));
    if (!cn_device_id(pairingKey, expectedID)) {
        cn_zero(pairingKey, 32);
        return;
    }
    safeMode = SendMessageW(safeCheck, BM_GETCHECK, 0, 0) == BST_CHECKED;
    EnableWindow(savedList, FALSE);
    EnableWindow(forgetButton, FALSE);
    EnableWindow(connectButton, FALSE);
    EnableWindow(safeCheck, FALSE);
    SetWindowTextW(hint, L"Connecting and waiting for video…");
    worker = CreateThread(NULL, 0, run_client, NULL, 0, NULL);
    if (!worker) {
        EnableWindow(savedList, TRUE);
        EnableWindow(forgetButton, TRUE);
        EnableWindow(connectButton, TRUE);
        EnableWindow(safeCheck, TRUE);
        cn_zero(pairingKey, 32);
        SetWindowTextW(hint, L"Could not start connection thread.");
    }
}

static int discover_address(const uint8_t *wanted, char out[64]) {
    cn_socket sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock == CN_BAD) return 0;
    BOOL yes = TRUE;
    DWORD timeout = 350;
    setsockopt(sock, SOL_SOCKET, SO_BROADCAST, (char*)&yes, sizeof(yes));
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, (char*)&timeout, sizeof(timeout));
    struct sockaddr_in dst = {0};
    dst.sin_family = AF_INET;
    dst.sin_port = htons((uint16_t)(portNumber + 1));
    dst.sin_addr.s_addr = INADDR_BROADCAST;
    sendto(sock, CN_DISCOVER_REQUEST, 8, 0, (struct sockaddr*)&dst, sizeof(dst));
    uint8_t buf[CN_DISCOVER_SIZE];
    int ok = 0;
    ULONGLONG deadline = GetTickCount64() + 500;
    while (GetTickCount64() < deadline) {
        struct sockaddr_in peer;
        int plen = sizeof(peer);
        int n = recvfrom(sock, (char*)buf, sizeof(buf), 0, (struct sockaddr*)&peer, &plen);
        if (n <= 0) break;
        if (n == CN_DISCOVER_SIZE && !memcmp(buf, CN_DISCOVER_REPLY, 8) && (!wanted || cn_equal(wanted, buf + 8, 32))) {
            memset(out, 0, 64);
            ok = inet_ntop(AF_INET, &peer.sin_addr, out, 64) != NULL;
            break;
        }
    }
    cn_close(sock);
    return ok;
}

static void refresh_saved(void) {
    load_saved();
    SendMessageW(savedList, LB_RESETCONTENT, 0, 0);
    for (int i = 0; i < savedCount; i++) {
        wchar_t label[256];
        swprintf(label, 256, L"%ls  (%S)", saved[i].name, saved[i].ip);
        SendMessageW(savedList, LB_ADDSTRING, 0, (LPARAM)label);
        if (cn_equal(saved[i].id, expectedID, 32)) SendMessageW(savedList, LB_SETCURSEL, i, 0);
    }
}

static void connect_saved(void) {
    if (worker) return;
    LRESULT idx = SendMessageW(savedList, LB_GETCURSEL, 0, 0);
    if (idx == LB_ERR || idx >= savedCount) return;
    SavedMac *d = &saved[idx];
    char key[65];
    cn_hex(d->key, key);
    SetWindowTextA(ipEdit, d->ip);
    SetWindowTextA(keyEdit, key);
    cn_zero(key, sizeof(key));
    SendMessageW(safeCheck, BM_SETCHECK, d->compatibility ? BST_CHECKED : BST_UNCHECKED, 0);
    savedConnection = TRUE;
    start_connection();
}

static LRESULT CALLBACK saved_list_proc(HWND list, UINT msg, WPARAM w, LPARAM l, UINT_PTR id, DWORD_PTR ref) {
    (void)ref;
    if (msg == WM_RBUTTONDOWN && !worker) {
        LRESULT hit = SendMessageW(list, LB_ITEMFROMPOINT, 0, l);
        if (!HIWORD(hit)) SendMessageW(list, LB_SETCURSEL, LOWORD(hit), 0);
        return 0;
    }
    LRESULT result = DefSubclassProc(list, msg, w, l);
    if (msg == WM_LBUTTONUP && !worker) {
        LRESULT hit = SendMessageW(list, LB_ITEMFROMPOINT, 0, l);
        if (!HIWORD(hit)) PostMessageW(GetParent(list), WM_COMMAND, MAKEWPARAM(5, LBN_DBLCLK), (LPARAM)list);
    }
    if (msg == WM_NCDESTROY) RemoveWindowSubclass(list, saved_list_proc, id);
    return result;
}

// Win32 window and event dispatch.
static void layout_setup(HWND h) {
    RECT rc;
    GetClientRect(h, &rc);
    int left = max(270, rc.right * 60 / 100), right = max(100, rc.right - left - 24);
    MoveWindow(hint, 24, 16, max(100, left - 48), 48, TRUE);
    MoveWindow(ipEdit, 24, 70, max(100, left - 48), 27, TRUE);
    MoveWindow(keyEdit, 24, 108, max(100, left - 48), 27, TRUE);
    MoveWindow(savedTitle, left, 20, right, 26, TRUE);
    MoveWindow(savedList, left, 55, right, max(80, rc.bottom - 120), TRUE);
    MoveWindow(forgetButton, left, max(140, rc.bottom - 52), right, 28, TRUE);
}

static void show_setup(BOOL yes) {
    ShowWindow(ipEdit, yes ? SW_SHOW : SW_HIDE);
    ShowWindow(keyEdit, yes ? SW_SHOW : SW_HIDE);
    ShowWindow(connectButton, yes ? SW_SHOW : SW_HIDE);
    ShowWindow(hint, yes ? SW_SHOW : SW_HIDE);
    ShowWindow(safeCheck, yes ? SW_SHOW : SW_HIDE);
    ShowWindow(savedList, yes ? SW_SHOW : SW_HIDE);
    ShowWindow(savedTitle, yes ? SW_SHOW : SW_HIDE);
    ShowWindow(forgetButton, yes ? SW_SHOW : SW_HIDE);
}

static const wchar_t *mode_name(LONG mode) {
    return mode == 2 ? L"DXVA / D3D11" : mode == 1 ? L"CPU decode / D3D11" : L"Compatibility mode";
}

static void update_title(HWND h) {
    wchar_t title[128];
    swprintf(title, 128, L"CapillaryNetwork — Mac | %ls", mode_name(presentationMode));
    SetWindowTextW(h, title);
}

static LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_CREATE:
        ipEdit = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"", WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL, 24, 70, 330, 27, h, (HMENU)1, NULL, NULL);
        keyEdit = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"", WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL | ES_PASSWORD, 24, 108, 500, 27, h, (HMENU)2, NULL, NULL);
        connectButton = CreateWindowW(L"BUTTON", L"Connect", WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON, 24, 148, 125, 32, h, (HMENU)3, NULL, NULL);
        hint = CreateWindowW(L"STATIC", L"Enter Mac IPv4 address and pairing key.", WS_CHILD | WS_VISIBLE, 24, 16, 700, 48, h, NULL, NULL, NULL);
        safeCheck = CreateWindowW(L"BUTTON", L"Compatibility mode (CPU decode and display)", WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX, 24, 190, 420, 28, h, (HMENU)4, NULL, NULL);
        savedTitle = CreateWindowW(L"STATIC", L"Saved Macs", WS_CHILD | WS_VISIBLE, 650, 20, 330, 26, h, NULL, NULL, NULL);
        savedList = CreateWindowExW(WS_EX_CLIENTEDGE, L"LISTBOX", L"", WS_CHILD | WS_VISIBLE | WS_VSCROLL | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT, 650, 55, 330, 400, h, (HMENU)5, NULL, NULL);
        SetWindowSubclass(savedList, saved_list_proc, 1, 0);
        forgetButton = CreateWindowW(L"BUTTON", L"Forget selected Mac", WS_CHILD | WS_VISIBLE, 650, 470, 330, 28, h, (HMENU)6, NULL, NULL);
        SendMessageW(ipEdit, EM_SETCUEBANNER, TRUE, (LPARAM)L"Mac IP address");
        SendMessageW(keyEdit, EM_SETCUEBANNER, TRUE, (LPARAM)L"64-character pairing key");
        SendMessageW(keyEdit, EM_SETLIMITTEXT, 64, 0);
        HFONT font = (HFONT)GetStockObject(DEFAULT_GUI_FONT);
        HWND controls[] = {ipEdit, keyEdit, connectButton, hint, safeCheck, savedTitle, savedList, forgetButton};
        for (int i = 0; i < 8; i++) SendMessageW(controls[i], WM_SETFONT, (WPARAM)font, TRUE);
        refresh_saved();
        layout_setup(h);
        AppendMenuW(GetSystemMenu(h, FALSE), MF_SEPARATOR, 0, NULL);
        AppendMenuW(GetSystemMenu(h, FALSE), MF_STRING, 0x1000, L"Disconnect from Mac");
        AppendMenuW(GetSystemMenu(h, FALSE), MF_STRING, 0x1010, L"Send clipboard to Mac");
        AppendMenuW(GetSystemMenu(h, FALSE), MF_STRING, 0x1020, L"Get clipboard from Mac");
        char discovered[64];
        if (discover_address(NULL, discovered)) SetWindowTextA(ipEdit, discovered);
        return 0;
    case WM_COMMAND:
        if (LOWORD(w) == 3 && HIWORD(w) == BN_CLICKED) {
            savedConnection = FALSE;
            start_connection();
        }
        if (LOWORD(w) == 5 && (HIWORD(w) == LBN_SELCHANGE || HIWORD(w) == LBN_DBLCLK)) connect_saved();
        if (LOWORD(w) == 6 && HIWORD(w) == BN_CLICKED && !worker) {
            LRESULT idx = SendMessageW(savedList, LB_GETCURSEL, 0, 0);
            if (idx != LB_ERR && idx < savedCount && MessageBoxW(h, L"Remove this Mac from saved devices?", L"CapillaryNetwork", MB_YESNO | MB_ICONQUESTION) == IDYES) {
                delete_mac(saved[idx].id);
                refresh_saved();
                SetWindowTextW(keyEdit, L"");
            }
        }
        return 0;
    case APP_READY:
        refresh_saved();
        lastX = lastY = -1;
        show_setup(FALSE);
        presentationMode = (LONG)w;
        update_title(h);
        SetFocus(h);
        keyboardReady = TRUE;
        keyboardHook = SetWindowsHookExW(WH_KEYBOARD_LL, keyboard_proc, GetModuleHandleW(NULL), 0);
        if (!keyboardHook)
            MessageBoxW(h, L"Exclusive keyboard capture is unavailable. Normal keyboard forwarding still works.",
                        L"CapillaryNetwork", MB_OK | MB_ICONWARNING);
        SetTimer(h, KEYBOARD_TIMER, 30, NULL);
        keyboard_refresh();
        SetTimer(h, 1, 2000, NULL);
        if (softwarePresent) InvalidateRect(h, NULL, FALSE);
        return 0;
    case APP_MODE:
        presentationMode = (LONG)w;
        update_title(h);
        return 0;
    case APP_END:
        keyboardReady = FALSE;
        keyboardEpoch++;
        keyboard_reset();
        KillTimer(h, KEYBOARD_TIMER);
        if (keyboardHook) {
            UnhookWindowsHookEx(keyboardHook);
            keyboardHook = NULL;
        }
        memset(capturedKeys, 0, sizeof(capturedKeys));
        if (worker) {
            WaitForSingleObject(worker, INFINITE);
            CloseHandle(worker);
            worker = NULL;
        }
        KillTimer(h, 1);
        refresh_saved();
        show_setup(TRUE);
        EnableWindow(savedList, TRUE);
        EnableWindow(forgetButton, TRUE);
        EnableWindow(connectButton, TRUE);
        EnableWindow(safeCheck, TRUE);
        SetWindowTextW(connectButton, L"Reconnect");
        SetWindowTextW(hint, (const wchar_t*)l);
        SetWindowTextW(h, L"CapillaryNetwork");
        InvalidateRect(h, NULL, TRUE);
        return 0;
    case APP_NOTICE: {
        wchar_t *message = (wchar_t * )l;
        MessageBoxW(h, message, L"CapillaryNetwork", MB_OK | MB_ICONINFORMATION);
        free(message);
        return 0;
    }
    case APP_CLIP: {
        HGLOBAL data = (HGLOBAL)l;
        if (OpenClipboard(h)) {
            EmptyClipboard();
            if (!SetClipboardData(CF_UNICODETEXT, data)) GlobalFree(data);
            CloseClipboard();
        } else GlobalFree(data);
        return 0;
    }
    case APP_RTT: {
        wchar_t title[128];
        swprintf(title, 128, L"CapillaryNetwork — Mac | %ls | RTT %llu ms", mode_name(presentationMode), (unsigned long long)w);
        SetWindowTextW(h, title);
        return 0;
    }
    case APP_KEY:
        if ((uint16_t)((uint32_t)l >> 16) == keyboardEpoch)
            keyboard_event((DWORD)w, (DWORD)l & 255u, (l & 256) != 0, (l & 512) == 0);
        return 0;
    case APP_KEYRESET:
        if ((uint16_t)w == keyboardEpoch) keyboard_reset();
        return 0;
    case WM_INPUTLANGCHANGE:
        if (keyboardActive) keyboard_sync_layout();
        break;
    case WM_TIMER:
        if (w == KEYBOARD_TIMER) {
            keyboard_refresh();
            return 0;
        }
        if (w == 1 && connected) {
            LARGE_INTEGER t;
            uint8_t p[8];
            QueryPerformanceCounter(&t);
            cn_put64(p, (uint64_t)t.QuadPart);
            send_ui(CN_PING, p, 8);
        }
        return 0;
    case WM_PAINT:
        if (softwarePresent) {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(h, &ps);
            RECT rc;
            GetClientRect(h, &rc);
            AcquireSRWLockShared(&imageLock);
            if (latestImage && latestWidth && latestHeight) {
                RECT dst = content_rect(rc.right, rc.bottom, latestWidth, latestHeight);
                FillRect(dc, &rc, (HBRUSH)GetStockObject(BLACK_BRUSH));
                BITMAPINFO bi = {0};
                bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
                bi.bmiHeader.biWidth = (LONG)latestWidth;
                bi.bmiHeader.biHeight = -(LONG)latestHeight;
                bi.bmiHeader.biPlanes = 1;
                bi.bmiHeader.biBitCount = 32;
                bi.bmiHeader.biCompression = BI_RGB;
                SetStretchBltMode(dc, COLORONCOLOR);
                StretchDIBits(dc, dst.left, dst.top, dst.right - dst.left, dst.bottom - dst.top,
                    0, 0, latestWidth, latestHeight, latestImage, &bi, DIB_RGB_COLORS, SRCCOPY);
            }
            ReleaseSRWLockShared(&imageLock);
            EndPaint(h, &ps);
            return 0;
        }
        break;
    case WM_SIZE:
        if (savedList) layout_setup(h);
        if (softwarePresent) InvalidateRect(h, NULL, FALSE);
        break;
    case WM_ERASEBKGND:
        if (connected || softwarePresent) return 1;
        break;
    case WM_MOUSEMOVE:
        keyboard_refresh();
        if (keyboardActive) {
            TRACKMOUSEEVENT track = {sizeof(track), TME_LEAVE, h, 0};
            TrackMouseEvent(&track);
            mouse_record(GET_X_LPARAM(l), GET_Y_LPARAM(l), -1, 0, 0);
        }
        return 0;
    case WM_MOUSELEAVE:
        keyboard_reset();
        lastX = lastY = -1;
        return 0;
    case WM_LBUTTONDOWN:
    case WM_RBUTTONDOWN:
    case WM_MBUTTONDOWN:
    case WM_LBUTTONDBLCLK:
    case WM_RBUTTONDBLCLK:
    case WM_MBUTTONDBLCLK:
    case WM_LBUTTONUP:
    case WM_RBUTTONUP:
    case WM_MBUTTONUP:
        if (connected) {
            int b = (m == WM_LBUTTONDOWN || m == WM_LBUTTONUP || m == WM_LBUTTONDBLCLK) ? 0 :
                  (m == WM_RBUTTONDOWN || m == WM_RBUTTONUP || m == WM_RBUTTONDBLCLK) ? 1 : 2;
            int down = m != WM_LBUTTONUP && m != WM_RBUTTONUP && m != WM_MBUTTONUP;
            int clicks = (m == WM_LBUTTONDBLCLK || m == WM_RBUTTONDBLCLK || m == WM_MBUTTONDBLCLK) ? 2 : 1;
            if (down) {
                SetFocus(h);
                mouseButtons |= 1 << b;
                SetCapture(h);
            }
            mouse_record(GET_X_LPARAM(l), GET_Y_LPARAM(l), b, down, clicks);
            if (!down) {
                mouseButtons &= ~(1 << b);
                if (!mouseButtons) ReleaseCapture();
            }
        }
        return 0;
    case WM_XBUTTONDOWN:
    case WM_XBUTTONUP:
    case WM_XBUTTONDBLCLK:
        if (connected) {
            int b = GET_XBUTTON_WPARAM(w) == XBUTTON1 ? 3 : 4, down = m != WM_XBUTTONUP;
            if (down) {
                SetFocus(h);
                mouseButtons |= 1 << b;
                SetCapture(h);
            }
            mouse_record(GET_X_LPARAM(l), GET_Y_LPARAM(l), b, down, m == WM_XBUTTONDBLCLK ? 2 : 1);
            if (!down) {
                mouseButtons &= ~(1 << b);
                if (!mouseButtons) ReleaseCapture();
            }
        }
        return TRUE;
    case WM_CAPTURECHANGED:
        if (connected && mouseButtons) {
            if (keyboardActive) keyboard_reset();
            else {
                mouseButtons = 0;
                send_input(5, 0, 0, 0);
            }
        }
        return 0;
    case WM_MOUSEWHEEL:
    case WM_MOUSEHWHEEL:
        if (connected) {
            POINT pt = {GET_X_LPARAM(l), GET_Y_LPARAM(l)};
            ScreenToClient(h, &pt);
            mouse_record(pt.x, pt.y, -1, 0, 0);
            int delta = GET_WHEEL_DELTA_WPARAM(w) / 3;
            send_input(3, m == WM_MOUSEWHEEL ? (uint32_t)delta : 0, m == WM_MOUSEHWHEEL ? (uint32_t)-delta : 0, 0);
        }
        return 0;
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN:
    case WM_KEYUP:
    case WM_SYSKEYUP:
        if (keyboard_inside()) {
            DWORD vk = (DWORD)w, scan = ((DWORD)l >> 16) & 255u;
            BOOL extended = (l & (1L << 24)) != 0;
            if (vk == VK_SHIFT) vk = scan == 0x36 ? VK_RSHIFT : VK_LSHIFT;
            if (vk == VK_CONTROL) vk = extended ? VK_RCONTROL : VK_LCONTROL;
            if (vk == VK_MENU) vk = extended ? VK_RMENU : VK_LMENU;
            keyboard_event(vk, scan, extended, m == WM_KEYDOWN || m == WM_SYSKEYDOWN);
            return 0;
        }
        break;
    case WM_KILLFOCUS:
        keyboard_reset();
        break;
    case WM_SYSCOMMAND:
        if (connected && (w & 0xfff0) == 0x1010) {
            upload_clip();
            return 0;
        }
        if (connected && (w & 0xfff0) == 0x1020) {
            send_ui(CN_CLIP, "", 0);
            return 0;
        }
        if ((w & 0xfff0) == 0x1000) {
            AcquireSRWLockExclusive(&wireLock);
            cn_interrupt(active);
            ReleaseSRWLockExclusive(&wireLock);
            return 0;
        }
        break;
    case WM_CLOSE:
        keyboardReady = FALSE;
        keyboard_reset();
        if (keyboardHook) {
            UnhookWindowsHookEx(keyboardHook);
            keyboardHook = NULL;
        }
        InterlockedExchange(&closing, 1);
        AcquireSRWLockExclusive(&wireLock);
        cn_interrupt(active);
        ReleaseSRWLockExclusive(&wireLock);
        DestroyWindow(h);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

// Blood platform entry point.
int32_t cn_run(uint32_t port, uint32_t fps, uint32_t width, uint32_t limit) {
    (void)fps;
    (void)width;
    portNumber = port;
    maxRecord = limit;
    if (!cn_net_init()) return 1;
    QueryPerformanceFrequency(&clockFreq);
    WNDCLASSEXW wc = {0};
    wc.cbSize = sizeof(wc);
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = wndproc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    wc.lpszClassName = L"CapillaryNetwork";
    if (!RegisterClassExW(&wc)) return 2;
    window = CreateWindowExW(0, wc.lpszClassName, L"CapillaryNetwork", WS_OVERLAPPEDWINDOW,
        CW_USEDEFAULT, CW_USEDEFAULT, 1050, 680, NULL, NULL, wc.hInstance, NULL);
    if (!window) return 3;
    ShowWindow(window, SW_SHOW);
    UpdateWindow(window);
    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (worker) {
        WaitForSingleObject(worker, INFINITE);
        CloseHandle(worker);
    }
    MSG leftover;
    while (PeekMessageW(&leftover, NULL, APP_CLIP, APP_CLIP, PM_REMOVE)) GlobalFree((HGLOBAL)leftover.lParam);
    cn_zero(saved, sizeof(saved));
    while (PeekMessageW(&leftover, NULL, APP_NOTICE, APP_NOTICE, PM_REMOVE)) free((void*)leftover.lParam);
    cn_net_stop();
    return 0;
}

