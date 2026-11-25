// SPDX-License-Identifier: BSD-2-Clause-Patent
// Tab 2: Dual AW86937 X-Axis Haptics Lab (12 patterns + L/R pan slider + custom pulse + stop + live telemetry).
#import "EldenHapticsLabVC.h"
#import "EldenLocalClient.h"
#import "EldenUIHelpers.h"

@interface EldenHapticsLabVC ()
@property (nonatomic, strong) UIView *statusBadgePill;
@property (nonatomic, strong) UILabel *statusBadgeLabel;
@property (nonatomic, strong) UILabel *leftChipLabel;
@property (nonatomic, strong) UILabel *rightChipLabel;
@property (nonatomic, strong) UILabel *countersLabel;
@property (nonatomic, strong) UILabel *lastPatLabel;
@property (nonatomic, strong) UILabel *rawSysctlLabel;

@property (nonatomic, strong) UISlider *panSlider;
@property (nonatomic, strong) UILabel *panValueLabel;

@property (nonatomic, strong) UISlider *gainSlider;
@property (nonatomic, strong) UILabel *gainValueLabel;
@property (nonatomic, strong) UISlider *durationSlider;
@property (nonatomic, strong) UILabel *durationValueLabel;
@property (nonatomic, strong) UIButton *customFireButton;

@property (nonatomic, strong) UILabel *commandLogLabel;
@property (nonatomic, strong, nullable) NSTimer *pollTimer;
@end

@implementation EldenHapticsLabVC

- (void)dealloc {
    [self.pollTimer invalidate];
}

- (void)viewDidLoad {
    [super viewDidLoad];
    self.title = @"Haptics Lab";
    self.view.backgroundColor = UIColor.systemGroupedBackgroundColor;
    [self buildInterface];
    [self refreshTelemetry];
}

- (void)viewWillAppear:(BOOL)animated {
    [super viewWillAppear:animated];
    [self refreshTelemetry];
    if (!self.pollTimer) {
        __weak typeof(self) weakSelf = self;
        self.pollTimer = [NSTimer scheduledTimerWithTimeInterval:4.0 repeats:YES block:^(NSTimer * _Nonnull timer) {
            (void)timer;
            [weakSelf refreshTelemetry];
        }];
    }
}

- (void)viewWillDisappear:(BOOL)animated {
    [super viewWillDisappear:animated];
    [self.pollTimer invalidate];
    self.pollTimer = nil;
}

- (void)buildInterface {
    UIStackView *rootStack = nil;
    (void)EldenInstallCenteredScrollStack(self, 680.0, &rootStack);

    // ---- 1. Live kern.elden_haptics Telemetry Card ----
    UIView *teleCard = EldenMakeCardView(20.0);

    UILabel *teleTitle = [[UILabel alloc] init];
    teleTitle.text = @"Dual X-Axis AW86937 Telemetry";
    teleTitle.textColor = UIColor.labelColor;
    teleTitle.font = [UIFont systemFontOfSize:19.0 weight:UIFontWeightBold];

    UIButtonConfiguration *refCfg = [UIButtonConfiguration tintedButtonConfiguration];
    refCfg.title = @"Refresh";
    refCfg.cornerStyle = UIButtonConfigurationCornerStyleCapsule;
    refCfg.buttonSize = UIButtonConfigurationSizeSmall;
    UIButton *refBtn = [UIButton buttonWithConfiguration:refCfg primaryAction:nil];
    [refBtn addTarget:self action:@selector(refreshTelemetry) forControlEvents:UIControlEventTouchUpInside];
    [refBtn setContentHuggingPriority:UILayoutPriorityRequired forAxis:UILayoutConstraintAxisHorizontal];

    UIStackView *teleHdr = [[UIStackView alloc] initWithArrangedSubviews:@[teleTitle, refBtn]];
    teleHdr.axis = UILayoutConstraintAxisHorizontal;
    teleHdr.alignment = UIStackViewAlignmentCenter;
    teleHdr.spacing = 10.0;

    UILabel *bLbl = nil;
    self.statusBadgePill = EldenMakeBadgePill(@"● Probing kern.elden_haptics…", &bLbl);
    self.statusBadgeLabel = bLbl;
    UIView *badgeWrap = [[UIView alloc] init];
    [badgeWrap addSubview:self.statusBadgePill];
    [NSLayoutConstraint activateConstraints:@[
        [self.statusBadgePill.topAnchor constraintEqualToAnchor:badgeWrap.topAnchor],
        [self.statusBadgePill.bottomAnchor constraintEqualToAnchor:badgeWrap.bottomAnchor],
        [self.statusBadgePill.leadingAnchor constraintEqualToAnchor:badgeWrap.leadingAnchor],
        [self.statusBadgePill.trailingAnchor constraintLessThanOrEqualToAnchor:badgeWrap.trailingAnchor],
    ]];

    UILabel *lLbl = nil, *rLbl = nil, *cLbl = nil, *pLbl = nil;
    UIView *tL = EldenMakeMetricTile(@"Left Motor (AW86937)", &lLbl);
    UIView *tR = EldenMakeMetricTile(@"Right Motor (AW86937)", &rLbl);
    UIView *tC = EldenMakeMetricTile(@"Played / Throttled / Err", &cLbl);
    UIView *tP = EldenMakeMetricTile(@"Last Pattern / rc", &pLbl);
    self.leftChipLabel = lLbl;
    self.rightChipLabel = rLbl;
    self.countersLabel = cLbl;
    self.lastPatLabel = pLbl;

    UIStackView *r1 = [[UIStackView alloc] initWithArrangedSubviews:@[tL, tR]];
    r1.axis = UILayoutConstraintAxisHorizontal;
    r1.distribution = UIStackViewDistributionFillEqually;
    r1.spacing = 10.0;

    UIStackView *r2 = [[UIStackView alloc] initWithArrangedSubviews:@[tC, tP]];
    r2.axis = UILayoutConstraintAxisHorizontal;
    r2.distribution = UIStackViewDistributionFillEqually;
    r2.spacing = 10.0;

    self.rawSysctlLabel = [[UILabel alloc] init];
    self.rawSysctlLabel.text = @"kern.elden_haptics: —";
    self.rawSysctlLabel.textColor = UIColor.secondaryLabelColor;
    self.rawSysctlLabel.font = [UIFont monospacedSystemFontOfSize:11.5 weight:UIFontWeightRegular];
    self.rawSysctlLabel.numberOfLines = 0;

    UIStackView *teleStack = [[UIStackView alloc] initWithArrangedSubviews:@[
        teleHdr, badgeWrap, r1, r2, self.rawSysctlLabel
    ]];
    teleStack.translatesAutoresizingMaskIntoConstraints = NO;
    teleStack.axis = UILayoutConstraintAxisVertical;
    teleStack.spacing = 10.0;
    [teleCard addSubview:teleStack];
    [NSLayoutConstraint activateConstraints:@[
        [teleStack.topAnchor constraintEqualToAnchor:teleCard.topAnchor constant:16.0],
        [teleStack.bottomAnchor constraintEqualToAnchor:teleCard.bottomAnchor constant:-16.0],
        [teleStack.leadingAnchor constraintEqualToAnchor:teleCard.leadingAnchor constant:16.0],
        [teleStack.trailingAnchor constraintEqualToAnchor:teleCard.trailingAnchor constant:-16.0],
    ]];
    [rootStack addArrangedSubview:teleCard];

    // ---- 2. L/R Stereo Pan Slider (-100 .. +100) + STOP ----
    UIView *panCard = EldenMakeCardView(18.0);

    UILabel *panTitle = [[UILabel alloc] init];
    panTitle.text = @"Stereo L/R Balance";
    panTitle.textColor = UIColor.labelColor;
    panTitle.font = [UIFont systemFontOfSize:16.0 weight:UIFontWeightBold];

    self.panValueLabel = [[UILabel alloc] init];
    self.panValueLabel.text = @"Center (0)";
    self.panValueLabel.textColor = UIColor.systemBlueColor;
    self.panValueLabel.font = [UIFont monospacedSystemFontOfSize:14.0 weight:UIFontWeightBold];
    [self.panValueLabel setContentHuggingPriority:UILayoutPriorityRequired forAxis:UILayoutConstraintAxisHorizontal];

    UIStackView *panHdr = [[UIStackView alloc] initWithArrangedSubviews:@[panTitle, self.panValueLabel]];
    panHdr.axis = UILayoutConstraintAxisHorizontal;
    panHdr.alignment = UIStackViewAlignmentCenter;

    self.panSlider = [[UISlider alloc] init];
    self.panSlider.minimumValue = -100.0f;
    self.panSlider.maximumValue = 100.0f;
    self.panSlider.value = 0.0f;
    self.panSlider.continuous = YES;
    [self.panSlider addTarget:self action:@selector(onPanChanged) forControlEvents:UIControlEventValueChanged];
    [self.panSlider addTarget:self action:@selector(onPanReleased)
             forControlEvents:UIControlEventTouchUpInside | UIControlEventTouchUpOutside];

    UIButton *btnL = [self makePresetButton:@"L -100" action:@selector(onPanFullLeft)];
    UIButton *btnC = [self makePresetButton:@"Center 0" action:@selector(onPanCenter)];
    UIButton *btnR = [self makePresetButton:@"R +100" action:@selector(onPanFullRight)];

    UIButtonConfiguration *stopCfg = [UIButtonConfiguration filledButtonConfiguration];
    stopCfg.title = @"STOP Motors";
    stopCfg.baseBackgroundColor = UIColor.systemRedColor;
    stopCfg.baseForegroundColor = UIColor.whiteColor;
    stopCfg.cornerStyle = UIButtonConfigurationCornerStyleMedium;
    stopCfg.buttonSize = UIButtonConfigurationSizeSmall;
    UIButton *stopBtn = [UIButton buttonWithConfiguration:stopCfg primaryAction:nil];
    [stopBtn addTarget:self action:@selector(onTapStop) forControlEvents:UIControlEventTouchUpInside];

    UIStackView *presetRow = [[UIStackView alloc] initWithArrangedSubviews:@[btnL, btnC, btnR, stopBtn]];
    presetRow.axis = UILayoutConstraintAxisHorizontal;
    presetRow.distribution = UIStackViewDistributionFillEqually;
    presetRow.spacing = 8.0;

    UIStackView *panStack = [[UIStackView alloc] initWithArrangedSubviews:@[panHdr, self.panSlider, presetRow]];
    panStack.translatesAutoresizingMaskIntoConstraints = NO;
    panStack.axis = UILayoutConstraintAxisVertical;
    panStack.spacing = 10.0;
    [panCard addSubview:panStack];
    [NSLayoutConstraint activateConstraints:@[
        [panStack.topAnchor constraintEqualToAnchor:panCard.topAnchor constant:15.0],
        [panStack.bottomAnchor constraintEqualToAnchor:panCard.bottomAnchor constant:-15.0],
        [panStack.leadingAnchor constraintEqualToAnchor:panCard.leadingAnchor constant:16.0],
        [panStack.trailingAnchor constraintEqualToAnchor:panCard.trailingAnchor constant:-16.0],
    ]];
    [rootStack addArrangedSubview:panCard];

    // ---- 3. All 12 AW86937 Semantic Patterns Grid ----
    UIView *gridCard = EldenMakeCardView(18.0);
    UILabel *gridTitle = [[UILabel alloc] init];
    gridTitle.text = @"12 AW86937 Semantic Patterns";
    gridTitle.textColor = UIColor.labelColor;
    gridTitle.font = [UIFont systemFontOfSize:16.0 weight:UIFontWeightBold];

    UILabel *gridSub = [[UILabel alloc] init];
    gridSub.text = @"Tap any pattern to fire POST /local/haptics (applies stereo pan slider on centered patterns).";
    gridSub.textColor = UIColor.secondaryLabelColor;
    gridSub.font = [UIFont systemFontOfSize:12.0 weight:UIFontWeightRegular];
    gridSub.numberOfLines = 0;

    struct PatternSpecUI {
        const char *title;
        const char *cmd;
        BOOL supportsBal;
        int colorKind; // 0=blue, 1=indigo, 2=green, 3=orange, 4=red, 5=teal
    };
    static const struct PatternSpecUI kItems[12] = {
        { "Selection",     "selection",     YES, 0 },
        { "Impact Light",  "impact-light",  YES, 0 },
        { "Impact Medium", "impact-medium", YES, 1 },
        { "Impact Heavy",  "impact-heavy",  YES, 1 },
        { "Impact Rigid",  "impact-rigid",  YES, 1 },
        { "Impact Soft",   "impact-soft",   YES, 0 },
        { "Success",       "success",       YES, 2 },
        { "Warning",       "warning",       YES, 3 },
        { "Error",         "error",         YES, 4 },
        { "Tap Left",      "tap-left",      NO,  5 },
        { "Tap Right",     "tap-right",     NO,  5 },
        { "Stereo Sweep",  "stereo-sweep",  NO,  5 },
    };

    NSMutableArray<UIView *> *rows = [NSMutableArray arrayWithObjects:gridTitle, gridSub, nil];
    for (int i = 0; i < 12; i += 2) {
        NSMutableArray<UIView *> *pair = [NSMutableArray arrayWithCapacity:2];
        for (int j = 0; j < 2; ++j) {
            const struct PatternSpecUI *it = &kItems[i + j];
            UIColor *accent = UIColor.systemBlueColor;
            switch (it->colorKind) {
                case 1: accent = UIColor.systemIndigoColor; break;
                case 2: accent = UIColor.systemGreenColor; break;
                case 3: accent = UIColor.systemOrangeColor; break;
                case 4: accent = UIColor.systemRedColor; break;
                case 5: accent = UIColor.systemTealColor; break;
                default: break;
            }
            EldenPatternButton *btn = [[EldenPatternButton alloc] initWithTitle:@(it->title)
                                                                       subtitle:@(it->cmd)
                                                                        command:@(it->cmd)
                                                                supportsBalance:it->supportsBal
                                                                    accentColor:accent];
            [btn addTarget:self action:@selector(onTapPattern:) forControlEvents:UIControlEventTouchUpInside];
            [pair addObject:btn];
        }
        UIStackView *row = [[UIStackView alloc] initWithArrangedSubviews:pair];
        row.axis = UILayoutConstraintAxisHorizontal;
        row.distribution = UIStackViewDistributionFillEqually;
        row.spacing = 10.0;
        [rows addObject:row];
    }

    UIStackView *gridStack = [[UIStackView alloc] initWithArrangedSubviews:rows];
    gridStack.translatesAutoresizingMaskIntoConstraints = NO;
    gridStack.axis = UILayoutConstraintAxisVertical;
    gridStack.spacing = 10.0;
    [gridStack setCustomSpacing:4.0 afterView:gridTitle];
    [gridCard addSubview:gridStack];
    [NSLayoutConstraint activateConstraints:@[
        [gridStack.topAnchor constraintEqualToAnchor:gridCard.topAnchor constant:15.0],
        [gridStack.bottomAnchor constraintEqualToAnchor:gridCard.bottomAnchor constant:-15.0],
        [gridStack.leadingAnchor constraintEqualToAnchor:gridCard.leadingAnchor constant:16.0],
        [gridStack.trailingAnchor constraintEqualToAnchor:gridCard.trailingAnchor constant:-16.0],
    ]];
    [rootStack addArrangedSubview:gridCard];

    // ---- 4. Custom Bounded Pulse Card ----
    UIView *customCard = EldenMakeCardView(18.0);
    UILabel *customTitle = [[UILabel alloc] init];
    customTitle.text = @"Custom Bounded Pulse (custom:<gain>:<ms>:<bal>)";
    customTitle.textColor = UIColor.labelColor;
    customTitle.font = [UIFont systemFontOfSize:15.5 weight:UIFontWeightBold];
    customTitle.adjustsFontSizeToFitWidth = YES;
    customTitle.minimumScaleFactor = 0.8;

    self.gainValueLabel = [[UILabel alloc] init];
    self.gainValueLabel.text = @"Gain: 88 (0x58)";
    self.gainValueLabel.textColor = UIColor.secondaryLabelColor;
    self.gainValueLabel.font = [UIFont monospacedSystemFontOfSize:13.0 weight:UIFontWeightSemibold];

    self.gainSlider = [[UISlider alloc] init];
    self.gainSlider.minimumValue = 1.0f;
    self.gainSlider.maximumValue = 127.0f;
    self.gainSlider.value = 88.0f;
    [self.gainSlider addTarget:self action:@selector(onCustomSlidersChanged) forControlEvents:UIControlEventValueChanged];

    self.durationValueLabel = [[UILabel alloc] init];
    self.durationValueLabel.text = @"Duration: 18 ms (safety cap 5..45 ms)";
    self.durationValueLabel.textColor = UIColor.secondaryLabelColor;
    self.durationValueLabel.font = [UIFont monospacedSystemFontOfSize:13.0 weight:UIFontWeightSemibold];

    self.durationSlider = [[UISlider alloc] init];
    self.durationSlider.minimumValue = 5.0f;
    self.durationSlider.maximumValue = 45.0f;
    self.durationSlider.value = 18.0f;
    [self.durationSlider addTarget:self action:@selector(onCustomSlidersChanged) forControlEvents:UIControlEventValueChanged];

    UIButtonConfiguration *fireCfg = [UIButtonConfiguration filledButtonConfiguration];
    fireCfg.title = @"Fire custom:88:18:0";
    fireCfg.baseBackgroundColor = UIColor.systemIndigoColor;
    fireCfg.cornerStyle = UIButtonConfigurationCornerStyleLarge;
    self.customFireButton = [UIButton buttonWithConfiguration:fireCfg primaryAction:nil];
    [self.customFireButton addTarget:self action:@selector(onTapCustomFire) forControlEvents:UIControlEventTouchUpInside];

    self.commandLogLabel = [[UILabel alloc] init];
    self.commandLogLabel.text = @"Last trigger: (none)";
    self.commandLogLabel.textColor = UIColor.tertiaryLabelColor;
    self.commandLogLabel.font = [UIFont monospacedSystemFontOfSize:12.0 weight:UIFontWeightRegular];
    self.commandLogLabel.numberOfLines = 0;

    UIStackView *customStack = [[UIStackView alloc] initWithArrangedSubviews:@[
        customTitle, self.gainValueLabel, self.gainSlider,
        self.durationValueLabel, self.durationSlider,
        self.customFireButton, self.commandLogLabel
    ]];
    customStack.translatesAutoresizingMaskIntoConstraints = NO;
    customStack.axis = UILayoutConstraintAxisVertical;
    customStack.spacing = 8.0;
    [customCard addSubview:customStack];
    [NSLayoutConstraint activateConstraints:@[
        [customStack.topAnchor constraintEqualToAnchor:customCard.topAnchor constant:15.0],
        [customStack.bottomAnchor constraintEqualToAnchor:customCard.bottomAnchor constant:-15.0],
        [customStack.leadingAnchor constraintEqualToAnchor:customCard.leadingAnchor constant:16.0],
        [customStack.trailingAnchor constraintEqualToAnchor:customCard.trailingAnchor constant:-16.0],
    ]];
    [rootStack addArrangedSubview:customCard];
}

- (UIButton *)makePresetButton:(NSString *)title action:(SEL)sel {
    UIButtonConfiguration *cfg = [UIButtonConfiguration tintedButtonConfiguration];
    cfg.title = title;
    cfg.cornerStyle = UIButtonConfigurationCornerStyleMedium;
    cfg.buttonSize = UIButtonConfigurationSizeSmall;
    UIButton *b = [UIButton buttonWithConfiguration:cfg primaryAction:nil];
    [b addTarget:self action:sel forControlEvents:UIControlEventTouchUpInside];
    return b;
}

#pragma mark - Controls & Actions

- (NSInteger)currentBalance {
    return (NSInteger)lroundf(self.panSlider.value);
}

- (void)updatePanAndCustomLabels {
    NSInteger bal = [self currentBalance];
    if (bal < 0) {
        self.panValueLabel.text = [NSString stringWithFormat:@"Left (%ld)", (long)bal];
    } else if (bal > 0) {
        self.panValueLabel.text = [NSString stringWithFormat:@"Right (+%ld)", (long)bal];
    } else {
        self.panValueLabel.text = @"Center (0)";
    }

    NSInteger gain = (NSInteger)lroundf(self.gainSlider.value);
    NSInteger ms = (NSInteger)lroundf(self.durationSlider.value);
    self.gainValueLabel.text = [NSString stringWithFormat:@"Gain: %ld (0x%02lx)", (long)gain, (long)gain];
    self.durationValueLabel.text = [NSString stringWithFormat:@"Duration: %ld ms (safety cap 5..45 ms)", (long)ms];

    UIButtonConfiguration *cfg = self.customFireButton.configuration;
    cfg.title = [NSString stringWithFormat:@"Fire custom:%ld:%ld:%ld", (long)gain, (long)ms, (long)bal];
    self.customFireButton.configuration = cfg;
}

- (void)onPanChanged {
    [self updatePanAndCustomLabels];
}

- (void)onPanReleased {
    NSInteger bal = [self currentBalance];
    NSString *cmd = (bal == 0) ? @"selection" : [NSString stringWithFormat:@"selection:100:%ld", (long)bal];
    [self fireHapticCommand:cmd];
}

- (void)onPanFullLeft {
    self.panSlider.value = -100.0f;
    [self updatePanAndCustomLabels];
    [self fireHapticCommand:@"tap-left"];
}

- (void)onPanCenter {
    self.panSlider.value = 0.0f;
    [self updatePanAndCustomLabels];
    [self fireHapticCommand:@"selection"];
}

- (void)onPanFullRight {
    self.panSlider.value = 100.0f;
    [self updatePanAndCustomLabels];
    [self fireHapticCommand:@"tap-right"];
}

- (void)onCustomSlidersChanged {
    [self updatePanAndCustomLabels];
}

- (void)onTapPattern:(EldenPatternButton *)sender {
    NSInteger bal = [self currentBalance];
    NSString *cmd = sender.patternCommand;
    if (sender.supportsBalance && bal != 0) {
        cmd = [NSString stringWithFormat:@"%@:100:%ld", sender.patternCommand, (long)bal];
    }
    [self fireHapticCommand:cmd];
}

- (void)onTapCustomFire {
    NSInteger gain = (NSInteger)lroundf(self.gainSlider.value);
    NSInteger ms = (NSInteger)lroundf(self.durationSlider.value);
    NSInteger bal = [self currentBalance];
    NSString *cmd = [NSString stringWithFormat:@"custom:%ld:%ld:%ld", (long)gain, (long)ms, (long)bal];
    [self fireHapticCommand:cmd];
}

- (void)onTapStop {
    [self fireHapticCommand:@"stop"];
}

- (void)fireHapticCommand:(NSString *)cmd {
    __weak typeof(self) weakSelf = self;
    [EldenLocalClient triggerHapticsCommand:cmd completion:^(EldenLocalResponse * _Nonnull resp) {
        __strong typeof(weakSelf) self = weakSelf;
        if (!self) return;

        if (resp.connected && resp.httpStatus == 200 && [resp.json[@"ok"] boolValue]) {
            NSString *kcmd = [resp.json[@"kernel_cmd"] isKindOfClass:[NSString class]] ? resp.json[@"kernel_cmd"] : cmd;
            NSString *st = [resp.json[@"status"] isKindOfClass:[NSString class]] ? resp.json[@"status"] : nil;
            self.commandLogLabel.text = [NSString stringWithFormat:@"OK (%.1f ms): %@ -> kernel '%@'",
                                         resp.latencyMs, cmd, kcmd];
            self.commandLogLabel.textColor = UIColor.systemGreenColor;
            if (st.length > 0) {
                [self applyHapticsStatusString:st sysctlPresent:YES];
            }
        } else {
            self.commandLogLabel.text = [NSString stringWithFormat:@"ERR (%.1f ms) '%@': %@",
                                         resp.latencyMs, cmd, resp.errorMessage ?: @"failed"];
            self.commandLogLabel.textColor = (resp.httpStatus == 429) ? UIColor.systemOrangeColor : UIColor.systemRedColor;
        }
    }];
}

#pragma mark - Telemetry Readback

- (void)refreshTelemetry {
    __weak typeof(self) weakSelf = self;
    [EldenLocalClient fetchHwStatusWithCompletion:^(EldenLocalResponse * _Nonnull resp) {
        __strong typeof(weakSelf) self = weakSelf;
        if (!self) return;

        if (!resp.connected || resp.httpStatus != 200 || !resp.json) {
            EldenStyleBadgePill(self.statusBadgePill, self.statusBadgeLabel,
                                @"● Daemon Offline (or v1 without /local/hwstatus)", UIColor.systemRedColor);
            self.rawSysctlLabel.text = resp.errorMessage ?: @"Cannot reach /local/hwstatus";
            return;
        }
        NSDictionary *hap = [resp.json[@"haptics"] isKindOfClass:[NSDictionary class]] ? resp.json[@"haptics"] : nil;
        BOOL present = [hap[@"sysctl_present"] boolValue];
        NSString *raw = [hap[@"status"] isKindOfClass:[NSString class]] ? hap[@"status"] : @"";
        [self applyHapticsStatusString:raw sysctlPresent:present];
    }];
}

- (void)applyHapticsStatusString:(NSString *)raw sysctlPresent:(BOOL)present {
    if (!present || !raw.length) {
        EldenStyleBadgePill(self.statusBadgePill, self.statusBadgeLabel, @"● kern.elden_haptics Absent", UIColor.systemOrangeColor);
        self.leftChipLabel.text = @"Unavailable";
        self.rightChipLabel.text = @"Unavailable";
        self.countersLabel.text = @"—";
        self.lastPatLabel.text = @"—";
        self.rawSysctlLabel.text = @"kern.elden_haptics: (not present in current kernel)";
        return;
    }

    EldenHapticsParsed *p = [EldenHapticsParsed parseStatusString:raw];
    if (p.valid && p.readyMask > 0) {
        NSString *msg = [NSString stringWithFormat:@"● v=%ld Active (ready=0x%lx · mode=%ld · play=%ld)",
                         (long)p.version, (long)p.readyMask, (long)p.mode, (long)p.playMode];
        EldenStyleBadgePill(self.statusBadgePill, self.statusBadgeLabel, msg, UIColor.systemGreenColor);
    } else {
        EldenStyleBadgePill(self.statusBadgePill, self.statusBadgeLabel,
                            [NSString stringWithFormat:@"● v=%ld Inactive (ready=0)", (long)p.version],
                            UIColor.systemOrangeColor);
    }
    self.leftChipLabel.text = p.leftDetail;
    self.rightChipLabel.text = p.rightDetail;
    self.countersLabel.text = [NSString stringWithFormat:@"%ld / %ld / %ld",
                               (long)p.playedCount, (long)p.throttledCount, (long)p.errorCount];
    self.lastPatLabel.text = [NSString stringWithFormat:@"%@ (rc=%ld)", p.lastPattern, (long)p.lastRc];
    self.rawSysctlLabel.text = [NSString stringWithFormat:@"kern.elden_haptics: %@", raw];
}

@end
