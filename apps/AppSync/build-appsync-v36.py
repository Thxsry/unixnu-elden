#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build isolated appsync/out-24b156-v36 (Round 36 Camera P3 End-to-End Hardening):
  - Strictly READ-ONLY against out-24b156-v34/, out-24b156-v35/, out-24b156-v35b/, and UniXNU-upstream/*.
  - Inherits ALL Round 35b stock cleanups verbatim:
      * UniXNUAppSync.dylib WITHOUT EldenDisplayCompat.m (optional --no-backboardd-inject)
      * Stock com.apple.prngseedd.plist & com.apple.filesystems.fskitd.plist preserved untouched
      * ONLY 1 stock launchd modification (com.apple.BlueTool -> /usr/libexec/elden-bluetool)
      * ONLY 3 added daemons (org.unixnu.appinstd, org.unixnu.wifi.supplicant, com.apple.cmio.eldencamassistant)
      * Hardened unixnu-appinstd bearer token auth (no /token leak, token=REDACTED on persistent boots)
      * Truthful audit metadata in appsync-overlay.json and strict 4K SHA-256 verification on every Mach-O.
  - Round 36 Camera P3 fixes (ZERO Apple binary patching):
      * Compiles & 4K-signs updated R36 /usr/libexec/EldenCamAssistant (-Wall -Wextra -Werror):
        - Atomic cross-sensor hardware mutex across Rear S5KJNS / Front GC08A8 streams
        - IOSurface-backed NV12 CVPixelBufferPool with explicit ITU-R 709/601 CVBuffer attachments
        - Continuous 15-30 fps frame-duration range & setStreamProperties support
        - Clean Rear (position=1, hasWide=YES, defaultInput=YES) vs Front (position=2, hasWide=NO, defaultInput=NO)
      * Hardens /usr/libexec/unixnu-appinstd /cam/devices & /cam/avcapture:
        - 2 MB HTTP worker pthread stack size (vs 512 KB default)
        - Full @try / @catch around handleCamDevices & handleCamAvCapture (NEVER aborts daemon)
        - Preflights [AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeVideo] (prompt_policy=Never)
          BEFORE AVCaptureDeviceInput creation, preventing tccd's ___TCC_CRASHING_DUE_TO_PRIVACY_VIOLATION__
          SIGABRT when TCC returns NotDetermined for a bare Mach-O daemon
        - Sets sessionPreset = AVCaptureSessionPresetInputPriority BEFORE canAddInput: so 1020x768/816x612
          streams are not rejected by default AVCaptureSessionPresetHigh
        - Selects supported pixel format dynamically (32BGRA preferred, NV12 420f/420v fallback with full
          YCbCr->RGBA conversion in EldenAvFrameGrabber)
        - Observes AVCaptureSessionRuntimeErrorNotification & AVCaptureSessionWasInterruptedNotification
          and surfaces exact interruption/error diagnostics in HTTP JSON + /dev/console
        - Grants complete legitimate camera capture entitlements (com.apple.private.tcc.allow,
          com.apple.security.device.camera, com.apple.private.avfoundation.capture.allow,
          com.apple.private.avfoundation.background-camera-access,
          com.apple.private.avfoundation.capture.nonstandard-client.allow,
          com.apple.private.avfoundation.capture.nonstandard-client.allowed-media-types=['vide'],
          plus com.apple.tccd / com.apple.tccd.system mach-lookup).
"""
from __future__ import annotations

import argparse
import os
import hashlib
import importlib.util
import json
import plistlib
import re
import shutil
import subprocess
import tempfile
from pathlib import Path

PROJECT = Path(os.environ.get('ELDEN_PROJECT_ROOT', str(Path(__file__).resolve().parents[2])))
UPSTREAM_APPSYNC = PROJECT / 'UniXNU-upstream/scripts/appsync'
APPSYNC = PROJECT / 'artifacts/24b156/appsync'
CAM_P3 = PROJECT / 'artifacts/24b156/camera-p3'
SRC_OUT = APPSYNC / 'out-24b156-v34'
DEFAULT_DST_OUT = APPSYNC / 'out-24b156-v36'
DEFAULT_STOCK_LAUNCHD = Path(os.environ.get('ELDEN_OS_ROOT', '/tmp/elden-24b156-os')) / 'System/Library/xpc/launchd.plist'
STOCK_LAUNCHD_SHA256 = 'f6c0980a7a10fdb284244fe79dd5e22cf608ce262aebed3f0075baf5bc3fae57'
RC4_PATCH = PROJECT / 'artifacts/24b156/elden-boot-app-v2/patches/0001-appinstd-haptics-and-hwstatus.patch'
MACHO_MAGICS = (b'\xcf\xfa\xed\xfe', b'\xca\xfe\xba\xbe', b'\xca\xfe\xba\xbf')
PROTECTED_DIRS = (
    APPSYNC / 'out-24b156-v34',
    APPSYNC / 'out-24b156-v35',
    APPSYNC / 'out-24b156-v35b',
)


def sha256(p: Path) -> str:
    return hashlib.sha256(p.read_bytes()).hexdigest()


def run(cmd, capture=False, **kw):
    return subprocess.run([str(x) for x in cmd], check=True, capture_output=capture, text=capture, **kw)


def load_enhancer(script: Path, attr: str):
    spec = importlib.util.spec_from_file_location(script.stem.replace('-', '_'), script)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return getattr(mod, attr)


def codesign_details(path: Path, detached: Path | None = None, verify: bool = True) -> dict:
    vcmd = ['codesign', '--verify', '--strict']
    dcmd = ['codesign', '-d', '--verbose=4']
    if detached is not None:
        vcmd += ['--detached', str(detached)]
        dcmd += ['--detached', str(detached)]
    vcmd.append(str(path))
    dcmd.append(str(path))
    if verify:
        run(vcmd)
    det = run(dcmd, capture=True).stderr
    assert re.search(r'^Page size=4096$', det, re.M), det
    assert re.search(r'^Hash type=sha256', det, re.M), det
    return {
        'cdhash': re.search(r'^CDHash=([a-f0-9]{40})$', det, re.M)[1],
        'identifier': re.search(r'^Identifier=(.+)$', det, re.M)[1],
    }


def apply_v36_avcapture_hardening(src: str) -> str:
    # 1. Bump HTTP worker pthread stack size to 2 MB (AVCaptureSession + CMCapture XPC + ImageIO JPEG).
    old_attr = '            pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);'
    new_attr = (
        '            pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);\n'
        '            pthread_attr_setstacksize(&attr, 2u * 1024u * 1024u);'
    )
    assert src.count(old_attr) == 1, 'pthread_attr_setdetachstate anchor not found'
    src = src.replace(old_attr, new_attr, 1)

    # 2. Replace handleCamDevices + EldenAvFrameGrabber + handleCamAvCapture with hardened R36 implementation.
    start_marker = 'static void handleCamDevices(int fd) {'
    end_marker = '    camSendJpegWithHeaders(fd, grabber.jpegData, extra);\n}'
    i0 = src.find(start_marker)
    i1 = src.find(end_marker)
    assert i0 != -1 and i1 != -1 and i1 > i0, 'v35 camera handler block anchors not found'
    i1 += len(end_marker)

    r36_cam_block = r'''static NSString *camAuthStatusName(AVAuthorizationStatus st) {
    switch (st) {
        case AVAuthorizationStatusNotDetermined: return @"not_determined";
        case AVAuthorizationStatusRestricted:    return @"restricted";
        case AVAuthorizationStatusDenied:        return @"denied";
        case AVAuthorizationStatusAuthorized:    return @"authorized";
    }
    return @"unknown";
}

static NSString *camFourCCString(OSType fmt) {
    char s[5] = {
        (char)((fmt >> 24) & 0xff),
        (char)((fmt >> 16) & 0xff),
        (char)((fmt >> 8)  & 0xff),
        (char)(fmt & 0xff),
        0,
    };
    for (int i = 0; i < 4; ++i) {
        if ((unsigned char)s[i] < 0x20 || (unsigned char)s[i] > 0x7e) {
            return [NSString stringWithFormat:@"0x%08x", (unsigned)fmt];
        }
    }
    return [NSString stringWithUTF8String:s];
}

static int camReadHvVmmPresent(void) {
    int v = -1;
    size_t sz = sizeof(v);
    if (sysctlbyname("kern.hv_vmm_present", &v, &sz, NULL, 0) != 0) return -1;
    return v;
}

static void handleCamDevices(int fd) {
    @try {
        AVAuthorizationStatus auth = [AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeVideo];
        NSArray<AVCaptureDevice *> *devs = camDiscoverAllDevices();
        NSMutableArray *list = [NSMutableArray arrayWithCapacity:devs.count];
        for (AVCaptureDevice *d in devs) {
            NSMutableArray *fmts = [NSMutableArray array];
            for (AVCaptureDeviceFormat *f in d.formats) {
                CMVideoDimensions dim = CMVideoFormatDescriptionGetDimensions(f.formatDescription);
                [fmts addObject:[NSString stringWithFormat:@"%dx%d", dim.width, dim.height]];
            }
            [list addObject:@{
                @"uniqueID": d.uniqueID ?: @"",
                @"localizedName": d.localizedName ?: @"",
                @"modelID": d.modelID ?: @"",
                @"deviceType": d.deviceType ?: @"",
                @"position": @(d.position),
                @"connected": @(d.connected),
                @"formats": fmts,
            }];
        }
        NSString *prefName = @"";
        if (@available(iOS 17.0, *)) {
            prefName = AVCaptureDevice.systemPreferredCamera.localizedName ?: @"";
        }
        sendJson(fd, 200, "OK", @{
            @"ok": @YES,
            @"count": @(list.count),
            @"systemPreferred": prefName,
            @"authStatus": @(auth),
            @"authStatusName": camAuthStatusName(auth),
            @"hvVmmPresent": @(camReadHvVmmPresent()),
            @"devices": list,
            @"kernel": camReadKernelStatus(),
        });
    } @catch (NSException *ex) {
        consoleLog("APPINSTD-CAM: /cam/devices exception %s: %s",
                   ex.name.UTF8String ?: "?", ex.reason.UTF8String ?: "?");
        sendJson(fd, 500, "Internal Server Error", @{
            @"ok": @NO,
            @"error": @"avcapture_devices_exception",
            @"exception": ex.name ?: @"",
            @"reason": ex.reason ?: @"",
        });
    }
}

@interface EldenAvFrameGrabber : NSObject <AVCaptureVideoDataOutputSampleBufferDelegate>
@property (nonatomic, assign) int targetFrame;
@property (nonatomic, assign) int frameCount;
@property (nonatomic, assign) uint32_t width;
@property (nonatomic, assign) uint32_t height;
@property (nonatomic, assign) OSType pixelFormat;
@property (nonatomic, assign) BOOL iosurfaceBacked;
@property (nonatomic, strong) NSData *jpegData;
@property (nonatomic, strong) dispatch_semaphore_t doneSem;
@property (nonatomic, assign) BOOL finished;
@end

@implementation EldenAvFrameGrabber
- (void)captureOutput:(AVCaptureOutput *)output
didOutputSampleBuffer:(CMSampleBufferRef)sampleBuffer
       fromConnection:(AVCaptureConnection *)connection {
    (void)output; (void)connection;
    if (self.finished) return;
    self.frameCount++;
    if (self.frameCount < self.targetFrame) return;
    CVImageBufferRef ib = CMSampleBufferGetImageBuffer(sampleBuffer);
    if (!ib) return;

    OSType fmt = CVPixelBufferGetPixelFormatType(ib);
    self.pixelFormat = fmt;
    self.iosurfaceBacked = (CVPixelBufferGetIOSurface(ib) != NULL);

    CVPixelBufferLockBaseAddress(ib, kCVPixelBufferLock_ReadOnly);
    uint32_t w = (uint32_t)CVPixelBufferGetWidth(ib);
    uint32_t h = (uint32_t)CVPixelBufferGetHeight(ib);
    if (w > 0 && h > 0) {
        uint8_t *tight = (uint8_t *)malloc((size_t)w * (size_t)h * 4u);
        if (tight) {
            BOOL encoded = NO;
            if (fmt == kCVPixelFormatType_32BGRA) {
                size_t bpr = CVPixelBufferGetBytesPerRow(ib);
                const uint8_t *base = (const uint8_t *)CVPixelBufferGetBaseAddress(ib);
                if (base && bpr >= (size_t)w * 4u) {
                    for (uint32_t y = 0; y < h; ++y) {
                        memcpy(tight + (size_t)y * w * 4u, base + (size_t)y * bpr, (size_t)w * 4u);
                    }
                    self.jpegData = camEncodeRgbaToJpeg(tight, w, h, YES, 0.88);
                    encoded = (self.jpegData.length > 0);
                }
            } else if (fmt == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange ||
                       fmt == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange) {
                const uint8_t *yPlane = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(ib, 0);
                const uint8_t *uvPlane = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(ib, 1);
                size_t yStride = CVPixelBufferGetBytesPerRowOfPlane(ib, 0);
                size_t uvStride = CVPixelBufferGetBytesPerRowOfPlane(ib, 1);
                if (yPlane && uvPlane && yStride >= w && uvStride >= w) {
                    BOOL fullRange = (fmt == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange);
                    for (uint32_t y = 0; y < h; ++y) {
                        const uint8_t *yp = yPlane + (size_t)y * yStride;
                        const uint8_t *uvp = uvPlane + (size_t)(y >> 1) * uvStride;
                        uint8_t *dst = tight + (size_t)y * w * 4u;
                        for (uint32_t x = 0; x < w; ++x) {
                            int Y = yp[x];
                            int Cb = (int)uvp[(x & ~1u)] - 128;
                            int Cr = (int)uvp[(x & ~1u) + 1u] - 128;
                            int yScaled = fullRange ? (Y * 256) : (((Y > 16 ? Y - 16 : 0) * 298));
                            int r = (yScaled + 359 * Cr + 128) >> 8;
                            int g = (yScaled - 88 * Cb - 183 * Cr + 128) >> 8;
                            int b = (yScaled + 454 * Cb + 128) >> 8;
                            dst[x * 4u + 0u] = (uint8_t)(r < 0 ? 0 : (r > 255 ? 255 : r));
                            dst[x * 4u + 1u] = (uint8_t)(g < 0 ? 0 : (g > 255 ? 255 : g));
                            dst[x * 4u + 2u] = (uint8_t)(b < 0 ? 0 : (b > 255 ? 255 : b));
                            dst[x * 4u + 3u] = 255u;
                        }
                    }
                    self.jpegData = camEncodeRgbaToJpeg(tight, w, h, NO, 0.88);
                    encoded = (self.jpegData.length > 0);
                }
            }
            if (encoded) {
                self.width = w;
                self.height = h;
            }
            free(tight);
        }
    }
    CVPixelBufferUnlockBaseAddress(ib, kCVPixelBufferLock_ReadOnly);
    self.finished = YES;
    dispatch_semaphore_signal(self.doneSem);
}
@end

static void handleCamAvCapture(int fd, NSString *query) {
    id obsErr = nil;
    id obsInt = nil;
    id obsStart = nil;
    AVCaptureSession *session = nil;
    @try {
        NSString *sensor = queryParam(query, @"sensor");
        if (![sensor isEqualToString:@"front"]) sensor = @"rear";
        NSString *tParam = queryParam(query, @"timeout");
        double timeoutSec = tParam.length ? tParam.doubleValue : 6.0;
        if (timeoutSec < 2.0) timeoutSec = 2.0;
        if (timeoutSec > 15.0) timeoutSec = 15.0;
        BOOL forcePrompt = [queryParam(query, @"force_prompt") isEqualToString:@"1"];

        // 1. Safe TCC preflight (prompt_policy = Never) BEFORE AVCaptureDeviceInput creation so a bare Mach-O
        //    daemon NEVER triggers tccd's ___TCC_CRASHING_DUE_TO_PRIVACY_VIOLATION__ SIGABRT!
        AVAuthorizationStatus auth = [AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeVideo];
        NSBundle *mainBundle = [NSBundle mainBundle];
        NSString *bundleID = mainBundle.bundleIdentifier ?: @"";
        NSString *usageDesc = [mainBundle objectForInfoDictionaryKey:@"NSCameraUsageDescription"] ?: @"";

        NSArray<AVCaptureDevice *> *devs = camDiscoverAllDevices();
        consoleLog("APPINSTD-CAM: /cam/avcapture sensor=%s auth=%ld(%s) devs=%lu bid=%s usage=%d",
                   sensor.UTF8String, (long)auth, camAuthStatusName(auth).UTF8String,
                   (unsigned long)devs.count, bundleID.UTF8String, usageDesc.length > 0 ? 1 : 0);

        AVCaptureDevice *chosen = nil;
        BOOL wantFront = [sensor isEqualToString:@"front"];
        AVCaptureDevicePosition wantPos = wantFront ? AVCaptureDevicePositionFront : AVCaptureDevicePositionBack;
        int wantW = wantFront ? 816 : 1020;
        for (AVCaptureDevice *d in devs) {
            if (d.position == wantPos) {
                for (AVCaptureDeviceFormat *f in d.formats) {
                    if (CMVideoFormatDescriptionGetDimensions(f.formatDescription).width == wantW) {
                        chosen = d; break;
                    }
                }
                if (chosen) break;
            }
        }
        if (!chosen) {
            for (AVCaptureDevice *d in devs) {
                for (AVCaptureDeviceFormat *f in d.formats) {
                    if (CMVideoFormatDescriptionGetDimensions(f.formatDescription).width == wantW) {
                        chosen = d; break;
                    }
                }
                if (chosen) break;
            }
        }
        if (!chosen) chosen = devs.firstObject;
        if (!chosen) {
            sendJson(fd, 404, "Not Found", @{
                @"ok": @NO,
                @"error": @"no_avcapture_devices",
                @"authStatus": @(auth),
                @"authStatusName": camAuthStatusName(auth),
                @"kernel": camReadKernelStatus(),
            });
            return;
        }

        if (auth != AVAuthorizationStatusAuthorized && !forcePrompt) {
            consoleLog("APPINSTD-CAM: refusing deviceInputWithDevice to avoid tccd privacy SIGABRT (auth=%ld/%s)",
                       (long)auth, camAuthStatusName(auth).UTF8String);
            sendJson(fd, 403, "Forbidden", @{
                @"ok": @NO,
                @"error": @"tcc_not_authorized",
                @"authStatus": @(auth),
                @"authStatusName": camAuthStatusName(auth),
                @"bundleID": bundleID,
                @"hasInfoPlistUsageDesc": @(usageDesc.length > 0),
                @"device": chosen.localizedName ?: @"",
                @"uniqueID": chosen.uniqueID ?: @"",
                @"position": @(chosen.position),
                @"deviceType": chosen.deviceType ?: @"",
                @"kernel": camReadKernelStatus(),
            });
            return;
        }

        NSError *err = nil;
        AVCaptureDeviceInput *input = [AVCaptureDeviceInput deviceInputWithDevice:chosen error:&err];
        if (!input) {
            consoleLog("APPINSTD-CAM: deviceInputWithDevice failed: %s (code=%ld)",
                       err.localizedDescription.UTF8String ?: "?", (long)err.code);
            sendJson(fd, 500, "Internal Server Error", @{
                @"ok": @NO,
                @"error": @"input_failed",
                @"detail": err.localizedDescription ?: @"?",
                @"code": @(err.code),
                @"authStatus": @(auth),
                @"device": chosen.localizedName ?: @"",
                @"uniqueID": chosen.uniqueID ?: @"",
            });
            return;
        }

        // Select matching native stream format when possible before session commit.
        AVCaptureDeviceFormat *targetFmt = nil;
        for (AVCaptureDeviceFormat *f in chosen.formats) {
            if (CMVideoFormatDescriptionGetDimensions(f.formatDescription).width == wantW) {
                targetFmt = f;
                break;
            }
        }
        if (targetFmt) {
            NSError *lockErr = nil;
            if ([chosen lockForConfiguration:&lockErr]) {
                chosen.activeFormat = targetFmt;
                [chosen unlockForConfiguration];
            } else {
                consoleLog("APPINSTD-CAM: lockForConfiguration warning: %s",
                           lockErr.localizedDescription.UTF8String ?: "?");
            }
        }

        session = [[AVCaptureSession alloc] init];
        __block BOOL didStart = NO;
        __block BOOL interrupted = NO;
        __block NSInteger interruptionReason = -1;
        __block NSString *runtimeErrorStr = @"";
        __block NSInteger runtimeErrorCode = 0;

        NSNotificationCenter *nc = [NSNotificationCenter defaultCenter];
        obsStart = [nc addObserverForName:AVCaptureSessionDidStartRunningNotification
                                   object:session
                                    queue:nil
                               usingBlock:^(NSNotification *note) {
            (void)note;
            didStart = YES;
        }];
        obsErr = [nc addObserverForName:AVCaptureSessionRuntimeErrorNotification
                                 object:session
                                  queue:nil
                             usingBlock:^(NSNotification *note) {
            NSError *re = note.userInfo[AVCaptureSessionErrorKey];
            runtimeErrorStr = re.localizedDescription ?: @"runtime_error";
            runtimeErrorCode = re.code;
            consoleLog("APPINSTD-CAM: session runtime error code=%ld: %s",
                       (long)re.code, runtimeErrorStr.UTF8String);
        }];
        obsInt = [nc addObserverForName:AVCaptureSessionWasInterruptedNotification
                                 object:session
                                  queue:nil
                             usingBlock:^(NSNotification *note) {
            interrupted = YES;
            NSNumber *r = note.userInfo[AVCaptureSessionInterruptionReasonKey];
            interruptionReason = r ? r.integerValue : -1;
            consoleLog("APPINSTD-CAM: session interrupted reason=%ld", (long)interruptionReason);
        }];

        [session beginConfiguration];
        // Critical: default AVCaptureSessionPresetHigh rejects non-High CMIOExtension streams in
        // -[AVCaptureSession _canAddInput:failureReason:]; InputPriority unconditionally succeeds.
        session.sessionPreset = AVCaptureSessionPresetInputPriority;

        if (![session canAddInput:input]) {
            [session commitConfiguration];
            consoleLog("APPINSTD-CAM: canAddInput returned NO for %s (%s)",
                       chosen.localizedName.UTF8String ?: "?", chosen.uniqueID.UTF8String ?: "?");
            sendJson(fd, 500, "Internal Server Error", @{
                @"ok": @NO,
                @"error": @"cannot_add_input",
                @"device": chosen.localizedName ?: @"",
                @"uniqueID": chosen.uniqueID ?: @"",
                @"position": @(chosen.position),
                @"deviceType": chosen.deviceType ?: @"",
            });
            return;
        }
        [session addInput:input];

        AVCaptureVideoDataOutput *output = [[AVCaptureVideoDataOutput alloc] init];
        NSArray<NSNumber *> *availFmts = output.availableVideoCVPixelFormatTypes;
        NSNumber *chosenFmtNum = nil;
        for (NSNumber *cand in @[
            @(kCVPixelFormatType_32BGRA),
            @(kCVPixelFormatType_420YpCbCr8BiPlanarFullRange),
            @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange),
        ]) {
            if ([availFmts containsObject:cand]) {
                chosenFmtNum = cand;
                break;
            }
        }
        if (chosenFmtNum) {
            output.videoSettings = @{ (id)kCVPixelBufferPixelFormatTypeKey: chosenFmtNum };
        }
        output.alwaysDiscardsLateVideoFrames = YES;

        EldenAvFrameGrabber *grabber = [[EldenAvFrameGrabber alloc] init];
        grabber.targetFrame = 8;
        grabber.doneSem = dispatch_semaphore_create(0);
        dispatch_queue_t dq = dispatch_queue_create("org.unixnu.appinstd.avcam", DISPATCH_QUEUE_SERIAL);
        [output setSampleBufferDelegate:grabber queue:dq];
        if (![session canAddOutput:output]) {
            [session commitConfiguration];
            consoleLog("APPINSTD-CAM: canAddOutput returned NO");
            sendJson(fd, 500, "Internal Server Error", @{
                @"ok": @NO,
                @"error": @"cannot_add_output",
                @"device": chosen.localizedName ?: @"",
            });
            return;
        }
        [session addOutput:output];
        [session commitConfiguration];

        [session startRunning];
        long waitRc = dispatch_semaphore_wait(
            grabber.doneSem,
            dispatch_time(DISPATCH_TIME_NOW, (int64_t)(timeoutSec * NSEC_PER_SEC)));
        BOOL wasRunning = session.isRunning;
        [session stopRunning];

        if (waitRc != 0 || !grabber.jpegData.length) {
            consoleLog("APPINSTD-CAM: timeout/no-frames sensor=%s frames=%d running=%d didStart=%d int=%d(%ld) err=%ld",
                       sensor.UTF8String, grabber.frameCount, wasRunning ? 1 : 0, didStart ? 1 : 0,
                       interrupted ? 1 : 0, (long)interruptionReason, (long)runtimeErrorCode);
            sendJson(fd, 504, "Gateway Timeout", @{
                @"ok": @NO,
                @"error": interrupted ? @"avcapture_interrupted" : @"avcapture_timeout",
                @"device": chosen.localizedName ?: @"",
                @"uniqueID": chosen.uniqueID ?: @"",
                @"position": @(chosen.position),
                @"deviceType": chosen.deviceType ?: @"",
                @"authStatus": @(auth),
                @"authStatusName": camAuthStatusName(auth),
                @"frames": @(grabber.frameCount),
                @"running": @(wasRunning),
                @"didStart": @(didStart),
                @"interrupted": @(interrupted),
                @"interruptionReason": @(interruptionReason),
                @"runtimeError": runtimeErrorStr ?: @"",
                @"runtimeErrorCode": @(runtimeErrorCode),
                @"pixelFormat": chosenFmtNum ? camFourCCString((OSType)chosenFmtNum.unsignedIntValue) : @"default",
                @"kernel": camReadKernelStatus(),
            });
            return;
        }

        NSString *fmtStr = camFourCCString(grabber.pixelFormat);
        consoleLog("APPINSTD-CAM: OK sensor=%s frames=%d size=%ux%u fmt=%s iosurf=%d",
                   sensor.UTF8String, grabber.frameCount, grabber.width, grabber.height,
                   fmtStr.UTF8String, grabber.iosurfaceBacked ? 1 : 0);
        NSString *extra = [NSString stringWithFormat:
            @"X-AvCapture-Device: %@\r\nX-AvCapture-UniqueID: %@\r\nX-AvCapture-Frames: %d\r\nX-AvCapture-Size: %ux%u\r\nX-AvCapture-PixelFormat: %@\r\nX-AvCapture-IOSurface: %d\r\n",
            chosen.localizedName ?: @"", chosen.uniqueID ?: @"",
            grabber.frameCount, grabber.width, grabber.height,
            fmtStr, grabber.iosurfaceBacked ? 1 : 0];
        camSendJpegWithHeaders(fd, grabber.jpegData, extra);
    } @catch (NSException *ex) {
        consoleLog("APPINSTD-CAM: /cam/avcapture exception %s: %s",
                   ex.name.UTF8String ?: "?", ex.reason.UTF8String ?: "?");
        sendJson(fd, 500, "Internal Server Error", @{
            @"ok": @NO,
            @"error": @"avcapture_exception",
            @"exception": ex.name ?: @"",
            @"reason": ex.reason ?: @"",
        });
    } @finally {
        NSNotificationCenter *nc = [NSNotificationCenter defaultCenter];
        if (obsStart) [nc removeObserver:obsStart];
        if (obsErr) [nc removeObserver:obsErr];
        if (obsInt) [nc removeObserver:obsInt];
        if (session && session.isRunning) {
            @try { [session stopRunning]; } @catch (NSException *e) { (void)e; }
        }
    }
}'''
    src = src[:i0] + r36_cam_block + src[i1:]
    assert 'AVCaptureSessionPresetInputPriority' in src
    assert 'tcc_not_authorized' in src
    assert 'AVCaptureSessionWasInterruptedNotification' in src
    return src


def build_clean_launchd_plist(
    stock_plist_path: Path,
    daemons_dir: Path,
    dst_plist: Path,
    dst_sig: Path,
) -> tuple[dict, dict]:
    """Construct minimal xpc/launchd.plist from stock 24B156 launchd.plist and return (sig_details, merge_report)."""
    stock_raw = stock_plist_path.read_bytes()
    stock_sha = hashlib.sha256(stock_raw).hexdigest()
    assert stock_sha == STOCK_LAUNCHD_SHA256, (
        f'Stock launchd.plist SHA-256 mismatch: got {stock_sha}, expected {STOCK_LAUNCHD_SHA256}'
    )
    stock = plistlib.loads(stock_raw)
    merged = plistlib.loads(stock_raw)
    jobs = merged['LaunchDaemons']

    prng_key = '/System/Library/LaunchDaemons/com.apple.prngseedd.plist'
    fskit_key = '/System/Library/LaunchDaemons/com.apple.filesystems.fskitd.plist'
    assert prng_key in jobs, f'{prng_key} missing from stock launchd.plist'
    assert fskit_key in jobs, f'{fskit_key} missing from stock launchd.plist'

    bt_key = '/System/Library/LaunchDaemons/com.apple.BlueTool.plist'
    assert bt_key in jobs, f'{bt_key} missing from stock launchd.plist'
    bt_before = dict(jobs[bt_key])
    bt_changes = {
        'ProgramArguments': ['/usr/libexec/elden-bluetool'],
        'UserName': 'root',
        'EnablePressuredExit': False,
        'EnableTransactions': True,
        'ThrottleInterval': 3,
    }
    jobs[bt_key].update(bt_changes)

    daemon_files = [
        'org.unixnu.appinstd.plist',
        'org.unixnu.wifi.supplicant.plist',
        'com.apple.cmio.eldencamassistant.plist',
    ]
    added_jobs = []
    for fname in daemon_files:
        p = daemons_dir / fname
        assert p.is_file(), f'missing daemon plist {p}'
        key = '/System/Library/LaunchDaemons/' + fname
        assert key not in stock['LaunchDaemons'], f'unexpected collision with stock key {key}'
        jobs[key] = plistlib.loads(p.read_bytes())
        added_jobs.append(key)

    dst_plist.write_bytes(plistlib.dumps(merged, fmt=plistlib.FMT_XML, sort_keys=False))
    run(['plutil', '-convert', 'binary1', dst_plist])
    loaded = plistlib.loads(dst_plist.read_bytes())
    assert loaded == merged, 'launchd.plist binary1 round-trip mismatch!'

    for top_k in set(stock.keys()) | set(loaded.keys()):
        if top_k != 'LaunchDaemons':
            assert loaded[top_k] == stock[top_k], f'top-level key {top_k} drifted from stock!'
    sk = set(stock['LaunchDaemons'].keys())
    lk = set(loaded['LaunchDaemons'].keys())
    assert lk - sk == set(added_jobs), f'unexpected added LaunchDaemons: {lk - sk}'
    assert sk - lk == set(), f'unexpected removed stock LaunchDaemons: {sk - lk}'
    modified = sorted(k for k in sk if loaded['LaunchDaemons'][k] != stock['LaunchDaemons'][k])
    assert modified == [bt_key], f'unexpected modified stock LaunchDaemons: {modified}'
    assert loaded['LaunchDaemons'][prng_key] == stock['LaunchDaemons'][prng_key]
    assert loaded['LaunchDaemons'][fskit_key] == stock['LaunchDaemons'][fskit_key]

    run([
        'codesign', '--force', '--sign', '-', '--pagesize', '4096',
        '--digest-algorithm', 'sha256', '--timestamp=none',
        '--identifier', 'org.unixnu.wifi.launchd-cache',
        '--detached', dst_sig, dst_plist,
    ])
    sig_details = codesign_details(dst_plist, detached=dst_sig)

    merge_report = {
        'source_sha256': stock_sha,
        'output_sha256': sha256(dst_plist),
        'original_jobs': len(stock['LaunchDaemons']),
        'added_jobs': added_jobs,
        'removed_stock_entries': [],
        'original_entries_preserved': False,
        'modified_stock_entries': [
            {
                'key': bt_key,
                'label': 'com.apple.BlueTool',
                'program_before': bt_before.get('ProgramArguments'),
                'program_after': bt_changes['ProgramArguments'],
                'changes': bt_changes,
            },
        ],
        'job_environment': {},
        'job_overrides': {
            'com.apple.BlueTool': bt_changes,
        },
        'serializer': 'Apple plutil binary1',
    }
    return sig_details, merge_report


def verify_all_outputs(dst_out: Path, meta: dict, no_backboardd_inject: bool) -> None:
    for group_name, group in (
        ('appsync_entries', meta['appsync_entries']),
        ('wifi_xpc_override', meta['wifi_xpc_override']['entries']),
    ):
        for item in group:
            fp = dst_out / item['rel']
            assert fp.is_file(), f'[{group_name}] missing file: {fp}'
            assert fp.stat().st_size == item['bytes'], f'[{group_name}] size mismatch: {fp}'
            assert sha256(fp) == item['sha256'], f'[{group_name}] sha256 mismatch: {fp}'

    stock_sounds_bundle = Path(os.environ.get('ELDEN_OS_ROOT', '/tmp/elden-24b156-os')) / 'System/Library/PreferenceBundles/SoundsAndHaptics.bundle'
    for rel, finfo in meta['files'].items():
        fp = dst_out / rel
        assert fp.is_file(), f'missing signed file: {fp}'
        if rel == 'sounds-haptics/SoundsAndHaptics':
            det = codesign_details(fp, verify=False)
            if stock_sounds_bundle.is_dir():
                with tempfile.TemporaryDirectory(prefix='elden-sh-verify-') as sh_tmp:
                    stage = Path(sh_tmp) / 'SoundsAndHaptics.bundle'
                    shutil.copytree(stock_sounds_bundle, stage)
                    shutil.copy2(dst_out / 'sounds-haptics/SoundsAndHaptics', stage / 'SoundsAndHaptics')
                    shutil.copy2(dst_out / 'sounds-haptics/EldenHapticsSettings.dylib', stage / 'EldenHapticsSettings.dylib')
                    shutil.copy2(dst_out / 'sounds-haptics/_CodeSignature/CodeResources', stage / '_CodeSignature/CodeResources')
                    run(['codesign', '--verify', '--strict', stage])
        else:
            det = codesign_details(fp)
        assert det['cdhash'] == finfo['cdhash'], f'CDHash mismatch for {rel}: {det} vs {finfo}'
        assert det['identifier'] == finfo['identifier'], f'Identifier mismatch for {rel}'
        assert fp.stat().st_size == finfo['bytes'], f'bytes mismatch for {rel}'
        assert sha256(fp) == finfo['sha256'], f'sha256 mismatch for {rel}'

    sys_execs = set(meta.get('system_executables', {}).keys())
    for fp in sorted(dst_out.rglob('*')):
        if not fp.is_file():
            continue
        rel = fp.relative_to(dst_out).as_posix()
        with fp.open('rb') as fh:
            magic = fh.read(4)
        if magic in MACHO_MAGICS:
            if ('appsync/' + rel) in sys_execs:
                continue
            assert rel in meta['files'], f'untracked Mach-O binary in output: {rel}'

    lp = dst_out / 'xpc/launchd.plist'
    lsig = dst_out / 'xpc/launchd.plist.sig'
    ld = codesign_details(lp, detached=lsig)
    assert ld['cdhash'] == meta['wifi_xpc_override']['launchd_cache_cdhash']

    bb_path = dst_out / 'libexec/backboardd'
    if no_backboardd_inject:
        assert not bb_path.exists(), 'libexec/backboardd must not exist with --no-backboardd-inject'
        assert 'libexec/backboardd' not in meta['files']
        assert 'backboardd' not in meta['signatures']
        assert 'backboardd' not in meta['trust_categories']
        assert all(e['rel'] != 'libexec/backboardd' for e in meta['appsync_entries'])
    else:
        assert bb_path.is_file()
        assert 'libexec/backboardd' in meta['files']
        assert 'backboardd' in meta['signatures']
        assert meta['trust_categories'].get('backboardd') == 5


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--output', type=Path, default=DEFAULT_DST_OUT,
                    help='Output directory (default: out-24b156-v36)')
    ap.add_argument('--stock-launchd-plist', type=Path, default=DEFAULT_STOCK_LAUNCHD,
                    help='Stock 24B156 System/Library/xpc/launchd.plist path')
    ap.add_argument('--no-backboardd-inject', action='store_true',
                    help='Build UniXNUAppSync.dylib without BacklightMode.m and omit patched libexec/backboardd')
    args = ap.parse_args()

    dst_out = args.output.resolve()
    stock_launchd = args.stock_launchd_plist.resolve()
    for prot in PROTECTED_DIRS:
        assert dst_out != prot.resolve(), f'Refusing to overwrite protected directory {prot}!'
    assert stock_launchd.is_file(), f'Stock launchd.plist not found at {stock_launchd}'

    apply_v30 = load_enhancer(APPSYNC / 'build-appsync-v30.py', 'apply_v30_appinstd_enhancements')
    apply_v31 = load_enhancer(APPSYNC / 'build-appsync-v31.py', 'apply_v31_mem_enhancements')
    apply_v32 = load_enhancer(APPSYNC / 'build-appsync-v32.py', 'apply_v32_pm_enhancements')
    apply_v34 = load_enhancer(APPSYNC / 'build-appsync-v34.py', 'apply_v34_haptics_enhancements')
    apply_v35 = load_enhancer(APPSYNC / 'build-appsync-v35.py', 'apply_v35_camera_enhancements')
    apply_v35b = load_enhancer(APPSYNC / 'build-appsync-v35b.py', 'apply_v35b_security_hardening')

    if dst_out.exists():
        shutil.rmtree(dst_out)
    shutil.copytree(SRC_OUT, dst_out)

    sdk = run(['xcrun', '--sdk', 'iphoneos', '--show-sdk-path'], capture=True).stdout.strip()
    base_flags = [
        '-target', 'arm64e-apple-ios27.0', '-isysroot', sdk, '-fobjc-arc', '-O2',
        '-Wall', '-Wextra', '-Werror', '-framework', 'Foundation',
    ]
    meta_path = dst_out / 'appsync-overlay.json'
    meta = json.loads(meta_path.read_text())

    if 'libexec/backboardd' in meta['files']:
        meta['files']['libexec/backboardd'].setdefault('constraint_category', 5)

    with tempfile.TemporaryDirectory(prefix='elden-v36-') as tmp_str:
        tmp = Path(tmp_str)

        # 1. Rebuild UniXNUAppSync.dylib WITHOUT EldenDisplayCompat.m (and conditionally without BacklightMode.m)
        dylib_dst = dst_out / 'lib/UniXNUAppSync.dylib'
        dylib_sources = [
            UPSTREAM_APPSYNC / 'AppSync.m',
            UPSTREAM_APPSYNC / 'Signing.m',
        ]
        if not args.no_backboardd_inject:
            dylib_sources.append(UPSTREAM_APPSYNC / 'BacklightMode.m')
        dylib_sources.append(APPSYNC / 'EldenHapticsSpringBoard.m')

        run([
            'xcrun', 'clang', *base_flags, '-dynamiclib',
            *dylib_sources,
            '-install_name', '/usr/lib/UniXNUAppSync.dylib',
            '-Wl,-reexport_framework,Foundation',
            '-Wl,-compatibility_version,300',
            '-Wl,-current_version,5027.1.8',
            '-o', dylib_dst,
        ])
        run([
            'codesign', '--force', '--sign', '-', '--pagesize', '4096',
            '--digest-algorithm', 'sha256', '--timestamp=none',
            '--identifier', 'org.unixnu.appsync', dylib_dst,
        ])
        dd = codesign_details(dylib_dst)
        dylib_raw = dylib_dst.read_bytes()
        assert b'_bypassesClassicMode' not in dylib_raw, 'EldenDisplayCompat.m must NOT be in UniXNUAppSync.dylib!'
        assert b'play:selection' in dylib_raw, 'EldenHapticsSpringBoard.m missing from UniXNUAppSync.dylib!'
        if args.no_backboardd_inject:
            assert b'initBLControl:' not in dylib_raw, 'BacklightMode.m must be omitted with --no-backboardd-inject!'
            (dst_out / 'libexec/backboardd').unlink(missing_ok=True)
            meta['files'].pop('libexec/backboardd', None)
            meta['signatures'].pop('backboardd', None)
            meta['trust_categories'].pop('backboardd', None)
            meta['appsync_entries'] = [e for e in meta['appsync_entries'] if e['rel'] != 'libexec/backboardd']
        else:
            assert b'initBLControl:' in dylib_raw and b'physical brightness control selected' in dylib_raw, (
                'BacklightMode.m missing from UniXNUAppSync.dylib!'
            )
        dylib_otool = run(['otool', '-L', dylib_dst], capture=True).stdout
        assert 'UIKit.framework' not in dylib_otool, f'UniXNUAppSync.dylib must not link UIKit:\n{dylib_otool}'
        meta['files']['lib/UniXNUAppSync.dylib'].update({
            **dd, 'sha256': sha256(dylib_dst), 'bytes': len(dylib_raw), 'constraint_category': 0,
        })
        meta['signatures']['UniXNUAppSync.dylib'] = dd['cdhash']
        for e in meta['appsync_entries']:
            if e['rel'] == 'lib/UniXNUAppSync.dylib':
                e['sha256'] = sha256(dylib_dst)
                e['bytes'] = len(dylib_raw)

        # 2. Compile & 4K-sign /usr/libexec/EldenCamAssistant (R36 CMIOExtension LaunchDaemon)
        cam_info = CAM_P3 / 'assistant/plists/EldenCamAssistant-Info.plist'
        cam_bin = dst_out / 'libexec/EldenCamAssistant'
        run([
            'xcrun', 'clang', *base_flags,
            '-I', CAM_P3,
            '-framework', 'CoreMediaIO', '-framework', 'CoreMedia',
            '-framework', 'CoreVideo', '-framework', 'IOSurface',
            '-Wl,-sectcreate,__TEXT,__info_plist,' + str(cam_info),
            CAM_P3 / 'EldenCamAssistant.m', '-o', cam_bin,
        ])
        cam_ent = tmp / 'cam-assistant-entitlements.plist'
        cam_ent.write_bytes(plistlib.dumps({
            'application-identifier': 'com.apple.cmio.eldencamassistant',
            'platform-application': True,
            'com.apple.private.cmio.extension.configuration': True,
            'com.apple.private.tcc.manager.check-by-audit-token': ['kTCCServiceCamera'],
            'com.apple.security.exception.iokit-user-client-class': [
                'IOSurfaceRootUserClient', 'RootDomainUserClient',
            ],
        }))
        run([
            'codesign', '--force', '--sign', '-', '--pagesize', '4096',
            '--digest-algorithm', 'sha256', '--timestamp=none',
            '--identifier', 'com.apple.cmio.eldencamassistant',
            '--entitlements', cam_ent, cam_bin,
        ])
        cd = codesign_details(cam_bin)
        cam_raw = cam_bin.read_bytes()
        for tok in (
            b'com.apple.cmio.eldencamassistant',
            b'TB322FC Rear Camera (S5KJNS)',
            b'TB322FC Front Camera (GC08A8)',
            b'kern.elden_cam_ctl',
            b'kern.elden_cam_frame',
            b'switching active sensor',
            b'iosurf=%d',
        ):
            assert tok in cam_raw, f'missing {tok!r} in EldenCamAssistant'
        cam_nm = run(['nm', '-u', cam_bin], capture=True).stdout
        for sym in (
            '_CMIOExtensionPropertyStreamPosition',
            '_CMIOExtensionPropertyStreamDeviceHasWideCamera',
            '_CMIOExtensionPropertyDeviceCanBeDefaultInputDevice',
            '_CMIOExtensionPropertyDeviceManufacturer',
            '_CMIOExtensionPropertyDeviceNameNonLocalized',
            '_CVBufferSetAttachments',
            '_CVPixelBufferGetIOSurface',
        ):
            assert sym in cam_nm, f'missing symbol {sym} in EldenCamAssistant'
        meta['files']['libexec/EldenCamAssistant'] = {
            **cd, 'sha256': sha256(cam_bin), 'bytes': len(cam_raw), 'constraint_category': 5,
        }
        meta['signatures']['EldenCamAssistant'] = cd['cdhash']
        meta['trust_categories']['EldenCamAssistant'] = 5
        meta['appsync_entries'] = [e for e in meta['appsync_entries'] if e['rel'] != 'libexec/EldenCamAssistant']
        meta['appsync_entries'].append({
            'name': 'appsync/libexec/EldenCamAssistant',
            'rel': 'libexec/EldenCamAssistant',
            'mode': '0o755',
            'bytes': len(cam_raw),
            'sha256': sha256(cam_bin),
        })

        # 3. Build clean minimal xpc/launchd.plist from stock 24B156 (preserves com.apple.prngseedd.plist)
        cam_daemon_src = CAM_P3 / 'assistant/plists/com.apple.cmio.eldencamassistant.plist'
        cam_daemon_dst = dst_out / 'daemons/com.apple.cmio.eldencamassistant.plist'
        shutil.copy2(cam_daemon_src, cam_daemon_dst)

        launchd_plist = dst_out / 'xpc/launchd.plist'
        launchd_sig = dst_out / 'xpc/launchd.plist.sig'
        ld, merge_report = build_clean_launchd_plist(
            stock_launchd, dst_out / 'daemons', launchd_plist, launchd_sig,
        )
        meta['wifi_xpc_override']['launchd_cache_cdhash'] = ld['cdhash']
        meta['wifi_xpc_override']['merge_report'] = merge_report
        for e in meta['wifi_xpc_override']['entries']:
            fp = dst_out / e['rel']
            e['sha256'] = sha256(fp)
            e['bytes'] = fp.stat().st_size

        # 4. Rebuild hardened unixnu-appinstd (RC4 + v30..v35 + v35b security + R36 AVCapture hardening)
        src_copy = tmp / 'unixnu-appinstd.m'
        shutil.copy2(APPSYNC / 'unixnu-appinstd.m', src_copy)
        run(['patch', '-p1', '--fuzz=0', '-i', str(RC4_PATCH)], cwd=tmp)
        text = apply_v30(src_copy.read_text())
        text = apply_v31(text)
        text = apply_v32(text)
        text = apply_v34(text)
        text = apply_v35(text)
        text = apply_v35b(text)
        text = apply_v36_avcapture_hardening(text)
        src_copy.write_text(text)

        appinstd_info = tmp / 'appinstd-Info.plist'
        appinstd_info.write_bytes(plistlib.dumps({
            'CFBundleIdentifier': 'org.unixnu.appinstd',
            'CFBundleName': 'unixnu-appinstd',
            'CFBundleExecutable': 'unixnu-appinstd',
            'CFBundleVersion': '1',
            'CFBundleShortVersionString': '1.0',
            'NSCameraUsageDescription': 'TB322FC Dual Camera verification service',
        }))
        appinstd_dst = dst_out / 'libexec/unixnu-appinstd'
        run([
            'xcrun', 'clang', *base_flags,
            '-I', CAM_P3,
            '-framework', 'IOSurface', '-framework', 'ImageIO',
            '-framework', 'CoreGraphics', '-framework', 'QuartzCore',
            '-framework', 'AVFoundation', '-framework', 'CoreMedia', '-framework', 'CoreVideo',
            '-Wl,-sectcreate,__TEXT,__info_plist,' + str(appinstd_info),
            src_copy, '-o', appinstd_dst,
        ])
        ent = tmp / 'appinstd-entitlements.plist'
        ent.write_bytes(plistlib.dumps({
            'application-identifier': 'org.unixnu.appinstd',
            'platform-application': True,
            'com.apple.private.InstallCoordination.allowed': True,
            'com.apple.private.MobileContainerManager.otherIdLookup': True,
            'com.apple.usermanagerd.persona.fetch': True,
            'com.apple.QuartzCore.global-capture': True,
            'com.apple.QuartzCore.secure-capture': True,
            'com.apple.private.tcc.allow': ['kTCCServiceCamera'],
            'com.apple.security.device.camera': True,
            'com.apple.private.avfoundation.capture.allow': True,
            'com.apple.private.avfoundation.background-camera-access': True,
            'com.apple.private.avfoundation.capture.nonstandard-client.allow': True,
            'com.apple.private.avfoundation.capture.nonstandard-client.allowed-media-types': ['vide'],
            'com.apple.security.exception.iokit-user-client-class': ['IOSurfaceRootUserClient'],
            'com.apple.private.mobileinstall.allowedSPI': [
                'Install', 'InstallForLaunchServices', 'Lookup',
                'UninstallForLaunchServices', 'Browse', 'InstallLocalProvisioned',
            ],
            'com.apple.security.exception.mach-lookup.global-name': [
                'com.apple.mobile.installd',
                'com.apple.installcoordinationd',
                'com.apple.CARenderServer',
                'com.apple.backlightd',
                'com.apple.tccd',
                'com.apple.tccd.system',
                'com.apple.coremedia.capturesource',
                'com.apple.coremedia.capturesession',
                'com.apple.coremedia.cameraviewfinder',
                'com.apple.cmio.eldencamassistant',
            ],
        }))
        run([
            'codesign', '--force', '--sign', '-', '--pagesize', '4096',
            '--digest-algorithm', 'sha256', '--timestamp=none',
            '--identifier', 'org.unixnu.appinstd',
            '--entitlements', ent, appinstd_dst,
        ])
        ad = codesign_details(appinstd_dst)
        app_raw = appinstd_dst.read_bytes()
        for tok in (
            b'/health', b'/pm', b'/klog', b'/hwstatus', b'/haptics',
            b'/cam/status', b'/cam/ctl', b'/cam/snap', b'/cam/devices', b'/cam/avcapture',
            b'APPINSTD-HAPTICS:', b'token=REDACTED', b'NSCameraUsageDescription',
            b'tcc_not_authorized', b'avcapture_interrupted', b'APPINSTD-CAM:',
        ):
            assert tok in app_raw, f'missing {tok!r} in unixnu-appinstd'
        assert b"fetch('/token')" not in app_raw, 'fetch(/token) leaked into unixnu-appinstd!'
        assert b'\x00/token\x00' not in app_raw, '/token route leaked into unixnu-appinstd!'
        info_sec = run(['otool', '-s', '__TEXT', '__info_plist', appinstd_dst], capture=True).stdout
        assert '__TEXT,__info_plist' in info_sec, 'missing __TEXT,__info_plist section!'

        meta['files']['libexec/unixnu-appinstd'].update({
            **ad, 'sha256': sha256(appinstd_dst), 'bytes': len(app_raw), 'constraint_category': 5,
        })
        meta['signatures']['unixnu-appinstd'] = ad['cdhash']
        for e in meta['appsync_entries']:
            if e['rel'] == 'libexec/unixnu-appinstd':
                e['sha256'] = sha256(appinstd_dst)
                e['bytes'] = len(app_raw)

    verify_all_outputs(dst_out, meta, args.no_backboardd_inject)
    meta_path.write_text(json.dumps(meta, indent=2) + '\n')

    mode_str = 'no-backboardd-inject' if args.no_backboardd_inject else 'with-backboardd-inject'
    print(f"PASS: built {dst_out.name} ({mode_str}, {len(meta['appsync_entries'])} entries, {len(meta['signatures'])} signatures):")
    print("  signatures:", sorted(meta['signatures'].keys()))
    print("  launchd_cache_cdhash:", meta['wifi_xpc_override']['launchd_cache_cdhash'])
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
