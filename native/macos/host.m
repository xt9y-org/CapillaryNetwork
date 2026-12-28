#import <AppKit/AppKit.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>
#import <VideoToolbox/VideoToolbox.h>
#import <ApplicationServices/ApplicationServices.h>
#import <CoreVideo/CoreVideo.h>
#import <Carbon/Carbon.h>
#include "../shared/transport.h"
#include "../shared/device.h"
#import <Security/Security.h>
#import <AudioToolbox/AudioToolbox.h>
#include "audio.h"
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
static uint8_t pairingKey[32], deviceID[32];
// Persistent pairing identity in the macOS Keychain.
static NSDictionary *key_query(void) {
    return @{(__bridge id)kSecClass:(__bridge id)kSecClassGenericPassword,
        (__bridge id)kSecAttrService:@"org.xt9y.capillarynetwork.pairing",
        (__bridge id)kSecAttrAccount:@"host-key",
        (__bridge id)kSecAttrSynchronizable:@NO};
}

static bool load_key(void) {
    NSMutableDictionary *q = [key_query() mutableCopy];
    q[(__bridge id)kSecReturnData] = @YES;
    CFTypeRef found = NULL;
    OSStatus rc = SecItemCopyMatching((__bridge CFDictionaryRef)q, &found);
    if (rc == errSecSuccess) {
        NSData *data = CFBridgingRelease(found);
        if (data.length != 32) return false;
        memcpy(pairingKey, data.bytes, 32);
    } else if (rc == errSecItemNotFound) {
        if (!cn_random(pairingKey, 32)) return false;
        NSMutableDictionary *add = [key_query() mutableCopy];
        add[(__bridge id)kSecValueData] = [NSData dataWithBytes:pairingKey length:32];
        if (SecItemAdd((__bridge CFDictionaryRef)add, NULL) != errSecSuccess) {
            cn_zero(pairingKey, 32);
            return false;
        }
    } else return false;
    return cn_device_id(pairingKey, deviceID) != 0;
}

static uint32_t portNumber, targetFPS, maxWidth, maxRecord;
static cn_socket listener = CN_BAD;
static atomic_bool quitting;
static pthread_mutex_t activeLock = PTHREAD_MUTEX_INITIALIZER;
static cn_socket activeSocket = CN_BAD;

static void status(NSString *text) {
    dispatch_async(dispatch_get_main_queue(), ^{
        statusLabel.stringValue = text;
    });
}

static NSString *addresses(void) {
    struct ifaddrs *list = NULL;
    NSMutableArray *out = [NSMutableArray array];
    if (!getifaddrs(&list)) {
        for (struct ifaddrs *a = list; a; a = a->ifa_next) {
            if (!a->ifa_addr || a->ifa_addr->sa_family != AF_INET || !(a->ifa_flags & IFF_UP) || (a->ifa_flags & IFF_LOOPBACK)) continue;
            char ip[INET_ADDRSTRLEN];
            if (inet_ntop(AF_INET, &((struct sockaddr_in*)a->ifa_addr)->sin_addr, ip, sizeof(ip)))
                [out addObject:[NSString stringWithUTF8String:ip]];
        }
        freeifaddrs(list);
    }
    return out.count ? [out componentsJoinedByString:@"  /  "] : @"No IPv4 network detected";
}
// State owned by one authenticated client session.
typedef struct {
    cn_session wire;
    pthread_mutex_t tx;
    atomic_bool dead, busy, audioReady, audioMuteAttempted, permissionWarned;
    VTCompressionSessionRef encoder;
    uint8_t *raw, *packet;
    uint32_t limit, width, height;
    CGRect bounds;
    uint32_t buttons;
    bool keys[128];
    CGEventFlags modifiers;
} Host;

static void die(Host *h) {
    atomic_store(&h->dead, true);
    cn_interrupt(h->wire.socket);
}

static int send_record(Host *h, uint8_t type, const void *p, uint32_t n) {
    pthread_mutex_lock(&h->tx);
    int ok = !atomic_load(&h->dead) && cn_send(&h->wire, type, p, n);
    pthread_mutex_unlock(&h->tx);
    if (!ok) die(h);
    return ok;
}

// H.264 encoding and Annex-B packet assembly.
static bool put_nal(Host *h, uint32_t *off, const uint8_t *data, size_t n) {
    if (n > h->limit - *off || h->limit - *off - n < 4) return false;
    memcpy(h->packet + *off, "\0\0\0\1", 4);
    *off += 4;
    memcpy(h->packet + *off, data, n);
    *off += (uint32_t)n;
    return true;
}

static void encoded(void *context, void *source, OSStatus result, VTEncodeInfoFlags flags, CMSampleBufferRef sample) {
    (void)source;
    (void)flags;
    Host *h = context;
    if (result || !sample || !CMSampleBufferDataIsReady(sample) || atomic_load(&h->dead)) goto done;
    uint32_t off = 8; // host capture timestamp, same clock as presentation timestamp
    CMTime pts = CMSampleBufferGetPresentationTimeStamp(sample);
    cn_put64(h->packet, (uint64_t)(CMTimeGetSeconds(pts)*1000000.0));
    CMFormatDescriptionRef fmt = CMSampleBufferGetFormatDescription(sample);
    CFArrayRef attachments = CMSampleBufferGetSampleAttachmentsArray(sample, false);
    bool key = true;
    if (attachments && CFArrayGetCount(attachments)) {
        CFDictionaryRef a = CFArrayGetValueAtIndex(attachments, 0);
        key = !CFDictionaryContainsKey(a, kCMSampleAttachmentKey_NotSync);
    }
    int nalLength = 4;
    if (key) {
        size_t count = 0, n = 0;
        const uint8_t *p = NULL;
        if (CMVideoFormatDescriptionGetH264ParameterSetAtIndex(fmt, 0, &p, &n, &count, &nalLength)) {
            die(h);
            goto done;
        }
        for (size_t i = 0; i < count; i++) {
            if (CMVideoFormatDescriptionGetH264ParameterSetAtIndex(fmt, i, &p, &n, NULL, NULL) || !put_nal(h, &off, p, n)) {
                die(h);
                goto done;
            }
        }
    }
    if (nalLength != 4) {
        die(h);
        goto done;
    }
    CMBlockBufferRef block = CMSampleBufferGetDataBuffer(sample);
    size_t size = CMBlockBufferGetDataLength(block);
    if (size > h->limit || CMBlockBufferCopyDataBytes(block, 0, size, h->raw)) {
        die(h);
        goto done;
    }
    for (size_t i = 0; i < size;) {
        if (size - i < 4) {
            die(h);
            goto done;
        }
        uint32_t n = cn_get32(h->raw + i);
        i += 4;
        if (n > size - i || !put_nal(h, &off, h->raw + i, n)) {
            die(h);
            goto done;
        }
        i += n;
    }
    if (off > 8) send_record(h, CN_VIDEO, h->packet, off);
done:
    atomic_store(&h->busy, false);
}

// Capture and forward stereo PCM audio.
static void audio_sample(Host *h, CMSampleBufferRef sample) {
    if (!atomic_load(&h->audioReady) || atomic_load(&h->dead) || !CMSampleBufferDataIsReady(sample)) return;
    const AudioStreamBasicDescription *fmt = CMAudioFormatDescriptionGetStreamBasicDescription(CMSampleBufferGetFormatDescription(sample));
    if (!fmt || fmt->mFormatID != kAudioFormatLinearPCM || fmt->mSampleRate != CN_AUDIO_RATE ||
       fmt->mChannelsPerFrame != 2 || fmt->mBitsPerChannel != 32 || !(fmt->mFormatFlags & kAudioFormatFlagIsFloat)) return;
    struct {
        AudioBufferList list;
        AudioBuffer extra;
    }
    storage = {0};
    CMBlockBufferRef block = NULL;
    if (CMSampleBufferGetAudioBufferListWithRetainedBlockBuffer(sample, NULL, &storage.list, sizeof(storage), NULL, NULL, 0, &block) != noErr) return;
    AudioBufferList *list = &storage.list;
    size_t frames = (size_t)CMSampleBufferGetNumSamples(sample);
    bool planar = (fmt->mFormatFlags & kAudioFormatFlagIsNonInterleaved) != 0;
    if (frames && frames <= CN_AUDIO_MAX / 4 && list->mNumberBuffers == (planar ? 2 : 1) && list->mBuffers[0].mData &&
       list->mBuffers[0].mDataByteSize >= frames*(planar ? 4 : 8) &&
       (!planar || (list->mBuffers[1].mData && list->mBuffers[1].mDataByteSize >= frames*4))) {
        int16_t pcm[CN_AUDIO_MAX / 2];
        const float *left = list->mBuffers[0].mData, *right = planar ? list->mBuffers[1].mData : left;
        for (size_t i = 0; i < frames; i++) {
            float l = left[planar ? i : i*2], r = right[planar ? i : i*2 + 1];
            pcm[i * 2] = (int16_t)(isfinite(l) ? fmaxf(-1, fminf(1, l))*32767 : 0);
            pcm[i * 2 + 1] = (int16_t)(isfinite(r) ? fmaxf(-1, fminf(1, r))*32767 : 0);
        }
        // Never allow audio to queue behind a slow video transmission.
        if (!pthread_mutex_trylock(&h->tx)) {
            int ok = !atomic_load(&h->dead) && cn_send(&h->wire, CN_AUDIO, pcm, (uint32_t)frames*4);
            pthread_mutex_unlock(&h->tx);
            if (!ok) die(h);
            else if (atomic_load(&h->audioReady) && !atomic_load(&quitting) && !atomic_load(&h->dead) &&
                    !atomic_exchange(&h->audioMuteAttempted, true)) {
                if (!mute_output()) {
                    const char *notice = "Mac output cannot be muted automatically. Audio still streams to Windows.";
                    send_record(h, CN_NOTICE, notice, (uint32_t)strlen(notice));
                }
            }
        }
    }
    if (block) CFRelease(block);
}

// ScreenCaptureKit callbacks.
@interface CaptureOutput : NSObject<SCStreamOutput, SCStreamDelegate>
@property(nonatomic, assign) Host *host;
@end

@implementation CaptureOutput
- (void)stream:(SCStream *)stream didOutputSampleBuffer:(CMSampleBufferRef)sample ofType:(SCStreamOutputType)type {
    (void)stream;
    Host *h = self.host;
    if (!CMSampleBufferIsValid(sample) || atomic_load(&h->dead)) return;
    if (type == SCStreamOutputTypeAudio) {
        audio_sample(h, sample);
        return;
    }
    if (type != SCStreamOutputTypeScreen) return;
    CFArrayRef attachments = CMSampleBufferGetSampleAttachmentsArray(sample, false);
    if (attachments && CFArrayGetCount(attachments)) {
        NSDictionary *info = (__bridge NSDictionary *)CFArrayGetValueAtIndex(attachments, 0);
        NSNumber *frameStatus = info[SCStreamFrameInfoStatus];
        if (frameStatus && frameStatus.integerValue != SCFrameStatusComplete) return;
    }
    CVImageBufferRef image = CMSampleBufferGetImageBuffer(sample);
    if (!image || atomic_exchange(&h->busy, true)) return; // discard before encoding, never after
    OSStatus rc = VTCompressionSessionEncodeFrame(h->encoder, image, CMSampleBufferGetPresentationTimeStamp(sample),
        kCMTimeInvalid, NULL, NULL, NULL);
    if (rc) {
        atomic_store(&h->busy, false);
        die(h);
    }
}

- (void)stream:(SCStream *)stream didStopWithError:(NSError *)error {
    (void)stream;
    status([NSString stringWithFormat:@"Capture stopped: %@", error.localizedDescription]);
    die(self.host);
}
@end

// Match Windows KLIDs to system-provided Apple keyboard layouts.
// These references are owned by the main thread and restored at session end.
static TISInputSourceRef previousLayout, selectedLayout;
static bool enabledLayout;

static const char *apple_layout(uint32_t id) {
    switch (id) {
    case 0x00000409: return "com.apple.keylayout.US";
    case 0x00010409: return "com.apple.keylayout.Dvorak";
    case 0x00020409: return "com.apple.keylayout.USInternational-PC";
    case 0x00000407: return "com.apple.keylayout.German";
    case 0x00000807: return "com.apple.keylayout.SwissGerman";
    case 0x00000809: return "com.apple.keylayout.British";
    case 0x0000040c: return "com.apple.keylayout.French";
    case 0x0000100c: return "com.apple.keylayout.SwissFrench";
    case 0x0000080c: return "com.apple.keylayout.Belgian";
    case 0x0000040a:
    case 0x0001040a: return "com.apple.keylayout.Spanish-ISO";
    case 0x00000410: return "com.apple.keylayout.Italian";
    case 0x00000416: return "com.apple.keylayout.Brazilian";
    case 0x00000816: return "com.apple.keylayout.Portuguese";
    case 0x00000406: return "com.apple.keylayout.Danish";
    case 0x0000040b: return "com.apple.keylayout.Finnish";
    case 0x00000414: return "com.apple.keylayout.Norwegian";
    case 0x0000041d: return "com.apple.keylayout.Swedish";
    case 0x00000419: return "com.apple.keylayout.Russian";
    case 0x00000408: return "com.apple.keylayout.Greek";
    case 0x00000415: return "com.apple.keylayout.Polish";
    case 0x00000405: return "com.apple.keylayout.Czech";
    case 0x0000040e: return "com.apple.keylayout.Hungarian";
    case 0x00000413: return "com.apple.keylayout.Dutch";
    case 0x0000041f: return "com.apple.keylayout.TurkishQ";
    default: return NULL;
    }
}

static CFStringRef layout_language(uint32_t id) {
    // Primary LANGID, used when there is no exact built-in layout ID.
    switch (id & 0x3ffu) {
    case 0x01: return CFSTR("ar");
    case 0x04: return CFSTR("zh");
    case 0x05: return CFSTR("cs");
    case 0x06: return CFSTR("da");
    case 0x07: return CFSTR("de");
    case 0x08: return CFSTR("el");
    case 0x09: return CFSTR("en");
    case 0x0a: return CFSTR("es");
    case 0x0b: return CFSTR("fi");
    case 0x0c: return CFSTR("fr");
    case 0x0d: return CFSTR("he");
    case 0x0e: return CFSTR("hu");
    case 0x10: return CFSTR("it");
    case 0x11: return CFSTR("ja");
    case 0x12: return CFSTR("ko");
    case 0x13: return CFSTR("nl");
    case 0x14: return CFSTR("no");
    case 0x15: return CFSTR("pl");
    case 0x16: return CFSTR("pt");
    case 0x19: return CFSTR("ru");
    case 0x1d: return CFSTR("sv");
    case 0x1f: return CFSTR("tr");
    case 0x22: return CFSTR("uk");
    default: return NULL;
    }
}

static void restore_keyboard_layout(void) {
    if (!selectedLayout) return;
    TISInputSourceRef current = TISCopyCurrentKeyboardInputSource();
    if (previousLayout && current && CFEqual(current, selectedLayout))
        TISSelectInputSource(previousLayout);
    if (current) CFRelease(current);
    if (enabledLayout) {
        current = TISCopyCurrentKeyboardInputSource();
        if (current && !CFEqual(current, selectedLayout)) TISDisableInputSource(selectedLayout);
        if (current) CFRelease(current);
    }
    if (previousLayout) CFRelease(previousLayout);
    CFRelease(selectedLayout);
    previousLayout = selectedLayout = NULL;
    enabledLayout = false;
}

static void select_keyboard_layout(uint32_t id) {
    restore_keyboard_layout();
    const char *identifier = apple_layout(id);
    TISInputSourceRef source = NULL;
    if (identifier) {
        NSDictionary *query = @{(__bridge NSString*)kTISPropertyInputSourceID:
                                  [NSString stringWithUTF8String:identifier]};
        CFArrayRef sources = TISCreateInputSourceList((__bridge CFDictionaryRef)query, true);
        if (sources) {
            if (CFArrayGetCount(sources)) {
                source = (TISInputSourceRef)CFArrayGetValueAtIndex(sources, 0);
                CFRetain(source);
            }
            CFRelease(sources);
        }
    }
    CFStringRef language = layout_language(id);
    if (!source && language) source = TISCopyInputSourceForLanguage(language);
    if (!source) return;

    previousLayout = TISCopyCurrentKeyboardInputSource();
    if (!previousLayout || CFEqual(previousLayout, source)) {
        if (previousLayout) CFRelease(previousLayout);
        previousLayout = NULL;
        CFRelease(source);
        return;
    }
    selectedLayout = source;
    CFBooleanRef enabled = TISGetInputSourceProperty(source, kTISPropertyInputSourceIsEnabled);
    if (enabled != kCFBooleanTrue && TISEnableInputSource(source) == noErr)
        enabledLayout = true;
    if (TISSelectInputSource(source) != noErr) restore_keyboard_layout();
}

// Remote keyboard and mouse events.
static void event_post(CGEventRef e, CGEventFlags flags) {
    if (e) {
        CGEventSetFlags(e, flags);
        CGEventPost(kCGHIDEventTap, e);
        CFRelease(e);
    }
}

static bool modifier_key(uint32_t key) {
    return key >= 54 && key <= 62;
}

static void post_key(uint32_t key, bool down, bool repeat, CGEventFlags flags) {
    CGEventRef event = CGEventCreateKeyboardEvent(NULL, (CGKeyCode)key, down);
    if (!event) return;
    if (modifier_key(key)) CGEventSetType(event, kCGEventFlagsChanged);
    else CGEventSetIntegerValueField(event, kCGKeyboardEventAutorepeat, repeat);
    event_post(event, flags);
}

static CGPoint current_position(void) {
    CGEventRef e = CGEventCreate(NULL);
    CGPoint p = e ? CGEventGetLocation(e) : CGPointZero;
    if (e) CFRelease(e);
    return p;
}

static void release_input(Host *h) {
    for (int k = 0; k < 128; k++) if (h->keys[k]) {
        post_key((uint32_t)k, false, false, 0);
        h->keys[k] = false;
    }
    CGPoint p = current_position();
    for (int b = 0; b < 5; b++) if (h->buttons & (1u << b)) {
        CGEventType t = b == 0 ? kCGEventLeftMouseUp : b == 1 ? kCGEventRightMouseUp : kCGEventOtherMouseUp;
        event_post(CGEventCreateMouseEvent(NULL, t, p, (CGMouseButton)b), 0);
    }
    h->buttons = 0;
    h->modifiers = 0;
}

static void input(Host *h, const uint8_t *p, uint32_t n) {
    if (n != CN_INPUT_SIZE) return;
    if (!AXIsProcessTrusted() || !CGPreflightPostEventAccess()) {
        if (!atomic_exchange(&h->permissionWarned, true)) {
            const char *notice = "Grant CapillaryNetwork Accessibility permission on your Mac to enable mouse and keyboard.";
            send_record(h, CN_NOTICE, notice, (uint32_t)strlen(notice));
            status(@"Mouse and keyboard need Accessibility permission. Use Grant permissions.");
            dispatch_async(dispatch_get_main_queue(), ^{
                CGRequestPostEventAccess();
            });
        }
        return;
    }
    atomic_store(&h->permissionWarned, false);
    uint32_t kind = cn_get32(p), a = cn_get32(p + 4), b = cn_get32(p + 8), c = cn_get32(p + 12), d = cn_get32(p + 16);
    if (kind == 5) {
        release_input(h);
        return;
    }
    if (kind == CN_INPUT_LAYOUT) {
        dispatch_sync(dispatch_get_main_queue(), ^{
            if (!atomic_load(&quitting)) select_keyboard_layout(a);
        });
        return;
    }
    CGEventFlags f = 0;
    if (d & 16) f |= kCGEventFlagMaskAlphaShift;
    if (d & 1) f |= kCGEventFlagMaskShift;
    if (d & 2) f |= kCGEventFlagMaskControl;
    if (d & 4) f |= kCGEventFlagMaskAlternate;
    if (d & 8) f |= kCGEventFlagMaskCommand;
    h->modifiers = f;
    if (kind == 1 || kind == 2) {
        if (a > 65535 || b > 65535) return;
        CGPoint pos = CGPointMake(h->bounds.origin.x + (h->bounds.size.width - 1)*a / 65535.0,
                                h->bounds.origin.y + (h->bounds.size.height - 1)*b / 65535.0);
        CGPoint previous = current_position();
        CGWarpMouseCursorPosition(pos);
        CGEventSourceRef source = CGEventSourceCreate(kCGEventSourceStateHIDSystemState);
        CGEventType type = kCGEventMouseMoved;
        CGMouseButton button = kCGMouseButtonLeft;
        if (kind == 1) {
            if (h->buttons & 1) type = kCGEventLeftMouseDragged;
            else if (h->buttons & 2) {
                type = kCGEventRightMouseDragged;
                button = kCGMouseButtonRight;
            } else if (h->buttons & 28) {
                type = kCGEventOtherMouseDragged;
                button = (h->buttons & 4) ? 2 : (h->buttons & 8) ? 3 : 4;
            }
        } else {
            unsigned index = c & 255, down = (c >> 8)&1, clicks = (c >> 16)&255;
            if (index > 4) {
                if (source) CFRelease(source);
                return;
            }
            button = (CGMouseButton)index;
            if (down) h->buttons |= 1u << index;
            else h->buttons &= ~(1u << index);
            type = index == 0 ? (down ? kCGEventLeftMouseDown : kCGEventLeftMouseUp) :
                 index == 1 ? (down ? kCGEventRightMouseDown : kCGEventRightMouseUp) :
                          (down ? kCGEventOtherMouseDown : kCGEventOtherMouseUp);
            CGEventRef e = CGEventCreateMouseEvent(source, type, pos, button);
            if (e) CGEventSetIntegerValueField(e, kCGMouseEventClickState, clicks ? clicks : 1);
            event_post(e, f);
            if (source) CFRelease(source);
            return;
        }
        CGEventRef move = CGEventCreateMouseEvent(source, type, pos, button);
        if (move) {
            CGEventSetIntegerValueField(move, kCGMouseEventDeltaX, (int64_t)(pos.x - previous.x));
            CGEventSetIntegerValueField(move, kCGMouseEventDeltaY, (int64_t)(pos.y - previous.y));
        }
        event_post(move, f);
        if (source) CFRelease(source);
    } else if (kind == 3) {
        int32_t y = (int32_t)a, x = (int32_t)b;
        if (y >= -1000 && y <= 1000 && x >= -1000 && x <= 1000)
            event_post(CGEventCreateScrollWheelEvent(NULL, kCGScrollEventUnitPixel, 2, y, x), f);
    } else if (kind == 4 && a < 128 && b <= 1) {
        bool repeat = b && h->keys[a];
        h->keys[a] = b != 0;
        // The formerly reserved field carries optional UTF-16 on key-down.
        // Older hosts ignore it and still receive the physical key event.
        if (b && c >= 32 && !modifier_key(a)) {
            UniChar characters[2] = {(UniChar)c, (UniChar)(c >> 16)};
            CGEventRef event = CGEventCreateKeyboardEvent(NULL, (CGKeyCode)a, true);
            if (event) {
                CGEventKeyboardSetUnicodeString(event, characters[1] ? 2 : 1, characters);
                CGEventSetIntegerValueField(event, kCGKeyboardEventAutorepeat, repeat);
                CGEventFlags textFlags = f & ~(kCGEventFlagMaskControl | kCGEventFlagMaskAlternate);
                event_post(event, textFlags);
            }
        } else {
            post_key(a, b != 0, repeat || c == 1, f);
        }
    }
}

static void set_clip(const uint8_t *p, uint32_t n) {
    NSString *s = [[NSString alloc] initWithBytes:p length:n encoding:NSUTF8StringEncoding];
    if (s) dispatch_async(dispatch_get_main_queue(), ^{
        NSPasteboard *pb = NSPasteboard.generalPasteboard;
        [pb clearContents];
        [pb setString:s forType:NSPasteboardTypeString];
    });
}

// Authenticated capture session and teardown.
static int serve(cn_socket sock) {
    Host h = {0};
    h.limit = maxRecord;
    pthread_mutex_init(&h.tx, NULL);
    atomic_init(&h.dead, false);
    atomic_init(&h.busy, false);
    atomic_init(&h.audioReady, false);
    atomic_init(&h.audioMuteAttempted, false);
    atomic_init(&h.permissionWarned, false);
    if (!cn_session_open(&h.wire, sock, pairingKey, 1, maxRecord)) {
        pthread_mutex_destroy(&h.tx);
        return 0;
    }
    h.raw = malloc(h.limit);
    h.packet = malloc(h.limit);
    uint8_t *incoming = malloc(h.limit + 32);
    if (!h.raw || !h.packet || !incoming) {
        die(&h);
        goto cleanup;
    }
    {
        __block SCShareableContent *content = nil;
        dispatch_semaphore_t ready = dispatch_semaphore_create(0);
        [SCShareableContent getShareableContentExcludingDesktopWindows:NO onScreenWindowsOnly:YES completionHandler:^(SCShareableContent *c, NSError *error) {
            (void)error;
            content = c;
            dispatch_semaphore_signal(ready);
        }];
        dispatch_semaphore_wait(ready, DISPATCH_TIME_FOREVER);
        SCDisplay *display = nil;
        for (SCDisplay *d in content.displays) if (d.displayID == CGMainDisplayID()) {
            display = d;
            break;
        }
        if (!display) {
            status(@"No accessible display. Enable Screen Recording and restart.");
            die(&h);
            goto cleanup;
        }
        h.bounds = CGDisplayBounds(display.displayID);
        h.width = (uint32_t)MIN((size_t)maxWidth, CGDisplayPixelsWide(display.displayID))&~1u;
        h.height = ((uint32_t)llround(h.width * h.bounds.size.height / h.bounds.size.width))&~1u;
        if (h.width < 2 || h.height < 2 || h.height > 2160) {
            die(&h);
            goto cleanup;
        }
        NSDictionary *spec = @{(__bridge NSString*)kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder:@YES,
                              (__bridge NSString*)kVTVideoEncoderSpecification_EnableLowLatencyRateControl:@YES};
        OSStatus rc = VTCompressionSessionCreate(NULL, (int32_t)h.width, (int32_t)h.height, kCMVideoCodecType_H264,
            (__bridge CFDictionaryRef)spec, NULL, NULL, encoded, &h, &h.encoder);
        if (rc || !h.encoder) {
            status(@"Hardware H.264 encoder unavailable.");
            die(&h);
            goto cleanup;
        }
        VTSessionSetProperty(h.encoder, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue);
        VTSessionSetProperty(h.encoder, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse);
        VTSessionSetProperty(h.encoder, kVTCompressionPropertyKey_ProfileLevel, kVTProfileLevel_H264_High_AutoLevel);
        NSNumber *fps = @(targetFPS), *bitrate = @(20000000), *interval = @(targetFPS * 2);
        VTSessionSetProperty(h.encoder, kVTCompressionPropertyKey_ExpectedFrameRate, (__bridge CFNumberRef)fps);
        VTSessionSetProperty(h.encoder, kVTCompressionPropertyKey_AverageBitRate, (__bridge CFNumberRef)bitrate);
        VTSessionSetProperty(h.encoder, kVTCompressionPropertyKey_MaxKeyFrameInterval, (__bridge CFNumberRef)interval);
        rc = VTCompressionSessionPrepareToEncodeFrames(h.encoder);
        if (rc) {
            die(&h);
            goto cleanup;
        }
        uint8_t config[12];
        cn_put32(config, h.width);
        cn_put32(config + 4, h.height);
        cn_put32(config + 8, targetFPS);
        if (!send_record(&h, CN_CONFIG, config, sizeof(config))) goto cleanup;
        NSData *name = [NSHost.currentHost.localizedName dataUsingEncoding:NSUTF8StringEncoding];
        uint8_t info[288];
        memcpy(info, deviceID, 32);
        size_t nameLen = MIN(name.length, 255);
        if (nameLen) memcpy(info + 32, name.bytes, nameLen);
        if (!send_record(&h, CN_HOSTINFO, info, (uint32_t)(32 + nameLen))) goto cleanup;
        SCStreamConfiguration *cfg = [SCStreamConfiguration new];
        cfg.width = h.width;
        cfg.height = h.height;
        cfg.pixelFormat = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
        cfg.capturesAudio = YES;
        cfg.sampleRate = CN_AUDIO_RATE;
        cfg.channelCount = CN_AUDIO_CHANNELS;
        cfg.excludesCurrentProcessAudio = YES;
        cfg.minimumFrameInterval = CMTimeMake(1, (int32_t)targetFPS);
        cfg.queueDepth = 3;
        cfg.showsCursor = NO;
        SCContentFilter *filter = [[SCContentFilter alloc] initWithDisplay:display excludingWindows:@[]];
        CaptureOutput *output = [CaptureOutput new];
        output.host = &h;
        SCStream *stream = [[SCStream alloc] initWithFilter:filter configuration:cfg delegate:output];
        dispatch_queue_t frames = dispatch_queue_create("capillary.capture", DISPATCH_QUEUE_SERIAL);
        NSError *error = nil;
        if (![stream addStreamOutput:output type:SCStreamOutputTypeScreen sampleHandlerQueue:frames error:&error]) {
            status(error.localizedDescription);
            die(&h);
            goto cleanup;
        }
        dispatch_queue_t audioQueue = dispatch_queue_create("capillary.audio", DISPATCH_QUEUE_SERIAL);
        BOOL audioAvailable = [stream addStreamOutput:output type:SCStreamOutputTypeAudio sampleHandlerQueue:audioQueue error:&error];
        __block NSError *startError = nil;
        [stream startCaptureWithCompletionHandler:^(NSError *e) {
            startError = e;
            dispatch_semaphore_signal(ready);
        }];
        dispatch_semaphore_wait(ready, DISPATCH_TIME_FOREVER);
        if (startError) {
            status(startError.localizedDescription);
            die(&h);
        } else {
            status([NSString stringWithFormat:@"Connected — %u × %u at up to %u FPS", h.width, h.height, targetFPS]);
            uint8_t type;
            uint32_t n;
            while (!atomic_load(&quitting) && !atomic_load(&h.dead) && cn_recv(&h.wire, &type, incoming, h.limit + 32, &n)) {
                @autoreleasepool {
                    if (type == CN_INPUT) input(&h, incoming, n);
                    else if (type == CN_AUDIO_STATE && n == 1) {
                        if (incoming[0] && audioAvailable) {
                            atomic_store(&h.audioReady, true);
                        } else {
                            atomic_store(&h.audioReady, false);
                            dispatch_sync(audioQueue, ^{
                                restore_output();
                            });
                        }
                        if (incoming[0] && !audioAvailable) {
                            const char *notice = "Mac audio capture is unavailable; local playback remains enabled.";
                            send_record(&h, CN_NOTICE, notice, (uint32_t)strlen(notice));
                        }
                    } else if (type == CN_CLIP && n > 0 && n <= 65536) set_clip(incoming, n);
                    else if (type == CN_CLIP && n == 0) {
                        __block NSData *data = nil;
                        dispatch_sync(dispatch_get_main_queue(), ^{
                            NSString *s = [NSPasteboard.generalPasteboard stringForType:NSPasteboardTypeString];
                            data = [s dataUsingEncoding:NSUTF8StringEncoding];
                        });
                        if (data.length && data.length <= 65536) send_record(&h, CN_CLIP, data.bytes, (uint32_t)data.length);
                    } else if (type == CN_PING && n == 8) send_record(&h, CN_PONG, incoming, n);
                    else {
                        die(&h);
                        break;
                    }
                }
            }
            die(&h);
            [stream stopCaptureWithCompletionHandler:^(NSError *e) {
                (void)e;
                dispatch_semaphore_signal(ready);
            }];
            dispatch_semaphore_wait(ready, DISPATCH_TIME_FOREVER);
        }
        atomic_store(&h.audioReady, false);
        if (audioAvailable) [stream removeStreamOutput:output type:SCStreamOutputTypeAudio error:nil];
        dispatch_sync(audioQueue, ^{
            restore_output();
        });
        [stream removeStreamOutput:output type:SCStreamOutputTypeScreen error:nil];
        dispatch_sync(frames, ^{
        });
    }
cleanup:
    restore_output();
    if (h.encoder) {
        VTCompressionSessionCompleteFrames(h.encoder, kCMTimeInvalid);
        VTCompressionSessionInvalidate(h.encoder);
        CFRelease(h.encoder);
    }
    release_input(&h);
    if (!atomic_load(&quitting))
        dispatch_sync(dispatch_get_main_queue(), ^{ restore_keyboard_layout(); });
    free(incoming);
    free(h.raw);
    free(h.packet);
    cn_session_free(&h.wire);
    pthread_mutex_destroy(&h.tx);
    return 1;
}

// Discovery never grants access; the user must enter the randomly generated 256-bit key.
static void discovery(void) {
    cn_socket sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock == CN_BAD) return;
    struct sockaddr_in a = {0};
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)(portNumber + 1));
    a.sin_addr.s_addr = INADDR_ANY;
    struct timeval tv = {1, 0};
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    if (bind(sock, (struct sockaddr*)&a, sizeof(a))) {
        cn_close(sock);
        return;
    }
    while (!atomic_load(&quitting)) {
        char msg[16];
        struct sockaddr_in peer;
        socklen_t len = sizeof(peer);
        ssize_t n = recvfrom(sock, msg, sizeof(msg), 0, (struct sockaddr*)&peer, &len);
        if (n == 8 && !memcmp(msg, CN_DISCOVER_REQUEST, 8)) {
            uint8_t response[CN_DISCOVER_SIZE];
            memcpy(response, CN_DISCOVER_REPLY, 8);
            memcpy(response + 8, deviceID, 32);
            sendto(sock, response, sizeof(response), 0, (struct sockaddr*)&peer, len);
        }
    }
    cn_close(sock);
}

// Native AppKit host window.
@interface HostApp : NSObject<NSApplicationDelegate>
@property(nonatomic, strong) NSWindow *window;
@end

@implementation HostApp
- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication *)app {
    (void)app;
    return YES;
}

- (void)applicationWillTerminate:(NSNotification *)n {
    (void)n;
    atomic_store(&quitting, true);
    restore_keyboard_layout();
    restore_output();
    pthread_mutex_lock(&activeLock);
    cn_interrupt(activeSocket);
    pthread_mutex_unlock(&activeLock);
    cn_close(listener);
}

- (void)applicationDidFinishLaunching:(NSNotification *)n {
    (void)n;
    self.window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 620, 290)
        styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable backing:NSBackingStoreBuffered defer:NO];
    self.window.title = @"CapillaryNetwork — Mac host";
    NSView *v = self.window.contentView;
    NSTextField *title = [NSTextField labelWithString:@"Connect from Windows"];
    title.font = [NSFont boldSystemFontOfSize:22];
    title.frame = NSMakeRect(24, 240, 570, 32);
    [v addSubview:title];
    NSTextField *ip = [NSTextField labelWithString:[NSString stringWithFormat:@"Mac address: %@", addresses()]];
    ip.selectable = YES;
    ip.frame = NSMakeRect(24, 205, 570, 25);
    [v addSubview:ip];
    NSTextField *label = [NSTextField labelWithString:@"Private pairing key (copy to the Windows client):"];
    label.frame = NSMakeRect(24, 167, 570, 24);
    [v addSubview:label];
    char key[65];
    cn_hex(pairingKey, key);
    NSTextField *field = [NSTextField labelWithString:[NSString stringWithUTF8String:key]];
    field.selectable = YES;
    field.font = [NSFont monospacedSystemFontOfSize:12 weight:NSFontWeightRegular];
    field.frame = NSMakeRect(24, 135, 570, 26);
    [v addSubview:field];
    cn_zero(key, sizeof(key));
    statusLabel = [NSTextField wrappingLabelWithString:@"Waiting for an authenticated Windows client."];
    statusLabel.frame = NSMakeRect(24, 61, 570, 55);
    [v addSubview:statusLabel];
    NSButton *permissions = [NSButton buttonWithTitle:@"Grant permissions" target:self action:@selector(permissions:)];
    permissions.frame = NSMakeRect(21, 19, 165, 32);
    [v addSubview:permissions];
    NSButton *reset = [NSButton buttonWithTitle:@"Reset pairing key…" target:self action:@selector(resetKey:)];
    reset.frame = NSMakeRect(196, 19, 170, 32);
    [v addSubview:reset];
    [self.window center];
    [self.window makeKeyAndOrderFront:nil];
    [NSApp activateIgnoringOtherApps:YES];
    if (!CGPreflightScreenCaptureAccess() || !AXIsProcessTrusted() || !CGPreflightPostEventAccess()) [self permissions:nil];
}

- (void)resetKey:(id)sender {
    (void)sender;
    NSAlert *alert = [NSAlert new];
    alert.messageText = @"Reset the pairing key?";
    alert.informativeText = @"All saved Windows connections will need to be paired again. Reopen CapillaryNetwork after resetting.";
    [alert addButtonWithTitle:@"Cancel"];
    [alert addButtonWithTitle:@"Reset and quit"];
    if ([alert runModal] == NSAlertSecondButtonReturn) {
        if (SecItemDelete((__bridge CFDictionaryRef)key_query()) == errSecSuccess) [NSApp terminate:nil];
        else status(@"Could not reset the stored Keychain key.");
    }
}

- (void)permissions:(id)sender {
    (void)sender;
    if (!CGPreflightScreenCaptureAccess()) CGRequestScreenCaptureAccess();
    NSDictionary *opts = @{(__bridge NSString*)kAXTrustedCheckOptionPrompt:@YES};
    AXIsProcessTrustedWithOptions((__bridge CFDictionaryRef)opts);
    CGRequestPostEventAccess();
    if (!CGPreflightScreenCaptureAccess()) status(@"Grant Screen Recording in System Settings, then restart this app.");
}
@end

// Blood platform entry point.
int32_t cn_run(uint32_t port, uint32_t fps, uint32_t width, uint32_t limit) {
    @autoreleasepool {
        portNumber = port;
        targetFPS = fps;
        maxWidth = width;
        maxRecord = limit;
        atomic_init(&quitting, false);
        if (!load_key()) {
            NSAlert *alert = [NSAlert new];
            alert.messageText = @"CapillaryNetwork cannot access its pairing key";
            alert.informativeText = @"Unlock the login Keychain and allow access to the CapillaryNetwork key, then reopen the app.";
            [alert runModal];
            return 1;
        }
        listener = cn_listen((uint16_t)port);
        if (listener == CN_BAD) return 2;
        NSApplication *app = NSApplication.sharedApplication;
        [app setActivationPolicy:NSApplicationActivationPolicyRegular];
        HostApp *delegate = [HostApp new];
        app.delegate = delegate;
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
            discovery();
        });
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            while (!atomic_load(&quitting)) {
                @autoreleasepool {
                    cn_socket s = accept(listener, NULL, NULL);
                    if (s == CN_BAD) break;
                    pthread_mutex_lock(&activeLock);
                    activeSocket = s;
                    pthread_mutex_unlock(&activeLock);
                    int authenticated = serve(s);
                    pthread_mutex_lock(&activeLock);
                    activeSocket = CN_BAD;
                    cn_close(s);
                    pthread_mutex_unlock(&activeLock);
                    if (authenticated) status(@"Disconnected. Waiting for a client.");
                }
            }
        });
        [app run];
    }
    return 0;
}

