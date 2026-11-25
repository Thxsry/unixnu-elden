// SPDX-License-Identifier: BSD-2-Clause-Patent
// Tab 3: Auto-refreshing Hardware Diagnostics Dashboard (BT, Haptics, Battery, Kernel, Loopback Daemon).
#import "EldenHardwareStatusVC.h"
#import "EldenLocalClient.h"
#import "EldenUIHelpers.h"

@interface EldenHardwareStatusVC ()
// Connection & IOKit summary
@property (nonatomic, strong) UIView *daemonBadgePill;
@property (nonatomic, strong) UILabel *daemonBadgeLabel;
@property (nonatomic, strong) UILabel *daemonLatencyLabel;
@property (nonatomic, strong) UILabel *iokitSummaryLabel;

// Bluetooth card
@property (nonatomic, strong) UIView *btBadgePill;
@property (nonatomic, strong) UILabel *btBadgeLabel;
@property (nonatomic, strong) UILabel *btAddrLabel;
@property (nonatomic, strong) UILabel *btPatchLabel;
@property (nonatomic, strong) UILabel *btMfgLabel;
@property (nonatomic, strong) UILabel *btEpochLabel;

// Haptics card
@property (nonatomic, strong) UIView *hapBadgePill;
@property (nonatomic, strong) UILabel *hapBadgeLabel;
@property (nonatomic, strong) UILabel *hapLeftLabel;
@property (nonatomic, strong) UILabel *hapRightLabel;
@property (nonatomic, strong) UILabel *hapRawLabel;

// Battery card
@property (nonatomic, strong) UIView *batBadgePill;
@property (nonatomic, strong) UILabel *batBadgeLabel;
@property (nonatomic, strong) UILabel *batLevelLabel;
@property (nonatomic, strong) UILabel *batVoltCurrLabel;
@property (nonatomic, strong) UILabel *batTempCycleLabel;
@property (nonatomic, strong) UILabel *batServiceLabel;

// Kernel card
@property (nonatomic, strong) UILabel *kernBuildLabel;
@property (nonatomic, strong) UILabel *kernReleaseLabel;
@property (nonatomic, strong) UILabel *kernUptimeLabel;
@property (nonatomic, strong) UILabel *kernBoottimeLabel;

@property (nonatomic, strong, nullable) NSTimer *refreshTimer;
@end

@implementation EldenHardwareStatusVC

- (void)dealloc {
    [self.refreshTimer invalidate];
    [NSNotificationCenter.defaultCenter removeObserver:self];
}

- (void)viewDidLoad {
    [super viewDidLoad];
    self.title = @"Hardware Status";
    self.view.backgroundColor = UIColor.systemGroupedBackgroundColor;
    UIDevice.currentDevice.batteryMonitoringEnabled = YES;

    [self buildInterface];
    [self refreshAll];

    [NSNotificationCenter.defaultCenter addObserver:self
                                           selector:@selector(refreshAll)
                                               name:UIApplicationDidBecomeActiveNotification
                                             object:nil];
}

- (void)viewWillAppear:(BOOL)animated {
    [super viewWillAppear:animated];
    [self refreshAll];
    if (!self.refreshTimer) {
        __weak typeof(self) weakSelf = self;
        self.refreshTimer = [NSTimer scheduledTimerWithTimeInterval:3.0 repeats:YES block:^(NSTimer * _Nonnull timer) {
            (void)timer;
            [weakSelf refreshAll];
        }];
    }
}

- (void)viewWillDisappear:(BOOL)animated {
    [super viewWillDisappear:animated];
    [self.refreshTimer invalidate];
    self.refreshTimer = nil;
}

- (UIView *)wrapBadge:(UIView *)pill {
    UIView *w = [[UIView alloc] init];
    w.translatesAutoresizingMaskIntoConstraints = NO;
    [w addSubview:pill];
    [NSLayoutConstraint activateConstraints:@[
        [pill.topAnchor constraintEqualToAnchor:w.topAnchor],
        [pill.bottomAnchor constraintEqualToAnchor:w.bottomAnchor],
        [pill.leadingAnchor constraintEqualToAnchor:w.leadingAnchor],
        [pill.trailingAnchor constraintLessThanOrEqualToAnchor:w.trailingAnchor],
    ]];
    return w;
}

- (UIStackView *)makeRow:(NSArray<UIView *> *)views {
    UIStackView *row = [[UIStackView alloc] initWithArrangedSubviews:views];
    row.axis = UILayoutConstraintAxisHorizontal;
    row.distribution = UIStackViewDistributionFillEqually;
    row.spacing = 10.0;
    return row;
}

- (UIView *)makeSectionCard:(NSString *)title
                      badge:(UIView * _Nullable)badgePill
                     action:(UIButton * _Nullable)rightButton
                   contents:(NSArray<UIView *> *)contents {
    UIView *card = EldenMakeCardView(18.0);
    UILabel *t = [[UILabel alloc] init];
    t.text = title;
    t.textColor = UIColor.labelColor;
    t.font = [UIFont systemFontOfSize:17.0 weight:UIFontWeightBold];

    NSMutableArray<UIView *> *hdrViews = [NSMutableArray arrayWithObject:t];
    if (rightButton) [hdrViews addObject:rightButton];
    UIStackView *hdr = [[UIStackView alloc] initWithArrangedSubviews:hdrViews];
    hdr.axis = UILayoutConstraintAxisHorizontal;
    hdr.alignment = UIStackViewAlignmentCenter;
    hdr.spacing = 8.0;

    NSMutableArray<UIView *> *arranged = [NSMutableArray arrayWithObject:hdr];
    if (badgePill) [arranged addObject:[self wrapBadge:badgePill]];
    [arranged addObjectsFromArray:contents];

    UIStackView *stack = [[UIStackView alloc] initWithArrangedSubviews:arranged];
    stack.translatesAutoresizingMaskIntoConstraints = NO;
    stack.axis = UILayoutConstraintAxisVertical;
    stack.spacing = 10.0;
    [card addSubview:stack];
    [NSLayoutConstraint activateConstraints:@[
        [stack.topAnchor constraintEqualToAnchor:card.topAnchor constant:15.0],
        [stack.bottomAnchor constraintEqualToAnchor:card.bottomAnchor constant:-15.0],
        [stack.leadingAnchor constraintEqualToAnchor:card.leadingAnchor constant:16.0],
        [stack.trailingAnchor constraintEqualToAnchor:card.trailingAnchor constant:-16.0],
    ]];
    return card;
}

- (void)buildInterface {
    UIStackView *rootStack = nil;
    (void)EldenInstallCenteredScrollStack(self, 680.0, &rootStack);

    // ---- 1. Loopback Daemon & IOKit Presence Card ----
    UIButtonConfiguration *refCfg = [UIButtonConfiguration tintedButtonConfiguration];
    refCfg.title = @"Refresh";
    refCfg.cornerStyle = UIButtonConfigurationCornerStyleCapsule;
    refCfg.buttonSize = UIButtonConfigurationSizeSmall;
    UIButton *refBtn = [UIButton buttonWithConfiguration:refCfg primaryAction:nil];
    [refBtn addTarget:self action:@selector(onTapRefresh) forControlEvents:UIControlEventTouchUpInside];
    [refBtn setContentHuggingPriority:UILayoutPriorityRequired forAxis:UILayoutConstraintAxisHorizontal];

    UILabel *dBadge = nil, *dLat = nil, *dIo = nil;
    self.daemonBadgePill = EldenMakeBadgePill(@"● Connecting 127.0.0.1:8080…", &dBadge);
    self.daemonBadgeLabel = dBadge;
    UIView *tLat = EldenMakeMetricTile(@"Loopback /local/hwstatus", &dLat);
    UIView *tIo  = EldenMakeMetricTile(@"IOKit Services (bat / hap / bt)", &dIo);
    self.daemonLatencyLabel = dLat;
    self.iokitSummaryLabel = dIo;
    [rootStack addArrangedSubview:[self makeSectionCard:@"unixnu-appinstd Loopback"
                                                  badge:self.daemonBadgePill
                                                 action:refBtn
                                               contents:@[[self makeRow:@[tLat, tIo]]]]];

    // ---- 2. Bluetooth Card ----
    UILabel *btB = nil, *btA = nil, *btP = nil, *btM = nil, *btE = nil;
    self.btBadgePill = EldenMakeBadgePill(@"● Reading kern.elden_bt_bootstrap…", &btB);
    self.btBadgeLabel = btB;
    UIView *tBtA = EldenMakeMetricTile(@"BD_ADDR", &btA);
    UIView *tBtP = EldenMakeMetricTile(@"WCN7861 Patch", &btP);
    UIView *tBtM = EldenMakeMetricTile(@"Manufacturer / IOKit", &btM);
    UIView *tBtE = EldenMakeMetricTile(@"Epoch / Error", &btE);
    self.btAddrLabel = btA;
    self.btPatchLabel = btP;
    self.btMfgLabel = btM;
    self.btEpochLabel = btE;
    [rootStack addArrangedSubview:[self makeSectionCard:@"Bluetooth (WCN7861)"
                                                  badge:self.btBadgePill
                                                 action:nil
                                               contents:@[[self makeRow:@[tBtA, tBtP]],
                                                          [self makeRow:@[tBtM, tBtE]]]]];

    // ---- 3. Dual X-Axis Haptics Card ----
    UILabel *hB = nil, *hL = nil, *hR = nil;
    self.hapBadgePill = EldenMakeBadgePill(@"● Reading kern.elden_haptics…", &hB);
    self.hapBadgeLabel = hB;
    UIView *tHL = EldenMakeMetricTile(@"Left AW86937", &hL);
    UIView *tHR = EldenMakeMetricTile(@"Right AW86937", &hR);
    self.hapLeftLabel = hL;
    self.hapRightLabel = hR;
    self.hapRawLabel = [[UILabel alloc] init];
    self.hapRawLabel.text = @"—";
    self.hapRawLabel.textColor = UIColor.secondaryLabelColor;
    self.hapRawLabel.font = [UIFont monospacedSystemFontOfSize:11.5 weight:UIFontWeightRegular];
    self.hapRawLabel.numberOfLines = 0;
    [rootStack addArrangedSubview:[self makeSectionCard:@"Dual X-Axis Haptics (AW86937)"
                                                  badge:self.hapBadgePill
                                                 action:nil
                                               contents:@[[self makeRow:@[tHL, tHR]], self.hapRawLabel]]];

    // ---- 4. Battery & Power Card ----
    UILabel *baB = nil, *baL = nil, *baV = nil, *baT = nil, *baS = nil;
    self.batBadgePill = EldenMakeBadgePill(@"● Reading IOKit PowerSource…", &baB);
    self.batBadgeLabel = baB;
    UIView *tBaL = EldenMakeMetricTile(@"Capacity / State", &baL);
    UIView *tBaV = EldenMakeMetricTile(@"Voltage / Current", &baV);
    UIView *tBaT = EldenMakeMetricTile(@"Temp / Cycles / Thermal", &baT);
    UIView *tBaS = EldenMakeMetricTile(@"IOKit Service", &baS);
    self.batLevelLabel = baL;
    self.batVoltCurrLabel = baV;
    self.batTempCycleLabel = baT;
    self.batServiceLabel = baS;
    [rootStack addArrangedSubview:[self makeSectionCard:@"Battery & Thermal"
                                                  badge:self.batBadgePill
                                                 action:nil
                                               contents:@[[self makeRow:@[tBaL, tBaV]],
                                                          [self makeRow:@[tBaT, tBaS]]]]];

    // ---- 5. Kernel & Uptime Card ----
    UILabel *kB = nil, *kR = nil, *kU = nil, *kBt = nil;
    UIView *tKB  = EldenMakeMetricTile(@"kern.osversion / Model", &kB);
    UIView *tKR  = EldenMakeMetricTile(@"kern.osrelease / Mode", &kR);
    UIView *tKU  = EldenMakeMetricTile(@"Uptime (kern.boottime)", &kU);
    UIView *tKBt = EldenMakeMetricTile(@"Boot Timestamp / Reboot Sysctl", &kBt);
    self.kernBuildLabel = kB;
    self.kernReleaseLabel = kR;
    self.kernUptimeLabel = kU;
    self.kernBoottimeLabel = kBt;
    [rootStack addArrangedSubview:[self makeSectionCard:@"Kernel & Uptime"
                                                  badge:nil
                                                 action:nil
                                               contents:@[[self makeRow:@[tKB, tKR]],
                                                          [self makeRow:@[tKU, tKBt]]]]];
}

- (void)onTapRefresh {
    [EldenLocalClient triggerHapticsCommand:@"selection" completion:nil];
    [self refreshAll];
}

- (NSString *)localThermalString {
    switch (NSProcessInfo.processInfo.thermalState) {
        case NSProcessInfoThermalStateNominal:  return @"Nominal";
        case NSProcessInfoThermalStateFair:     return @"Fair";
        case NSProcessInfoThermalStateSerious:  return @"Serious";
        case NSProcessInfoThermalStateCritical: return @"Critical";
        default:                                return @"Unknown";
    }
}

- (void)refreshAll {
    __weak typeof(self) weakSelf = self;
    [EldenLocalClient fetchHwStatusWithCompletion:^(EldenLocalResponse * _Nonnull resp) {
        __strong typeof(weakSelf) self = weakSelf;
        if (!self) return;

        if (!resp.connected || resp.httpStatus != 200 || !resp.json) {
            EldenStyleBadgePill(self.daemonBadgePill, self.daemonBadgeLabel, @"● Loopback Disconnected", UIColor.systemRedColor);
            self.daemonLatencyLabel.text = resp.errorMessage ?: @"Offline";
            self.iokitSummaryLabel.text = @"—";
            EldenStyleBadgePill(self.btBadgePill, self.btBadgeLabel, @"● Unavailable (Daemon Offline)", UIColor.systemGrayColor);
            EldenStyleBadgePill(self.hapBadgePill, self.hapBadgeLabel, @"● Unavailable (Daemon Offline)", UIColor.systemGrayColor);
            [self updateBatteryFallbackOnly];
            return;
        }

        NSDictionary *j = resp.json;
        NSDictionary *iokit = [j[@"iokit"] isKindOfClass:[NSDictionary class]] ? j[@"iokit"] : @{};
        BOOL ioBat = [iokit[@"battery"] boolValue];
        BOOL ioHap = [iokit[@"EldenHaptics"] boolValue];
        BOOL ioBt  = [iokit[@"bluetooth"] boolValue];

        EldenStyleBadgePill(self.daemonBadgePill, self.daemonBadgeLabel, @"● Connected (127.0.0.1:8080)", UIColor.systemGreenColor);
        self.daemonLatencyLabel.text = [NSString stringWithFormat:@"HTTP 200 · %.1f ms", resp.latencyMs];
        self.iokitSummaryLabel.text = [NSString stringWithFormat:@"bat:%@ · hap:%@ · bt:%@",
                                       ioBat ? @"YES" : @"no",
                                       ioHap ? @"YES" : @"no",
                                       ioBt  ? @"YES" : @"no"];

        // ---- Bluetooth ----
        NSDictionary *bt = [j[@"bt_bootstrap"] isKindOfClass:[NSDictionary class]] ? j[@"bt_bootstrap"] : @{};
        BOOL btSys = [bt[@"sysctl_present"] boolValue];
        NSString *btState = [bt[@"state"] isKindOfClass:[NSString class]] ? bt[@"state"] : @"Unknown";
        NSString *btMfg = [bt[@"mfg"] isKindOfClass:[NSString class]] ? bt[@"mfg"] : @"0x0000";
        NSString *btPatch = [bt[@"patch"] isKindOfClass:[NSString class]] ? bt[@"patch"] : @"0x0000";
        NSString *btAddr = [bt[@"bdaddr"] isKindOfClass:[NSString class]] ? bt[@"bdaddr"] : @"00:00:00:00:00:00";
        long long btEpoch = [bt[@"epoch"] respondsToSelector:@selector(longLongValue)] ? [bt[@"epoch"] longLongValue] : 0;
        NSInteger btErr = [bt[@"error"] respondsToSelector:@selector(integerValue)] ? [bt[@"error"] integerValue] : 0;

        if (!btSys) {
            EldenStyleBadgePill(self.btBadgePill, self.btBadgeLabel, @"● kern.elden_bt_bootstrap Absent", UIColor.systemOrangeColor);
        } else if ([btState isEqualToString:@"Ready"]) {
            EldenStyleBadgePill(self.btBadgePill, self.btBadgeLabel, @"● Ready (QCA WCN7861 Active)", UIColor.systemGreenColor);
        } else if ([btState isEqualToString:@"Starting"]) {
            EldenStyleBadgePill(self.btBadgePill, self.btBadgeLabel, @"● Starting Bootstrap…", UIColor.systemBlueColor);
        } else if ([btState isEqualToString:@"Off"]) {
            EldenStyleBadgePill(self.btBadgePill, self.btBadgeLabel, @"● Off (elden-bt=0 / Radio Off)", UIColor.systemGrayColor);
        } else {
            EldenStyleBadgePill(self.btBadgePill, self.btBadgeLabel,
                                [NSString stringWithFormat:@"● Failed (err=%ld)", (long)btErr], UIColor.systemRedColor);
        }
        self.btAddrLabel.text = btAddr;
        self.btPatchLabel.text = btPatch;
        self.btMfgLabel.text = [NSString stringWithFormat:@"%@ · IOKit:%@", btMfg, ioBt ? @"OK" : @"no"];
        self.btEpochLabel.text = [NSString stringWithFormat:@"ep=%lld · err=%ld", btEpoch, (long)btErr];

        // ---- Haptics ----
        NSDictionary *hap = [j[@"haptics"] isKindOfClass:[NSDictionary class]] ? j[@"haptics"] : @{};
        BOOL hapSys = [hap[@"sysctl_present"] boolValue];
        NSString *hapRaw = [hap[@"status"] isKindOfClass:[NSString class]] ? hap[@"status"] : @"";
        EldenHapticsParsed *hp = [EldenHapticsParsed parseStatusString:hapRaw];
        if (!hapSys) {
            EldenStyleBadgePill(self.hapBadgePill, self.hapBadgeLabel, @"● kern.elden_haptics Absent", UIColor.systemOrangeColor);
            self.hapLeftLabel.text = @"—";
            self.hapRightLabel.text = @"—";
            self.hapRawLabel.text = @"kern.elden_haptics unavailable";
        } else if (hp.valid && hp.readyMask > 0) {
            EldenStyleBadgePill(self.hapBadgePill, self.hapBadgeLabel,
                                [NSString stringWithFormat:@"● v=%ld Ready (IOKit:%@ · played=%ld)",
                                 (long)hp.version, ioHap ? @"OK" : @"no", (long)hp.playedCount],
                                UIColor.systemGreenColor);
            self.hapLeftLabel.text = hp.leftDetail;
            self.hapRightLabel.text = hp.rightDetail;
            self.hapRawLabel.text = hapRaw;
        } else {
            EldenStyleBadgePill(self.hapBadgePill, self.hapBadgeLabel,
                                [NSString stringWithFormat:@"● v=%ld Inactive (ready=0)", (long)hp.version],
                                UIColor.systemOrangeColor);
            self.hapLeftLabel.text = hp.leftDetail;
            self.hapRightLabel.text = hp.rightDetail;
            self.hapRawLabel.text = hapRaw.length ? hapRaw : @"inactive";
        }

        // ---- Battery ----
        NSDictionary *bat = [j[@"battery"] isKindOfClass:[NSDictionary class]] ? j[@"battery"] : @{};
        [self updateBatteryFromDict:bat];

        // ---- Kernel & Uptime ----
        NSString *osVer = [j[@"osversion"] isKindOfClass:[NSString class]] ? j[@"osversion"] : @"—";
        NSString *osRel = [j[@"osrelease"] isKindOfClass:[NSString class]] ? j[@"osrelease"] : @"—";
        NSString *hwMod = [j[@"hw_model"] isKindOfClass:[NSString class]] ? j[@"hw_model"] : @"—";
        NSString *bMode = [j[@"boot_mode"] isKindOfClass:[NSString class]] ? j[@"boot_mode"] : @"normal";
        long long upSec = [j[@"uptime_s"] respondsToSelector:@selector(longLongValue)] ? [j[@"uptime_s"] longLongValue] : -1;
        long long btSec = [j[@"boottime_s"] respondsToSelector:@selector(longLongValue)] ? [j[@"boottime_s"] longLongValue] : 0;
        BOOL rebReady = [j[@"reboot_sysctl_ready"] boolValue];

        self.kernBuildLabel.text = [NSString stringWithFormat:@"%@ · %@", osVer, hwMod];
        self.kernReleaseLabel.text = [NSString stringWithFormat:@"Darwin %@ · %@", osRel, bMode];
        self.kernUptimeLabel.text = EldenFormatUptime(upSec);
        if (btSec > 0) {
            NSDateFormatter *df = [[NSDateFormatter alloc] init];
            df.dateFormat = @"MM-dd HH:mm:ss";
            NSString *ts = [df stringFromDate:[NSDate dateWithTimeIntervalSince1970:(NSTimeInterval)btSec]];
            self.kernBoottimeLabel.text = [NSString stringWithFormat:@"%@ · reboot:%@", ts, rebReady ? @"OK" : @"no"];
        } else {
            self.kernBoottimeLabel.text = [NSString stringWithFormat:@"— · reboot:%@", rebReady ? @"OK" : @"no"];
        }
    }];
}

- (void)updateBatteryFallbackOnly {
    float lvl = UIDevice.currentDevice.batteryLevel;
    EldenStyleBadgePill(self.batBadgePill, self.batBadgeLabel, @"● Local UIDevice Only", UIColor.systemOrangeColor);
    self.batLevelLabel.text = (lvl >= 0.0f) ? [NSString stringWithFormat:@"%d%%", (int)(lvl * 100.0f + 0.5f)] : @"Unknown";
    self.batVoltCurrLabel.text = @"—";
    self.batTempCycleLabel.text = [self localThermalString];
    self.batServiceLabel.text = @"UIDevice fallback";
}

- (void)updateBatteryFromDict:(NSDictionary *)bat {
    BOOL present = [bat[@"iokit_present"] boolValue];
    NSString *svc = [bat[@"service"] isKindOfClass:[NSString class]] ? bat[@"service"] : @"";
    if (!present) {
        [self updateBatteryFallbackOnly];
        return;
    }

    BOOL charging = [bat[@"IsCharging"] boolValue];
    BOOL ext = [bat[@"ExternalConnected"] boolValue];
    BOOL full = [bat[@"FullyCharged"] boolValue];
    NSNumber *curCap = [bat[@"CurrentCapacity"] isKindOfClass:[NSNumber class]] ? bat[@"CurrentCapacity"] : nil;
    NSNumber *maxCap = [bat[@"MaxCapacity"] isKindOfClass:[NSNumber class]] ? bat[@"MaxCapacity"] : nil;
    NSNumber *volt = [bat[@"Voltage"] isKindOfClass:[NSNumber class]] ? bat[@"Voltage"] : nil;
    NSNumber *amp = [bat[@"InstantAmperage"] isKindOfClass:[NSNumber class]] ? bat[@"InstantAmperage"]
                  : ([bat[@"Amperage"] isKindOfClass:[NSNumber class]] ? bat[@"Amperage"] : nil);
    NSNumber *temp = [bat[@"Temperature"] isKindOfClass:[NSNumber class]] ? bat[@"Temperature"] : nil;
    NSNumber *cyc = [bat[@"CycleCount"] isKindOfClass:[NSNumber class]] ? bat[@"CycleCount"] : nil;

    NSString *stTxt = full ? @"Full" : (charging ? @"Charging" : (ext ? @"AC Connected" : @"Discharging"));
    UIColor *tint = (charging || full) ? UIColor.systemGreenColor : UIColor.systemBlueColor;
    EldenStyleBadgePill(self.batBadgePill, self.batBadgeLabel,
                        [NSString stringWithFormat:@"● %@ (IOKit Online)", stTxt], tint);

    if (curCap && maxCap && maxCap.doubleValue > 0.0) {
        double pct = (maxCap.doubleValue <= 100.0) ? curCap.doubleValue : (curCap.doubleValue * 100.0 / maxCap.doubleValue);
        self.batLevelLabel.text = [NSString stringWithFormat:@"%.0f%% · %@", pct, stTxt];
    } else {
        float lvl = UIDevice.currentDevice.batteryLevel;
        self.batLevelLabel.text = (lvl >= 0.0f)
            ? [NSString stringWithFormat:@"%d%% · %@", (int)(lvl * 100.0f + 0.5f), stTxt]
            : stTxt;
    }

    if (volt && amp) {
        self.batVoltCurrLabel.text = [NSString stringWithFormat:@"%ld mV · %ld mA", (long)volt.integerValue, (long)amp.integerValue];
    } else if (volt) {
        self.batVoltCurrLabel.text = [NSString stringWithFormat:@"%ld mV", (long)volt.integerValue];
    } else {
        self.batVoltCurrLabel.text = @"—";
    }

    NSMutableArray<NSString *> *tc = [NSMutableArray array];
    if (temp) {
        double deg = (temp.doubleValue > 100.0) ? (temp.doubleValue / 100.0) : temp.doubleValue;
        [tc addObject:[NSString stringWithFormat:@"%.1f°C", deg]];
    }
    if (cyc) [tc addObject:[NSString stringWithFormat:@"%ld cyc", (long)cyc.integerValue]];
    [tc addObject:[self localThermalString]];
    self.batTempCycleLabel.text = [tc componentsJoinedByString:@" · "];
    self.batServiceLabel.text = svc.length ? svc : @"IOPMPowerSource";
}

@end
