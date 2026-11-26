// SPDX-License-Identifier: BSD-2-Clause-Patent
// v29 Hardware Verification Tests for iPadOS 27.2.1 (24B156):
//   - hw-v29/bt-bootstrap-sysctl (kern.elden_bt_bootstrap 32B ABI)
//   - hw-v29/audio-input-route   (AVAudioSession built-in mic route visibility)
//   - hw-v29/haptics-sysctl-status (kern.elden_haptics Phase 2 status)
#import "Suite.h"
#import <AVFAudio/AVFAudio.h>
#include <errno.h>
#include <stdint.h>
#include <string.h>
#include <sys/sysctl.h>

#define ELDEN_BT_BOOT_ABI_VERSION 1u
#define ELDEN_BT_QCA_MANUFACTURER 0x001du

enum EldenBtBootState {
    EldenBtBootOff      = 0,
    EldenBtBootStarting = 1,
    EldenBtBootReady    = 2,
    EldenBtBootFailed   = 3,
};

typedef struct {
    uint32_t version;
    uint32_t state;
    uint16_t manufacturer;
    uint16_t patch_version;
    int32_t  error;
    uint64_t epoch;
    uint8_t  bdaddr[6];
    uint16_t reserved;
} EldenBtBootStatus;

_Static_assert(sizeof(EldenBtBootStatus) == 32, "EldenBtBootStatus ABI must be 32 bytes");

static NSString *BtStateLabel(uint32_t state) {
    switch (state) {
        case EldenBtBootOff:      return @"Off";
        case EldenBtBootStarting: return @"Starting";
        case EldenBtBootReady:    return @"Ready";
        case EldenBtBootFailed:   return @"Failed";
        default:                  return @"Unknown";
    }
}

void GSRegisterHardwareV29Tests(void) {
    GSRegister(@"hw-v29", @"bt-bootstrap-sysctl", 15, ^GSResult * {
        EldenBtBootStatus st = {0};
        size_t sz = sizeof(st);
        if (sysctlbyname("kern.elden_bt_bootstrap", &st, &sz, NULL, 0) != 0) {
            int en = errno;
            if (en == ENOENT) {
                GSResult *r = [GSResult info:@"kern.elden_bt_bootstrap absent (older kernel or elden-bt disabled)"];
                r.details[@"sysctl_present"] = @NO;
                r.details[@"errno"] = @(en);
                return r;
            }
            return [GSResult fail:[NSString stringWithFormat:@"sysctlbyname(kern.elden_bt_bootstrap) failed errno=%d (%s)", en, strerror(en)]];
        }

        if (sz != sizeof(st)) {
            return [GSResult fail:[NSString stringWithFormat:@"kern.elden_bt_bootstrap size mismatch: got %zu want %zu", sz, sizeof(st)]];
        }

        NSString *stateStr = BtStateLabel(st.state);
        NSString *mfgStr   = [NSString stringWithFormat:@"0x%04x", (unsigned)st.manufacturer];
        NSString *patchStr = [NSString stringWithFormat:@"0x%04x", (unsigned)st.patch_version];
        NSString *addrStr  = [NSString stringWithFormat:@"%02X:%02X:%02X:%02X:%02X:%02X",
                              st.bdaddr[0], st.bdaddr[1], st.bdaddr[2],
                              st.bdaddr[3], st.bdaddr[4], st.bdaddr[5]];
        BOOL addrNonZero = (st.bdaddr[0] | st.bdaddr[1] | st.bdaddr[2] |
                            st.bdaddr[3] | st.bdaddr[4] | st.bdaddr[5]) != 0;

        GSResult *r = nil;
        if (st.version != ELDEN_BT_BOOT_ABI_VERSION) {
            r = [GSResult fail:[NSString stringWithFormat:@"unexpected BT ABI version %u (expected %u)",
                                (unsigned)st.version, (unsigned)ELDEN_BT_BOOT_ABI_VERSION]];
        } else if (st.state == EldenBtBootReady) {
            if (st.manufacturer == ELDEN_BT_QCA_MANUFACTURER && addrNonZero) {
                r = [GSResult pass:[NSString stringWithFormat:@"state=Ready manufacturer=%@ patch=%@ bdaddr=%@",
                                    mfgStr, patchStr, addrStr]];
            } else {
                r = [GSResult fail:[NSString stringWithFormat:@"state=Ready but invalid QCA identity: manufacturer=%@ bdaddr=%@",
                                    mfgStr, addrStr]];
            }
        } else if (st.state == EldenBtBootOff) {
            r = [GSResult info:[NSString stringWithFormat:@"state=Off (elden-bt=0 or radio off) manufacturer=%@ patch=%@",
                                mfgStr, patchStr]];
        } else if (st.state == EldenBtBootStarting) {
            r = [GSResult info:@"state=Starting (WCN7861 bootstrap in progress)"];
        } else if (st.state == EldenBtBootFailed) {
            r = [GSResult fail:[NSString stringWithFormat:@"state=Failed error=%d epoch=%llu",
                                (int)st.error, (unsigned long long)st.epoch]];
        } else {
            r = [GSResult fail:[NSString stringWithFormat:@"unknown BT bootstrap state %u", (unsigned)st.state]];
        }

        r.details[@"sysctl_present"] = @YES;
        r.details[@"version"] = @(st.version);
        r.details[@"state_code"] = @(st.state);
        r.details[@"state"] = stateStr;
        r.details[@"manufacturer"] = mfgStr;
        r.details[@"manufacturer_id"] = @(st.manufacturer);
        r.details[@"patch"] = patchStr;
        r.details[@"patch_version"] = @(st.patch_version);
        r.details[@"bdaddr"] = addrStr;
        r.details[@"epoch"] = @(st.epoch);
        r.details[@"error"] = @(st.error);
        return r;
    });

    GSRegister(@"hw-v29", @"audio-input-route", 15, ^GSResult * {
        AVAudioSession *session = [AVAudioSession sharedInstance];
        NSError *catErr = nil;
        BOOL catOk = [session setCategory:AVAudioSessionCategoryPlayAndRecord
                              withOptions:AVAudioSessionCategoryOptionMixWithOthers | AVAudioSessionCategoryOptionDefaultToSpeaker
                                    error:&catErr];
        NSError *actErr = nil;
        BOOL actOk = [session setActive:YES error:&actErr];

        NSArray<AVAudioSessionPortDescription *> *inputs = session.availableInputs ?: @[];
        NSMutableArray<NSDictionary *> *inputSummary = [NSMutableArray array];
        BOOL foundBuiltInMic = NO;
        NSString *builtInName = nil;

        for (AVAudioSessionPortDescription *port in inputs) {
            BOOL isBuiltIn = [port.portType isEqualToString:AVAudioSessionPortBuiltInMic];
            if (isBuiltIn) {
                foundBuiltInMic = YES;
                builtInName = port.portName ?: port.portType;
            }
            [inputSummary addObject:@{
                @"portType": port.portType ?: @"",
                @"portName": port.portName ?: @"",
                @"uid": port.UID ?: @"",
                @"channels": @(port.channels.count),
                @"dataSources": @(port.dataSources.count),
            }];
        }

        NSMutableArray<NSString *> *routeInputs = [NSMutableArray array];
        for (AVAudioSessionPortDescription *p in session.currentRoute.inputs ?: @[]) {
            [routeInputs addObject:[NSString stringWithFormat:@"%@(%@)", p.portName ?: @"", p.portType ?: @""]];
            if ([p.portType isEqualToString:AVAudioSessionPortBuiltInMic]) {
                foundBuiltInMic = YES;
                if (!builtInName) builtInName = p.portName ?: p.portType;
            }
        }

        BOOL inputAvail = session.isInputAvailable;
        double sampleRate = session.sampleRate;
        NSInteger inputCh = session.inputNumberOfChannels;
        NSInteger maxInputCh = session.maximumInputNumberOfChannels;
        if (actOk) {
            [session setActive:NO withOptions:AVAudioSessionSetActiveOptionNotifyOthersOnDeactivation error:nil];
        }

        GSResult *r = nil;
        if (foundBuiltInMic) {
            r = [GSResult pass:[NSString stringWithFormat:@"BuiltInMic visible (%@, %lu input(s), %ld ch / max %ld, %.0f Hz)",
                                builtInName ?: @"BuiltInMic", (unsigned long)inputs.count,
                                (long)inputCh, (long)maxInputCh, sampleRate]];
        } else {
            r = [GSResult fail:[NSString stringWithFormat:@"BuiltInMic not found in AVAudioSession.availableInputs (count=%lu inputAvailable=%@ catErr=%@ actErr=%@)",
                                (unsigned long)inputs.count, inputAvail ? @"YES" : @"NO",
                                catErr.localizedDescription ?: @"none", actErr.localizedDescription ?: @"none"]];
        }

        r.details[@"category_ok"] = @(catOk);
        r.details[@"active_ok"] = @(actOk);
        if (catErr) r.details[@"category_error"] = catErr.localizedDescription ?: @"";
        if (actErr) r.details[@"active_error"] = actErr.localizedDescription ?: @"";
        r.details[@"input_available"] = @(inputAvail);
        r.details[@"sample_rate"] = @(sampleRate);
        r.details[@"input_channels"] = @(inputCh);
        r.details[@"max_input_channels"] = @(maxInputCh);
        r.details[@"input_count"] = @(inputs.count);
        r.details[@"builtin_mic_found"] = @(foundBuiltInMic);
        r.details[@"inputs"] = inputSummary;
        r.details[@"current_route_inputs"] = routeInputs;
        return r;
    });

    GSRegister(@"hw-v29", @"haptics-sysctl-status", 15, ^GSResult * {
        char buf[256] = {0};
        size_t sz = sizeof(buf) - 1;
        if (sysctlbyname("kern.elden_haptics", buf, &sz, NULL, 0) != 0) {
            int en = errno;
            if (en == ENOENT) {
                GSResult *r = [GSResult info:@"kern.elden_haptics absent (inactive / older kernel)"];
                r.details[@"sysctl_present"] = @NO;
                r.details[@"errno"] = @(en);
                return r;
            }
            return [GSResult fail:[NSString stringWithFormat:@"sysctlbyname(kern.elden_haptics) failed errno=%d (%s)", en, strerror(en)]];
        }
        buf[sizeof(buf) - 1] = '\0';
        NSString *raw = @(buf);

        NSInteger abiVer = -1;
        NSInteger readyMask = 0;
        NSMutableDictionary *parsed = [NSMutableDictionary dictionary];
        for (NSString *tok in [raw componentsSeparatedByCharactersInSet:[NSCharacterSet whitespaceCharacterSet]]) {
            NSRange eq = [tok rangeOfString:@"="];
            if (eq.location == NSNotFound) continue;
            NSString *k = [tok substringToIndex:eq.location];
            NSString *v = [tok substringFromIndex:eq.location + 1];
            parsed[k] = v;
            if ([k isEqualToString:@"v"]) abiVer = v.integerValue;
            else if ([k isEqualToString:@"ready"]) readyMask = v.integerValue;
        }

        GSResult *r = nil;
        if (abiVer == 2 && readyMask > 0) {
            r = [GSResult pass:[NSString stringWithFormat:@"kern.elden_haptics active: %@", raw]];
        } else if (abiVer == 2 && readyMask == 0) {
            r = [GSResult info:[NSString stringWithFormat:@"kern.elden_haptics v=2 inactive (ready=0): %@", raw]];
        } else {
            r = [GSResult fail:[NSString stringWithFormat:@"unexpected kern.elden_haptics format: %@", raw]];
        }
        r.details[@"sysctl_present"] = @YES;
        r.details[@"abi_version"] = @(abiVer);
        r.details[@"ready_mask"] = @(readyMask);
        r.details[@"raw"] = raw;
        r.details[@"parsed"] = parsed;
        return r;
    });
}
