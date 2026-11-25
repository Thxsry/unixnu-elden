// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "EldenUIHelpers.h"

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
    _titleLabel.font = [UIFont systemFontOfSize:19.0 weight:UIFontWeightBold];
    _titleLabel.userInteractionEnabled = NO;

    _subtitleLabel = [[UILabel alloc] init];
    _subtitleLabel.translatesAutoresizingMaskIntoConstraints = NO;
    _subtitleLabel.text = subtitle;
    _subtitleLabel.textColor = [UIColor colorWithWhite:1.0 alpha:0.86];
    _subtitleLabel.font = [UIFont systemFontOfSize:13.0 weight:UIFontWeightMedium];
    _subtitleLabel.numberOfLines = 0;
    _subtitleLabel.userInteractionEnabled = NO;

    _chevronLabel = [[UILabel alloc] init];
    _chevronLabel.translatesAutoresizingMaskIntoConstraints = NO;
    _chevronLabel.text = @"›";
    _chevronLabel.textColor = [UIColor colorWithWhite:1.0 alpha:0.75];
    _chevronLabel.font = [UIFont systemFontOfSize:26.0 weight:UIFontWeightRegular];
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
        [textStack.topAnchor constraintGreaterThanOrEqualToAnchor:self.topAnchor constant:13.0],
        [textStack.bottomAnchor constraintLessThanOrEqualToAnchor:self.bottomAnchor constant:-13.0],
        [textStack.centerYAnchor constraintEqualToAnchor:self.centerYAnchor],
        [_chevronLabel.trailingAnchor constraintEqualToAnchor:self.trailingAnchor constant:-20.0],
        [_chevronLabel.centerYAnchor constraintEqualToAnchor:self.centerYAnchor],
    ]];
    return self;
}

- (void)setHighlighted:(BOOL)highlighted {
    [super setHighlighted:highlighted];
    [UIView animateWithDuration:0.10 animations:^{
        self.backgroundColor = highlighted ? self.pressedBackgroundColor : self.normalBackgroundColor;
        self.transform = highlighted ? CGAffineTransformMakeScale(0.985, 0.985) : CGAffineTransformIdentity;
    }];
}

- (void)setEnabled:(BOOL)enabled {
    [super setEnabled:enabled];
    self.alpha = enabled ? 1.0 : 0.45;
}

@end

@interface EldenPatternButton ()
@property (nonatomic, strong) UIColor *accentColor;
@end

@implementation EldenPatternButton

- (instancetype)initWithTitle:(NSString *)title
                     subtitle:(NSString *)subtitle
                      command:(NSString *)command
              supportsBalance:(BOOL)supportsBalance
                  accentColor:(UIColor *)accentColor {
    self = [super initWithFrame:CGRectZero];
    if (!self) return nil;

    _patternCommand = [command copy];
    _supportsBalance = supportsBalance;
    _accentColor = accentColor;

    self.translatesAutoresizingMaskIntoConstraints = NO;
    self.backgroundColor = UIColor.tertiarySystemGroupedBackgroundColor;
    self.layer.cornerRadius = 14.0;
    self.layer.cornerCurve = kCACornerCurveContinuous;
    self.layer.borderWidth = 1.0;
    self.layer.borderColor = [accentColor colorWithAlphaComponent:0.30].CGColor;
    self.isAccessibilityElement = YES;
    self.accessibilityTraits = UIAccessibilityTraitButton;
    self.accessibilityLabel = [NSString stringWithFormat:@"%@, %@", title, subtitle];

    UIView *dot = [[UIView alloc] init];
    dot.translatesAutoresizingMaskIntoConstraints = NO;
    dot.backgroundColor = accentColor;
    dot.layer.cornerRadius = 4.0;
    dot.userInteractionEnabled = NO;

    UILabel *t = [[UILabel alloc] init];
    t.translatesAutoresizingMaskIntoConstraints = NO;
    t.text = title;
    t.textColor = UIColor.labelColor;
    t.font = [UIFont systemFontOfSize:14.5 weight:UIFontWeightSemibold];
    t.adjustsFontSizeToFitWidth = YES;
    t.minimumScaleFactor = 0.8;
    t.userInteractionEnabled = NO;

    UILabel *s = [[UILabel alloc] init];
    s.translatesAutoresizingMaskIntoConstraints = NO;
    s.text = subtitle;
    s.textColor = UIColor.secondaryLabelColor;
    s.font = [UIFont monospacedSystemFontOfSize:11.5 weight:UIFontWeightRegular];
    s.adjustsFontSizeToFitWidth = YES;
    s.minimumScaleFactor = 0.8;
    s.userInteractionEnabled = NO;

    UIStackView *topRow = [[UIStackView alloc] initWithArrangedSubviews:@[dot, t]];
    topRow.translatesAutoresizingMaskIntoConstraints = NO;
    topRow.axis = UILayoutConstraintAxisHorizontal;
    topRow.alignment = UIStackViewAlignmentCenter;
    topRow.spacing = 7.0;
    topRow.userInteractionEnabled = NO;

    UIStackView *col = [[UIStackView alloc] initWithArrangedSubviews:@[topRow, s]];
    col.translatesAutoresizingMaskIntoConstraints = NO;
    col.axis = UILayoutConstraintAxisVertical;
    col.spacing = 3.0;
    col.userInteractionEnabled = NO;

    [self addSubview:col];
    [NSLayoutConstraint activateConstraints:@[
        [self.heightAnchor constraintGreaterThanOrEqualToConstant:58.0],
        [dot.widthAnchor constraintEqualToConstant:8.0],
        [dot.heightAnchor constraintEqualToConstant:8.0],
        [col.leadingAnchor constraintEqualToAnchor:self.leadingAnchor constant:12.0],
        [col.trailingAnchor constraintEqualToAnchor:self.trailingAnchor constant:-12.0],
        [col.topAnchor constraintGreaterThanOrEqualToAnchor:self.topAnchor constant:9.0],
        [col.bottomAnchor constraintLessThanOrEqualToAnchor:self.bottomAnchor constant:-9.0],
        [col.centerYAnchor constraintEqualToAnchor:self.centerYAnchor],
    ]];
    return self;
}

- (void)setHighlighted:(BOOL)highlighted {
    [super setHighlighted:highlighted];
    [UIView animateWithDuration:0.08 animations:^{
        self.backgroundColor = highlighted
            ? [self.accentColor colorWithAlphaComponent:0.20]
            : UIColor.tertiarySystemGroupedBackgroundColor;
        self.transform = highlighted ? CGAffineTransformMakeScale(0.97, 0.97) : CGAffineTransformIdentity;
    }];
}

@end

@implementation EldenHapticsParsed

+ (instancetype)parseStatusString:(nullable NSString *)status {
    EldenHapticsParsed *p = [[EldenHapticsParsed alloc] init];
    p.leftDetail = @"—";
    p.rightDetail = @"—";
    p.lastPattern = @"none";
    if (!status.length) return p;

    NSArray<NSString *> *parts = [status componentsSeparatedByCharactersInSet:[NSCharacterSet whitespaceCharacterSet]];
    for (NSString *tok in parts) {
        if (!tok.length) continue;
        NSRange eq = [tok rangeOfString:@"="];
        if (eq.location == NSNotFound) continue;
        NSString *k = [tok substringToIndex:eq.location];
        NSString *v = [tok substringFromIndex:eq.location + 1];
        if ([k isEqualToString:@"v"]) { p.version = v.integerValue; p.valid = YES; }
        else if ([k isEqualToString:@"ready"]) { p.readyMask = v.integerValue; }
        else if ([k isEqualToString:@"mode"]) { p.mode = v.integerValue; }
        else if ([k isEqualToString:@"play"]) { p.playMode = v.integerValue; }
        else if ([k isEqualToString:@"L"]) { p.leftReady = [v hasPrefix:@"1"]; p.leftDetail = v; }
        else if ([k isEqualToString:@"R"]) { p.rightReady = [v hasPrefix:@"1"]; p.rightDetail = v; }
        else if ([k isEqualToString:@"played"]) { p.playedCount = v.integerValue; }
        else if ([k isEqualToString:@"throttled"]) { p.throttledCount = v.integerValue; }
        else if ([k isEqualToString:@"err"]) { p.errorCount = v.integerValue; }
        else if ([k isEqualToString:@"last"]) { p.lastPattern = v; }
        else if ([k isEqualToString:@"rc"]) { p.lastRc = v.integerValue; }
    }
    return p;
}

@end

UIView *EldenMakeCardView(CGFloat cornerRadius) {
    UIView *card = [[UIView alloc] init];
    card.translatesAutoresizingMaskIntoConstraints = NO;
    card.backgroundColor = UIColor.secondarySystemGroupedBackgroundColor;
    card.layer.cornerRadius = cornerRadius;
    card.layer.cornerCurve = kCACornerCurveContinuous;
    return card;
}

UIView *EldenMakeMetricTile(NSString *title, UILabel * _Nullable __strong * _Nonnull outValueLabel) {
    UIView *tile = [[UIView alloc] init];
    tile.translatesAutoresizingMaskIntoConstraints = NO;
    tile.backgroundColor = UIColor.tertiarySystemGroupedBackgroundColor;
    tile.layer.cornerRadius = 12.0;
    tile.layer.cornerCurve = kCACornerCurveContinuous;

    UILabel *k = [[UILabel alloc] init];
    k.translatesAutoresizingMaskIntoConstraints = NO;
    k.text = title;
    k.textColor = UIColor.secondaryLabelColor;
    k.font = [UIFont systemFontOfSize:11.5 weight:UIFontWeightSemibold];

    UILabel *v = [[UILabel alloc] init];
    v.translatesAutoresizingMaskIntoConstraints = NO;
    v.text = @"—";
    v.textColor = UIColor.labelColor;
    v.font = [UIFont monospacedSystemFontOfSize:14.5 weight:UIFontWeightSemibold];
    v.numberOfLines = 1;
    v.adjustsFontSizeToFitWidth = YES;
    v.minimumScaleFactor = 0.72;

    [tile addSubview:k];
    [tile addSubview:v];
    [NSLayoutConstraint activateConstraints:@[
        [k.topAnchor constraintEqualToAnchor:tile.topAnchor constant:9.0],
        [k.leadingAnchor constraintEqualToAnchor:tile.leadingAnchor constant:12.0],
        [k.trailingAnchor constraintEqualToAnchor:tile.trailingAnchor constant:-12.0],
        [v.topAnchor constraintEqualToAnchor:k.bottomAnchor constant:3.0],
        [v.leadingAnchor constraintEqualToAnchor:tile.leadingAnchor constant:12.0],
        [v.trailingAnchor constraintEqualToAnchor:tile.trailingAnchor constant:-12.0],
        [v.bottomAnchor constraintEqualToAnchor:tile.bottomAnchor constant:-9.0],
    ]];
    *outValueLabel = v;
    return tile;
}

UIView *EldenMakeBadgePill(NSString *initialText, UILabel * _Nullable __strong * _Nonnull outBadgeLabel) {
    UIView *pill = [[UIView alloc] init];
    pill.translatesAutoresizingMaskIntoConstraints = NO;
    pill.layer.cornerRadius = 11.0;
    pill.layer.cornerCurve = kCACornerCurveContinuous;
    pill.backgroundColor = [UIColor.systemGrayColor colorWithAlphaComponent:0.16];

    UILabel *lbl = [[UILabel alloc] init];
    lbl.translatesAutoresizingMaskIntoConstraints = NO;
    lbl.text = initialText;
    lbl.textColor = UIColor.secondaryLabelColor;
    lbl.font = [UIFont systemFontOfSize:12.5 weight:UIFontWeightSemibold];
    lbl.numberOfLines = 1;
    lbl.adjustsFontSizeToFitWidth = YES;
    lbl.minimumScaleFactor = 0.8;

    [pill addSubview:lbl];
    [NSLayoutConstraint activateConstraints:@[
        [lbl.topAnchor constraintEqualToAnchor:pill.topAnchor constant:5.0],
        [lbl.bottomAnchor constraintEqualToAnchor:pill.bottomAnchor constant:-5.0],
        [lbl.leadingAnchor constraintEqualToAnchor:pill.leadingAnchor constant:11.0],
        [lbl.trailingAnchor constraintEqualToAnchor:pill.trailingAnchor constant:-11.0],
    ]];
    *outBadgeLabel = lbl;
    return pill;
}

void EldenStyleBadgePill(UIView *pill, UILabel *label, NSString *text, UIColor *tint) {
    label.text = text;
    label.textColor = tint;
    pill.backgroundColor = [tint colorWithAlphaComponent:0.16];
}

NSString *EldenFormatUptime(long long secs) {
    if (secs < 0) return @"—";
    long long d = secs / 86400;
    long long h = (secs % 86400) / 3600;
    long long m = (secs % 3600) / 60;
    long long s = secs % 60;
    if (d > 0) return [NSString stringWithFormat:@"%lldd %02lldh %02lldm", d, h, m];
    if (h > 0) return [NSString stringWithFormat:@"%lldh %02lldm %02llds", h, m, s];
    return [NSString stringWithFormat:@"%lldm %02llds", m, s];
}

UIScrollView *EldenInstallCenteredScrollStack(UIViewController *vc,
                                              CGFloat maxWidth,
                                              UIStackView * _Nullable __strong * _Nonnull outRootStack) {
    UIScrollView *scroll = [[UIScrollView alloc] init];
    scroll.translatesAutoresizingMaskIntoConstraints = NO;
    scroll.alwaysBounceVertical = YES;
    [vc.view addSubview:scroll];

    UIView *content = [[UIView alloc] init];
    content.translatesAutoresizingMaskIntoConstraints = NO;
    [scroll addSubview:content];

    UIStackView *stack = [[UIStackView alloc] init];
    stack.translatesAutoresizingMaskIntoConstraints = NO;
    stack.axis = UILayoutConstraintAxisVertical;
    stack.spacing = 14.0;
    [content addSubview:stack];

    NSLayoutConstraint *mw = [stack.widthAnchor constraintLessThanOrEqualToConstant:maxWidth];
    NSLayoutConstraint *fw = [stack.widthAnchor constraintEqualToAnchor:content.widthAnchor constant:-36.0];
    fw.priority = UILayoutPriorityDefaultHigh;

    [NSLayoutConstraint activateConstraints:@[
        [scroll.topAnchor constraintEqualToAnchor:vc.view.safeAreaLayoutGuide.topAnchor],
        [scroll.bottomAnchor constraintEqualToAnchor:vc.view.safeAreaLayoutGuide.bottomAnchor],
        [scroll.leadingAnchor constraintEqualToAnchor:vc.view.safeAreaLayoutGuide.leadingAnchor],
        [scroll.trailingAnchor constraintEqualToAnchor:vc.view.safeAreaLayoutGuide.trailingAnchor],

        [content.topAnchor constraintEqualToAnchor:scroll.contentLayoutGuide.topAnchor],
        [content.bottomAnchor constraintEqualToAnchor:scroll.contentLayoutGuide.bottomAnchor],
        [content.leadingAnchor constraintEqualToAnchor:scroll.contentLayoutGuide.leadingAnchor],
        [content.trailingAnchor constraintEqualToAnchor:scroll.contentLayoutGuide.trailingAnchor],
        [content.widthAnchor constraintEqualToAnchor:scroll.frameLayoutGuide.widthAnchor],

        [stack.topAnchor constraintEqualToAnchor:content.topAnchor constant:16.0],
        [stack.bottomAnchor constraintEqualToAnchor:content.bottomAnchor constant:-24.0],
        [stack.centerXAnchor constraintEqualToAnchor:content.centerXAnchor],
        [stack.leadingAnchor constraintGreaterThanOrEqualToAnchor:content.leadingAnchor constant:18.0],
        [stack.trailingAnchor constraintLessThanOrEqualToAnchor:content.trailingAnchor constant:-18.0],
        mw,
        fw,
    ]];
    *outRootStack = stack;
    return scroll;
}
