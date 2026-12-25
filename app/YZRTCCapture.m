#import "YZRTCCapture.h"
#import "YozoraRTC.h"
#import <AVFoundation/AVFoundation.h>
#import <AudioToolbox/AudioToolbox.h>
#import <UIKit/UIKit.h>
#import <objc/message.h>
#import <dlfcn.h>

#define YZ_RTC_SAMPLES 960
#define YZ_RTC_WIDTH 320
#define YZ_RTC_HEIGHT 240

typedef struct {
    unsigned requestID;
    int16_t samples[YZ_RTC_SAMPLES];
    size_t count;
} YZRTCInput;

static void YZRTCRecord(void *context, AudioQueueRef queue, AudioQueueBufferRef buffer,
                        const AudioTimeStamp *time, UInt32 packets, const AudioStreamPacketDescription *descriptions) {
    (void)time;
    (void)packets;
    (void)descriptions;
    YZRTCInput *input = context;
    const int16_t *samples = buffer->mAudioData;
    size_t left = buffer->mAudioDataByteSize / sizeof(int16_t);
    while (left) {
        size_t count = MIN(left, YZ_RTC_SAMPLES - input->count);
        memcpy(input->samples + input->count, samples, count * sizeof(int16_t));
        input->count += count;
        samples += count;
        left -= count;
        if (input->count == YZ_RTC_SAMPLES) {
            yozora_rtc_push(input->requestID, input->samples, sizeof(input->samples));
            input->count = 0;
        }
    }
    if (AudioQueueEnqueueBuffer(queue, buffer, 0, NULL) != noErr)
        yozora_rtc_device_failed(input->requestID);
}

@interface YZRTCCapture () <AVCaptureVideoDataOutputSampleBufferDelegate> {
    unsigned _requestID;
    BOOL _camera;
    BOOL _stopped;
    AudioQueueRef _audio;
    YZRTCInput _input;
    NSString *_previousCategory;
    AVCaptureSession *_session;
    AVCaptureVideoDataOutput *_output;
    dispatch_queue_t _frames;
    uint8_t *_rgba;
    double _lastFrame;
}
@end

@implementation YZRTCCapture
@synthesize requestID = _requestID;

- (BOOL)startAudio {
    // a direct AVAudioSession reference can bring AVFAudio into the arm64 slice before ios 14
    AVAudioSession *session = [NSClassFromString(@"AVAudioSession") sharedInstance];
    NSString *const *record = dlsym(RTLD_DEFAULT, "AVAudioSessionCategoryPlayAndRecord");
    if (!session || !record || !*record)
        return NO;
    _previousCategory = [[session category] copy];
    NSError *error = nil;
    if (![session setCategory:*record error:&error] || ![session setActive:YES error:&error]) {
        NSLog(@"yozora: microphone session failed: %@", error);
        return NO;
    }
    AudioStreamBasicDescription format = {0};
    format.mSampleRate = 48000;
    format.mFormatID = kAudioFormatLinearPCM;
    format.mFormatFlags = kAudioFormatFlagIsSignedInteger | kAudioFormatFlagIsPacked;
    format.mBytesPerPacket = format.mBytesPerFrame = 2;
    format.mChannelsPerFrame = format.mFramesPerPacket = 1;
    format.mBitsPerChannel = 16;
    _input.requestID = _requestID;
    if (AudioQueueNewInput(&format, YZRTCRecord, &_input, NULL, NULL, 0, &_audio) != noErr)
        return NO;
    for (unsigned i = 0; i < 3; ++i) {
        AudioQueueBufferRef buffer = NULL;
        if (AudioQueueAllocateBuffer(_audio, sizeof(_input.samples), &buffer) != noErr ||
            AudioQueueEnqueueBuffer(_audio, buffer, 0, NULL) != noErr)
            return NO;
    }
    return AudioQueueStart(_audio, NULL) == noErr;
}

- (BOOL)startCamera {
    AVCaptureDevice *device = nil;
    SEL devices = NSSelectorFromString(@"devicesWithMediaType:");
    if ([[AVCaptureDevice class] respondsToSelector:devices]) {
        NSArray *available = ((id (*)(id, SEL, id))objc_msgSend)([AVCaptureDevice class], devices, AVMediaTypeVideo);
        for (AVCaptureDevice *candidate in available) {
            if (!device || candidate.position == AVCaptureDevicePositionFront)
                device = candidate;
        }
    }
    if (!device)
        return NO;
    NSError *error = nil;
    AVCaptureDeviceInput *input = [AVCaptureDeviceInput deviceInputWithDevice:device error:&error];
    if (!input) {
        NSLog(@"yozora: video input failed: %@", error);
        return NO;
    }
    _session = [[AVCaptureSession alloc] init];
    if ([_session canSetSessionPreset:AVCaptureSessionPreset352x288])
        _session.sessionPreset = AVCaptureSessionPreset352x288;
    else if ([_session canSetSessionPreset:AVCaptureSessionPreset640x480])
        _session.sessionPreset = AVCaptureSessionPreset640x480;
    else
        return NO;
    if (![_session canAddInput:input])
        return NO;
    [_session addInput:input];
    _output = [[AVCaptureVideoDataOutput alloc] init];
    _output.alwaysDiscardsLateVideoFrames = YES;
    _output.videoSettings = [NSDictionary dictionaryWithObject:[NSNumber numberWithUnsignedInt:kCVPixelFormatType_32BGRA]
                                                       forKey:(NSString *)kCVPixelBufferPixelFormatTypeKey];
    if (![_session canAddOutput:_output])
        return NO;
    [_session addOutput:_output];
    _rgba = malloc(YZ_RTC_WIDTH * YZ_RTC_HEIGHT * 4);
    _frames = dispatch_queue_create("yozora.camera", NULL);
    if (!_rgba || !_frames)
        return NO;
    [_output setSampleBufferDelegate:self queue:_frames];
    [[NSNotificationCenter defaultCenter] addObserver:self selector:@selector(interrupted:) name:AVCaptureSessionRuntimeErrorNotification object:_session];
    AVCaptureSession *session = _session;
    unsigned requestID = _requestID;
    dispatch_async(_frames, ^{
        @autoreleasepool {
            [session startRunning];
            if (![session isRunning])
                yozora_rtc_device_failed(requestID);
        }
    });
    return YES;
}

- (void)captureOutput:(AVCaptureOutput *)output didOutputSampleBuffer:(CMSampleBufferRef)sample fromConnection:(AVCaptureConnection *)connection {
    (void)output;
    (void)connection;
    double time = CMTimeGetSeconds(CMSampleBufferGetPresentationTimeStamp(sample));
    if (_lastFrame && time - _lastFrame < 0.095)
        return;
    _lastFrame = time;
    CVPixelBufferRef image = CMSampleBufferGetImageBuffer(sample);
    if (!image || CVPixelBufferGetPixelFormatType(image) != kCVPixelFormatType_32BGRA ||
        CVPixelBufferLockBaseAddress(image, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) {
        yozora_rtc_device_failed(_requestID);
        return;
    }
    size_t width = CVPixelBufferGetWidth(image), height = CVPixelBufferGetHeight(image);
    size_t stride = CVPixelBufferGetBytesPerRow(image);
    const uint8_t *base = CVPixelBufferGetBaseAddress(image);
    if (base && width && height && width <= stride / 4) {
        uint8_t *pixel = _rgba;
        for (unsigned y = 0; y < YZ_RTC_HEIGHT; ++y) {
            const uint8_t *row = base + (y * height / YZ_RTC_HEIGHT) * stride;
            for (unsigned x = 0; x < YZ_RTC_WIDTH; ++x) {
                const uint8_t *source = row + (x * width / YZ_RTC_WIDTH) * 4;
                *pixel++ = source[2];
                *pixel++ = source[1];
                *pixel++ = source[0];
                *pixel++ = 255;
            }
        }
        yozora_rtc_push(_requestID, _rgba, YZ_RTC_WIDTH * YZ_RTC_HEIGHT * 4);
    } else {
        yozora_rtc_device_failed(_requestID);
    }
    if (CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess)
        yozora_rtc_device_failed(_requestID);
}

- (void)start:(BOOL)allowed {
    if (_stopped)
        return;
    if (!allowed || !(_camera ? [self startCamera] : [self startAudio])) {
        yozora_rtc_device_failed(_requestID);
        [self stop];
    }
}

- (id)initWithRequest:(unsigned)requestID camera:(BOOL)camera {
    self = [super init];
    if (!self)
        return nil;
    _requestID = requestID;
    _camera = camera;
    [[NSNotificationCenter defaultCenter] addObserver:self selector:@selector(interrupted:) name:UIApplicationDidEnterBackgroundNotification object:nil];
    SEL request = NSSelectorFromString(@"requestAccessForMediaType:completionHandler:");
    Class device = [AVCaptureDevice class];
    if ([device respondsToSelector:request]) {
        void (^answer)(BOOL) = ^(BOOL allowed) {
            dispatch_async(dispatch_get_main_queue(), ^{ [self start:allowed]; });
        };
        ((void (*)(id, SEL, id, id))objc_msgSend)(device, request, camera ? AVMediaTypeVideo : AVMediaTypeAudio, answer);
    } else {
        // ios 5 and 6 open the input directly and report a refusal there
        [self start:YES];
    }
    return self;
}

- (void)interrupted:(NSNotification *)notification {
    (void)notification;
    dispatch_async(dispatch_get_main_queue(), ^{
        yozora_rtc_device_failed(_requestID);
        [self stop];
    });
}

- (void)stop {
    if (_stopped)
        return;
    _stopped = YES;
    [[NSNotificationCenter defaultCenter] removeObserver:self];
    if (_audio) {
        if (AudioQueueStop(_audio, true) != noErr)
            NSLog(@"yozora: microphone stop failed");
        if (AudioQueueDispose(_audio, true) != noErr)
            NSLog(@"yozora: microphone disposal failed");
        _audio = NULL;
    }
    if (_previousCategory) {
        AVAudioSession *audio = [NSClassFromString(@"AVAudioSession") sharedInstance];
        NSError *error = nil;
        if (![audio setCategory:_previousCategory error:&error])
            NSLog(@"yozora: audio category restore failed: %@", error);
    }
    if (_frames) {
        [_output setSampleBufferDelegate:nil queue:NULL];
        AVCaptureSession *session = _session;
        dispatch_sync(_frames, ^{ @autoreleasepool { [session stopRunning]; } });
        dispatch_release(_frames);
        _frames = NULL;
    }
}

- (void)dealloc {
    [self stop];
    [_previousCategory release];
    [_session release];
    [_output release];
    free(_rgba);
    [super dealloc];
}
@end
