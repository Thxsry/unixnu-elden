// SPDX-License-Identifier: BSD-2-Clause-Patent
// Native iPadOS UIKit interface for one-tap APFS-synced Fastboot / Reboot / Power Off.
#import "EldenBootViewController.h"
#import "EldenLocalClient.h"

@interface EldenActionCardButton : UIControl
@property (nonatomic, strong) UILabel *titleLabel;
@property (nonatomic, strong) UILabel *subtitleLabel;
@property (nonatomic, strong) UILabel *chevronLabel;
@property (nonatomic, strong) UIColor *normalBackgroundColor;
@property (nonatomic, strong) UIColor *pressedBackgroundColor;
- (instancetype)initWithTitle:(NSString *)title
                     subtitle:(NSString *)subtitle
                  normalColor:(UIColor *)normalColor
                 pressedColor:(UIColor *)pressedColor
                    minHeight:(CGFloat)minHeight;
@end

@implementation EldenActionCardButton

- (instancetype)initWithTitle:(NSString *)title
                     subtitle:(NSString *)subtitle
                  normalColor:(UIColor *)normalColor
                 pressedColor:(UIColor *)pressedColor
                    minHeight:(CGFloat)minHeight {
    self = [super initWithFrame:CGRectZero];
    if (!self) return nil;

    _normalBackgroundColor = normalColor;
    _pressedBackgroundColor = pressedColor;

    self.translatesAutoresizingMaskIntoConstraints = NO;
    self.backgroundColor = normalColor;
    self.layer.cornerRadius = 18.0;
    self.layer.cornerCurve = kCACornerCurveContinuous;
    self.isAccessibilityElement = YES;
    self.accessibilityTraits = UIAccessibilityTraitButton;
    self.accessibilityLabel = [NSString stringWithFormat:@"%@, %@", title, subtitle];

    _titleLabel = [[UILabel alloc] init];
    _titleLabel.translatesAutoresizingMaskIntoConstraints = NO;
    _titleLabel.text = title;
    _titleLabel.textColor = UIColor.whiteColor;
    _titleLabel.font = [UIFont systemFontOfSize:20.0 weight:UIFontWeightBold];
    _titleLabel.userInteractionEnabled = NO;

    _subtitleLabel = [[UILabel alloc] init];
    _subtitleLabel.translatesAutoresizingMaskIntoConstraints = NO;
    _subtitleLabel.text = subtitle;
    _subtitleLabel.textColor = [UIColor colorWithWhite:1.0 alpha:0.86];
    _subtitleLabel.font = [UIFont systemFontOfSize:13.5 weight:UIFontWeightMedium];
    _subtitleLabel.numberOfLines = 0;
    _subtitleLabel.userInteractionEnabled = NO;

    _chevronLabel = [[UILabel alloc] init];
    _chevronLabel.translatesAutoresizingMaskIntoConstraints = NO;
    _chevronLabel.text = @"›";
    _chevronLabel.textColor = [UIColor colorWithWhite:1.0 alpha:0.75];
    _chevronLabel.font = [UIFont systemFontOfSize:28.0 weight:UIFontWeightRegular];
    _chevronLabel.userInteractionEnabled = NO;
    [_chevronLabel setContentHuggingPriority:UILayoutPriorityRequired forAxis:UILayoutConstraintAxisHorizontal];
    [_chevronLabel setContentCompressionResistancePriority:UILayoutPriorityRequired forAxis:UILayoutConstraintAxisHorizontal];

    UIStackView *textStack = [[UIStackView alloc] initWithArrangedSubviews:@[_titleLabel, _subtitleLabel]];
    textStack.translatesAutoresizingMaskIntoConstraints = NO;
    textStack.axis = UILayoutConstraintAxisVertical;
    textStack.spacing = 3.0;
    textStack.userInteractionEnabled = NO;

    [self addSubview:textStack];
    [self addSubview:_chevronLabel];

    [NSLayoutConstraint activateConstraints:@[
        [self.heightAnchor constraintGreaterThanOrEqualToConstant:minHeight],
        [textStack.leadingAnchor constraintEqualToAnchor:self.leadingAnchor constant:20.0],
        [textStack.trailingAnchor constraintEqualToAnchor:_chevronLabel.leadingAnchor constant:-12.0],
        [textStack.topAnchor constraintGreaterThanOrEqualToAnchor:self.topAnchor constant:14.0],
        [textStack.bottomAnchor constraintLessThanOrEqualToAnchor:self.bottomAnchor constant:-14.0],
        [textStack.centerYAnchor constraintEqualToAnchor:self.centerYAnchor],
        [_chevronLabel.trailingAnchor constraintEqualToAnchor:self.trailingAnchor constant:-20.0],
        [_chevronLabel.centerYAnchor constraintEqualToAnchor:self.centerYAnchor],
    ]];
    return self;
}

- (void)setHighlighted:(BOOL)highlighted {
    [super setHighlighted:highlighted];
    [UIView animateWithDuration:0.12 animations:^{
        self.backgroundColor = highlighted ? self.pressedBackgroundColor : self.normalBackgroundColor;
        self.transform = highlighted ? CGAffineTransformMakeScale(0.985, 0.985) : CGAffineTransformIdentity;
    }];
}

- (void)setEnabled:(BOOL)enabled {
    [super setEnabled:enabled];
    self.alpha = enabled ? 1.0 : 0.45;
}

@end

@interface EldenBootViewController ()
@property (nonatomic, strong) UILabel *badgeLabel;
@property (nonatomic, strong) UIView *badgePill;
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

@implementation EldenBootViewController

- (void)dealloc {
    [self.refreshTimer invalidate];
    [NSNotificationCenter.defaultCenter removeObserver:self];
}

- (void)viewDidLoad {
    [super viewDidLoad];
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

- (UIView *)makeMetricTileWithTitle:(NSString *)title valueLabel:(UILabel * __strong *)outLabel {
    UIView *tile = [[UIView alloc] init];
    tile.translatesAutoresizingMaskIntoConstraints = NO;
    tile.backgroundColor = UIColor.tertiarySystemGroupedBackgroundColor;
    tile.layer.cornerRadius = 12.0;
    tile.layer.cornerCurve = kCACornerCurveContinuous;

    UILabel *k = [[UILabel alloc] init];
    k.translatesAutoresizingMaskIntoConstraints = NO;
    k.text = title;
    k.textColor = UIColor.secondaryLabelColor;
    k.font = [UIFont systemFontOfSize:12.0 weight:UIFontWeightSemibold];

    UILabel *v = [[UILabel alloc] init];
    v.translatesAutoresizingMaskIntoConstraints = NO;
    v.text = @"—";
    v.textColor = UIColor.labelColor;
    v.font = [UIFont monospacedSystemFontOfSize:15.5 weight:UIFontWeightSemibold];
    v.numberOfLines = 1;
    v.adjustsFontSizeToFitWidth = YES;
    v.minimumScaleFactor = 0.75;

    [tile addSubview:k];
    [tile addSubview:v];
    [NSLayoutConstraint activateConstraints:@[
        [k.topAnchor constraintEqualToAnchor:tile.topAnchor constant:10.0],
        [k.leadingAnchor constraintEqualToAnchor:tile.leadingAnchor constant:12.0],
        [k.trailingAnchor constraintEqualToAnchor:tile.trailingAnchor constant:-12.0],
        [v.topAnchor constraintEqualToAnchor:k.bottomAnchor constant:4.0],
        [v.leadingAnchor constraintEqualToAnchor:tile.leadingAnchor constant:12.0],
        [v.trailingAnchor constraintEqualToAnchor:tile.trailingAnchor constant:-12.0],
        [v.bottomAnchor constraintEqualToAnchor:tile.bottomAnchor constant:-10.0],
    ]];
    if (outLabel) *outLabel = v;
    return tile;
}

- (void)buildInterface {
    UIScrollView *scroll = [[UIScrollView alloc] init];
    scroll.translatesAutoresizingMaskIntoConstraints = NO;
    scroll.alwaysBounceVertical = YES;
    [self.view addSubview:scroll];

    UIView *content = [[UIView alloc] init];
    content.translatesAutoresizingMaskIntoConstraints = NO;
    [scroll addSubview:content];

    UIStackView *rootStack = [[UIStackView alloc] init];
    rootStack.translatesAutoresizingMaskIntoConstraints = NO;
    rootStack.axis = UILayoutConstraintAxisVertical;
    rootStack.spacing = 16.0;
    [content addSubview:rootStack];

    // ---- 1. Header & Live Telemetry Card ----
    UIView *headerCard = [[UIView alloc] init];
    headerCard.translatesAutoresizingMaskIntoConstraints = NO;
    headerCard.backgroundColor = UIColor.secondarySystemGroupedBackgroundColor;
    headerCard.layer.cornerRadius = 22.0;
    headerCard.layer.cornerCurve = kCACornerCurveContinuous;

    UILabel *deviceTitle = [[UILabel alloc] init];
    deviceTitle.translatesAutoresizingMaskIntoConstraints = NO;
    deviceTitle.text = @"Lenovo Y700 Gen 4 (TB322FC)";
    deviceTitle.textColor = UIColor.labelColor;
    deviceTitle.font = [UIFont systemFontOfSize:22.0 weight:UIFontWeightBold];
    deviceTitle.adjustsFontSizeToFitWidth = YES;
    deviceTitle.minimumScaleFactor = 0.8;

    UILabel *deviceSub = [[UILabel alloc] init];
    deviceSub.translatesAutoresizingMaskIntoConstraints = NO;
    deviceSub.text = @"SM8750P · iPadOS 27.2.1 · EldenBoot 电源与 Fastboot 控制";
    deviceSub.textColor = UIColor.secondaryLabelColor;
    deviceSub.font = [UIFont systemFontOfSize:13.5 weight:UIFontWeightMedium];
    deviceSub.numberOfLines = 0;

    UIButtonConfiguration *refreshCfg = [UIButtonConfiguration tintedButtonConfiguration];
    refreshCfg.title = @"刷新";
    refreshCfg.cornerStyle = UIButtonConfigurationCornerStyleCapsule;
    refreshCfg.buttonSize = UIButtonConfigurationSizeSmall;
    self.refreshButton = [UIButton buttonWithConfiguration:refreshCfg primaryAction:nil];
    self.refreshButton.translatesAutoresizingMaskIntoConstraints = NO;
    [self.refreshButton addTarget:self action:@selector(onTapRefresh) forControlEvents:UIControlEventTouchUpInside];
    [self.refreshButton setContentHuggingPriority:UILayoutPriorityRequired forAxis:UILayoutConstraintAxisHorizontal];
    [self.refreshButton setContentCompressionResistancePriority:UILayoutPriorityRequired forAxis:UILayoutConstraintAxisHorizontal];

    UIStackView *titleRow = [[UIStackView alloc] initWithArrangedSubviews:@[deviceTitle, self.refreshButton]];
    titleRow.translatesAutoresizingMaskIntoConstraints = NO;
    titleRow.axis = UILayoutConstraintAxisHorizontal;
    titleRow.alignment = UIStackViewAlignmentCenter;
    titleRow.spacing = 10.0;

    self.badgePill = [[UIView alloc] init];
    self.badgePill.translatesAutoresizingMaskIntoConstraints = NO;
    self.badgePill.layer.cornerRadius = 11.0;
    self.badgePill.layer.cornerCurve = kCACornerCurveContinuous;
    self.badgePill.backgroundColor = [UIColor.systemGrayColor colorWithAlphaComponent:0.16];

    self.badgeLabel = [[UILabel alloc] init];
    self.badgeLabel.translatesAutoresizingMaskIntoConstraints = NO;
    self.badgeLabel.text = @"● 正在检测本机守护进程…";
    self.badgeLabel.textColor = UIColor.secondaryLabelColor;
    self.badgeLabel.font = [UIFont systemFontOfSize:13.0 weight:UIFontWeightSemibold];
    [self.badgePill addSubview:self.badgeLabel];
    [NSLayoutConstraint activateConstraints:@[
        [self.badgeLabel.topAnchor constraintEqualToAnchor:self.badgePill.topAnchor constant:6.0],
        [self.badgeLabel.bottomAnchor constraintEqualToAnchor:self.badgePill.bottomAnchor constant:-6.0],
        [self.badgeLabel.leadingAnchor constraintEqualToAnchor:self.badgePill.leadingAnchor constant:12.0],
        [self.badgeLabel.trailingAnchor constraintEqualToAnchor:self.badgePill.trailingAnchor constant:-12.0],
    ]];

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
    UIView *tileOs = [self makeMetricTileWithTitle:@"系统版本 / 模式" valueLabel:&osLbl];
    UIView *tileUp = [self makeMetricTileWithTitle:@"已运行时间 (Uptime)" valueLabel:&upLbl];
    UIView *tileBat = [self makeMetricTileWithTitle:@"电池状态" valueLabel:&batLbl];
    UIView *tileTh = [self makeMetricTileWithTitle:@"温控状态 (Thermal)" valueLabel:&thLbl];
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
    self.statusNoteLabel.text = @"127.0.0.1:8080/local/status (POSIX Loopback)";
    self.statusNoteLabel.textColor = UIColor.tertiaryLabelColor;
    self.statusNoteLabel.font = [UIFont monospacedSystemFontOfSize:11.5 weight:UIFontWeightRegular];
    self.statusNoteLabel.numberOfLines = 0;

    UIStackView *cardStack = [[UIStackView alloc] initWithArrangedSubviews:@[
        titleRow, deviceSub, badgeWrap, row1, row2, self.statusNoteLabel
    ]];
    cardStack.translatesAutoresizingMaskIntoConstraints = NO;
    cardStack.axis = UILayoutConstraintAxisVertical;
    cardStack.spacing = 12.0;
    [cardStack setCustomSpacing:4.0 afterView:titleRow];
    [headerCard addSubview:cardStack];
    [NSLayoutConstraint activateConstraints:@[
        [cardStack.topAnchor constraintEqualToAnchor:headerCard.topAnchor constant:20.0],
        [cardStack.bottomAnchor constraintEqualToAnchor:headerCard.bottomAnchor constant:-18.0],
        [cardStack.leadingAnchor constraintEqualToAnchor:headerCard.leadingAnchor constant:20.0],
        [cardStack.trailingAnchor constraintEqualToAnchor:headerCard.trailingAnchor constant:-20.0],
    ]];
    [rootStack addArrangedSubview:headerCard];

    // ---- 2. Busy / Reboot Progress Banner (hidden until triggered) ----
    self.busyBanner = [[UIView alloc] init];
    self.busyBanner.translatesAutoresizingMaskIntoConstraints = NO;
    self.busyBanner.backgroundColor = [UIColor colorWithRed:0.918 green:0.345 blue:0.047 alpha:0.16];
    self.busyBanner.layer.cornerRadius = 16.0;
    self.busyBanner.layer.cornerCurve = kCACornerCurveContinuous;
    self.busyBanner.layer.borderWidth = 1.0;
    self.busyBanner.layer.borderColor = [UIColor colorWithRed:0.918 green:0.345 blue:0.047 alpha:0.5].CGColor;
    self.busyBanner.hidden = YES;

    self.busySpinner = [[UIActivityIndicatorView alloc] initWithActivityIndicatorStyle:UIActivityIndicatorViewStyleMedium];
    self.busySpinner.translatesAutoresizingMaskIntoConstraints = NO;
    self.busySpinner.color = [UIColor colorWithRed:0.918 green:0.345 blue:0.047 alpha:1.0];

    self.busyLabel = [[UILabel alloc] init];
    self.busyLabel.translatesAutoresizingMaskIntoConstraints = NO;
    self.busyLabel.textColor = UIColor.labelColor;
    self.busyLabel.font = [UIFont systemFontOfSize:15.5 weight:UIFontWeightSemibold];
    self.busyLabel.numberOfLines = 0;

    UIStackView *busyRow = [[UIStackView alloc] initWithArrangedSubviews:@[self.busySpinner, self.busyLabel]];
    busyRow.translatesAutoresizingMaskIntoConstraints = NO;
    busyRow.axis = UILayoutConstraintAxisHorizontal;
    busyRow.alignment = UIStackViewAlignmentCenter;
    busyRow.spacing = 12.0;
    [self.busyBanner addSubview:busyRow];
    [NSLayoutConstraint activateConstraints:@[
        [busyRow.topAnchor constraintEqualToAnchor:self.busyBanner.topAnchor constant:16.0],
        [busyRow.bottomAnchor constraintEqualToAnchor:self.busyBanner.bottomAnchor constant:-16.0],
        [busyRow.leadingAnchor constraintEqualToAnchor:self.busyBanner.leadingAnchor constant:18.0],
        [busyRow.trailingAnchor constraintEqualToAnchor:self.busyBanner.trailingAnchor constant:-18.0],
    ]];
    [rootStack addArrangedSubview:self.busyBanner];

    // ---- 3. Primary & Secondary Action Buttons ----
    UIColor *orangeNormal = [UIColor colorWithRed:0.918 green:0.345 blue:0.047 alpha:1.0];  // #EA580C
    UIColor *orangePress  = [UIColor colorWithRed:0.761 green:0.255 blue:0.047 alpha:1.0];  // #C2410C
    self.fastbootButton = [[EldenActionCardButton alloc] initWithTitle:@"重启至 Fastboot"
                                                              subtitle:@"Reboot to Fastboot (APFS 安全同步)"
                                                           normalColor:orangeNormal
                                                          pressedColor:orangePress
                                                             minHeight:78.0];
    [self.fastbootButton addTarget:self action:@selector(onTapFastboot) forControlEvents:UIControlEventTouchUpInside];
    [rootStack addArrangedSubview:self.fastbootButton];

    UIColor *blueNormal = [UIColor colorWithRed:0.039 green:0.486 blue:0.961 alpha:1.0];
    UIColor *bluePress  = [UIColor colorWithRed:0.020 green:0.369 blue:0.784 alpha:1.0];
    self.rebootButton = [[EldenActionCardButton alloc] initWithTitle:@"正常重启系统"
                                                            subtitle:@"Normal Reboot (APFS 安全同步)"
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
    self.poweroffButton = [[EldenActionCardButton alloc] initWithTitle:@"安全关机"
                                                              subtitle:@"Power Off (APFS 安全同步后断电)"
                                                           normalColor:grayNormal
                                                          pressedColor:grayPress
                                                             minHeight:64.0];
    [self.poweroffButton addTarget:self action:@selector(onTapPoweroff) forControlEvents:UIControlEventTouchUpInside];
    [rootStack addArrangedSubview:self.poweroffButton];

    // ---- 4. Hardware Fallback Safety Footer ----
    UIView *footerCard = [[UIView alloc] init];
    footerCard.translatesAutoresizingMaskIntoConstraints = NO;
    footerCard.backgroundColor = UIColor.secondarySystemGroupedBackgroundColor;
    footerCard.layer.cornerRadius = 16.0;
    footerCard.layer.cornerCurve = kCACornerCurveContinuous;

    UILabel *footerTitle = [[UILabel alloc] init];
    footerTitle.translatesAutoresizingMaskIntoConstraints = NO;
    footerTitle.text = @"物理兜底：长按 电源 + 音量上 + 音量下 5 秒强制安全重启至 Fastboot";
    footerTitle.textColor = UIColor.labelColor;
    footerTitle.font = [UIFont systemFontOfSize:13.5 weight:UIFontWeightSemibold];
    footerTitle.numberOfLines = 0;

    UILabel *footerSub = [[UILabel alloc] init];
    footerSub.translatesAutoresizingMaskIntoConstraints = NO;
    footerSub.text = @"离线本机回环通信 (127.0.0.1:8080) · 飞行模式及关闭 Wi-Fi 时同样可用 · 仅接受本机请求";
    footerSub.textColor = UIColor.secondaryLabelColor;
    footerSub.font = [UIFont systemFontOfSize:12.0 weight:UIFontWeightRegular];
    footerSub.numberOfLines = 0;

    UIStackView *footerStack = [[UIStackView alloc] initWithArrangedSubviews:@[footerTitle, footerSub]];
    footerStack.translatesAutoresizingMaskIntoConstraints = NO;
    footerStack.axis = UILayoutConstraintAxisVertical;
    footerStack.spacing = 4.0;
    [footerCard addSubview:footerStack];
    [NSLayoutConstraint activateConstraints:@[
        [footerStack.topAnchor constraintEqualToAnchor:footerCard.topAnchor constant:14.0],
        [footerStack.bottomAnchor constraintEqualToAnchor:footerCard.bottomAnchor constant:-14.0],
        [footerStack.leadingAnchor constraintEqualToAnchor:footerCard.leadingAnchor constant:16.0],
        [footerStack.trailingAnchor constraintEqualToAnchor:footerCard.trailingAnchor constant:-16.0],
    ]];
    [rootStack addArrangedSubview:footerCard];

    // ---- Responsive centered layout for iPad Portrait & Landscape ----
    NSLayoutConstraint *maxWidth = [rootStack.widthAnchor constraintLessThanOrEqualToConstant:600.0];
    NSLayoutConstraint *fillWidth = [rootStack.widthAnchor constraintEqualToAnchor:content.widthAnchor constant:-40.0];
    fillWidth.priority = UILayoutPriorityDefaultHigh;

    [NSLayoutConstraint activateConstraints:@[
        [scroll.topAnchor constraintEqualToAnchor:self.view.safeAreaLayoutGuide.topAnchor],
        [scroll.bottomAnchor constraintEqualToAnchor:self.view.safeAreaLayoutGuide.bottomAnchor],
        [scroll.leadingAnchor constraintEqualToAnchor:self.view.safeAreaLayoutGuide.leadingAnchor],
        [scroll.trailingAnchor constraintEqualToAnchor:self.view.safeAreaLayoutGuide.trailingAnchor],

        [content.topAnchor constraintEqualToAnchor:scroll.contentLayoutGuide.topAnchor],
        [content.bottomAnchor constraintEqualToAnchor:scroll.contentLayoutGuide.bottomAnchor],
        [content.leadingAnchor constraintEqualToAnchor:scroll.contentLayoutGuide.leadingAnchor],
        [content.trailingAnchor constraintEqualToAnchor:scroll.contentLayoutGuide.trailingAnchor],
        [content.widthAnchor constraintEqualToAnchor:scroll.frameLayoutGuide.widthAnchor],

        [rootStack.topAnchor constraintEqualToAnchor:content.topAnchor constant:24.0],
        [rootStack.bottomAnchor constraintEqualToAnchor:content.bottomAnchor constant:-28.0],
        [rootStack.centerXAnchor constraintEqualToAnchor:content.centerXAnchor],
        [rootStack.leadingAnchor constraintGreaterThanOrEqualToAnchor:content.leadingAnchor constant:20.0],
        [rootStack.trailingAnchor constraintLessThanOrEqualToAnchor:content.trailingAnchor constant:-20.0],
        maxWidth,
        fillWidth,
    ]];
}

#pragma mark - Status Updates

- (void)updateLocalDeviceMetrics {
    float level = UIDevice.currentDevice.batteryLevel;
    UIDeviceBatteryState st = UIDevice.currentDevice.batteryState;
    if (level < 0.0f) {
        self.batteryValueLabel.text = @"未知";
    } else {
        int pct = (int)(level * 100.0f + 0.5f);
        NSString *stateStr = @"";
        switch (st) {
            case UIDeviceBatteryStateCharging: stateStr = @" 充电中"; break;
            case UIDeviceBatteryStateFull:     stateStr = @" 已充满"; break;
            case UIDeviceBatteryStateUnplugged:stateStr = @" 电池"; break;
            default: break;
        }
        self.batteryValueLabel.text = [NSString stringWithFormat:@"%d%%%@", pct, stateStr];
    }

    switch (NSProcessInfo.processInfo.thermalState) {
        case NSProcessInfoThermalStateNominal:  self.thermalValueLabel.text = @"正常 (Nominal)"; break;
        case NSProcessInfoThermalStateFair:     self.thermalValueLabel.text = @"温热 (Fair)"; break;
        case NSProcessInfoThermalStateSerious:  self.thermalValueLabel.text = @"较热 (Serious)"; break;
        case NSProcessInfoThermalStateCritical: self.thermalValueLabel.text = @"过热 (Critical)"; break;
        default:                                self.thermalValueLabel.text = @"未知"; break;
    }
}

static NSString *formatUptime(long long secs) {
    if (secs < 0) return @"—";
    long long d = secs / 86400;
    long long h = (secs % 86400) / 3600;
    long long m = (secs % 3600) / 60;
    long long s = secs % 60;
    if (d > 0) return [NSString stringWithFormat:@"%lldd %02lldh %02lldm", d, h, m];
    if (h > 0) return [NSString stringWithFormat:@"%lldh %02lldm %02llds", h, m, s];
    return [NSString stringWithFormat:@"%lldm %02llds", m, s];
}

- (void)refreshRemoteStatus {
    __weak typeof(self) weakSelf = self;
    [EldenLocalClient fetchStatusWithCompletion:^(EldenLocalResponse * _Nonnull resp) {
        __strong typeof(weakSelf) self = weakSelf;
        if (!self) return;

        if (!resp.connected || resp.httpStatus != 200 || !resp.json) {
            self.badgeLabel.text = @"● 本地守护进程未连接";
            self.badgeLabel.textColor = UIColor.systemRedColor;
            self.badgePill.backgroundColor = [UIColor.systemRedColor colorWithAlphaComponent:0.15];
            self.osValueLabel.text = @"离线";
            self.uptimeValueLabel.text = @"—";
            self.statusNoteLabel.text = resp.errorMessage ?: @"无法访问 127.0.0.1:8080/local/status";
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
        self.uptimeValueLabel.text = formatUptime(up);

        if (ready) {
            self.badgeLabel.text = @"● 内核安全重启接口就绪";
            self.badgeLabel.textColor = UIColor.systemGreenColor;
            self.badgePill.backgroundColor = [UIColor.systemGreenColor colorWithAlphaComponent:0.16];
            self.statusNoteLabel.text = @"kern.elden_reboot_action 已验证 · 127.0.0.1:8080 回环就绪";
        } else {
            self.badgeLabel.text = @"● 内核未提供重启接口 (无 sysctl)";
            self.badgeLabel.textColor = UIColor.systemOrangeColor;
            self.badgePill.backgroundColor = [UIColor.systemOrangeColor colorWithAlphaComponent:0.16];
            self.statusNoteLabel.text = @"守护进程在线，但当前内核缺少 kern.elden_reboot_action";
        }
    }];
}

- (void)onTapRefresh {
    [self updateLocalDeviceMetrics];
    [self refreshRemoteStatus];
}

#pragma mark - Actions

- (void)onTapFastboot {
    [self confirmAndRunTitle:@"确认重启至 Fastboot？"
                     message:@"系统将通过内核安全同步 APFS 卷，随后立即重启进入 Fastboot 模式。"
               confirmButton:@"重启至 Fastboot"
                       style:UIAlertActionStyleDestructive
                        path:@"/local/reboot-fastboot"
                     confirm:@"fastboot"
                  busyBanner:@"正在同步 APFS 并重启至 Fastboot…"];
}

- (void)onTapNormalReboot {
    [self confirmAndRunTitle:@"确认正常重启系统？"
                     message:@"系统将安全同步 APFS 卷并重新启动。"
               confirmButton:@"正常重启"
                       style:UIAlertActionStyleDefault
                        path:@"/local/reboot-normal"
                     confirm:@"normal"
                  busyBanner:@"正在同步 APFS 并正常重启系统…"];
}

- (void)onTapPoweroff {
    [self confirmAndRunTitle:@"确认安全关机？"
                     message:@"系统将安全同步 APFS 卷并通过 PSCI 切断电源。"
               confirmButton:@"安全关机"
                       style:UIAlertActionStyleDestructive
                        path:@"/local/poweroff"
                     confirm:@"poweroff"
                  busyBanner:@"正在同步 APFS 并安全关机…"];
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
    [alert addAction:[UIAlertAction actionWithTitle:@"取消" style:UIAlertActionStyleCancel handler:nil]];
    __weak typeof(self) weakSelf = self;
    [alert addAction:[UIAlertAction actionWithTitle:confirmBtnTitle style:style handler:^(UIAlertAction * _Nonnull act) {
        (void)act;
        __strong typeof(weakSelf) self = weakSelf;
        if (!self || self.actionInFlight) return;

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
                strongSelf.busyLabel.text = [NSString stringWithFormat:@"已接受请求：%@", busyText];
                return;
            }

            strongSelf.actionInFlight = NO;
            [strongSelf setButtonsEnabled:YES];
            [strongSelf.busySpinner stopAnimating];
            strongSelf.busyBanner.hidden = YES;

            NSString *detail = resp.errorMessage ?: @"请求失败，请检查 unixnu-appinstd 是否运行";
            UIAlertController *errAlert = [UIAlertController alertControllerWithTitle:@"操作未能执行"
                                                                              message:detail
                                                                       preferredStyle:UIAlertControllerStyleAlert];
            [errAlert addAction:[UIAlertAction actionWithTitle:@"好" style:UIAlertActionStyleDefault handler:nil]];
            [strongSelf presentViewController:errAlert animated:YES completion:nil];
            [strongSelf refreshRemoteStatus];
        }];
    }]];
    [self presentViewController:alert animated:YES completion:nil];
}

@end
