// SPDX-License-Identifier: BSD-2-Clause-Patent
// Lightweight, non-blocking loopback UDP client (127.0.0.1:18081) for TB322FC Dual AW86937 haptics.
// Zero main-thread blocking (MSG_DONTWAIT), zero Seatbelt sysctl-write hazards.
#pragma once

#import <Foundation/Foundation.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define ELDEN_HAPTICS_UDP_PORT  18081u
#define ELDEN_HAPTICS_PLIST     "/private/var/mobile/Library/Preferences/com.elden.haptics.plist"

typedef struct {
    BOOL enabled;
    BOOL keyboardEnabled;
    int  strength;   // 20..100 (presets: 40=light, 75=medium, 100=strong)
    int  channel;    // 3=both, 1=left, 2=right
    int  playMode;   // 1=RAM crisp, 2=CONT smooth, 0=auto
} EldenHapticsConfig;

static inline EldenHapticsConfig eldenHapticsDefaultConfig(void)
{
    EldenHapticsConfig cfg;
    cfg.enabled = YES;
    cfg.keyboardEnabled = YES;
    cfg.strength = 75;
    cfg.channel = 3;
    cfg.playMode = 1;
    return cfg;
}

static inline EldenHapticsConfig eldenHapticsLoadConfig(void)
{
    EldenHapticsConfig cfg = eldenHapticsDefaultConfig();
    NSDictionary *dict = [NSDictionary dictionaryWithContentsOfFile:@ELDEN_HAPTICS_PLIST];
    if (![dict isKindOfClass:[NSDictionary class]]) {
        return cfg;
    }
    NSNumber *v;
    if ((v = dict[@"enabled"]) && [v isKindOfClass:[NSNumber class]]) {
        cfg.enabled = [v boolValue];
    }
    if ((v = dict[@"keyboardEnabled"]) && [v isKindOfClass:[NSNumber class]]) {
        cfg.keyboardEnabled = [v boolValue];
    }
    if ((v = dict[@"strength"]) && [v isKindOfClass:[NSNumber class]]) {
        int s = [v intValue];
        if (s >= 20 && s <= 100) cfg.strength = s;
    }
    if ((v = dict[@"channel"]) && [v isKindOfClass:[NSNumber class]]) {
        int c = [v intValue];
        if (c >= 1 && c <= 3) cfg.channel = c;
    }
    if ((v = dict[@"playMode"]) && [v isKindOfClass:[NSNumber class]]) {
        int m = [v intValue];
        if (m >= 0 && m <= 2) cfg.playMode = m;
    }
    return cfg;
}

static inline void eldenHapticsSendUdp(const char *cmd)
{
    if (!cmd || !cmd[0]) return;
    static int sSock = -1;
    static dispatch_once_t once;
    static struct sockaddr_in sAddr;
    dispatch_once(&once, ^{
        int fd = socket(AF_INET, SOCK_DGRAM, 0);
        if (fd >= 0) {
            memset(&sAddr, 0, sizeof(sAddr));
            sAddr.sin_family = AF_INET;
            sAddr.sin_port = htons(ELDEN_HAPTICS_UDP_PORT);
            sAddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            sSock = fd;
        }
    });
    if (sSock < 0) return;
    size_t len = strlen(cmd);
    if (len == 0 || len > 63) return;
    (void)sendto(sSock, cmd, len, MSG_DONTWAIT,
                 (const struct sockaddr *)&sAddr, sizeof(sAddr));
}

static inline void eldenHapticsPushConfig(EldenHapticsConfig cfg)
{
    char buf[64];
    int n = snprintf(buf, sizeof(buf), "cfg:%d:%d:%d:%d:%d",
                     cfg.enabled ? 1 : 0,
                     cfg.keyboardEnabled ? 1 : 0,
                     cfg.strength,
                     cfg.channel,
                     cfg.playMode);
    if (n > 0 && (size_t)n < sizeof(buf)) {
        eldenHapticsSendUdp(buf);
    }
}
