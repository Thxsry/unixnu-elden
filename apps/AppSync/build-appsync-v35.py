#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build isolated appsync/out-24b156-v35 incrementally on top of certified out-24b156-v34:
  - Preserves ALL v34 components intact (UniXNUAppSync.dylib + Haptics SpringBoard,
    SoundsAndHaptics.bundle + EldenHapticsSettings.dylib, backboardd, elden-bluetool,
    SpringBoard, installd, MobileInstallationHelperService, libunixnu-ldid.dylib, etc.).
  - Compiles & 4K-signs /usr/libexec/EldenCamAssistant (CMIOExtension LaunchDaemon exposing
    TB322FC Rear S5KJNS + Front GC08A8 directly to stock 24B156 cameracaptured / AVFoundation).
  - Merges com.apple.cmio.eldencamassistant.plist ON TOP OF out-24b156-v34/xpc/launchd.plist
    (preserving all existing v32d/v34 job overrides including BlueTool & appinstd) and re-signs
    launchd.plist.sig.
  - Enhances unixnu-appinstd with /cam/status, /cam/ctl, /cam/snap (live JPEG from kernel),
    /cam/devices (AVCaptureDeviceDiscoverySession), and /cam/avcapture (end-to-end live JPEG
    through stock AVFoundation -> cameracaptured -> EldenCamAssistant -> kernel RDI0 DMA).
"""
from __future__ import annotations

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
APPSYNC = PROJECT / 'artifacts/24b156/appsync'
CAM_P3 = PROJECT / 'artifacts/24b156/camera-p3'
SRC_OUT = APPSYNC / 'out-24b156-v34'
DST_OUT = APPSYNC / 'out-24b156-v35'
RC4_PATCH = PROJECT / 'artifacts/24b156/elden-boot-app-v2/patches/0001-appinstd-haptics-and-hwstatus.patch'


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


def codesign_details(path: Path, detached: Path | None = None) -> dict:
    cmd = ['codesign', '-d', '--verbose=4']
    if detached is not None:
        cmd += ['--detached', str(detached)]
    cmd.append(str(path))
    det = run(cmd, capture=True).stderr
    assert re.search(r'^Page size=4096$', det, re.M), det
    return {
        'cdhash': re.search(r'^CDHash=([a-f0-9]{40})$', det, re.M)[1],
        'identifier': re.search(r'^Identifier=(.+)$', det, re.M)[1],
    }


def apply_v35_camera_enhancements(src: str) -> str:
    inc_anchor = '#import <objc/message.h>'
    assert src.count(inc_anchor) == 1
    src = src.replace(
        inc_anchor,
        inc_anchor
        + '\n#import <AVFoundation/AVFoundation.h>'
        + '\n#import <CoreMedia/CoreMedia.h>'
        + '\n#import <CoreVideo/CoreVideo.h>'
        + f'\n#import "{CAM_P3 / "EldenCamWire.h"}"'
        + f'\n#import "{CAM_P3 / "EldenCamIsp.h"}"',
        1,
    )

    fn_anchor = 'static void handlePmDiag(int fd) {'
    assert src.count(fn_anchor) == 1
    cam_code = r'''// --- TB322FC Dual Camera Phase 3 HTTP & AVFoundation Verification Endpoints ---
static NSString *camReadKernelStatus(void) {
    char buf[256] = {0};
    size_t sz = sizeof(buf) - 1;
    if (sysctlbyname("kern.elden_cam_ctl", buf, &sz, NULL, 0) != 0) {
        return @"unavailable";
    }
    buf[sizeof(buf) - 1] = '\0';
    return @(buf);
}

static int camWriteKernelCtl(const char *cmd) {
    if (!cmd || !cmd[0]) return EINVAL;
    if (sysctlbyname("kern.elden_cam_ctl", NULL, NULL, (void *)cmd, strlen(cmd)) != 0) {
        return errno ? errno : EIO;
    }
    return 0;
}

static NSData *camEncodeRgbaToJpeg(const uint8_t *rgba, uint32_t w, uint32_t h, BOOL isBgra, double quality) {
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    if (!cs) return nil;
    CGBitmapInfo bi = isBgra
        ? (CGBitmapInfo)(kCGBitmapByteOrder32Little | kCGImageAlphaPremultipliedFirst)
        : (CGBitmapInfo)(kCGBitmapByteOrderDefault | kCGImageAlphaNoneSkipLast);
    CGDataProviderRef dp = CGDataProviderCreateWithData(NULL, rgba, (size_t)w * (size_t)h * 4u, NULL);
    CGImageRef img = dp ? CGImageCreate(w, h, 8, 32, (size_t)w * 4u, cs, bi, dp, NULL, false, kCGRenderingIntentDefault) : NULL;
    if (dp) CGDataProviderRelease(dp);
    CGColorSpaceRelease(cs);
    if (!img) return nil;
    NSMutableData *jpg = [NSMutableData data];
    CGImageDestinationRef dst = CGImageDestinationCreateWithData((__bridge CFMutableDataRef)jpg, CFSTR("public.jpeg"), 1, NULL);
    if (dst) {
        NSDictionary *opts = @{ (__bridge NSString *)kCGImageDestinationLossyCompressionQuality: @(quality) };
        CGImageDestinationAddImage(dst, img, (__bridge CFDictionaryRef)opts);
        if (!CGImageDestinationFinalize(dst)) jpg = nil;
        CFRelease(dst);
    } else {
        jpg = nil;
    }
    CGImageRelease(img);
    return jpg;
}

static void camWriteAll(int fd, const uint8_t *p, size_t n) {
    while (n > 0) {
        ssize_t w = send(fd, p, n, 0);
        if (w <= 0) {
            if (w < 0 && errno == EINTR) continue;
            break;
        }
        p += (size_t)w;
        n -= (size_t)w;
    }
}

static void camSendJpegWithHeaders(int fd, NSData *jpg, NSString *extraHeaders) {
    NSString *hdr = [NSString stringWithFormat:
        @"HTTP/1.1 200 OK\r\n"
         "Content-Type: image/jpeg\r\n"
         "Content-Length: %lu\r\n"
         "%@"
         "Connection: close\r\n\r\n",
        (unsigned long)jpg.length, extraHeaders ?: @""];
    NSData *hd = [hdr dataUsingEncoding:NSUTF8StringEncoding];
    camWriteAll(fd, (const uint8_t *)hd.bytes, hd.length);
    camWriteAll(fd, (const uint8_t *)jpg.bytes, jpg.length);
}

static void handleCamSnap(int fd, NSString *query) {
    NSString *sensor = queryParam(query, @"sensor");
    if (![sensor isEqualToString:@"front"]) sensor = @"rear";
    NSString *rotParam = queryParam(query, @"rot");
    NSString *qParam = queryParam(query, @"q");
    double quality = qParam.length ? qParam.doubleValue : 0.88;
    if (quality < 0.2) quality = 0.2;
    if (quality > 1.0) quality = 1.0;

    char cmd[32];
    snprintf(cmd, sizeof(cmd), "snap:%s", sensor.UTF8String);
    int rc = camWriteKernelCtl(cmd);
    if (rc != 0) {
        sendJson(fd, 500, "Internal Server Error", @{
            @"ok": @NO, @"step": @"ctl", @"cmd": @(cmd), @"rc": @(rc), @"kernel": camReadKernelStatus(),
        });
        return;
    }

    size_t sz = ELDEN_CAM_MAX_FRAME_BYTES;
    uint8_t *raw = (uint8_t *)malloc(sz);
    if (!raw) {
        sendJson(fd, 500, "Internal Server Error", @{@"ok": @NO, @"error": @"oom_raw"});
        return;
    }
    if (sysctlbyname("kern.elden_cam_frame", raw, &sz, NULL, 0) != 0) {
        int e = errno ? errno : EIO;
        free(raw);
        sendJson(fd, 500, "Internal Server Error", @{
            @"ok": @NO, @"step": @"frame", @"rc": @(e), @"kernel": camReadKernelStatus(),
        });
        return;
    }
    if (sz < sizeof(EldenCamFrameHdr)) {
        free(raw);
        sendJson(fd, 500, "Internal Server Error", @{@"ok": @NO, @"error": @"short_header", @"bytes": @(sz)});
        return;
    }
    const EldenCamFrameHdr *hdr = (const EldenCamFrameHdr *)raw;
    if (hdr->magic != ELDEN_CAM_FRAME_MAGIC || hdr->version != ELDEN_CAM_FRAME_VERSION ||
        sz < sizeof(EldenCamFrameHdr) + hdr->payload_bytes || hdr->width == 0 || hdr->height == 0) {
        free(raw);
        sendJson(fd, 500, "Internal Server Error", @{@"ok": @NO, @"error": @"bad_header"});
        return;
    }

    uint32_t rotDeg = rotParam.length ? (uint32_t)rotParam.intValue : hdr->rotation_deg;
    if (rotDeg != 0u && rotDeg != 90u && rotDeg != 180u && rotDeg != 270u) rotDeg = 0u;
    uint8_t *rgba = (uint8_t *)malloc((size_t)hdr->width * (size_t)hdr->height * 4u);
    if (!rgba) {
        free(raw);
        sendJson(fd, 500, "Internal Server Error", @{@"ok": @NO, @"error": @"oom_rgba"});
        return;
    }
    uint32_t outW = 0, outH = 0;
    const uint32_t *pix = (const uint32_t *)(raw + sizeof(EldenCamFrameHdr));
    eldenCamIspToRgba8(hdr, pix, rotDeg, rgba, &outW, &outH);
    NSData *jpg = camEncodeRgbaToJpeg(rgba, outW, outH, NO, quality);

    NSString *extra = [NSString stringWithFormat:
        @"X-Cam-Sensor: %@\r\nX-Cam-Size: %ux%u\r\nX-Cam-Rot: %u\r\nX-Cam-Seq: %u\r\n"
         "X-Cam-Exp: %u\r\nX-Cam-Gain: %u\r\nX-Cam-Mean: %u\r\nX-Cam-MinMax: %u-%u\r\n",
        sensor, outW, outH, rotDeg, hdr->seq, hdr->exp_lines, hdr->gain_code,
        hdr->bayer_mean, hdr->bayer_min, hdr->bayer_max];
    free(rgba);
    free(raw);

    if (!jpg.length) {
        sendJson(fd, 500, "Internal Server Error", @{@"ok": @NO, @"error": @"jpeg_encode_failed"});
        return;
    }
    camSendJpegWithHeaders(fd, jpg, extra);
}

static NSArray<AVCaptureDevice *> *camDiscoverAllDevices(void) {
    NSMutableArray<AVCaptureDeviceType> *types = [NSMutableArray array];
    if (@available(iOS 17.0, *)) {
        [types addObject:AVCaptureDeviceTypeExternal];
        [types addObject:AVCaptureDeviceTypeContinuityCamera];
    }
    [types addObject:AVCaptureDeviceTypeBuiltInWideAngleCamera];
    [types addObject:AVCaptureDeviceTypeBuiltInUltraWideCamera];
    AVCaptureDeviceDiscoverySession *disc = [AVCaptureDeviceDiscoverySession
        discoverySessionWithDeviceTypes:types
                              mediaType:AVMediaTypeVideo
                               position:AVCaptureDevicePositionUnspecified];
    return disc.devices ?: @[];
}

static void handleCamDevices(int fd) {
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
        @"devices": list,
        @"kernel": camReadKernelStatus(),
    });
}

@interface EldenAvFrameGrabber : NSObject <AVCaptureVideoDataOutputSampleBufferDelegate>
@property (nonatomic, assign) int targetFrame;
@property (nonatomic, assign) int frameCount;
@property (nonatomic, assign) uint32_t width;
@property (nonatomic, assign) uint32_t height;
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
    CVPixelBufferLockBaseAddress(ib, kCVPixelBufferLock_ReadOnly);
    uint32_t w = (uint32_t)CVPixelBufferGetWidth(ib);
    uint32_t h = (uint32_t)CVPixelBufferGetHeight(ib);
    size_t bpr = CVPixelBufferGetBytesPerRow(ib);
    const uint8_t *base = (const uint8_t *)CVPixelBufferGetBaseAddress(ib);
    if (base && w > 0 && h > 0) {
        uint8_t *tight = (uint8_t *)malloc((size_t)w * (size_t)h * 4u);
        if (tight) {
            for (uint32_t y = 0; y < h; ++y) {
                memcpy(tight + (size_t)y * w * 4u, base + (size_t)y * bpr, (size_t)w * 4u);
            }
            self.width = w;
            self.height = h;
            self.jpegData = camEncodeRgbaToJpeg(tight, w, h, YES, 0.88);
            free(tight);
        }
    }
    CVPixelBufferUnlockBaseAddress(ib, kCVPixelBufferLock_ReadOnly);
    self.finished = YES;
    dispatch_semaphore_signal(self.doneSem);
}
@end

static void handleCamAvCapture(int fd, NSString *query) {
    NSString *sensor = queryParam(query, @"sensor");
    if (![sensor isEqualToString:@"front"]) sensor = @"rear";
    NSString *tParam = queryParam(query, @"timeout");
    double timeoutSec = tParam.length ? tParam.doubleValue : 6.0;
    if (timeoutSec < 2.0) timeoutSec = 2.0;
    if (timeoutSec > 15.0) timeoutSec = 15.0;

    NSArray<AVCaptureDevice *> *devs = camDiscoverAllDevices();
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
            @"ok": @NO, @"error": @"no_avcapture_devices", @"kernel": camReadKernelStatus(),
        });
        return;
    }

    NSError *err = nil;
    AVCaptureDeviceInput *input = [AVCaptureDeviceInput deviceInputWithDevice:chosen error:&err];
    if (!input) {
        sendJson(fd, 500, "Internal Server Error", @{
            @"ok": @NO, @"error": @"input_failed", @"detail": err.localizedDescription ?: @"?",
            @"device": chosen.localizedName ?: @"",
        });
        return;
    }

    AVCaptureSession *session = [[AVCaptureSession alloc] init];
    [session beginConfiguration];
    if ([session canAddInput:input]) [session addInput:input];
    AVCaptureVideoDataOutput *output = [[AVCaptureVideoDataOutput alloc] init];
    output.videoSettings = @{ (id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_32BGRA) };
    output.alwaysDiscardsLateVideoFrames = YES;

    EldenAvFrameGrabber *grabber = [[EldenAvFrameGrabber alloc] init];
    grabber.targetFrame = 8;
    grabber.doneSem = dispatch_semaphore_create(0);
    dispatch_queue_t dq = dispatch_queue_create("org.unixnu.appinstd.avcam", DISPATCH_QUEUE_SERIAL);
    [output setSampleBufferDelegate:grabber queue:dq];
    if ([session canAddOutput:output]) [session addOutput:output];
    [session commitConfiguration];

    [session startRunning];
    long waitRc = dispatch_semaphore_wait(grabber.doneSem, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(timeoutSec * NSEC_PER_SEC)));
    [session stopRunning];

    if (waitRc != 0 || !grabber.jpegData.length) {
        sendJson(fd, 504, "Gateway Timeout", @{
            @"ok": @NO, @"error": @"avcapture_timeout",
            @"device": chosen.localizedName ?: @"",
            @"frames": @(grabber.frameCount),
            @"running": @(session.isRunning),
            @"kernel": camReadKernelStatus(),
        });
        return;
    }

    NSString *extra = [NSString stringWithFormat:
        @"X-AvCapture-Device: %@\r\nX-AvCapture-Frames: %d\r\nX-AvCapture-Size: %ux%u\r\n",
        chosen.localizedName ?: @"", grabber.frameCount, grabber.width, grabber.height];
    camSendJpegWithHeaders(fd, grabber.jpegData, extra);
}

'''
    src = src.replace(fn_anchor, cam_code + fn_anchor, 1)

    route_anchor = '        if ([path isEqualToString:@"/haptics"] || [path isEqualToString:@"/local/haptics"]) {'
    assert src.count(route_anchor) == 1
    cam_routes = '''        if ([path isEqualToString:@"/cam/status"] || [path isEqualToString:@"/local/cam/status"]) {
            sendJson(fd, 200, "OK", @{@"ok": @YES, @"kernel": camReadKernelStatus()});
            free(hdrBuf);
            close(fd);
            return NULL;
        }
        if ([path isEqualToString:@"/cam/ctl"] || [path isEqualToString:@"/local/cam/ctl"]) {
            NSString *cmd = queryParam(query, @"cmd");
            int rc = cmd.length ? camWriteKernelCtl(cmd.UTF8String) : EINVAL;
            sendJson(fd, rc == 0 ? 200 : 400, rc == 0 ? "OK" : "Bad Request", @{
                @"ok": @(rc == 0), @"rc": @(rc), @"kernel": camReadKernelStatus(),
            });
            free(hdrBuf);
            close(fd);
            return NULL;
        }
        if ([path isEqualToString:@"/cam/snap"] || [path isEqualToString:@"/local/cam/snap"]) {
            handleCamSnap(fd, query);
            free(hdrBuf);
            close(fd);
            return NULL;
        }
        if ([path isEqualToString:@"/cam/devices"] || [path isEqualToString:@"/local/cam/devices"]) {
            handleCamDevices(fd);
            free(hdrBuf);
            close(fd);
            return NULL;
        }
        if ([path isEqualToString:@"/cam/avcapture"] || [path isEqualToString:@"/local/cam/avcapture"]) {
            handleCamAvCapture(fd, query);
            free(hdrBuf);
            close(fd);
            return NULL;
        }
        '''
    src = src.replace(route_anchor, cam_routes + route_anchor, 1)
    return src


def main() -> int:
    apply_v30 = load_enhancer(APPSYNC / 'build-appsync-v30.py', 'apply_v30_appinstd_enhancements')
    apply_v31 = load_enhancer(APPSYNC / 'build-appsync-v31.py', 'apply_v31_mem_enhancements')
    apply_v32 = load_enhancer(APPSYNC / 'build-appsync-v32.py', 'apply_v32_pm_enhancements')
    apply_v34 = load_enhancer(APPSYNC / 'build-appsync-v34.py', 'apply_v34_haptics_enhancements')

    if DST_OUT.exists():
        shutil.rmtree(DST_OUT)
    shutil.copytree(SRC_OUT, DST_OUT)

    sdk = run(['xcrun', '--sdk', 'iphoneos', '--show-sdk-path'], capture=True).stdout.strip()
    base_flags = [
        '-target', 'arm64e-apple-ios27.0', '-isysroot', sdk, '-fobjc-arc', '-O2',
        '-Wall', '-Wextra', '-Werror', '-framework', 'Foundation',
    ]
    meta_path = DST_OUT / 'appsync-overlay.json'
    meta = json.loads(meta_path.read_text())

    with tempfile.TemporaryDirectory(prefix='elden-v35-') as tmp_str:
        tmp = Path(tmp_str)

        # 1. Compile & 4K-sign /usr/libexec/EldenCamAssistant (CMIOExtension LaunchDaemon)
        cam_info = CAM_P3 / 'assistant/plists/EldenCamAssistant-Info.plist'
        cam_bin = DST_OUT / 'libexec/EldenCamAssistant'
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
        run(['codesign', '--verify', '--strict', cam_bin])
        cam_raw = cam_bin.read_bytes()
        for tok in (b'com.apple.cmio.eldencamassistant', b'TB322FC Rear Camera (S5KJNS)',
                    b'TB322FC Front Camera (GC08A8)', b'kern.elden_cam_ctl', b'kern.elden_cam_frame'):
            assert tok in cam_raw, f'missing {tok!r} in EldenCamAssistant'
        cd = codesign_details(cam_bin)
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

        # 2. Merge com.apple.cmio.eldencamassistant.plist ON TOP OF v34's launchd.plist & re-sign
        cam_daemon_src = CAM_P3 / 'assistant/plists/com.apple.cmio.eldencamassistant.plist'
        cam_daemon_dst = DST_OUT / 'daemons/com.apple.cmio.eldencamassistant.plist'
        shutil.copy2(cam_daemon_src, cam_daemon_dst)
        cam_job = plistlib.loads(cam_daemon_dst.read_bytes())

        launchd_plist = DST_OUT / 'xpc/launchd.plist'
        launchd_sig = DST_OUT / 'xpc/launchd.plist.sig'
        merged = plistlib.loads(launchd_plist.read_bytes())
        cam_key = '/System/Library/LaunchDaemons/com.apple.cmio.eldencamassistant.plist'
        merged['LaunchDaemons'][cam_key] = cam_job
        launchd_plist.write_bytes(plistlib.dumps(merged, fmt=plistlib.FMT_XML, sort_keys=False))
        run(['plutil', '-convert', 'binary1', launchd_plist])
        assert plistlib.loads(launchd_plist.read_bytes())['LaunchDaemons'][cam_key] == cam_job
        run([
            'codesign', '--force', '--sign', '-', '--pagesize', '4096',
            '--digest-algorithm', 'sha256', '--identifier', 'org.unixnu.wifi.launchd-cache',
            '--detached', launchd_sig, launchd_plist,
        ])
        ld = codesign_details(launchd_plist, detached=launchd_sig)
        meta['wifi_xpc_override']['launchd_cache_cdhash'] = ld['cdhash']
        if cam_key not in meta['wifi_xpc_override']['merge_report']['added_jobs']:
            meta['wifi_xpc_override']['merge_report']['added_jobs'].append(cam_key)
        meta['wifi_xpc_override']['merge_report']['output_sha256'] = sha256(launchd_plist)
        for e in meta['wifi_xpc_override']['entries']:
            fp = DST_OUT / e['rel']
            e['sha256'] = sha256(fp)
            e['bytes'] = fp.stat().st_size

        # 3. Rebuild unixnu-appinstd (RC4 + v30 + v31 + v32 + v34 haptics + v35 camera/AVCapture)
        src_copy = tmp / 'unixnu-appinstd.m'
        shutil.copy2(APPSYNC / 'unixnu-appinstd.m', src_copy)
        run(['patch', '-p1', '--fuzz=0', '-i', str(RC4_PATCH)], cwd=tmp)
        text = apply_v30(src_copy.read_text())
        text = apply_v31(text)
        text = apply_v32(text)
        text = apply_v34(text)
        text = apply_v35_camera_enhancements(text)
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
        appinstd_dst = DST_OUT / 'libexec/unixnu-appinstd'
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
        run(['codesign', '--verify', '--strict', appinstd_dst])
        app_raw = appinstd_dst.read_bytes()
        for tok in (b'/pm', b'/klog', b'/hwstatus', b'/haptics', b'/cam/snap', b'/cam/devices', b'/cam/avcapture'):
            assert tok in app_raw, f'missing {tok!r} in unixnu-appinstd'
        ad = codesign_details(appinstd_dst)
        meta['files']['libexec/unixnu-appinstd'].update({**ad, 'sha256': sha256(appinstd_dst), 'bytes': len(app_raw)})
        meta['signatures']['unixnu-appinstd'] = ad['cdhash']
        for e in meta['appsync_entries']:
            if e['rel'] == 'libexec/unixnu-appinstd':
                e['sha256'] = sha256(appinstd_dst)
                e['bytes'] = len(app_raw)

    meta_path.write_text(json.dumps(meta, indent=2) + '\n')
    print(f"PASS: built out-24b156-v35 ({len(meta['appsync_entries'])} entries, {len(meta['signatures'])} signatures):")
    print("  signatures:", sorted(meta['signatures'].keys()))
    print("  launchd_cache_cdhash:", meta['wifi_xpc_override']['launchd_cache_cdhash'])
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
