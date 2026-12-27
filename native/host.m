#import <AppKit/AppKit.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>
#import <VideoToolbox/VideoToolbox.h>
#import <ApplicationServices/ApplicationServices.h>
#import <CoreVideo/CoreVideo.h>
#include "transport.h"
#include <dispatch/dispatch.h>
#include <pthread.h>
#include <stdatomic.h>
#include <ifaddrs.h>
#include <sys/time.h>
#include <net/if.h>
#include <stdlib.h>
#include <math.h>
#include <string.h>

static NSTextField *statusLabel;
static uint8_t pairingKey[32];
static uint32_t portNumber, targetFPS, maxWidth, maxRecord;
static cn_socket listener=CN_BAD;
static atomic_bool quitting;
static pthread_mutex_t activeLock=PTHREAD_MUTEX_INITIALIZER;
static cn_socket activeSocket=CN_BAD;

static void status(NSString *text) {
    dispatch_async(dispatch_get_main_queue(), ^{ statusLabel.stringValue=text; });
}
static NSString *addresses(void) {
    struct ifaddrs *list=NULL; NSMutableArray *out=[NSMutableArray array];
    if(!getifaddrs(&list)) {
        for(struct ifaddrs *a=list;a;a=a->ifa_next) {
            if(!a->ifa_addr||a->ifa_addr->sa_family!=AF_INET||!(a->ifa_flags&IFF_UP)||(a->ifa_flags&IFF_LOOPBACK)) continue;
            char ip[INET_ADDRSTRLEN];
            if(inet_ntop(AF_INET,&((struct sockaddr_in*)a->ifa_addr)->sin_addr,ip,sizeof(ip)))
                [out addObject:[NSString stringWithUTF8String:ip]];
        }
        freeifaddrs(list);
    }
    return out.count?[out componentsJoinedByString:@"  /  "]:@"No IPv4 network detected";
}
typedef struct {
    cn_session wire;
    pthread_mutex_t tx;
    atomic_bool dead,busy;
    VTCompressionSessionRef encoder;
    uint8_t *raw,*packet;
    uint32_t limit,width,height;
    CGRect bounds;
    uint32_t buttons;
    bool keys[128];
    CGEventFlags modifiers;
} Host;

static void die(Host *h) {
    atomic_store(&h->dead,true);
    cn_interrupt(h->wire.socket);
}
static int send_record(Host *h,uint8_t type,const void *p,uint32_t n) {
    pthread_mutex_lock(&h->tx);
    int ok=!atomic_load(&h->dead)&&cn_send(&h->wire,type,p,n);
    pthread_mutex_unlock(&h->tx);
    if(!ok) die(h);
    return ok;
}
static bool put_nal(Host *h,uint32_t *off,const uint8_t *data,size_t n) {
    if(n>h->limit-*off || h->limit-*off-n<4) return false;
    memcpy(h->packet+*off,"\0\0\0\1",4);*off+=4;
    memcpy(h->packet+*off,data,n);*off+=(uint32_t)n;return true;
}
static void encoded(void *context,void *source,OSStatus result,VTEncodeInfoFlags flags,CMSampleBufferRef sample) {
    (void)source;(void)flags;Host *h=context;
    if(result||!sample||!CMSampleBufferDataIsReady(sample)||atomic_load(&h->dead)) goto done;
    uint32_t off=8; // host capture timestamp, same clock as presentation timestamp
    CMTime pts=CMSampleBufferGetPresentationTimeStamp(sample);
    cn_put64(h->packet,(uint64_t)(CMTimeGetSeconds(pts)*1000000.0));
    CMFormatDescriptionRef fmt=CMSampleBufferGetFormatDescription(sample);
    CFArrayRef attachments=CMSampleBufferGetSampleAttachmentsArray(sample,false);
    bool key=true;
    if(attachments&&CFArrayGetCount(attachments)) {
        CFDictionaryRef a=CFArrayGetValueAtIndex(attachments,0);
        key=!CFDictionaryContainsKey(a,kCMSampleAttachmentKey_NotSync);
    }
    int nalLength=4;
    if(key) {
        size_t count=0,n=0;const uint8_t *p=NULL;
        if(CMVideoFormatDescriptionGetH264ParameterSetAtIndex(fmt,0,&p,&n,&count,&nalLength)) {die(h);goto done;}
        for(size_t i=0;i<count;i++) {
            if(CMVideoFormatDescriptionGetH264ParameterSetAtIndex(fmt,i,&p,&n,NULL,NULL)||!put_nal(h,&off,p,n)) {die(h);goto done;}
        }
    }
    if(nalLength!=4) {die(h);goto done;}
    CMBlockBufferRef block=CMSampleBufferGetDataBuffer(sample);
    size_t size=CMBlockBufferGetDataLength(block);
    if(size>h->limit||CMBlockBufferCopyDataBytes(block,0,size,h->raw)) {die(h);goto done;}
    for(size_t i=0;i<size;) {
        if(size-i<4) {die(h);goto done;}
        uint32_t n=cn_get32(h->raw+i);i+=4;
        if(n>size-i||!put_nal(h,&off,h->raw+i,n)) {die(h);goto done;}
        i+=n;
    }
    if(off>8) send_record(h,CN_VIDEO,h->packet,off);
done:
    atomic_store(&h->busy,false);
}
@interface CaptureOutput : NSObject<SCStreamOutput,SCStreamDelegate>
@property(nonatomic,assign) Host *host;
@end
@implementation CaptureOutput
- (void)stream:(SCStream *)stream didOutputSampleBuffer:(CMSampleBufferRef)sample ofType:(SCStreamOutputType)type {
    (void)stream;
    Host *h=self.host;
    if(type!=SCStreamOutputTypeScreen||!CMSampleBufferIsValid(sample)||atomic_load(&h->dead)) return;
    CFArrayRef attachments=CMSampleBufferGetSampleAttachmentsArray(sample,false);
    if(attachments&&CFArrayGetCount(attachments)) {
        NSDictionary *info=(__bridge NSDictionary *)CFArrayGetValueAtIndex(attachments,0);
        NSNumber *frameStatus=info[SCStreamFrameInfoStatus];
        if(frameStatus&&frameStatus.integerValue!=SCFrameStatusComplete) return;
    }
    CVImageBufferRef image=CMSampleBufferGetImageBuffer(sample);
    if(!image||atomic_exchange(&h->busy,true)) return; // discard before encoding, never after
    OSStatus rc=VTCompressionSessionEncodeFrame(h->encoder,image,CMSampleBufferGetPresentationTimeStamp(sample),
        kCMTimeInvalid,NULL,NULL,NULL);
    if(rc) {atomic_store(&h->busy,false);die(h);}
}
- (void)stream:(SCStream *)stream didStopWithError:(NSError *)error {
    (void)stream;status([NSString stringWithFormat:@"Capture stopped: %@",error.localizedDescription]);die(self.host);
}
@end

static void event_post(CGEventRef e,CGEventFlags flags) {
    if(e) {CGEventSetFlags(e,flags);CGEventPost(kCGHIDEventTap,e);CFRelease(e);}
}
static CGPoint current_position(void) {
    CGEventRef e=CGEventCreate(NULL);CGPoint p=e?CGEventGetLocation(e):CGPointZero;
    if(e) CFRelease(e);return p;
}
static void release_input(Host *h) {
    for(int k=0;k<128;k++) if(h->keys[k]) {
        event_post(CGEventCreateKeyboardEvent(NULL,(CGKeyCode)k,false),0);h->keys[k]=false;
    }
    CGPoint p=current_position();
    for(int b=0;b<3;b++) if(h->buttons&(1u<<b)) {
        CGEventType t=b==0?kCGEventLeftMouseUp:b==1?kCGEventRightMouseUp:kCGEventOtherMouseUp;
        event_post(CGEventCreateMouseEvent(NULL,t,p,(CGMouseButton)b),0);
    }
    h->buttons=0;h->modifiers=0;
}
static void input(Host *h,const uint8_t *p,uint32_t n) {
    if(n!=CN_INPUT_SIZE || !AXIsProcessTrusted()) return;
    uint32_t kind=cn_get32(p),a=cn_get32(p+4),b=cn_get32(p+8),c=cn_get32(p+12),d=cn_get32(p+16);
    if(kind==5) {release_input(h);return;}
    CGEventFlags f=0;
    if(d&1) f|=kCGEventFlagMaskShift;
    if(d&2) f|=kCGEventFlagMaskControl;
    if(d&4) f|=kCGEventFlagMaskAlternate;
    if(d&8) f|=kCGEventFlagMaskCommand;
    h->modifiers=f;
    if(kind==1||kind==2) {
        if(a>65535||b>65535) return;
        CGPoint pos=CGPointMake(h->bounds.origin.x+h->bounds.size.width*a/65535.0,
                                h->bounds.origin.y+h->bounds.size.height*b/65535.0);
        CGEventType type=kCGEventMouseMoved; CGMouseButton button=kCGMouseButtonLeft;
        if(kind==1) {
            if(h->buttons&1) type=kCGEventLeftMouseDragged;
            else if(h->buttons&2) {type=kCGEventRightMouseDragged;button=kCGMouseButtonRight;}
            else if(h->buttons&4) {type=kCGEventOtherMouseDragged;button=kCGMouseButtonCenter;}
        } else {
            unsigned index=c&255,down=(c>>8)&1,clicks=(c>>16)&255;
            if(index>2) return;
            button=(CGMouseButton)index;
            if(down) h->buttons|=1u<<index;else h->buttons&=~(1u<<index);
            type=index==0?(down?kCGEventLeftMouseDown:kCGEventLeftMouseUp):
                 index==1?(down?kCGEventRightMouseDown:kCGEventRightMouseUp):
                          (down?kCGEventOtherMouseDown:kCGEventOtherMouseUp);
            CGEventRef e=CGEventCreateMouseEvent(NULL,type,pos,button);
            if(e) CGEventSetIntegerValueField(e,kCGMouseEventClickState,clicks?clicks:1);
            event_post(e,f);return;
        }
        event_post(CGEventCreateMouseEvent(NULL,type,pos,button),f);
    } else if(kind==3) {
        int32_t y=(int32_t)a,x=(int32_t)b;
        if(y>=-1000&&y<=1000&&x>=-1000&&x<=1000)
            event_post(CGEventCreateScrollWheelEvent(NULL,kCGScrollEventUnitPixel,2,y,x),f);
    } else if(kind==4 && a<128 && b<=1) {
        h->keys[a]=b!=0;
        event_post(CGEventCreateKeyboardEvent(NULL,(CGKeyCode)a,b!=0),f);
    }
}
static void set_clip(const uint8_t *p,uint32_t n) {
    NSString *s=[[NSString alloc] initWithBytes:p length:n encoding:NSUTF8StringEncoding];
    if(s) dispatch_async(dispatch_get_main_queue(), ^{
        NSPasteboard *pb=NSPasteboard.generalPasteboard;[pb clearContents];[pb setString:s forType:NSPasteboardTypeString];
    });
}
static int serve(cn_socket sock) {
    Host h={0};h.limit=maxRecord;pthread_mutex_init(&h.tx,NULL);
    atomic_init(&h.dead,false);atomic_init(&h.busy,false);
    if(!cn_session_open(&h.wire,sock,pairingKey,1,maxRecord)) {pthread_mutex_destroy(&h.tx);return 0;}
    h.raw=malloc(h.limit);h.packet=malloc(h.limit);
    uint8_t *incoming=malloc(h.limit+32);
    if(!h.raw||!h.packet||!incoming) {die(&h);goto cleanup;}
    {
    __block SCShareableContent *content=nil;
    dispatch_semaphore_t ready=dispatch_semaphore_create(0);
    [SCShareableContent getShareableContentExcludingDesktopWindows:NO onScreenWindowsOnly:YES completionHandler:^(SCShareableContent *c,NSError *error) {
        (void)error;content=c;dispatch_semaphore_signal(ready);
    }];
    dispatch_semaphore_wait(ready,DISPATCH_TIME_FOREVER);
    SCDisplay *display=nil;
    for(SCDisplay *d in content.displays) if(d.displayID==CGMainDisplayID()) {display=d;break;}
    if(!display) {status(@"No accessible display. Enable Screen Recording and restart.");die(&h);goto cleanup;}
    h.bounds=CGDisplayBounds(display.displayID);
    h.width=(uint32_t)MIN((size_t)maxWidth,CGDisplayPixelsWide(display.displayID))&~1u;
    h.height=((uint32_t)llround(h.width*h.bounds.size.height/h.bounds.size.width))&~1u;
    if(h.width<2||h.height<2||h.height>2160) {die(&h);goto cleanup;}
    NSDictionary *spec=@{(__bridge NSString*)kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder:@YES,
                          (__bridge NSString*)kVTVideoEncoderSpecification_EnableLowLatencyRateControl:@YES};
    OSStatus rc=VTCompressionSessionCreate(NULL,(int32_t)h.width,(int32_t)h.height,kCMVideoCodecType_H264,
        (__bridge CFDictionaryRef)spec,NULL,NULL,encoded,&h,&h.encoder);
    if(rc||!h.encoder) {status(@"Hardware H.264 encoder unavailable.");die(&h);goto cleanup;}
    VTSessionSetProperty(h.encoder,kVTCompressionPropertyKey_RealTime,kCFBooleanTrue);
    VTSessionSetProperty(h.encoder,kVTCompressionPropertyKey_AllowFrameReordering,kCFBooleanFalse);
    VTSessionSetProperty(h.encoder,kVTCompressionPropertyKey_ProfileLevel,kVTProfileLevel_H264_High_AutoLevel);
    NSNumber *fps=@(targetFPS),*bitrate=@(20000000),*interval=@(targetFPS*2);
    VTSessionSetProperty(h.encoder,kVTCompressionPropertyKey_ExpectedFrameRate,(__bridge CFNumberRef)fps);
    VTSessionSetProperty(h.encoder,kVTCompressionPropertyKey_AverageBitRate,(__bridge CFNumberRef)bitrate);
    VTSessionSetProperty(h.encoder,kVTCompressionPropertyKey_MaxKeyFrameInterval,(__bridge CFNumberRef)interval);
    rc=VTCompressionSessionPrepareToEncodeFrames(h.encoder);
    if(rc) {die(&h);goto cleanup;}
    uint8_t config[12];cn_put32(config,h.width);cn_put32(config+4,h.height);cn_put32(config+8,targetFPS);
    if(!send_record(&h,CN_CONFIG,config,sizeof(config))) goto cleanup;
    SCStreamConfiguration *cfg=[SCStreamConfiguration new];
    cfg.width=h.width;cfg.height=h.height;cfg.pixelFormat=kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
    cfg.minimumFrameInterval=CMTimeMake(1,(int32_t)targetFPS);cfg.queueDepth=3;cfg.showsCursor=NO;
    SCContentFilter *filter=[[SCContentFilter alloc] initWithDisplay:display excludingWindows:@[]];
    CaptureOutput *output=[CaptureOutput new];output.host=&h;
    SCStream *stream=[[SCStream alloc] initWithFilter:filter configuration:cfg delegate:output];
    dispatch_queue_t frames=dispatch_queue_create("capillary.capture",DISPATCH_QUEUE_SERIAL);
    NSError *error=nil;
    if(![stream addStreamOutput:output type:SCStreamOutputTypeScreen sampleHandlerQueue:frames error:&error]) {status(error.localizedDescription);die(&h);goto cleanup;}
    __block NSError *startError=nil;
    [stream startCaptureWithCompletionHandler:^(NSError *e) {startError=e;dispatch_semaphore_signal(ready);}];
    dispatch_semaphore_wait(ready,DISPATCH_TIME_FOREVER);
    if(startError) {status(startError.localizedDescription);die(&h);}
    else {
        status([NSString stringWithFormat:@"Connected — %u × %u at up to %u FPS",h.width,h.height,targetFPS]);
        uint8_t type;uint32_t n;
        while(!atomic_load(&quitting)&&!atomic_load(&h.dead)&&cn_recv(&h.wire,&type,incoming,h.limit+32,&n)) {
            @autoreleasepool {
                if(type==CN_INPUT) input(&h,incoming,n);
                else if(type==CN_CLIP&&n>0&&n<=65536) set_clip(incoming,n);
                else if(type==CN_CLIP&&n==0) {
                    __block NSData *data=nil;
                    dispatch_sync(dispatch_get_main_queue(), ^{
                        NSString *s=[NSPasteboard.generalPasteboard stringForType:NSPasteboardTypeString];
                        data=[s dataUsingEncoding:NSUTF8StringEncoding];
                    });
                    if(data.length&&data.length<=65536) send_record(&h,CN_CLIP,data.bytes,(uint32_t)data.length);
                } else if(type==CN_PING&&n==8) send_record(&h,CN_PONG,incoming,n);
                else {die(&h);break;}
            }
        }
        die(&h);
        [stream stopCaptureWithCompletionHandler:^(NSError *e) {(void)e;dispatch_semaphore_signal(ready);}];
        dispatch_semaphore_wait(ready,DISPATCH_TIME_FOREVER);
    }
    [stream removeStreamOutput:output type:SCStreamOutputTypeScreen error:nil];
    dispatch_sync(frames, ^{});
    }
cleanup:
    if(h.encoder) {VTCompressionSessionCompleteFrames(h.encoder,kCMTimeInvalid);VTCompressionSessionInvalidate(h.encoder);CFRelease(h.encoder);}
    release_input(&h);free(incoming);free(h.raw);free(h.packet);cn_session_free(&h.wire);pthread_mutex_destroy(&h.tx);
    return 1;
}

// Discovery never grants access; the user must enter the randomly generated 256-bit key.
static void discovery(void) {
    cn_socket sock=socket(AF_INET,SOCK_DGRAM,IPPROTO_UDP);
    if(sock==CN_BAD) return;
    struct sockaddr_in a={0};a.sin_family=AF_INET;a.sin_port=htons((uint16_t)(portNumber+1));
    a.sin_addr.s_addr=INADDR_ANY;
    struct timeval tv={1,0};setsockopt(sock,SOL_SOCKET,SO_RCVTIMEO,&tv,sizeof(tv));
    if(bind(sock,(struct sockaddr*)&a,sizeof(a))) {cn_close(sock);return;}
    while(!atomic_load(&quitting)) {
        char msg[16];struct sockaddr_in peer;socklen_t len=sizeof(peer);
        ssize_t n=recvfrom(sock,msg,sizeof(msg),0,(struct sockaddr*)&peer,&len);
        if(n==8&&!memcmp(msg,"CN_FIND1",8)) sendto(sock,"CN_HOST1",8,0,(struct sockaddr*)&peer,len);
    }
    cn_close(sock);
}
@interface HostApp : NSObject<NSApplicationDelegate>
@property(nonatomic,strong) NSWindow *window;
@end
@implementation HostApp
- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication *)app {(void)app;return YES;}
- (void)applicationWillTerminate:(NSNotification *)n {
    (void)n;atomic_store(&quitting,true);
    pthread_mutex_lock(&activeLock);cn_interrupt(activeSocket);pthread_mutex_unlock(&activeLock);
    cn_close(listener);
}
- (void)applicationDidFinishLaunching:(NSNotification *)n {
    (void)n;
    self.window=[[NSWindow alloc] initWithContentRect:NSMakeRect(0,0,620,290)
        styleMask:NSWindowStyleMaskTitled|NSWindowStyleMaskClosable backing:NSBackingStoreBuffered defer:NO];
    self.window.title=@"CapillaryNetwork — Mac host";
    NSView *v=self.window.contentView;
    NSTextField *title=[NSTextField labelWithString:@"Connect from Windows"];
    title.font=[NSFont boldSystemFontOfSize:22];title.frame=NSMakeRect(24,240,570,32);[v addSubview:title];
    NSTextField *ip=[NSTextField labelWithString:[NSString stringWithFormat:@"Mac address: %@",addresses()]];
    ip.selectable=YES;ip.frame=NSMakeRect(24,205,570,25);[v addSubview:ip];
    NSTextField *label=[NSTextField labelWithString:@"Private pairing key (copy to the Windows client):"];
    label.frame=NSMakeRect(24,167,570,24);[v addSubview:label];
    char key[65];cn_hex(pairingKey,key);
    NSTextField *field=[NSTextField labelWithString:[NSString stringWithUTF8String:key]];
    field.selectable=YES;field.font=[NSFont monospacedSystemFontOfSize:12 weight:NSFontWeightRegular];
    field.frame=NSMakeRect(24,135,570,26);[v addSubview:field];cn_zero(key,sizeof(key));
    statusLabel=[NSTextField wrappingLabelWithString:@"Waiting for an authenticated Windows client."];
    statusLabel.frame=NSMakeRect(24,61,570,55);[v addSubview:statusLabel];
    NSButton *permissions=[NSButton buttonWithTitle:@"Grant permissions" target:self action:@selector(permissions:)];
    permissions.frame=NSMakeRect(21,19,165,32);[v addSubview:permissions];
    [self.window center];[self.window makeKeyAndOrderFront:nil];[NSApp activateIgnoringOtherApps:YES];
    if(!CGPreflightScreenCaptureAccess()||!AXIsProcessTrusted()) [self permissions:nil];
}
- (void)permissions:(id)sender {
    (void)sender;
    if(!CGPreflightScreenCaptureAccess()) CGRequestScreenCaptureAccess();
    NSDictionary *opts=@{(__bridge NSString*)kAXTrustedCheckOptionPrompt:@YES};
    AXIsProcessTrustedWithOptions((__bridge CFDictionaryRef)opts);
    if(!CGPreflightScreenCaptureAccess()) status(@"Grant Screen Recording in System Settings, then restart this app.");
}
@end

int32_t cn_run(uint32_t port,uint32_t fps,uint32_t width,uint32_t limit) {
    @autoreleasepool {
        portNumber=port;targetFPS=fps;maxWidth=width;maxRecord=limit;atomic_init(&quitting,false);
        if(!cn_random(pairingKey,sizeof(pairingKey))) return 1;
        listener=cn_listen((uint16_t)port);if(listener==CN_BAD) return 2;
        NSApplication *app=NSApplication.sharedApplication;
        [app setActivationPolicy:NSApplicationActivationPolicyRegular];
        HostApp *delegate=[HostApp new];app.delegate=delegate;
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY,0), ^{discovery();});
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED,0), ^{
            while(!atomic_load(&quitting)) {
                @autoreleasepool {
                    cn_socket s=accept(listener,NULL,NULL);if(s==CN_BAD) break;
                    pthread_mutex_lock(&activeLock);activeSocket=s;pthread_mutex_unlock(&activeLock);
                    int authenticated=serve(s);
                    pthread_mutex_lock(&activeLock);activeSocket=CN_BAD;cn_close(s);pthread_mutex_unlock(&activeLock);
                    if(authenticated) status(@"Disconnected. Waiting for a client.");
                }
            }
        });
        [app run];
    }
    return 0;
}
