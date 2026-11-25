// SPDX-License-Identifier: BSD-2-Clause-Patent
// Offline-safe POSIX BSD loopback HTTP/1.1 client for unixnu-appinstd (127.0.0.1:8080).
// Intentionally avoids NSURLSession so requests succeed 100% reliably in Airplane Mode / Wi-Fi OFF.
#import "EldenLocalClient.h"
#import <QuartzCore/QuartzCore.h>
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

static const uint16_t kLoopbackPort = 8080;
static const size_t kMaxResponseBytes = 65536;

@implementation EldenLocalResponse
@end

static EldenLocalResponse *performLoopbackRequest(NSString *method,
                                                  NSString *path,
                                                  NSString * _Nullable confirmHeader,
                                                  NSData * _Nullable body,
                                                  NSString * _Nullable contentType) {
    double t0 = CACurrentMediaTime();
    EldenLocalResponse *result = [[EldenLocalResponse alloc] init];

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        result.socketErrno = errno;
        result.latencyMs = (CACurrentMediaTime() - t0) * 1000.0;
        result.errorMessage = [NSString stringWithFormat:@"socket() failed (errno %d: %s)", errno, strerror(errno)];
        return result;
    }

    struct timeval tv = { .tv_sec = 3, .tv_usec = 0 };
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    int one = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));

    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_len = sizeof(sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons(kLoopbackPort);
    inet_pton(AF_INET, "127.0.0.1", &sa.sin_addr);

    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        int en = errno;
        close(fd);
        result.socketErrno = en;
        result.latencyMs = (CACurrentMediaTime() - t0) * 1000.0;
        result.errorMessage = [NSString stringWithFormat:@"Cannot connect to 127.0.0.1:%u (errno %d: %s)",
                               kLoopbackPort, en, strerror(en)];
        return result;
    }

    result.connected = YES;

    NSMutableString *reqStr = [NSMutableString stringWithFormat:
        @"%@ %@ HTTP/1.1\r\n"
        @"Host: 127.0.0.1:%u\r\n"
        @"Connection: close\r\n",
        method, path, kLoopbackPort];
    if (confirmHeader.length > 0) {
        [reqStr appendFormat:@"X-Elden-Confirm: %@\r\n", confirmHeader];
    }
    if (contentType.length > 0) {
        [reqStr appendFormat:@"Content-Type: %@\r\n", contentType];
    }
    if (body.length > 0 || [method isEqualToString:@"POST"]) {
        [reqStr appendFormat:@"Content-Length: %lu\r\n", (unsigned long)body.length];
    }
    [reqStr appendString:@"\r\n"];

    NSMutableData *wire = [[reqStr dataUsingEncoding:NSUTF8StringEncoding] mutableCopy];
    if (body.length > 0) {
        [wire appendData:body];
    }

    const uint8_t *ptr = (const uint8_t *)wire.bytes;
    size_t remaining = wire.length;
    while (remaining > 0) {
        ssize_t w = send(fd, ptr, remaining, 0);
        if (w < 0) {
            if (errno == EINTR) continue;
            int en = errno;
            close(fd);
            result.socketErrno = en;
            result.latencyMs = (CACurrentMediaTime() - t0) * 1000.0;
            result.errorMessage = [NSString stringWithFormat:@"send() failed (errno %d: %s)", en, strerror(en)];
            return result;
        }
        if (w == 0) {
            close(fd);
            result.latencyMs = (CACurrentMediaTime() - t0) * 1000.0;
            result.errorMessage = @"Connection closed while sending request";
            return result;
        }
        ptr += (size_t)w;
        remaining -= (size_t)w;
    }

    NSMutableData *rawResp = [NSMutableData dataWithCapacity:2048];
    uint8_t buf[4096];
    for (;;) {
        size_t space = kMaxResponseBytes - rawResp.length;
        if (space == 0) break;
        ssize_t r = recv(fd, buf, space < sizeof(buf) ? space : sizeof(buf), 0);
        if (r < 0) {
            if (errno == EINTR) continue;
            int en = errno;
            if (rawResp.length == 0) {
                close(fd);
                result.socketErrno = en;
                result.latencyMs = (CACurrentMediaTime() - t0) * 1000.0;
                result.errorMessage = [NSString stringWithFormat:@"recv() failed (errno %d: %s)", en, strerror(en)];
                return result;
            }
            break;
        }
        if (r == 0) break;
        [rawResp appendBytes:buf length:(NSUInteger)r];
    }
    close(fd);
    result.latencyMs = (CACurrentMediaTime() - t0) * 1000.0;

    if (rawResp.length == 0) {
        result.errorMessage = @"Empty response from unixnu-appinstd";
        return result;
    }

    NSData *sep = [@"\r\n\r\n" dataUsingEncoding:NSUTF8StringEncoding];
    NSRange sepRange = [rawResp rangeOfData:sep options:0 range:NSMakeRange(0, rawResp.length)];
    if (sepRange.location == NSNotFound) {
        result.errorMessage = @"Malformed HTTP response headers";
        return result;
    }

    NSData *hdrData = [rawResp subdataWithRange:NSMakeRange(0, sepRange.location)];
    NSData *bodyData = [rawResp subdataWithRange:NSMakeRange(NSMaxRange(sepRange),
                                                             rawResp.length - NSMaxRange(sepRange))];
    NSString *hdrText = [[NSString alloc] initWithData:hdrData encoding:NSUTF8StringEncoding] ?: @"";
    NSArray<NSString *> *hdrLines = [hdrText componentsSeparatedByString:@"\r\n"];
    if (hdrLines.count > 0) {
        NSArray<NSString *> *parts = [hdrLines[0] componentsSeparatedByString:@" "];
        if (parts.count >= 2) {
            result.httpStatus = parts[1].integerValue;
        }
    }

    if (bodyData.length > 0) {
        id parsed = [NSJSONSerialization JSONObjectWithData:bodyData options:0 error:nil];
        if ([parsed isKindOfClass:[NSDictionary class]]) {
            result.json = (NSDictionary<NSString *, id> *)parsed;
        }
    }

    if (result.httpStatus != 200) {
        NSString *apiErr = [result.json[@"error"] isKindOfClass:[NSString class]] ? result.json[@"error"] : nil;
        if ([apiErr isEqualToString:@"kernel_not_supported"]) {
            result.errorMessage = @"Kernel lacks kern.elden_reboot_action (HTTP 501)";
        } else if ([apiErr isEqualToString:@"haptics_kernel_not_supported"]) {
            result.errorMessage = @"Kernel lacks kern.elden_haptics (HTTP 501)";
        } else if ([apiErr isEqualToString:@"haptics_hardware_unavailable"]) {
            result.errorMessage = @"AW86937 haptics hardware unavailable (HTTP 503)";
        } else if ([apiErr isEqualToString:@"haptics_throttled"]) {
            result.errorMessage = @"Thermal/cooldown budget active (HTTP 429)";
        } else if ([apiErr isEqualToString:@"loopback_only"]) {
            result.errorMessage = @"Loopback only endpoint rejected peer (HTTP 403)";
        } else if ([apiErr isEqualToString:@"reboot_already_in_progress"]) {
            result.errorMessage = @"Reboot already in progress (HTTP 409)";
        } else if (apiErr.length > 0) {
            result.errorMessage = [NSString stringWithFormat:@"HTTP %ld: %@", (long)result.httpStatus, apiErr];
        } else {
            result.errorMessage = [NSString stringWithFormat:@"Daemon returned HTTP %ld", (long)result.httpStatus];
        }
    }

    return result;
}

@implementation EldenLocalClient

+ (void)fetchStatusWithCompletion:(void (^)(EldenLocalResponse *))completion {
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        EldenLocalResponse *resp = performLoopbackRequest(@"GET", @"/local/status", nil, nil, nil);
        dispatch_async(dispatch_get_main_queue(), ^{
            if (completion) completion(resp);
        });
    });
}

+ (void)fetchHwStatusWithCompletion:(void (^)(EldenLocalResponse *))completion {
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        EldenLocalResponse *resp = performLoopbackRequest(@"GET", @"/local/hwstatus", nil, nil, nil);
        dispatch_async(dispatch_get_main_queue(), ^{
            if (completion) completion(resp);
        });
    });
}

+ (void)triggerActionAtPath:(NSString *)path
              confirmHeader:(NSString *)confirm
                 completion:(void (^)(EldenLocalResponse *))completion {
    NSString *pathCopy = [path copy];
    NSString *confirmCopy = [confirm copy];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        EldenLocalResponse *resp = performLoopbackRequest(@"POST", pathCopy, confirmCopy, nil, nil);
        dispatch_async(dispatch_get_main_queue(), ^{
            if (completion) completion(resp);
        });
    });
}

+ (void)triggerHapticsCommand:(NSString *)command
                   completion:(nullable void (^)(EldenLocalResponse *))completion {
    NSString *cmdCopy = [command copy];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), ^{
        NSData *body = [cmdCopy dataUsingEncoding:NSUTF8StringEncoding];
        EldenLocalResponse *resp = performLoopbackRequest(@"POST", @"/local/haptics", nil, body, @"text/plain; charset=utf-8");
        if (completion) {
            dispatch_async(dispatch_get_main_queue(), ^{
                completion(resp);
            });
        }
    });
}

@end
