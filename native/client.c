#ifndef COBJMACROS
#define COBJMACROS
#endif
#include "transport.h"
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

#define SAFE_RELEASE(p) do { if(p) { (p)->lpVtbl->Release(p); (p)=NULL; } } while(0)
#define CHECK(x) do { hr=(x); if(FAILED(hr)) goto fail; } while(0)
#define APP_END (WM_APP+1)
#define APP_READY (WM_APP+2)
#define APP_CLIP (WM_APP+3)
#define APP_RTT (WM_APP+4)
static HWND window,ipEdit,keyEdit,connectButton,hint;
static HANDLE worker;
static SRWLOCK wireLock=SRWLOCK_INIT;
static cn_session wire;
static cn_socket active=CN_BAD;
static LONG connected,closing,frameWidth,frameHeight;
static uint32_t portNumber,maxRecord;
static uint8_t pairingKey[32];
static char address[64];
static LARGE_INTEGER clockFreq;
static LONG mouseButtons;

static int lastX=-1,lastY=-1;

typedef struct {
    ID3D11Device *device;
    ID3D11DeviceContext *ctx;
    ID3D11VideoDevice *video;
    ID3D11VideoContext *vctx;
    IDXGISwapChain2 *swap;
    ID3D11VideoProcessorEnumerator *enumerator;
    ID3D11VideoProcessor *processor;
    ID3D11VideoProcessorOutputView *out;
    ID3D11Texture2D *upload;
    IMFDXGIDeviceManager *manager;
    IMFTransform *decoder;
    UINT width,height,sw,sh,stride,resetToken,fps;
    BOOL gpu,decoderOwnsSamples;
    LONGLONG pts;
} Render;

static RECT content_rect(int cw,int ch,int w,int h) {
    RECT r={0,0,cw,ch};
    if(cw<1||ch<1||w<1||h<1) return r;
    int dw=cw,dh=(int)((int64_t)cw*h/w);
    if(dh>ch) {dh=ch;dw=(int)((int64_t)ch*w/h);}
    r.left=(cw-dw)/2;r.top=(ch-dh)/2;r.right=r.left+dw;r.bottom=r.top+dh;return r;
}
static void release_views(Render *r) {
    SAFE_RELEASE(r->out);SAFE_RELEASE(r->processor);SAFE_RELEASE(r->enumerator);
}
static void render_free(Render *r) {
    if(r->decoder) IMFTransform_ProcessMessage(r->decoder,MFT_MESSAGE_NOTIFY_END_STREAMING,0);
    SAFE_RELEASE(r->decoder);SAFE_RELEASE(r->manager);release_views(r);SAFE_RELEASE(r->upload);
    SAFE_RELEASE(r->swap);SAFE_RELEASE(r->vctx);SAFE_RELEASE(r->video);SAFE_RELEASE(r->ctx);SAFE_RELEASE(r->device);
}
static HRESULT render_init(Render *r) {
    HRESULT hr;IDXGIDevice *dxgi=NULL;IDXGIAdapter *adapter=NULL;IDXGIFactory2 *factory=NULL;
    IDXGISwapChain1 *swap1=NULL;ID3D10Multithread *multi=NULL;
    RECT rect;GetClientRect(window,&rect);
    r->sw=(UINT)max(1,rect.right);r->sh=(UINT)max(1,rect.bottom);
    CHECK(D3D11CreateDevice(NULL,D3D_DRIVER_TYPE_HARDWARE,NULL,D3D11_CREATE_DEVICE_BGRA_SUPPORT|
        D3D11_CREATE_DEVICE_VIDEO_SUPPORT,NULL,0,D3D11_SDK_VERSION,&r->device,NULL,&r->ctx));
    CHECK(ID3D11Device_QueryInterface(r->device,&IID_ID3D11VideoDevice,(void**)&r->video));
    CHECK(ID3D11DeviceContext_QueryInterface(r->ctx,&IID_ID3D11VideoContext,(void**)&r->vctx));
    if(SUCCEEDED(ID3D11DeviceContext_QueryInterface(r->ctx,&IID_ID3D10Multithread,(void**)&multi))) {
        ID3D10Multithread_SetMultithreadProtected(multi,TRUE);SAFE_RELEASE(multi);
    }
    CHECK(ID3D11Device_QueryInterface(r->device,&IID_IDXGIDevice,(void**)&dxgi));
    CHECK(IDXGIDevice_GetAdapter(dxgi,&adapter));
    CHECK(IDXGIAdapter_GetParent(adapter,&IID_IDXGIFactory2,(void**)&factory));
    DXGI_SWAP_CHAIN_DESC1 desc={0};desc.Width=r->sw;desc.Height=r->sh;desc.Format=DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count=1;desc.BufferUsage=DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount=2;desc.SwapEffect=DXGI_SWAP_EFFECT_FLIP_DISCARD;
    desc.Scaling=DXGI_SCALING_STRETCH;desc.AlphaMode=DXGI_ALPHA_MODE_IGNORE;
    desc.Flags=DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
    CHECK(IDXGIFactory2_CreateSwapChainForHwnd(factory,(IUnknown*)r->device,window,&desc,NULL,NULL,&swap1));
    CHECK(IDXGISwapChain1_QueryInterface(swap1,&IID_IDXGISwapChain2,(void**)&r->swap));
    CHECK(IDXGISwapChain2_SetMaximumFrameLatency(r->swap,1));
    IDXGIFactory2_MakeWindowAssociation(factory,window,DXGI_MWA_NO_ALT_ENTER);
    hr=S_OK;
fail:
    SAFE_RELEASE(swap1);SAFE_RELEASE(factory);SAFE_RELEASE(adapter);SAFE_RELEASE(dxgi);SAFE_RELEASE(multi);return hr;
}
static HRESULT prepare_views(Render *r) {
    RECT rc;GetClientRect(window,&rc);
    if(rc.right<1||rc.bottom<1) return S_FALSE;
    HRESULT hr;ID3D11Texture2D *back=NULL;
    if((UINT)rc.right!=r->sw||(UINT)rc.bottom!=r->sh) {
        release_views(r);
        r->sw=(UINT)rc.right;r->sh=(UINT)rc.bottom;
        CHECK(IDXGISwapChain2_ResizeBuffers(r->swap,0,r->sw,r->sh,DXGI_FORMAT_UNKNOWN,DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT));
    }
    if(!r->processor) {
        D3D11_VIDEO_PROCESSOR_CONTENT_DESC d={0};
        d.InputFrameFormat=D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        d.InputFrameRate.Numerator=r->fps;d.InputFrameRate.Denominator=1;
        d.InputWidth=r->width;d.InputHeight=r->height;d.OutputWidth=r->sw;d.OutputHeight=r->sh;
        d.OutputFrameRate=d.InputFrameRate;d.Usage=D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
        CHECK(ID3D11VideoDevice_CreateVideoProcessorEnumerator(r->video,&d,&r->enumerator));
        CHECK(ID3D11VideoDevice_CreateVideoProcessor(r->video,r->enumerator,0,&r->processor));
        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC od={0};od.ViewDimension=D3D11_VPOV_DIMENSION_TEXTURE2D;
        CHECK(IDXGISwapChain2_GetBuffer(r->swap,0,&IID_ID3D11Texture2D,(void**)&back));
        CHECK(ID3D11VideoDevice_CreateVideoProcessorOutputView(r->video,(ID3D11Resource*)back,r->enumerator,&od,&r->out));
        RECT src={0,0,(LONG)r->width,(LONG)r->height};
        RECT dst=content_rect((int)r->sw,(int)r->sh,(int)r->width,(int)r->height);
        RECT full={0,0,(LONG)r->sw,(LONG)r->sh};
        D3D11_VIDEO_COLOR black={0};
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE inputColor={0},outputColor={0};
        inputColor.YCbCr_Matrix=1;inputColor.Nominal_Range=D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
        outputColor.Nominal_Range=D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
        ID3D11VideoContext_VideoProcessorSetStreamColorSpace(r->vctx,r->processor,0,&inputColor);
        ID3D11VideoContext_VideoProcessorSetOutputColorSpace(r->vctx,r->processor,&outputColor);
        ID3D11VideoContext_VideoProcessorSetStreamFrameFormat(r->vctx,r->processor,0,D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
        ID3D11VideoContext_VideoProcessorSetStreamSourceRect(r->vctx,r->processor,0,TRUE,&src);
        ID3D11VideoContext_VideoProcessorSetStreamDestRect(r->vctx,r->processor,0,TRUE,&dst);
        ID3D11VideoContext_VideoProcessorSetOutputTargetRect(r->vctx,r->processor,TRUE,&full);
        ID3D11VideoContext_VideoProcessorSetOutputBackgroundColor(r->vctx,r->processor,FALSE,&black);
    }
    hr=S_OK;
fail:
    SAFE_RELEASE(back);return hr;
}
static HRESULT show_sample(Render *r,IMFSample *sample) {
    HRESULT hr=prepare_views(r);
    if(hr!=S_OK) return hr;
    IMFMediaBuffer *buffer=NULL;IMFDXGIBuffer *dxgb=NULL;
    ID3D11Texture2D *texture=NULL;ID3D11VideoProcessorInputView *view=NULL;
    UINT sub=0;BYTE *bytes=NULL;DWORD len=0;
    CHECK(IMFSample_GetBufferByIndex(sample,0,&buffer));
    if(SUCCEEDED(IMFMediaBuffer_QueryInterface(buffer,&IID_IMFDXGIBuffer,(void**)&dxgb))) {
        CHECK(IMFDXGIBuffer_GetResource(dxgb,&IID_ID3D11Texture2D,(void**)&texture));
        CHECK(IMFDXGIBuffer_GetSubresourceIndex(dxgb,&sub));
    } else {
        SAFE_RELEASE(buffer);
        CHECK(IMFSample_ConvertToContiguousBuffer(sample,&buffer));
        CHECK(IMFMediaBuffer_Lock(buffer,&bytes,NULL,&len));
        if((uint64_t)len<(uint64_t)r->stride*r->height*3/2) {hr=E_FAIL;goto fail;}
        if(!r->upload) {
            D3D11_TEXTURE2D_DESC d={0};d.Width=r->width;d.Height=r->height;d.MipLevels=1;d.ArraySize=1;
            d.Format=DXGI_FORMAT_NV12;d.SampleDesc.Count=1;d.Usage=D3D11_USAGE_DEFAULT;
            CHECK(ID3D11Device_CreateTexture2D(r->device,&d,NULL,&r->upload));
        }
        ID3D11DeviceContext_UpdateSubresource(r->ctx,(ID3D11Resource*)r->upload,0,NULL,bytes,r->stride,0);
        IMFMediaBuffer_Unlock(buffer);bytes=NULL;
        texture=r->upload;ID3D11Texture2D_AddRef(texture);
    }
    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC id={0};id.ViewDimension=D3D11_VPIV_DIMENSION_TEXTURE2D;
    id.Texture2D.ArraySlice=sub;
    CHECK(ID3D11VideoDevice_CreateVideoProcessorInputView(r->video,(ID3D11Resource*)texture,r->enumerator,&id,&view));
    D3D11_VIDEO_PROCESSOR_STREAM stream={0};stream.Enable=TRUE;stream.pInputSurface=view;
    CHECK(ID3D11VideoContext_VideoProcessorBlt(r->vctx,r->processor,r->out,0,1,&stream));
    // Keep at most one queued frame. A congested compositor is a drop, not a growing queue.
    hr=IDXGISwapChain2_Present(r->swap,0,DXGI_PRESENT_DO_NOT_WAIT);
    if(hr==DXGI_ERROR_WAS_STILL_DRAWING||hr==DXGI_STATUS_OCCLUDED) hr=S_OK;
fail:
    if(bytes) IMFMediaBuffer_Unlock(buffer);
    SAFE_RELEASE(view);SAFE_RELEASE(texture);SAFE_RELEASE(dxgb);SAFE_RELEASE(buffer);return hr;
}

static HRESULT output_type(Render *r) {
    HRESULT hr=E_FAIL;IMFMediaType *type=NULL;
    for(DWORD i=0;;i++) {
        hr=IMFTransform_GetOutputAvailableType(r->decoder,0,i,&type);if(FAILED(hr)) break;
        GUID subtype;
        if(SUCCEEDED(IMFMediaType_GetGUID(type,&MF_MT_SUBTYPE,&subtype))&&IsEqualGUID(&subtype,&MFVideoFormat_NV12)) {
            hr=IMFTransform_SetOutputType(r->decoder,0,type,0);
            if(SUCCEEDED(hr)) {
                UINT32 stride=0;UINT64 size=0;
                if(SUCCEEDED(IMFMediaType_GetUINT64(type,&MF_MT_FRAME_SIZE,&size)) &&
                   ((UINT32)(size>>32)!=r->width||(UINT32)size!=r->height)) {hr=E_FAIL;SAFE_RELEASE(type);break;}
                if(FAILED(IMFMediaType_GetUINT32(type,&MF_MT_DEFAULT_STRIDE,&stride))) stride=r->width;
                if(stride<r->width||stride>r->width+4096) {hr=E_FAIL;SAFE_RELEASE(type);break;}
                r->stride=stride;
                MFT_OUTPUT_STREAM_INFO info;
                hr=IMFTransform_GetOutputStreamInfo(r->decoder,0,&info);
                if(SUCCEEDED(hr)) r->decoderOwnsSamples=(info.dwFlags&(MFT_OUTPUT_STREAM_PROVIDES_SAMPLES|MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES))!=0;
                SAFE_RELEASE(type);return hr;
            }
        }
        SAFE_RELEASE(type);
    }
    SAFE_RELEASE(type);return hr;
}
// Microsoft inbox H.264 decoder. Give it a DXGI manager to enable DXVA when the driver supports it.
static const GUID decoderClass={0x62ce7e72,0x4c71,0x4d20,{0xb1,0x5d,0x45,0x28,0x31,0xa8,0x7d,0x9d}};
static HRESULT decoder_init(Render *r,BOOL accelerate) {
    HRESULT hr;IMFMediaType *type=NULL;IMFAttributes *attrs=NULL;
    CHECK(CoCreateInstance(&decoderClass,NULL,CLSCTX_INPROC_SERVER,&IID_IMFTransform,(void**)&r->decoder));
    if(SUCCEEDED(IMFTransform_GetAttributes(r->decoder,&attrs))) {
        IMFAttributes_SetUINT32(attrs,&MF_LOW_LATENCY,TRUE);
        UINT32 aware=0;
        if(accelerate&&SUCCEEDED(IMFAttributes_GetUINT32(attrs,&MF_SA_D3D11_AWARE,&aware))&&aware) {
            if(SUCCEEDED(MFCreateDXGIDeviceManager(&r->resetToken,&r->manager))&&
               SUCCEEDED(IMFDXGIDeviceManager_ResetDevice(r->manager,(IUnknown*)r->device,r->resetToken))&&
               SUCCEEDED(IMFTransform_ProcessMessage(r->decoder,MFT_MESSAGE_SET_D3D_MANAGER,(ULONG_PTR)r->manager))) r->gpu=TRUE;
            else SAFE_RELEASE(r->manager);
        }
    }
    CHECK(MFCreateMediaType(&type));
    CHECK(IMFMediaType_SetGUID(type,&MF_MT_MAJOR_TYPE,&MFMediaType_Video));
    CHECK(IMFMediaType_SetGUID(type,&MF_MT_SUBTYPE,&MFVideoFormat_H264));
    CHECK(IMFMediaType_SetUINT64(type,&MF_MT_FRAME_SIZE,((UINT64)r->width<<32)|r->height));
    CHECK(IMFMediaType_SetUINT64(type,&MF_MT_FRAME_RATE,((UINT64)r->fps<<32)|1));
    CHECK(IMFMediaType_SetUINT32(type,&MF_MT_INTERLACE_MODE,MFVideoInterlace_Progressive));
    CHECK(IMFTransform_SetInputType(r->decoder,0,type,0));
    CHECK(output_type(r));
    CHECK(IMFTransform_ProcessMessage(r->decoder,MFT_MESSAGE_NOTIFY_BEGIN_STREAMING,0));
    CHECK(IMFTransform_ProcessMessage(r->decoder,MFT_MESSAGE_NOTIFY_START_OF_STREAM,0));
    hr=S_OK;
fail:
    SAFE_RELEASE(type);SAFE_RELEASE(attrs);return hr;
}
static HRESULT drain(Render *r) {
    for(;;) {
        HRESULT hr;IMFSample *owned=NULL;IMFMediaBuffer *buffer=NULL;
        MFT_OUTPUT_DATA_BUFFER out={0};DWORD status=0;
        if(!r->decoderOwnsSamples) {
            MFT_OUTPUT_STREAM_INFO info;
            CHECK(IMFTransform_GetOutputStreamInfo(r->decoder,0,&info));
            CHECK(MFCreateSample(&owned));
            DWORD n=r->stride*r->height*3/2;
            if(info.cbSize>n) n=info.cbSize;
            CHECK(MFCreateMemoryBuffer(n,&buffer));
            CHECK(IMFSample_AddBuffer(owned,buffer));SAFE_RELEASE(buffer);
            out.pSample=owned;
        }
        hr=IMFTransform_ProcessOutput(r->decoder,0,1,&out,&status);
        SAFE_RELEASE(out.pEvents);
        if(hr==MF_E_TRANSFORM_NEED_MORE_INPUT) {SAFE_RELEASE(owned);return S_OK;}
        if(hr==MF_E_TRANSFORM_STREAM_CHANGE) {
            SAFE_RELEASE(owned);hr=output_type(r);if(FAILED(hr)) return hr;continue;
        }
        if(SUCCEEDED(hr)&&out.pSample) hr=show_sample(r,out.pSample);
        if(out.pSample!=owned) SAFE_RELEASE(out.pSample);
fail:
        SAFE_RELEASE(buffer);SAFE_RELEASE(owned);if(FAILED(hr)) return hr;
    }
}
static HRESULT decode(Render *r,const uint8_t *data,DWORD n) {
    HRESULT hr;IMFSample *sample=NULL;IMFMediaBuffer *buffer=NULL;BYTE *ptr=NULL;
    CHECK(MFCreateSample(&sample));CHECK(MFCreateMemoryBuffer(n,&buffer));
    CHECK(IMFMediaBuffer_Lock(buffer,&ptr,NULL,NULL));memcpy(ptr,data,n);IMFMediaBuffer_Unlock(buffer);
    CHECK(IMFMediaBuffer_SetCurrentLength(buffer,n));CHECK(IMFSample_AddBuffer(sample,buffer));
    CHECK(IMFSample_SetSampleTime(sample,r->pts));CHECK(IMFSample_SetSampleDuration(sample,10000000/r->fps));
    r->pts+=10000000/r->fps;
    hr=IMFTransform_ProcessInput(r->decoder,0,sample,0);
    if(hr==MF_E_NOTACCEPTING) {CHECK(drain(r));hr=IMFTransform_ProcessInput(r->decoder,0,sample,0);}
    if(SUCCEEDED(hr)) hr=drain(r);
fail:
    SAFE_RELEASE(sample);SAFE_RELEASE(buffer);return hr;
}

static int send_ui(uint8_t kind,const void *data,uint32_t n) {
    AcquireSRWLockExclusive(&wireLock);
    int ok=InterlockedCompareExchange(&connected,0,0)&&cn_send(&wire,kind,data,n);
    if(!ok&&active!=CN_BAD) cn_interrupt(active);
    ReleaseSRWLockExclusive(&wireLock);return ok;
}
static void clipboard_from_mac(const uint8_t *p,uint32_t n) {
    if(!n||n>65536) return;
    int count=MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,(const char*)p,(int)n,NULL,0);
    if(count<=0) return;
    HGLOBAL h=GlobalAlloc(GMEM_MOVEABLE,((size_t)count+1)*sizeof(wchar_t));
    if(!h) return;
    wchar_t *s=GlobalLock(h);
    if(!s) {GlobalFree(h);return;}
    MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,(const char*)p,(int)n,s,count);s[count]=0;
    GlobalUnlock(h);
    if(!PostMessageW(window,APP_CLIP,0,(LPARAM)h)) GlobalFree(h);
}
static DWORD WINAPI run_client(void *arg) {
    (void)arg;const wchar_t *failure=L"Connection closed.";
    cn_socket sock=cn_connect(address,(uint16_t)portNumber);
    if(sock==CN_BAD) {failure=L"Could not connect to Mac. Check the IP and firewall.";goto end_early;}
    AcquireSRWLockExclusive(&wireLock);active=sock;
    BOOL stop=InterlockedCompareExchange(&closing,0,0);ReleaseSRWLockExclusive(&wireLock);
    if(stop||!cn_session_open(&wire,sock,pairingKey,0,maxRecord)) {
        failure=L"Pairing failed. Verify the key and Mac permissions.";goto end_socket;
    }
    cn_zero(pairingKey,32);
    HRESULT co=CoInitializeEx(NULL,COINIT_MULTITHREADED);
    HRESULT mf=FAILED(co)?co:MFStartup(MF_VERSION,MFSTARTUP_LITE);
    Render r={0};uint8_t *data=malloc(maxRecord+32);
    uint8_t kind;uint32_t n;
    if(FAILED(mf)||!data) {failure=L"Media Foundation initialization failed.";goto end_render;}
    if(!cn_recv(&wire,&kind,data,maxRecord+32,&n)||kind!=CN_CONFIG||n!=12) goto end_render;
    r.width=cn_get32(data);r.height=cn_get32(data+4);r.fps=cn_get32(data+8);
    if(r.width<2||r.width>3840||r.height<2||r.height>2160||(r.width&1)||(r.height&1)||!r.fps||r.fps>120) goto end_render;
    if(FAILED(render_init(&r))) {failure=L"Direct3D 11 video presentation unavailable.";goto end_render;}
    if(FAILED(decoder_init(&r,TRUE))) {
        SAFE_RELEASE(r.decoder);SAFE_RELEASE(r.manager);r.gpu=FALSE;
        if(FAILED(decoder_init(&r,FALSE))) {failure=L"H.264 Media Foundation decoder unavailable.";goto end_render;}
    }
    InterlockedExchange(&frameWidth,(LONG)r.width);InterlockedExchange(&frameHeight,(LONG)r.height);
    InterlockedExchange(&connected,1);PostMessageW(window,APP_READY,r.gpu,0);
    while(!InterlockedCompareExchange(&closing,0,0)&&cn_recv(&wire,&kind,data,maxRecord+32,&n)) {
        if(kind==CN_VIDEO&&n>8) {
            if(FAILED(decode(&r,data+8,n-8))) {failure=L"Video decode/presentation failed. Try reconnecting.";break;}
        } else if(kind==CN_CLIP&&n<=65536) clipboard_from_mac(data,n);
        else if(kind==CN_PONG&&n==8) {
            LARGE_INTEGER now;QueryPerformanceCounter(&now);
            uint64_t start=cn_get64(data);
            if(start<=(uint64_t)now.QuadPart)
                PostMessageW(window,APP_RTT,(WPARAM)((now.QuadPart-start)*1000/clockFreq.QuadPart),0);
        } else break;
    }
end_render:
    InterlockedExchange(&connected,0);
    render_free(&r);free(data);
    if(SUCCEEDED(mf)) MFShutdown();
    if(SUCCEEDED(co)) CoUninitialize();
end_socket:
    AcquireSRWLockExclusive(&wireLock);
    cn_interrupt(sock);cn_close(sock);active=CN_BAD;cn_session_free(&wire);ReleaseSRWLockExclusive(&wireLock);
end_early:
    cn_zero(pairingKey,32);PostMessageW(window,APP_END,0,(LPARAM)failure);return 0;
}
static uint32_t modifiers(void) {
    return ((GetKeyState(VK_SHIFT)&0x8000)?1u:0u)|((GetKeyState(VK_CONTROL)&0x8000)?2u:0u)|
           ((GetKeyState(VK_MENU)&0x8000)?4u:0u)|((GetKeyState(VK_LWIN)&0x8000)||(GetKeyState(VK_RWIN)&0x8000)?8u:0u);
}
static void send_input(uint32_t type,uint32_t a,uint32_t b,uint32_t c) {
    uint8_t p[CN_INPUT_SIZE];cn_put32(p,type);cn_put32(p+4,a);cn_put32(p+8,b);cn_put32(p+12,c);cn_put32(p+16,modifiers());
    send_ui(CN_INPUT,p,sizeof(p));
}
static int mac_key(WPARAM vk,LPARAM flags) {
    // Physical US scan code mapping preserves keyboard shortcuts and lets macOS apply its own layout.
    int scan=(int)((flags>>16)&255);BOOL ex=(flags&(1L<<24))!=0;
    if(ex) {
        switch(scan) {case 0x1c:return 76;case 0x1d:return 62;case 0x35:return 75;case 0x38:return 61;
        case 0x47:return 115;case 0x48:return 126;case 0x49:return 116;case 0x4b:return 123;
        case 0x4d:return 124;case 0x4f:return 119;case 0x50:return 125;case 0x51:return 121;
        case 0x52:return 114;case 0x53:return 117;case 0x5b:return 55;case 0x5c:return 54;default:break;}
    }
    static const int map[89]={
        -1,53,18,19,20,21,23,22,26,28,25,29,27,24,51,48,
        12,13,14,15,17,16,32,34,31,35,33,30,36,59,0,1,
        2,3,5,4,38,40,37,41,39,50,56,42,6,7,8,9,
        11,45,46,43,47,44,60,67,58,49,57,122,120,99,118,96,
        97,98,100,101,109,71,107,89,91,92,78,86,87,88,69,83,
        84,85,82,65,-1,-1,10,103,111};
    if(vk==VK_LWIN) return 55;if(vk==VK_RWIN) return 54;
    return scan<89?map[scan]:-1;
}
static void mouse_record(int x,int y,int button,int down,int clicks) {
    RECT rc;GetClientRect(window,&rc);
    RECT r=content_rect(rc.right,rc.bottom,frameWidth,frameHeight);
    if(r.right<=r.left||r.bottom<=r.top) return;
    if(x<r.left)x=r.left;if(x>=r.right)x=r.right-1;if(y<r.top)y=r.top;if(y>=r.bottom)y=r.bottom-1;
    uint32_t a=(uint32_t)((int64_t)(x-r.left)*65535/max(1,r.right-r.left-1));
    uint32_t b=(uint32_t)((int64_t)(y-r.top)*65535/max(1,r.bottom-r.top-1));
    if(button<0) {if(x==lastX&&y==lastY)return;lastX=x;lastY=y;send_input(1,a,b,0);}
    else send_input(2,a,b,(uint32_t)button|((uint32_t)down<<8)|((uint32_t)clicks<<16));
}
static void upload_clip(void) {
    if(!OpenClipboard(window)) return;
    HANDLE h=GetClipboardData(CF_UNICODETEXT);wchar_t *w=h?GlobalLock(h):NULL;
    if(w) {
        int n=WideCharToMultiByte(CP_UTF8,0,w,-1,NULL,0,NULL,NULL);
        if(n>1&&n<=65537) {
            char *p=malloc(n);
            if(p) {WideCharToMultiByte(CP_UTF8,0,w,-1,p,n,NULL,NULL);send_ui(CN_CLIP,p,(uint32_t)n-1);free(p);}
        }
        GlobalUnlock(h);
    }
    CloseClipboard();
}
static void start_connection(void) {
    if(worker) return;
    char key[80];GetWindowTextA(ipEdit,address,sizeof(address));GetWindowTextA(keyEdit,key,sizeof(key));
    if(!cn_unhex(key,pairingKey)) {MessageBoxW(window,L"Paste the 64-character pairing key shown on your Mac.",L"CapillaryNetwork",MB_OK|MB_ICONINFORMATION);cn_zero(key,sizeof(key));return;}
    cn_zero(key,sizeof(key));SetWindowTextW(keyEdit,L"");
    EnableWindow(connectButton,FALSE);SetWindowTextW(hint,L"Connecting…");
    worker=CreateThread(NULL,0,run_client,NULL,0,NULL);
    if(!worker) {EnableWindow(connectButton,TRUE);cn_zero(pairingKey,32);SetWindowTextW(hint,L"Could not start connection thread.");}
}
static void discover(void) {
    cn_socket s=socket(AF_INET,SOCK_DGRAM,IPPROTO_UDP);if(s==CN_BAD) return;
    BOOL yes=TRUE;DWORD timeout=350;
    setsockopt(s,SOL_SOCKET,SO_BROADCAST,(char*)&yes,sizeof(yes));
    setsockopt(s,SOL_SOCKET,SO_RCVTIMEO,(char*)&timeout,sizeof(timeout));
    struct sockaddr_in dst={0};dst.sin_family=AF_INET;dst.sin_port=htons((uint16_t)(portNumber+1));dst.sin_addr.s_addr=INADDR_BROADCAST;
    sendto(s,"CN_FIND1",8,0,(struct sockaddr*)&dst,sizeof(dst));
    char buf[16];struct sockaddr_in peer;int plen=sizeof(peer);
    int n=recvfrom(s,buf,sizeof(buf),0,(struct sockaddr*)&peer,&plen);
    if(n==8&&!memcmp(buf,"CN_HOST1",8)) {
        char ip[INET_ADDRSTRLEN];if(inet_ntop(AF_INET,&peer.sin_addr,ip,sizeof(ip))) SetWindowTextA(ipEdit,ip);
    }
    cn_close(s);
}
static void show_setup(BOOL yes) {
    ShowWindow(ipEdit,yes?SW_SHOW:SW_HIDE);ShowWindow(keyEdit,yes?SW_SHOW:SW_HIDE);
    ShowWindow(connectButton,yes?SW_SHOW:SW_HIDE);ShowWindow(hint,yes?SW_SHOW:SW_HIDE);
}
static LRESULT CALLBACK wndproc(HWND h,UINT m,WPARAM w,LPARAM l) {
    switch(m) {
    case WM_CREATE:
        ipEdit=CreateWindowExW(WS_EX_CLIENTEDGE,L"EDIT",L"",WS_CHILD|WS_VISIBLE|ES_AUTOHSCROLL,24,70,330,27,h,(HMENU)1,NULL,NULL);
        keyEdit=CreateWindowExW(WS_EX_CLIENTEDGE,L"EDIT",L"",WS_CHILD|WS_VISIBLE|ES_AUTOHSCROLL|ES_PASSWORD,24,108,500,27,h,(HMENU)2,NULL,NULL);
        connectButton=CreateWindowW(L"BUTTON",L"Connect",WS_CHILD|WS_VISIBLE|BS_DEFPUSHBUTTON,24,148,125,32,h,(HMENU)3,NULL,NULL);
        hint=CreateWindowW(L"STATIC",L"Enter Mac IPv4 address and pairing key.",WS_CHILD|WS_VISIBLE,24,25,510,35,h,NULL,NULL,NULL);
        SendMessageW(ipEdit,EM_SETCUEBANNER,TRUE,(LPARAM)L"Mac IP address");
        SendMessageW(keyEdit,EM_SETCUEBANNER,TRUE,(LPARAM)L"64-character pairing key");
        HFONT font=(HFONT)GetStockObject(DEFAULT_GUI_FONT);
        HWND controls[]={ipEdit,keyEdit,connectButton,hint};
        for(int i=0;i<4;i++) SendMessageW(controls[i],WM_SETFONT,(WPARAM)font,TRUE);
        discover();return 0;
    case WM_COMMAND: if(LOWORD(w)==3&&HIWORD(w)==BN_CLICKED) start_connection();return 0;
    case APP_READY:
        show_setup(FALSE);SetWindowTextW(h,w?L"CapillaryNetwork — Mac (DXVA requested)":L"CapillaryNetwork — Mac (CPU decode)");
        SetFocus(h);SetTimer(h,1,2000,NULL);return 0;
    case APP_END:
        if(worker) {WaitForSingleObject(worker,INFINITE);CloseHandle(worker);worker=NULL;}
        KillTimer(h,1);show_setup(TRUE);EnableWindow(connectButton,TRUE);SetWindowTextW(hint,(const wchar_t*)l);
        SetWindowTextW(h,L"CapillaryNetwork");InvalidateRect(h,NULL,TRUE);return 0;
    case APP_CLIP: {
        HGLOBAL data=(HGLOBAL)l;
        if(OpenClipboard(h)) {EmptyClipboard();if(!SetClipboardData(CF_UNICODETEXT,data)) GlobalFree(data);CloseClipboard();}
        else GlobalFree(data);return 0;
    }
    case APP_RTT: {
        wchar_t title[128];swprintf(title,128,L"CapillaryNetwork — Mac | control RTT %llu ms",(unsigned long long)w);
        SetWindowTextW(h,title);return 0;
    }
    case WM_TIMER:
        if(w==1&&connected) {LARGE_INTEGER t;uint8_t p[8];QueryPerformanceCounter(&t);cn_put64(p,(uint64_t)t.QuadPart);send_ui(CN_PING,p,8);}
        return 0;
    case WM_ERASEBKGND: if(connected) return 1;break;
    case WM_MOUSEMOVE: if(connected) mouse_record(GET_X_LPARAM(l),GET_Y_LPARAM(l),-1,0,0);return 0;
    case WM_LBUTTONDOWN:case WM_RBUTTONDOWN:case WM_MBUTTONDOWN:
    case WM_LBUTTONDBLCLK:case WM_RBUTTONDBLCLK:case WM_MBUTTONDBLCLK:
    case WM_LBUTTONUP:case WM_RBUTTONUP:case WM_MBUTTONUP:
        if(connected) {
            int b=(m==WM_LBUTTONDOWN||m==WM_LBUTTONUP||m==WM_LBUTTONDBLCLK)?0:
                  (m==WM_RBUTTONDOWN||m==WM_RBUTTONUP||m==WM_RBUTTONDBLCLK)?1:2;
            int down=m!=WM_LBUTTONUP&&m!=WM_RBUTTONUP&&m!=WM_MBUTTONUP;
            int clicks=(m==WM_LBUTTONDBLCLK||m==WM_RBUTTONDBLCLK||m==WM_MBUTTONDBLCLK)?2:1;
            if(down) {mouseButtons|=1<<b;SetCapture(h);SetFocus(h);} else {mouseButtons&=~(1<<b);if(!mouseButtons)ReleaseCapture();}
            mouse_record(GET_X_LPARAM(l),GET_Y_LPARAM(l),b,down,clicks);
        }
        return 0;
    case WM_MOUSEWHEEL:case WM_MOUSEHWHEEL:
        if(connected) {int delta=GET_WHEEL_DELTA_WPARAM(w)/3;send_input(3,m==WM_MOUSEWHEEL?(uint32_t)delta:0,m==WM_MOUSEHWHEEL?(uint32_t)-delta:0,0);}
        return 0;
    case WM_KEYDOWN:case WM_SYSKEYDOWN:case WM_KEYUP:case WM_SYSKEYUP:
        if(connected) {
            BOOL down=m==WM_KEYDOWN||m==WM_SYSKEYDOWN;
            if(down&&(modifiers()&3)==3&&w=='V') {upload_clip();return 0;}
            if(down&&(modifiers()&3)==3&&w=='C') {send_ui(CN_CLIP,"",0);return 0;}
            int k=mac_key(w,l);if(k>=0) {send_input(4,(uint32_t)k,down,0);}
            return 0;
        }
        break;
    case WM_KILLFOCUS:
        if(connected) {send_input(5,0,0,0);mouseButtons=0;ReleaseCapture();}
        break;
    case WM_CLOSE:
        InterlockedExchange(&closing,1);
        AcquireSRWLockExclusive(&wireLock);cn_interrupt(active);ReleaseSRWLockExclusive(&wireLock);
        DestroyWindow(h);return 0;
    case WM_DESTROY: PostQuitMessage(0);return 0;
    }
    return DefWindowProcW(h,m,w,l);
}
int32_t cn_run(uint32_t port,uint32_t fps,uint32_t width,uint32_t limit) {
    (void)fps;(void)width;portNumber=port;maxRecord=limit;
    if(!cn_net_init()) return 1;
    QueryPerformanceFrequency(&clockFreq);
    WNDCLASSEXW wc={0};wc.cbSize=sizeof(wc);wc.style=CS_DBLCLKS;wc.lpfnWndProc=wndproc;
    wc.hInstance=GetModuleHandleW(NULL);wc.hCursor=LoadCursorW(NULL,IDC_ARROW);
    wc.hbrBackground=(HBRUSH)(COLOR_WINDOW+1);wc.lpszClassName=L"CapillaryNetwork";
    if(!RegisterClassExW(&wc)) return 2;
    window=CreateWindowExW(0,wc.lpszClassName,L"CapillaryNetwork",WS_OVERLAPPEDWINDOW,
        CW_USEDEFAULT,CW_USEDEFAULT,1050,680,NULL,NULL,wc.hInstance,NULL);
    if(!window) return 3;
    ShowWindow(window,SW_SHOW);UpdateWindow(window);
    MSG msg;while(GetMessageW(&msg,NULL,0,0)>0) {TranslateMessage(&msg);DispatchMessageW(&msg);}
    if(worker) {WaitForSingleObject(worker,INFINITE);CloseHandle(worker);}
    MSG leftover;while(PeekMessageW(&leftover,NULL,APP_CLIP,APP_CLIP,PM_REMOVE)) GlobalFree((HGLOBAL)leftover.lParam);
    cn_net_stop();return 0;
}
