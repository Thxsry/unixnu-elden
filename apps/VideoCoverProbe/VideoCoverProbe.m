// SPDX-License-Identifier: BSD-2-Clause-Patent
// Read-only, native cover diagnostic. The user selects exactly one video.
// Nothing is written to Photos, and no asset IDs, paths, or images are logged.
#import <UIKit/UIKit.h>
#import <Photos/Photos.h>
#import <PhotosUI/PhotosUI.h>
#import <AVFoundation/AVFoundation.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#include "CoverProbeSampleInfo.h"

static NSString *StatusError(NSError *error) {
    // Domain/code and bounded underlying chain only: descriptions and other
    // NSError userInfo values can contain an asset path or identifier.
    if (!error) return @"none";
    NSMutableArray<NSString *> *codes = [NSMutableArray array];
    NSError *current = error;
    for (unsigned i = 0; i < 4 && [current isKindOfClass:NSError.class]; ++i) {
        [codes addObject:[NSString stringWithFormat:@"%@/%ld", current.domain, (long)current.code]];
        id underlying = current.userInfo[NSUnderlyingErrorKey];
        if (underlying == current || ![underlying isKindOfClass:NSError.class]) break;
        current = underlying;
    }
    return [codes componentsJoinedByString:@" -> "];
}

static NSString *FlagText(id object) {
    return [object isKindOfClass:NSNumber.class] ? ([object boolValue] ? @"1" : @"0") : @"unknown";
}

static NSString *TimeText(CMTime t) {
    if (!CMTIME_IS_NUMERIC(t) || t.timescale <= 0) return @"invalid";
    return [NSString stringWithFormat:@"%lld/%d (%.3fs)", (long long)t.value,
            t.timescale, CMTimeGetSeconds(t)];
}

static NSString *FourCC(OSType code) {
    char chars[5] = { (char)(code >> 24), (char)(code >> 16),
                      (char)(code >> 8), (char)code, 0 };
    for (unsigned i = 0; i < 4; ++i)
        if (chars[i] < 32 || chars[i] > 126) chars[i] = '?';
    return [NSString stringWithUTF8String:chars];
}

// Aggregate contrast only (no source pixels, hashes, or preview images).
static NSString *ImageStats(CGImageRef image) {
    if (!image) return @"no image";
    enum { N = 16 };
    uint8_t data[N * N] = {0};
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceGray();
    CGContextRef ctx = CGBitmapContextCreate(data, N, N, 8, N, cs, (CGBitmapInfo)kCGImageAlphaNone);
    CGColorSpaceRelease(cs);
    if (!ctx) return @"image exists; aggregate unavailable";
    CGContextDrawImage(ctx, CGRectMake(0, 0, N, N), image);
    CGContextRelease(ctx);
    unsigned low = 255, high = 0, sum = 0;
    for (unsigned i = 0; i < N * N; ++i) {
        unsigned v = data[i]; low = MIN(low, v); high = MAX(high, v); sum += v;
    }
    return [NSString stringWithFormat:@"%zux%zu gray min/max/mean=%u/%u/%u",
            CGImageGetWidth(image), CGImageGetHeight(image), low, high, sum / (N * N)];
}

static NSString *PixelStats(CVPixelBufferRef pb) {
    if (!pb || CVPixelBufferGetPlaneCount(pb) < 1) return @"no planar image";
    CVReturn status = CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
    if (status != kCVReturnSuccess) return [NSString stringWithFormat:@"pixel lock=%d", status];
    const uint8_t *y = CVPixelBufferGetBaseAddressOfPlane(pb, 0);
    size_t w = CVPixelBufferGetWidthOfPlane(pb, 0), h = CVPixelBufferGetHeightOfPlane(pb, 0);
    size_t stride = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
    NSString *result = @"plane unavailable";
    if (y && w && h && stride >= w) {
        unsigned low = 255, high = 0, sum = 0;
        for (unsigned row = 0; row < 8; ++row) {
            size_t py = ((2 * row + 1) * h) / 16;
            for (unsigned col = 0; col < 8; ++col) {
                unsigned v = y[py * stride + ((2 * col + 1) * w) / 16];
                low = MIN(low, v); high = MAX(high, v); sum += v;
            }
        }
        result = [NSString stringWithFormat:@"%zux%zu %@ Y min/max/mean=%u/%u/%u",
                  w, h, FourCC(CVPixelBufferGetPixelFormatType(pb)), low, high, sum / 64];
    }
    CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
    return result;
}

@interface ProbeController : UIViewController <PHPickerViewControllerDelegate>
@property(nonatomic, strong) UITextView *report;
@property(nonatomic, strong) UIButton *pickButton;
@property(nonatomic, strong) UIButton *allowButton;
@property(nonatomic, strong) UISwitch *comparePickerFile;
@property(nonatomic, strong) dispatch_queue_t worker;
@property(nonatomic) NSUInteger generation;
@end

@implementation ProbeController
- (void)viewDidLoad {
    [super viewDidLoad];
    self.view.backgroundColor = UIColor.systemBackgroundColor;
    // Reclaim only this probe's own temporary files from a previously aborted run.
    NSString *tmpDir = NSTemporaryDirectory();
    for (NSString *name in [NSFileManager.defaultManager contentsOfDirectoryAtPath:tmpDir error:nil])
        if ([name hasPrefix:@"cover-probe-"] && [name hasSuffix:@".mov"])
            [NSFileManager.defaultManager removeItemAtPath:[tmpDir stringByAppendingPathComponent:name] error:nil];
    self.worker = dispatch_queue_create("org.unixnu.VideoCoverProbe", DISPATCH_QUEUE_SERIAL);
    self.pickButton = [UIButton buttonWithType:UIButtonTypeSystem];
    [self.pickButton setTitle:@"选择一段录屏 / 视频" forState:UIControlStateNormal];
    [self.pickButton addTarget:self action:@selector(pickVideo) forControlEvents:UIControlEventTouchUpInside];
    self.allowButton = [UIButton buttonWithType:UIButtonTypeSystem];
    [self.allowButton setTitle:@"可选：授权读取选中的相册项目" forState:UIControlStateNormal];
    [self.allowButton addTarget:self action:@selector(allowPhotos) forControlEvents:UIControlEventTouchUpInside];
    UILabel *compareLabel = [UILabel new];
    compareLabel.text = @"可选：PHPicker 文件对照（系统可能获取云端资源；默认关闭）";
    compareLabel.numberOfLines = 0;
    compareLabel.font = [UIFont preferredFontForTextStyle:UIFontTextStyleFootnote];
    self.comparePickerFile = [UISwitch new];
    self.comparePickerFile.on = NO;
    UIStackView *compareRow = [[UIStackView alloc] initWithArrangedSubviews:@[compareLabel, self.comparePickerFile]];
    compareRow.alignment = UIStackViewAlignmentCenter;
    compareRow.spacing = 12;
    self.report = [UITextView new];
    self.report.editable = NO;
    self.report.font = [UIFont monospacedSystemFontOfSize:15 weight:UIFontWeightRegular];
    self.report.text = @"原生视频封面诊断（只读）\n选择刚录制的短视频。不会写入相册、上传或展示图片内容。\n"
        "默认只检查授权选中项目的本地 PhotoKit 资源。请先允许系统有限访问该项目。\n"
        "PHPicker 文件对照默认关闭；只有明确启用时才要求系统提供选中的视频文件。\n";
    UIStackView *stack = [[UIStackView alloc] initWithArrangedSubviews:@[self.pickButton, self.allowButton, compareRow, self.report]];
    stack.axis = UILayoutConstraintAxisVertical;
    stack.spacing = 12;
    stack.translatesAutoresizingMaskIntoConstraints = NO;
    [self.view addSubview:stack];
    UILayoutGuide *g = self.view.safeAreaLayoutGuide;
    [NSLayoutConstraint activateConstraints:@[
        [stack.topAnchor constraintEqualToAnchor:g.topAnchor constant:16],
        [stack.leadingAnchor constraintEqualToAnchor:g.leadingAnchor constant:20],
        [stack.trailingAnchor constraintEqualToAnchor:g.trailingAnchor constant:-20],
        [stack.bottomAnchor constraintEqualToAnchor:g.bottomAnchor constant:-16],
        [self.pickButton.heightAnchor constraintGreaterThanOrEqualToConstant:44],
        [self.allowButton.heightAnchor constraintGreaterThanOrEqualToConstant:44],
    ]];
}

- (void)append:(NSString *)line generation:(NSUInteger)gen {
    dispatch_async(dispatch_get_main_queue(), ^{
        if (self.generation != gen) return;
        self.report.text = [self.report.text stringByAppendingFormat:@"%@\n", line];
        [self.report scrollRangeToVisible:NSMakeRange(self.report.text.length, 0)];
    });
}

- (void)allowPhotos {
    PHAuthorizationStatus status = [PHPhotoLibrary authorizationStatusForAccessLevel:PHAccessLevelReadWrite];
    if (status == PHAuthorizationStatusLimited) {
        [PHPhotoLibrary.sharedPhotoLibrary presentLimitedLibraryPickerFromViewController:self];
        return;
    }
    // PhotoKit has no read-only authorization enum; this app NEVER uses write APIs.
    [PHPhotoLibrary requestAuthorizationForAccessLevel:PHAccessLevelReadWrite handler:^(PHAuthorizationStatus s) {
        [self append:[NSString stringWithFormat:@"PhotoKit permission=%ld", (long)s] generation:self.generation];
    }];
}

- (void)pickVideo {
    if (!self.pickButton.enabled) return;
    PHPickerConfiguration *config = [[PHPickerConfiguration alloc] initWithPhotoLibrary:PHPhotoLibrary.sharedPhotoLibrary];
    config.filter = PHPickerFilter.videosFilter;
    config.selectionLimit = 1;
    config.preferredAssetRepresentationMode = PHPickerConfigurationAssetRepresentationModeCurrent;
    PHPickerViewController *picker = [[PHPickerViewController alloc] initWithConfiguration:config];
    picker.delegate = self;
    [self presentViewController:picker animated:YES completion:nil];
}

- (void)probeAsset:(AVAsset *)asset name:(NSString *)name generation:(NSUInteger)gen {
    // All AVFoundation operations are on a worker, not the UI thread.
    [self append:[NSString stringWithFormat:@"%@: duration=%@", name, TimeText(asset.duration)] generation:gen];
    AVAssetTrack *track = [asset tracksWithMediaType:AVMediaTypeVideo].firstObject;
    if (!track) { [self append:@"video track missing" generation:gen]; return; }
    NSArray *descriptions = track.formatDescriptions;
    CMFormatDescriptionRef fmt = (__bridge CMFormatDescriptionRef)descriptions.firstObject;
    CMVideoDimensions dim = fmt ? CMVideoFormatDescriptionGetDimensions(fmt) : (CMVideoDimensions){0, 0};
    [self append:[NSString stringWithFormat:@"track %@ %dx%d start=%@ duration=%@", fmt ? FourCC(CMFormatDescriptionGetMediaSubType(fmt)) : @"?",
                  dim.width, dim.height, TimeText(track.timeRange.start), TimeText(track.timeRange.duration)] generation:gen];

    NSError *error = nil;
    AVAssetReader *compressed = [[AVAssetReader alloc] initWithAsset:asset error:&error];
    AVAssetReaderTrackOutput *raw = [[AVAssetReaderTrackOutput alloc] initWithTrack:track outputSettings:nil];
    CMTime firstPTS = kCMTimeInvalid;
    if (compressed && [compressed canAddOutput:raw]) {
        raw.alwaysCopiesSampleData = NO;
        [compressed addOutput:raw];
        if ([compressed startReading]) {
            // AVAssetReader may yield a zero-sample marker for an empty edit at
            // the track start. Do not count a marker as a zero-byte sync frame.
            BOOL foundCoded = NO;
            for (unsigned i = 0; i < 32; ++i) {
                CMSampleBufferRef sb = [raw copyNextSampleBuffer];
                if (!sb) break;
                CoverProbeSampleInfo m = CoverProbeInspectSample(sb);
                CMTime pts = CMSampleBufferGetPresentationTimeStamp(sb);
                CMTime dur = CMSampleBufferGetDuration(sb);
                if (CoverProbeIsCodedSample(m)) {
                    firstPTS = pts;
                    [self append:[NSString stringWithFormat:@"first coded sample: ordinal=%u count=%ld sampleBytes=%zu blockBytes=%zu ready=%d reference=%d sync=%d\nPTS=%@\nDTS=%@\ndur=%@ trimStart=%d trimEnd=%d",
                                  i + 1, (long)m.sampleCount, m.sampleBytes, m.blockBytes, m.dataReady, m.sampleReference, m.sync,
                                  TimeText(pts), TimeText(CMSampleBufferGetDecodeTimeStamp(sb)), TimeText(dur), m.trimAtStart, m.trimAtEnd] generation:gen];
                    foundCoded = YES;
                    CFRelease(sb);
                    break;
                }
                // Limit reported markers and expose only flags, never reference URLs.
                if (i < 4)
                    [self append:[NSString stringWithFormat:@"non-coded buffer %u: count=%ld sampleBytes=%zu blockBytes=%zu ready=%d PTS=%@ dur=%@\nempty=%d permanent=%d immediate=%d endsPrevious=%d reference=%d reset=%d drain=%d",
                                  i + 1, (long)m.sampleCount, m.sampleBytes, m.blockBytes, m.dataReady,
                                  TimeText(pts), TimeText(dur), m.emptyMedia, m.permanentEmptyMedia,
                                  m.displayEmptyImmediately, m.endsPreviousDuration, m.sampleReference, m.resetDecoder, m.drainAfter] generation:gen];
                CFRelease(sb);
            }
            if (!foundCoded)
                [self append:[NSString stringWithFormat:@"no coded sample in first 32 buffers (inconclusive) status=%ld err=%@",
                              (long)compressed.status, StatusError(compressed.error)] generation:gen];
        } else [self append:[NSString stringWithFormat:@"compressed reader error=%@", StatusError(compressed.error)] generation:gen];
        [compressed cancelReading];
    } else [self append:[NSString stringWithFormat:@"compressed reader unavailable err=%@", StatusError(error)] generation:gen];

    // Independent decoded CVPixelBuffer path. Only one sample, no conversion to CGImage.
    error = nil;
    AVAssetReader *decoded = [[AVAssetReader alloc] initWithAsset:asset error:&error];
    AVAssetReaderTrackOutput *nv12 = [[AVAssetReaderTrackOutput alloc] initWithTrack:track outputSettings:@{
        (id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange)
    }];
    if (decoded && [decoded canAddOutput:nv12]) {
        nv12.alwaysCopiesSampleData = NO;
        [decoded addOutput:nv12];
        if ([decoded startReading]) {
            CMSampleBufferRef sb = [nv12 copyNextSampleBuffer];
            if (sb) {
                [self append:[NSString stringWithFormat:@"native decoded first: %@ PTS=%@", PixelStats(CMSampleBufferGetImageBuffer(sb)),
                              TimeText(CMSampleBufferGetPresentationTimeStamp(sb))] generation:gen];
                CFRelease(sb);
            } else [self append:[NSString stringWithFormat:@"decoded first missing status=%ld err=%@", (long)decoded.status, StatusError(decoded.error)] generation:gen];
        } else [self append:[NSString stringWithFormat:@"decoded reader error=%@", StatusError(decoded.error)] generation:gen];
        [decoded cancelReading];
    } else [self append:[NSString stringWithFormat:@"decoded reader unavailable err=%@", StatusError(error)] generation:gen];

    AVAssetImageGenerator *generator = [AVAssetImageGenerator assetImageGeneratorWithAsset:asset];
    generator.appliesPreferredTrackTransform = YES;
    generator.maximumSize = CGSizeMake(256, 256);
    generator.requestedTimeToleranceBefore = kCMTimeZero;
    generator.requestedTimeToleranceAfter = kCMTimeZero;
    // Test timeline zero, the real first PTS, then tolerant seek (ordinary poster-style request).
    CMTime times[3] = { kCMTimeZero, CMTIME_IS_NUMERIC(firstPTS) ? firstPTS : track.timeRange.start,
        CMTimeMakeWithSeconds(0.25, 600) };
    for (unsigned i = 0; i < 3; ++i) {
        if (!CMTIME_IS_NUMERIC(times[i])) continue;
        if (i == 1 && CMTimeCompare(times[0], times[1]) == 0) {
            [self append:@"actual first PTS equals zero; exact request already tested" generation:gen];
            continue;
        }
        if (i == 2) {
            if (CMTIME_IS_NUMERIC(asset.duration) && CMTimeCompare(asset.duration, times[i]) <= 0) continue;
            generator.requestedTimeToleranceBefore = CMTimeMakeWithSeconds(0.25, 600);
            generator.requestedTimeToleranceAfter = CMTimeMakeWithSeconds(0.25, 600);
        }
        CMTime actual = kCMTimeInvalid;
        error = nil;
        CGImageRef image = [generator copyCGImageAtTime:times[i] actualTime:&actual error:&error];
        [self append:[NSString stringWithFormat:@"image %@ requested=%@ actual=%@\n%@ err=%@", i == 2 ? @"tolerant" : @"exact",
                      TimeText(times[i]), TimeText(actual), ImageStats(image), StatusError(error)] generation:gen];
        if (image) CGImageRelease(image);
    }
}

- (void)probeCover:(PHAsset *)asset size:(CGSize)size mode:(PHImageRequestOptionsDeliveryMode)mode
             label:(NSString *)label generation:(NSUInteger)gen {
    PHImageRequestOptions *opts = [PHImageRequestOptions new];
    opts.deliveryMode = mode;
    opts.networkAccessAllowed = NO;
    __block BOOL final = NO;
    PHImageManager *manager = PHImageManager.defaultManager;
    PHImageRequestID req = [manager requestImageForAsset:asset targetSize:size
        contentMode:PHImageContentModeAspectFit options:opts resultHandler:^(UIImage *image, NSDictionary *info) {
        NSString *signal = image.CGImage ? ImageStats(image.CGImage) : (image ? @"image object (no CGImage)" : @"nil");
        dispatch_async(dispatch_get_main_queue(), ^{
            if (self.generation != gen || final) return;
            BOOL degraded = [info[PHImageResultIsDegradedKey] boolValue];
            BOOL cancelled = [info[PHImageCancelledKey] boolValue];
            [self append:[NSString stringWithFormat:@"PhotoKit cover %@: %@ degraded=%@ cloud=%@ cancelled=%@ err=%@",
                          label, signal, FlagText(info[PHImageResultIsDegradedKey]), FlagText(info[PHImageResultIsInCloudKey]),
                          FlagText(info[PHImageCancelledKey]), StatusError(info[PHImageErrorKey])] generation:gen];
            // FastFormat promises a single result which may be degraded.
            if (mode == PHImageRequestOptionsDeliveryModeFastFormat || !degraded || cancelled || info[PHImageErrorKey]) final = YES;
        });
    }];
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 15 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        if (!final) {
            final = YES; [manager cancelImageRequest:req];
            [self append:[NSString stringWithFormat:@"PhotoKit cover %@: no final callback within 15s (cancelled request)", label] generation:gen];
        }
    });
}

- (void)probePhotoKit:(NSString *)identifier generation:(NSUInteger)gen {
    PHAuthorizationStatus auth = [PHPhotoLibrary authorizationStatusForAccessLevel:PHAccessLevelReadWrite];
    if (!identifier || (auth != PHAuthorizationStatusAuthorized && auth != PHAuthorizationStatusLimited)) {
        [self append:@"PhotoKit cover: unavailable until selected asset is readable; grant limited access and retry" generation:gen];
        return;
    }
    PHAsset *asset = [PHAsset fetchAssetsWithLocalIdentifiers:@[identifier] options:nil].firstObject;
    if (!asset) { [self append:@"PhotoKit: selected asset not visible in granted library access" generation:gen]; return; }
    [self append:[NSString stringWithFormat:@"PhotoKit: video=%d duration=%.3fs dimensions=%zux%zu",
                  asset.mediaType == PHAssetMediaTypeVideo, asset.duration, asset.pixelWidth, asset.pixelHeight] generation:gen];
    // Public resource inventory exposes original/edited media, not the internal
    // Photos thumbnail cache. Do not infer a missing derivative from this list.
    NSArray<PHAssetResource *> *resources = [PHAssetResource assetResourcesForAsset:asset];
    [self append:[NSString stringWithFormat:@"PhotoKit public resource count=%zu (not private derivative cache)", resources.count] generation:gen];
    for (NSUInteger i = 0; i < MIN((NSUInteger)8, resources.count); ++i) {
        PHAssetResource *r = resources[i];
        NSString *type = @"unknown", *size = @"unknown";
        if (@available(iOS 26.0, *)) type = r.contentType.identifier;
        else type = r.uniformTypeIdentifier;
        if (@available(iOS 27.0, *)) if (r.dataSize) size = r.dataSize.stringValue;
        [self append:[NSString stringWithFormat:@"resource[%zu] type=%ld UTI=%@ dimensions=%ldx%ld bytes=%@",
                      i, (long)r.type, type, (long)r.pixelWidth, (long)r.pixelHeight, size] generation:gen];
    }
    [self probeCover:asset size:CGSizeMake(256, 256) mode:PHImageRequestOptionsDeliveryModeHighQualityFormat label:@"high256" generation:gen];
    [self probeCover:asset size:CGSizeMake(128, 128) mode:PHImageRequestOptionsDeliveryModeFastFormat label:@"fast128" generation:gen];
    PHImageManager *manager = PHImageManager.defaultManager;
    PHVideoRequestOptions *vopts = [PHVideoRequestOptions new];
    vopts.version = PHVideoRequestOptionsVersionOriginal;
    vopts.deliveryMode = PHVideoRequestOptionsDeliveryModeHighQualityFormat;
    vopts.networkAccessAllowed = NO;
    __block BOOL assetFinal = NO;
    PHImageRequestID vreq = [manager requestAVAssetForVideo:asset options:vopts resultHandler:^(AVAsset *av, AVAudioMix *mix, NSDictionary *info) {
        (void)mix;
        dispatch_async(dispatch_get_main_queue(), ^{
            if (assetFinal || self.generation != gen) return;
            assetFinal = YES;
            [self append:[NSString stringWithFormat:@"PhotoKit original asset=%d cloud=%@ err=%@", av != nil,
                          FlagText(info[PHImageResultIsInCloudKey]), StatusError(info[PHImageErrorKey])] generation:gen];
            if (av) dispatch_async(self.worker, ^{ [self probeAsset:av name:@"PhotoKit original" generation:gen]; });
        });
    }];
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 15 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        if (!assetFinal) {
            assetFinal = YES; [manager cancelImageRequest:vreq];
            [self append:@"PhotoKit original: timeout (cancelled request)" generation:gen];
        }
    });
}

- (void)picker:(PHPickerViewController *)picker didFinishPicking:(NSArray<PHPickerResult *> *)results {
    [picker dismissViewControllerAnimated:YES completion:nil];
    PHPickerResult *result = results.firstObject;
    if (!result) return;
    NSUInteger gen = ++self.generation;
    self.report.text = @"开始：原生只读封面诊断\n";
    self.pickButton.enabled = NO;
    [self probePhotoKit:result.assetIdentifier generation:gen];
    // No default request for a provider file: even a native PHPicker request
    // could fetch an iCloud-backed selected representation. PhotoKit requests
    // above explicitly disallow network access. The user can opt in to the
    // independent picker-file comparison for a known local recording.
    if (!self.comparePickerFile.on) {
        [self append:@"PHPicker file comparison disabled (default local-only PhotoKit probe)" generation:gen];
        self.pickButton.enabled = YES;
        return;
    }
    // The provider's file URL is only valid during the completion handler.
    // Copy just the user-selected short video into the app's temporary folder,
    // then remove it after the test. Do not block the UI with AVFoundation work.
    __block BOOL pickerDone = NO;
    NSProgress *progress = [result.itemProvider loadFileRepresentationForTypeIdentifier:UTTypeMovie.identifier
        completionHandler:^(NSURL *url, NSError *err) {
        NSURL *tmp = nil;
        if (url) {
            NSNumber *size = nil;
            [url getResourceValue:&size forKey:NSURLFileSizeKey error:nil];
            if (size && size.unsignedLongLongValue <= 512ULL * 1024 * 1024) {
                NSURL *dir = [NSURL fileURLWithPath:NSTemporaryDirectory() isDirectory:YES];
                NSString *filename = [NSString stringWithFormat:@"cover-probe-%@.mov", NSUUID.UUID.UUIDString];
                tmp = [dir URLByAppendingPathComponent:filename];
                if (![NSFileManager.defaultManager copyItemAtURL:url toURL:tmp error:&err]) tmp = nil;
            } else [self append:@"PHPicker: select a short recording (maximum 512 MiB)" generation:gen];
        }
        dispatch_async(dispatch_get_main_queue(), ^{
            if (pickerDone || self.generation != gen) {
                if (tmp) [NSFileManager.defaultManager removeItemAtURL:tmp error:nil];
                return;
            }
            pickerDone = YES;
            if (!tmp) {
                [self append:[NSString stringWithFormat:@"PHPicker file unavailable err=%@", StatusError(err)] generation:gen];
                self.pickButton.enabled = YES;
                return;
            }
            dispatch_async(self.worker, ^{
                @try {
                    [self probeAsset:[AVURLAsset URLAssetWithURL:tmp options:nil] name:@"PHPicker native current file" generation:gen];
                } @finally {
                    [NSFileManager.defaultManager removeItemAtURL:tmp error:nil];
                    dispatch_async(dispatch_get_main_queue(), ^{
                        if (self.generation == gen) {
                            self.pickButton.enabled = YES;
                            [self append:@"PHPicker pass complete (PhotoKit may still be running)" generation:gen];
                        }
                    });
                }
            });
        });
    }];
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 30 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        if (!pickerDone) {
            pickerDone = YES;
            [progress cancel];
            if (self.generation == gen) self.pickButton.enabled = YES;
            [self append:@"PHPicker file request timeout (cancelled)" generation:gen];
        }
    });
}
@end

@interface ProbeApp : UIResponder <UIApplicationDelegate>
@property(nonatomic, strong) UIWindow *window;
@end
@implementation ProbeApp
- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)options {
    (void)application; (void)options;
    return YES;
}
@end

@interface ProbeScene : UIResponder <UIWindowSceneDelegate>
@property(nonatomic, strong) UIWindow *window;
@end
@implementation ProbeScene
- (void)scene:(UIScene *)scene willConnectToSession:(UISceneSession *)session options:(UISceneConnectionOptions *)options {
    (void)session; (void)options;
    if (![scene isKindOfClass:UIWindowScene.class]) return;
    self.window = [[UIWindow alloc] initWithWindowScene:(UIWindowScene *)scene];
    self.window.rootViewController = [ProbeController new];
    [self.window makeKeyAndVisible];
}
@end

int main(int argc, char *argv[]) {
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, NSStringFromClass(ProbeApp.class)); }
}
