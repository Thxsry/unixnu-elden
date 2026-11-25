// SPDX-License-Identifier: BSD-2-Clause-Patent
// Tab 1: Boot & Power Control with dual-X haptic feedback via /local/haptics.
#import "EldenBootPowerVC.h"
#import "EldenLocalClient.h"
#import "EldenUIHelpers.h"

@interface EldenBootPowerVC ()
@property (nonatomic, strong) UIView *badgePill;
@property (nonatomic, strong) UILabel *badgeLabel;
@property (nonatomic, strong) UILabel *osValueLabel;
@property (nonatomic, strong) UILabel *uptimeValueLabel;
@property (nonatomic, strong) UILabel *batteryValueLabel;
@property (nonatomic, strong) UILabel *thermalValueLabel;
@property (nonatomic, strong) UILabel *statusNoteLabel;
@property (nonatomic, strong) UIButton *refreshButton;

@property (nonatomic, strong) EldenActionCardButton *fastbootButton;
@property (nonatomic, strong) EldenActionCardButton *rebootButton;
@property (nonatomic, strong) EldenActionCardButton *poweroffButton;

@property (nonatomic, strong) UIView *busyBanner;
@property (nonatomic, strong) UIActivityIndicatorView *busySpinner;
@property (nonatomic, strong) UILabel *busyLabel;

@property (nonatomic, strong, nullable) NSTimer *refreshTimer;
@property (nonatomic, assign) BOOL actionInFlight;
@end

@implementation EldenBootPowerVC

- (void)dealloc {
    [self.refreshTimer invalidate];
    [NSNotificationCenter.defaultCenter removeObserver:self];
}

- (void)viewDidLoad {
    [super viewDidLoad];
    self.title = @"Boot & Power";
    self.view.backgroundColor = UIColor.systemGroupedBackgroundColor;
    UIDevice.currentDevice.batteryMonitoringEnabled = YES;

    [self buildInterface];
    [self updateLocalDeviceMetrics];
    [self refreshRemoteStatus];

    [NSNotificationCenter.defaultCenter addObserver:self
                                           selector:@selector(handleDidBecomeActive)
                                               name:UIApplicationDidBecomeActiveNotification
                                             object:nil];
    [NSNotificationCenter.defaultCenter addObserver:self
                                           selector:@selector(updateLocalDeviceMetrics)
                                               name:UIDeviceBatteryLevelDidChangeNotification
                                             object:nil];
    [NSNotificationCenter.defaultCenter addObserver:self
                                           selector:@selector(updateLocalDeviceMetrics)
                                               name:UIDeviceBatteryStateDidChangeNotification
                                             object:nil];
    [NSNotificationCenter.defaultCenter addObserver:self
                                           selector:@selector(updateLocalDeviceMetrics)
                                               name:NSProcessInfoThermalStateDidChangeNotification
                                             object:nil];

    __weak typeof(self) weakSelf = self;
    self.refreshTimer = [NSTimer scheduledTimerWithTimeInterval:5.0 repeats:YES block:^(NSTimer * _Nonnull timer) {
        (void)timer;
        __strong typeof(weakSelf) strongSelf = weakSelf;
        if (!strongSelf || strongSelf.actionInFlight) return;
        [strongSelf updateLocalDeviceMetrics];
        [strongSelf refreshRemoteStatus];
    }];
}

- (void)handleDidBecomeActive {
    if (!self.actionInFlight) {
        [self updateLocalDeviceMetrics];
        [self refreshRemoteStatus];
    }
}

- (void)buildInterface {
    UIStackView *rootStack = nil;
    (void)EldenInstallCenteredScrollStack(self, 620.0, &rootStack);

    // ---- 1. Header Card ----
    UIView *headerCard = EldenMakeCardView(20.0);

    UILabel *deviceTitle = [[UILabel alloc] init];
    deviceTitle.translatesAutoresizingMaskIntoConstraints = NO;
    deviceTitle.text = @"Lenovo Y700 Gen 4 (TB322FC)";
    deviceTitle.textColor = UIColor.labelColor;
    deviceTitle.font = [UIFont systemFontOfSize:21.0 weight:UIFontWeightBold];
    deviceTitle.adjustsFontSizeToFitWidth = YES;
    deviceTitle.minimumScaleFactor = 0.8;

    UILabel *deviceSub = [[UILabel alloc] init];
    deviceSub.translatesAutoresizingMaskIntoConstraints = NO;
    deviceSub.text = @"SM8750P · iPadOS 27.2.1 (24B156) · EldenBoot v2 Control Center";
    deviceSub.textColor = UIColor.secondaryLabelColor;
    deviceSub.font = [UIFont systemFontOfSize:13.0 weight:UIFontWeightMedium];
    deviceSub.numberOfLines = 0;

    UIButtonConfiguration *refreshCfg = [UIButtonConfiguration tintedButtonConfiguration];
    refreshCfg.title = @"Refresh";
    refreshCfg.cornerStyle = UIButtonConfigurationCornerStyleCapsule;
    refreshCfg.buttonSize = UIButtonConfigurationSizeSmall;
    self.refreshButton = [UIButton buttonWithConfiguration:refreshCfg primaryAction:nil];
    self.refreshButton.translatesAutoresizingMaskIntoConstraints = NO;
    [self.refreshButton addTarget:self action:@selector(onTapRefresh) forControlEvents:UIControlEventTouchUpInside];
    [self.refreshButton setContentHuggingPriority:UILayoutPriorityRequired forAxis:UILayoutConstraintAxisHorizontal];
    [self.refreshButton setContentCompressionResistancePriority:UILayoutPriorityRequired forAxis:UILayoutConstraintAxisHorizontal];

    UIStackView *titleRow = [[UIStackView alloc] initWithArrangedSubviews:@[deviceTitle, self.refreshButton]];
    titleRow.axis = UILayoutConstraintAxisHorizontal;
    titleRow.alignment = UIStackViewAlignmentCenter;
    titleRow.spacing = 10.0;

    UILabel *bLbl = nil;
    self.badgePill = EldenMakeBadgePill(@"● Probing 127.0.0.1:8080…", &bLbl);
    self.badgeLabel = bLbl;

    UIView *badgeWrap = [[UIView alloc] init];
    badgeWrap.translatesAutoresizingMaskIntoConstraints = NO;
    [badgeWrap addSubview:self.badgePill];
    [NSLayoutConstraint activateConstraints:@[
        [self.badgePill.topAnchor constraintEqualToAnchor:badgeWrap.topAnchor],
        [self.badgePill.bottomAnchor constraintEqualToAnchor:badgeWrap.bottomAnchor],
        [self.badgePill.leadingAnchor constraintEqualToAnchor:badgeWrap.leadingAnchor],
        [self.badgePill.trailingAnchor constraintLessThanOrEqualToAnchor:badgeWrap.trailingAnchor],
    ]];

    UILabel *osLbl = nil, *upLbl = nil, *batLbl = nil, *thLbl = nil;
    UIView *tileOs  = EldenMakeMetricTile(@"OS Build / Mode", &osLbl);
    UIView *tileUp  = EldenMakeMetricTile(@"Uptime", &upLbl);
    UIView *tileBat = EldenMakeMetricTile(@"Battery", &batLbl);
    UIView *tileTh  = EldenMakeMetricTile(@"Thermal", &thLbl);
    self.osValueLabel = osLbl;
    self.uptimeValueLabel = upLbl;
    self.batteryValueLabel = batLbl;
    self.thermalValueLabel = thLbl;

    UIStackView *row1 = [[UIStackView alloc] initWithArrangedSubviews:@[tileOs, tileUp]];
    row1.axis = UILayoutConstraintAxisHorizontal;
    row1.distribution = UIStackViewDistributionFillEqually;
    row1.spacing = 10.0;

    UIStackView *row2 = [[UIStackView alloc] initWithArrangedSubviews:@[tileBat, tileTh]];
    row2.axis = UILayoutConstraintAxisHorizontal;
    row2.distribution = UIStackViewDistributionFillEqually;
    row2.spacing = 10.0;

    self.statusNoteLabel = [[UILabel alloc] init];
    self.statusNoteLabel.translatesAutoresizingMaskIntoConstraints = NO;
    self.statusNoteLabel.text = @"127.0.0.1:8080/local/status (Pure POSIX Loopback)";
    self.statusNoteLabel.textColor = UIColor.tertiaryLabelColor;
    self.statusNoteLabel.font = [UIFont monospacedSystemFontOfSize:11.5 weight:UIFontWeightRegular];
    self.statusNoteLabel.numberOfLines = 0;

    UIStackView *cardStack = [[UIStackView alloc] initWithArrangedSubviews:@[
        titleRow, deviceSub, badgeWrap, row1, row2, self.statusNoteLabel
    ]];
    cardStack.translatesAutoresizingMaskIntoConstraints = NO;
    cardStack.axis = UILayoutConstraintAxisVertical;
    cardStack.spacing = 10.0;
    [cardStack setCustomSpacing:4.0 afterView:titleRow];
    [headerCard addSubview:cardStack];
    [NSLayoutConstraint activateConstraints:@[
        [cardStack.topAnchor constraintEqualToAnchor:headerCard.topAnchor constant:18.0],
        [cardStack.bottomAnchor constraintEqualToAnchor:headerCard.bottomAnchor constant:-16.0],
        [cardStack.leadingAnchor constraintEqualToAnchor:headerCard.leadingAnchor constant:18.0],
        [cardStack.trailingAnchor constraintEqualToAnchor:headerCard.trailingAnchor constant:-18.0],
    ]];
    [rootStack addArrangedSubview:headerCard];

    // ---- 2. Busy Progress Banner ----
    self.busyBanner = [[UIView alloc] init];
    self.busyBanner.translatesAutoresizingMaskIntoConstraints = NO;
    self.busyBanner.backgroundColor = [UIColor colorWithRed:0.918 green:0.345 blue:0.047 alpha:0.16];
    self.busyBanner.layer.cornerRadius = 16.0;
    self.busyBanner.layer.cornerCurve = kCACornerCurveContinuous;
    self.busyBanner.layer.borderWidth = 1.0;
    self.busyBanner.layer.borderColor = [UIColor colorWithRed:0.918 green:0.345 blue:0.047 alpha:0.5].CGColor;
    self.busyBanner.hidden = YES;

    self.busySpinner = [[UIActivityIndicatorView alloc] initWithActivityIndicatorStyle:UIActivityIndicatorViewStyleMedium];
    self.busySpinner.color = [UIColor colorWithRed:0.918 green:0.345 blue:0.047 alpha:1.0];

    self.busyLabel = [[UILabel alloc] init];
    self.busyLabel.textColor = UIColor.labelColor;
    self.busyLabel.font = [UIFont systemFontOfSize:15.0 weight:UIFontWeightSemibold];
    self.busyLabel.numberOfLines = 0;

    UIStackView *busyRow = [[UIStackView alloc] initWithArrangedSubviews:@[self.busySpinner, self.busyLabel]];
    busyRow.translatesAutoresizingMaskIntoConstraints = NO;
    busyRow.axis = UILayoutConstraintAxisHorizontal;
    busyRow.alignment = UIStackViewAlignmentCenter;
    busyRow.spacing = 12.0;
    [self.busyBanner addSubview:busyRow];
    [NSLayoutConstraint activateConstraints:@[
        [busyRow.topAnchor constraintEqualToAnchor:self.busyBanner.topAnchor constant:14.0],
        [busyRow.bottomAnchor constraintEqualToAnchor:self.busyBanner.bottomAnchor constant:-14.0],
        [busyRow.leadingAnchor constraintEqualToAnchor:self.busyBanner.leadingAnchor constant:16.0],
        [busyRow.trailingAnchor constraintEqualToAnchor:self.busyBanner.trailingAnchor constant:-16.0],
    ]];
    [rootStack addArrangedSubview:self.busyBanner];

    // ---- 3. Power Control Cards ----
    UIColor *orangeNormal = [UIColor colorWithRed:0.918 green:0.345 blue:0.047 alpha:1.0];
    UIColor *orangePress  = [UIColor colorWithRed:0.761 green:0.255 blue:0.047 alpha:1.0];
    self.fastbootButton = [[EldenActionCardButton alloc] initWithTitle:@"Reboot to Fastboot"
                                                              subtitle:@"重启至 Fastboot · APFS Safe Sync + Dual-X Haptic Click"
                                                           normalColor:orangeNormal
                                                          pressedColor:orangePress
                                                             minHeight:74.0];
    [self.fastbootButton addTarget:self action:@selector(onTapFastboot) forControlEvents:UIControlEventTouchUpInside];
    [rootStack addArrangedSubview:self.fastbootButton];

    UIColor *blueNormal = [UIColor colorWithRed:0.039 green:0.486 blue:0.961 alpha:1.0];
    UIColor *bluePress  = [UIColor colorWithRed:0.020 green:0.369 blue:0.784 alpha:1.0];
    self.rebootButton = [[EldenActionCardButton alloc] initWithTitle:@"Restart"
                                                            subtitle:@"正常重启系统 · APFS Safe Sync Reboot"
                                                         normalColor:blueNormal
                                                        pressedColor:bluePress
                                                           minHeight:64.0];
    [self.rebootButton addTarget:self action:@selector(onTapNormalReboot) forControlEvents:UIControlEventTouchUpInside];
    [rootStack addArrangedSubview:self.rebootButton];

    UIColor *grayNormal = [UIColor colorWithDynamicProvider:^UIColor * _Nonnull(UITraitCollection * _Nonnull tc) {
        if (tc.userInterfaceStyle == UIUserInterfaceStyleDark) {
            return [UIColor colorWithRed:0.275 green:0.290 blue:0.329 alpha:1.0];
        }
        return [UIColor colorWithRed:0.310 green:0.333 blue:0.380 alpha:1.0];
    }];
    UIColor *grayPress = [UIColor colorWithRed:0.745 green:0.169 blue:0.169 alpha:1.0];
    self.poweroffButton = [[EldenActionCardButton alloc] initWithTitle:@"Power Off"
                                                              subtitle:@"安全关机 · APFS Sync + PSCI Power Down"
                                                           normalColor:grayNormal
                                                          pressedColor:grayPress
                                                             minHeight:64.0];
    [self.poweroffButton addTarget:self action:@selector(onTapPoweroff) forControlEvents:UIControlEventTouchUpInside];
    [rootStack addArrangedSubview:self.poweroffButton];

    // ---- 4. Hardware Safety Footer ----
    UIView *footerCard = EldenMakeCardView(16.0);
    UILabel *footerTitle = [[UILabel alloc] init];
    footerTitle.text = @"Physical Fallback: Hold Power + Vol Up + Vol Down for 5s -> Fastboot";
    footerTitle.textColor = UIColor.labelColor;
    footerTitle.font = [UIFont systemFontOfSize:13.0 weight:UIFontWeightSemibold];
    footerTitle.numberOfLines = 0;

    UILabel *footerSub = [[UILabel alloc] init];
    footerSub.text = @"Offline POSIX loopback (127.0.0.1:8080) · Works in Airplane Mode · Rejects non-loopback peers (403).";
    footerSub.textColor = UIColor.secondaryLabelColor;
    footerSub.font = [UIFont systemFontOfSize:12.0 weight:UIFontWeightRegular];
    footerSub.numberOfLines = 0;

    UIStackView *footerStack = [[UIStackView alloc] initWithArrangedSubviews:@[footerTitle, footerSub]];
    footerStack.translatesAutoresizingMaskIntoConstraints = NO;
    footerStack.axis = UILayoutConstraintAxisVertical;
    footerStack.spacing = 4.0;
    [footerCard addSubview:footerStack];
    [NSLayoutConstraint activateConstraints:@[
        [footerStack.topAnchor constraintEqualToAnchor:footerCard.topAnchor constant:13.0],
        [footerStack.bottomAnchor constraintEqualToAnchor:footerCard.bottomAnchor constant:-13.0],
        [footerStack.leadingAnchor constraintEqualToAnchor:footerCard.leadingAnchor constant:16.0],
        [footerStack.trailingAnchor constraintEqualToAnchor:footerCard.trailingAnchor constant:-16.0],
    ]];
    [rootStack addArrangedSubview:footerCard];
}

#pragma mark - Status Updates

- (void)updateLocalDeviceMetrics {
    float level = UIDevice.currentDevice.batteryLevel;
    UIDeviceBatteryState st = UIDevice.currentDevice.batteryState;
    if (level < 0.0f) {
        self.batteryValueLabel.text = @"Unknown";
    } else {
        int pct = (int)(level * 100.0f + 0.5f);
        NSString *stateStr = @"";
        switch (st) {
            case UIDeviceBatteryStateCharging:  stateStr = @" Charging"; break;
            case UIDeviceBatteryStateFull:      stateStr = @" Full"; break;
            case UIDeviceBatteryStateUnplugged: stateStr = @" Battery"; break;
            default: break;
        }
        self.batteryValueLabel.text = [NSString stringWithFormat:@"%d%%%@", pct, stateStr];
    }

    switch (NSProcessInfo.processInfo.thermalState) {
        case NSProcessInfoThermalStateNominal:  self.thermalValueLabel.text = @"Nominal"; break;
        case NSProcessInfoThermalStateFair:     self.thermalValueLabel.text = @"Fair"; break;
        case NSProcessInfoThermalStateSerious:  self.thermalValueLabel.text = @"Serious"; break;
        case NSProcessInfoThermalStateCritical: self.thermalValueLabel.text = @"Critical"; break;
        default:                                self.thermalValueLabel.text = @"Unknown"; break;
    }
}

- (void)refreshRemoteStatus {
    __weak typeof(self) weakSelf = self;
    [EldenLocalClient fetchStatusWithCompletion:^(EldenLocalResponse * _Nonnull resp) {
        __strong typeof(weakSelf) self = weakSelf;
        if (!self) return;

        if (!resp.connected || resp.httpStatus != 200 || !resp.json) {
            EldenStyleBadgePill(self.badgePill, self.badgeLabel, @"● Loopback Daemon Offline", UIColor.systemRedColor);
            self.osValueLabel.text = @"Offline";
            self.uptimeValueLabel.text = @"—";
            self.statusNoteLabel.text = resp.errorMessage ?: @"Cannot reach 127.0.0.1:8080/local/status";
            return;
        }

        NSString *osVer = [resp.json[@"osversion"] isKindOfClass:[NSString class]] ? resp.json[@"osversion"] : @"";
        NSString *mode = [resp.json[@"boot_mode"] isKindOfClass:[NSString class]] ? resp.json[@"boot_mode"] : @"normal";
        BOOL ready = [resp.json[@"reboot_sysctl_ready"] boolValue];
        long long up = [resp.json[@"uptime_s"] respondsToSelector:@selector(longLongValue)]
            ? [resp.json[@"uptime_s"] longLongValue] : -1;

        self.osValueLabel.text = osVer.length > 0
            ? [NSString stringWithFormat:@"%@ · %@", osVer, mode]
            : mode;
        self.uptimeValueLabel.text = EldenFormatUptime(up);

        if (ready) {
            EldenStyleBadgePill(self.badgePill, self.badgeLabel, @"● Kernel Safe Reboot Ready", UIColor.systemGreenColor);
            self.statusNoteLabel.text = [NSString stringWithFormat:@"kern.elden_reboot_action ready · %.1f ms loopback", resp.latencyMs];
        } else {
            EldenStyleBadgePill(self.badgePill, self.badgeLabel, @"● Reboot Sysctl Absent", UIColor.systemOrangeColor);
            self.statusNoteLabel.text = @"Daemon online, but kernel lacks kern.elden_reboot_action";
        }
    }];
}

- (void)onTapRefresh {
    [EldenLocalClient triggerHapticsCommand:@"selection" completion:nil];
    [self updateLocalDeviceMetrics];
    [self refreshRemoteStatus];
}

#pragma mark - Power Actions (with Dual-X Haptic Feedback)

- (void)onTapFastboot {
    [EldenLocalClient triggerHapticsCommand:@"warning" completion:nil];
    [self confirmAndRunTitle:@"Reboot to Fastboot?"
                     message:@"Syncs APFS volumes safely via kernel sysctl, then reboots directly into Fastboot mode."
               confirmButton:@"Reboot to Fastboot"
                       style:UIAlertActionStyleDestructive
                        path:@"/local/reboot-fastboot"
                     confirm:@"fastboot"
                  busyBanner:@"Syncing APFS & rebooting to Fastboot…"];
}

- (void)onTapNormalReboot {
    [EldenLocalClient triggerHapticsCommand:@"impact-medium" completion:nil];
    [self confirmAndRunTitle:@"Restart System?"
                     message:@"Syncs APFS volumes safely and performs a normal restart."
               confirmButton:@"Restart"
                       style:UIAlertActionStyleDefault
                        path:@"/local/reboot-normal"
                     confirm:@"normal"
                  busyBanner:@"Syncing APFS & restarting…"];
}

- (void)onTapPoweroff {
    [EldenLocalClient triggerHapticsCommand:@"warning" completion:nil];
    [self confirmAndRunTitle:@"Power Off Tablet?"
                     message:@"Syncs APFS volumes safely and shuts down via PSCI power-off."
               confirmButton:@"Power Off"
                       style:UIAlertActionStyleDestructive
                        path:@"/local/poweroff"
                     confirm:@"poweroff"
                  busyBanner:@"Syncing APFS & powering off…"];
}

- (void)setButtonsEnabled:(BOOL)enabled {
    self.fastbootButton.enabled = enabled;
    self.rebootButton.enabled = enabled;
    self.poweroffButton.enabled = enabled;
    self.refreshButton.enabled = enabled;
}

- (void)confirmAndRunTitle:(NSString *)title
                   message:(NSString *)message
             confirmButton:(NSString *)confirmBtnTitle
                     style:(UIAlertActionStyle)style
                      path:(NSString *)path
                   confirm:(NSString *)confirmValue
                busyBanner:(NSString *)busyText {
    if (self.actionInFlight) return;

    UIAlertController *alert = [UIAlertController alertControllerWithTitle:title
                                                                   message:message
                                                            preferredStyle:UIAlertControllerStyleAlert];
    [alert addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel handler:^(UIAlertAction * _Nonnull act) {
        (void)act;
        [EldenLocalClient triggerHapticsCommand:@"impact-light" completion:nil];
    }]];
    __weak typeof(self) weakSelf = self;
    [alert addAction:[UIAlertAction actionWithTitle:confirmBtnTitle style:style handler:^(UIAlertAction * _Nonnull act) {
        (void)act;
        __strong typeof(weakSelf) self = weakSelf;
        if (!self || self.actionInFlight) return;

        // Fire tactile confirmation click on both AW86937 X-axis motors.
        [EldenLocalClient triggerHapticsCommand:@"impact-heavy" completion:nil];

        self.actionInFlight = YES;
        [self setButtonsEnabled:NO];
        self.busyLabel.text = busyText;
        self.busyBanner.hidden = NO;
        [self.busySpinner startAnimating];

        [EldenLocalClient triggerActionAtPath:path confirmHeader:confirmValue completion:^(EldenLocalResponse * _Nonnull resp) {
            __strong typeof(weakSelf) strongSelf = weakSelf;
            if (!strongSelf) return;

            if (resp.connected && resp.httpStatus == 200 && [resp.json[@"ok"] boolValue]) {
                [strongSelf.refreshTimer invalidate];
                strongSelf.refreshTimer = nil;
                strongSelf.busyLabel.text = [NSString stringWithFormat:@"Accepted: %@", busyText];
                return;
            }

            strongSelf.actionInFlight = NO;
            [strongSelf setButtonsEnabled:YES];
            [strongSelf.busySpinner stopAnimating];
            strongSelf.busyBanner.hidden = YES;

            [EldenLocalClient triggerHapticsCommand:@"error" completion:nil];
            NSString *detail = resp.errorMessage ?: @"Request failed. Check unixnu-appinstd on 127.0.0.1:8080.";
            UIAlertController *errAlert = [UIAlertController alertControllerWithTitle:@"Action Failed"
                                                                              message:detail
                                                                       preferredStyle:UIAlertControllerStyleAlert];
            [errAlert addAction:[UIAlertAction actionWithTitle:@"OK" style:UIAlertActionStyleDefault handler:nil]];
            [strongSelf presentViewController:errAlert animated:YES completion:nil];
            [strongSelf refreshRemoteStatus];
        }];
    }]];
    [self presentViewController:alert animated:YES completion:nil];
}

@end
