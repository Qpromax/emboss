#include "platform/macos/mac_capture.hpp"

#include "core/frame_pool.hpp"
#include "core/log.hpp"
#include "platform/macos/mac_util.hpp"

#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <vector>

#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

using namespace emboss;

void bgra_row_to_rgba(const uint8_t* src, uint8_t* dst, int width) {
    const int bytes = width * 4;
    int x = 0;
#if defined(__ARM_NEON)
    static const uint8_t map[16] = {2, 1, 0, 3, 6, 5, 4, 7, 10, 9, 8, 11, 14, 13, 12, 15};
    const uint8x16_t table = vld1q_u8(map);
    for (; x + 64 <= bytes; x += 64) {
        vst1q_u8(dst + x, vqtbl1q_u8(vld1q_u8(src + x), table));
        vst1q_u8(dst + x + 16, vqtbl1q_u8(vld1q_u8(src + x + 16), table));
        vst1q_u8(dst + x + 32, vqtbl1q_u8(vld1q_u8(src + x + 32), table));
        vst1q_u8(dst + x + 48, vqtbl1q_u8(vld1q_u8(src + x + 48), table));
    }
    for (; x + 16 <= bytes; x += 16) {
        vst1q_u8(dst + x, vqtbl1q_u8(vld1q_u8(src + x), table));
    }
#endif
    for (; x + 4 <= bytes; x += 4) {
        dst[x + 0] = src[x + 2];
        dst[x + 1] = src[x + 1];
        dst[x + 2] = src[x + 0];
        dst[x + 3] = src[x + 3];
    }
}

@implementation EmbossCapture {
    std::function<void(emboss::Frame&&)> _frameCallback;
    std::function<void(std::string)> _errorCallback;
    SCStream* _stream;
    dispatch_queue_t _queue;
    std::atomic<bool> _active;
    std::atomic<int> _width;
    std::atomic<int> _height;
    uint64_t _seq;
    std::atomic<bool> _loggedMismatch;
    std::atomic<bool> _loggedDirtyFormat;
    std::atomic<uint64_t> _callbacksSeen;
    std::shared_ptr<emboss::FrameBufferPool> _pool;
    std::mutex _poolMutex;
}

- (instancetype)initWithFrameCallback:(std::function<void(emboss::Frame&&)>)frameCallback
                        errorCallback:(std::function<void(std::string)>)errorCallback {
    self = [super init];
    if (self) {
        _frameCallback = std::move(frameCallback);
        _errorCallback = std::move(errorCallback);
        _queue = dispatch_queue_create("emboss.capture", DISPATCH_QUEUE_SERIAL);
        _active = false;
        _width = 0;
        _height = 0;
        _seq = 0;
        _loggedMismatch = false;
        _loggedDirtyFormat = false;
        _callbacksSeen = 0;
    }
    return self;
}

- (SCStreamConfiguration*)configurationWithSourceRect:(CGRect)sourceRect
                                                 width:(int)width
                                                height:(int)height
                                                   fps:(int)fps {
    SCStreamConfiguration* config = [[SCStreamConfiguration alloc] init];
    config.width = size_t(width);
    config.height = size_t(height);
    config.minimumFrameInterval = CMTimeMake(1, fps);
    config.pixelFormat = kCVPixelFormatType_32BGRA;
    config.colorSpaceName = kCGColorSpaceSRGB;
    config.showsCursor = NO;
    config.queueDepth = 3;
    config.capturesAudio = NO;
    config.sourceRect = sourceRect;
    config.ignoreShadowsDisplay = YES;
    // backgroundColor is an `assign` property, and SCStream copies the configuration.
    // Never hand it a color we release immediately — use the process-lifetime constant.
    CGColorRef black = CGColorGetConstantColor(kCGColorBlack);
    if (black) config.backgroundColor = black;
    return config;
}

- (BOOL)startWithFilter:(SCContentFilter*)filter
             sourceRect:(CGRect)sourceRect
                  width:(int)width
                 height:(int)height
                    fps:(int)fps
                  error:(NSString**)errorOut {
    SCStreamConfiguration* config = [self configurationWithSourceRect:sourceRect
                                                                width:width
                                                               height:height
                                                                  fps:fps];
    SCStream* stream = [[SCStream alloc] initWithFilter:filter configuration:config delegate:self];
    NSError* addError = nil;
    if (![stream addStreamOutput:self
                            type:SCStreamOutputTypeScreen
              sampleHandlerQueue:_queue
                           error:&addError]) {
        if (errorOut) *errorOut = addError ? addError.localizedDescription : @"addStreamOutput failed";
        return NO;
    }

    // Set the expected frame size and accept callbacks before startCapture: the stream
    // can deliver its first frame before the start completion handler runs. Dropping
    // that frame would leave a static app blank forever.
    _width = width;
    _height = height;
    _seq = 0;
    _callbacksSeen = 0;
    _loggedMismatch = false;
    _loggedDirtyFormat = false;
    _active = true;
    {
        std::lock_guard<std::mutex> lock(_poolMutex);
        _pool = std::make_shared<emboss::FrameBufferPool>(
            size_t(width) * size_t(height) * 4);
    }
    dispatch_semaphore_t semaphore = dispatch_semaphore_create(0);
    __block NSError* startError = nil;
    [stream startCaptureWithCompletionHandler:^(NSError* error) {
        startError = error;
        dispatch_semaphore_signal(semaphore);
    }];
    if (!wait_semaphore(semaphore, 12.0)) {
        _active = false;
        if (errorOut) *errorOut = @"timed out starting ScreenCaptureKit stream";
        return NO;
    }
    if (startError) {
        _active = false;
        if (errorOut) *errorOut = startError.localizedDescription;
        return NO;
    }
    _stream = stream;
    return YES;
}

- (BOOL)updateWithSourceRect:(CGRect)sourceRect
                       width:(int)width
                      height:(int)height
                         fps:(int)fps
                       error:(NSString**)errorOut {
    if (!_stream) return NO;
    SCStreamConfiguration* config = [self configurationWithSourceRect:sourceRect
                                                                width:width
                                                               height:height
                                                                  fps:fps];
    const int oldWidth = _width.load();
    const int oldHeight = _height.load();
    std::shared_ptr<emboss::FrameBufferPool> oldPool;
    {
        std::lock_guard<std::mutex> lock(_poolMutex);
        oldPool = _pool;
        _pool = std::make_shared<emboss::FrameBufferPool>(
            size_t(width) * size_t(height) * 4);
    }
    _width = width;
    _height = height;
    _loggedMismatch = false;
    dispatch_semaphore_t semaphore = dispatch_semaphore_create(0);
    __block NSError* updateError = nil;
    [_stream updateConfiguration:config
               completionHandler:^(NSError* error) {
                   updateError = error;
                   dispatch_semaphore_signal(semaphore);
               }];
    if (!wait_semaphore(semaphore, 5.0)) {
        _width = oldWidth;
        _height = oldHeight;
        {
            std::lock_guard<std::mutex> lock(_poolMutex);
            _pool = oldPool;
        }
        if (errorOut) *errorOut = @"timed out updating ScreenCaptureKit stream";
        return NO;
    }
    if (updateError) {
        _width = oldWidth;
        _height = oldHeight;
        {
            std::lock_guard<std::mutex> lock(_poolMutex);
            _pool = oldPool;
        }
        if (errorOut) *errorOut = updateError.localizedDescription;
        return NO;
    }
    return YES;
}

- (void)stop {
    _active = false;
    SCStream* stream = _stream;
    _stream = nil;
    if (!stream) return;
    dispatch_semaphore_t semaphore = dispatch_semaphore_create(0);
    [stream stopCaptureWithCompletionHandler:^(NSError* error) {
        (void)error;
        dispatch_semaphore_signal(semaphore);
    }];
    wait_semaphore(semaphore, 2.0);
}

- (void)stream:(SCStream*)stream
    didOutputSampleBuffer:(CMSampleBufferRef)sampleBuffer
                   ofType:(SCStreamOutputType)type {
    (void)stream;
    const uint64_t seen = ++_callbacksSeen;
    if (seen <= 3) {
        emboss::log_line("capture callback #%llu type=%d active=%d", seen, int(type),
                         _active.load() ? 1 : 0);
    }
    if (type != SCStreamOutputTypeScreen || !_active) return;
    if (!CMSampleBufferIsValid(sampleBuffer)) return;
    CFArrayRef attachments = CMSampleBufferGetSampleAttachmentsArray(sampleBuffer, false);
    if (!attachments || CFArrayGetCount(attachments) == 0) return;
    NSDictionary* info = (__bridge NSDictionary*)CFArrayGetValueAtIndex(attachments, 0);
    NSNumber* status = info[SCStreamFrameInfoStatus];
    if (!status || ![status isKindOfClass:[NSNumber class]]) return;
    const SCFrameStatus frameStatus = SCFrameStatus(status.integerValue);
    // The first frame after startCapture can be reported as "started"; it already
    // carries the screen content and must not be dropped or a static app stays blank.
    if (frameStatus != SCFrameStatusComplete && frameStatus != SCFrameStatusStarted) return;

    CVPixelBufferRef pixelBuffer = CMSampleBufferGetImageBuffer(sampleBuffer);
    if (!pixelBuffer) return;
    if (CVPixelBufferGetPixelFormatType(pixelBuffer) != kCVPixelFormatType_32BGRA) return;
    if (CVPixelBufferLockBaseAddress(pixelBuffer, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) {
        return;
    }
    const int width = int(CVPixelBufferGetWidth(pixelBuffer));
    const int height = int(CVPixelBufferGetHeight(pixelBuffer));
    const uint8_t* base = static_cast<const uint8_t*>(CVPixelBufferGetBaseAddress(pixelBuffer));
    const size_t sourceStride = CVPixelBufferGetBytesPerRow(pixelBuffer);
    if (!base || width != _width.load() || height != _height.load()) {
        if (!_loggedMismatch.exchange(true)) {
            emboss::log_line("capture: pixel buffer mismatch got %dx%d want %dx%d", width,
                             height, _width.load(), _height.load());
        }
        CVPixelBufferUnlockBaseAddress(pixelBuffer, kCVPixelBufferLock_ReadOnly);
        return;
    }

    std::shared_ptr<emboss::FrameBufferPool> pool;
    {
        std::lock_guard<std::mutex> lock(_poolMutex);
        pool = _pool;
    }
    std::shared_ptr<std::vector<uint8_t>> pixels;
    if (pool && pool->bytes() == size_t(width) * size_t(height) * 4) {
        pixels = pool->acquire();
    } else {
        pixels = std::make_shared<std::vector<uint8_t>>(size_t(width) * size_t(height) * 4);
    }
    for (int y = 0; y < height; ++y) {
        bgra_row_to_rgba(base + size_t(y) * sourceStride,
                         pixels->data() + size_t(y) * size_t(width) * 4, width);
    }
    CVPixelBufferUnlockBaseAddress(pixelBuffer, kCVPixelBufferLock_ReadOnly);

    emboss::Frame frame;
    frame.rgba = std::move(pixels);
    frame.width = width;
    frame.height = height;
    frame.seq = ++_seq;
    id dirtyObject = info[SCStreamFrameInfoDirtyRects];
    if ([dirtyObject isKindOfClass:[NSArray class]]) {
        NSArray* dirty = (NSArray*)dirtyObject;
        frame.damage.reserve(dirty.count);
        for (id item in dirty) {
            CGRect rect = CGRectZero;
            bool valid = false;
            // The documentation describes NSValue-wrapped CGRects, but current macOS
            // can hand the rects over as NSDictionary objects. Handle both; an
            // unparseable list is left empty, which makes the core diff the whole frame.
            if ([item isKindOfClass:[NSValue class]]) {
                rect = [(NSValue*)item rectValue];
                valid = true;
            } else if ([item isKindOfClass:[NSDictionary class]]) {
                valid = CGRectMakeWithDictionaryRepresentation(
                    (__bridge CFDictionaryRef)item, &rect);
                if (!valid && !_loggedDirtyFormat.exchange(true)) {
                    emboss::log_line("capture: unparsed dirty-rect dictionary: %s",
                                     [[(NSDictionary*)item description] UTF8String]);
                }
            } else if (!_loggedDirtyFormat.exchange(true)) {
                emboss::log_line("capture: unsupported dirty-rect item class=%s",
                                 NSStringFromClass([item class]).UTF8String);
            }
            if (!valid) continue;
            const int x0 = std::max(0, int(std::floor(rect.origin.x)));
            const int y0 = std::max(0, int(std::floor(rect.origin.y)));
            const int x1 = std::min(width, int(std::ceil(CGRectGetMaxX(rect))));
            const int y1 = std::min(height, int(std::ceil(CGRectGetMaxY(rect))));
            if (x1 > x0 && y1 > y0) {
                frame.damage.push_back(emboss::Rect{x0, y0, x1 - x0, y1 - y0});
            }
        }
    } else if (dirtyObject && !_loggedDirtyFormat.exchange(true)) {
        emboss::log_line("capture: unexpected dirtyRects container class=%s",
                         NSStringFromClass([dirtyObject class]).UTF8String);
    }
    if (frame.seq <= 3 || frame.seq % 120 == 0) {
        emboss::log_line("capture frame #%llu %dx%d dirty=%zu status=%d", frame.seq, width,
                         height, frame.damage.size(), int(frameStatus));
    }
    if (_frameCallback) _frameCallback(std::move(frame));
}

- (void)stream:(SCStream*)stream didStopWithError:(NSError*)error {
    (void)stream;
    if (!_active) return;
    _active = false;
    emboss::log_line("capture stream stopped: %s", ns_error(error).c_str());
    if (_errorCallback) {
        _errorCallback("ScreenCaptureKit stream stopped: " + ns_error(error));
    }
}

@end
