// SPDX-License-Identifier: BSD-2-Clause-Patent
#import <UIKit/UIKit.h>

NS_ASSUME_NONNULL_BEGIN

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

@interface EldenPatternButton : UIControl
@property (nonatomic, copy) NSString *patternCommand;
@property (nonatomic, assign) BOOL supportsBalance;
- (instancetype)initWithTitle:(NSString *)title
                     subtitle:(NSString *)subtitle
                      command:(NSString *)command
              supportsBalance:(BOOL)supportsBalance
                  accentColor:(UIColor *)accentColor;
@end

@interface EldenHapticsParsed : NSObject
@property (nonatomic, assign) BOOL valid;
@property (nonatomic, assign) NSInteger version;
@property (nonatomic, assign) NSInteger readyMask;
@property (nonatomic, assign) NSInteger mode;
@property (nonatomic, assign) NSInteger playMode;
@property (nonatomic, assign) BOOL leftReady;
@property (nonatomic, assign) BOOL rightReady;
@property (nonatomic, copy) NSString *leftDetail;
@property (nonatomic, copy) NSString *rightDetail;
@property (nonatomic, assign) NSInteger playedCount;
@property (nonatomic, assign) NSInteger throttledCount;
@property (nonatomic, assign) NSInteger errorCount;
@property (nonatomic, copy) NSString *lastPattern;
@property (nonatomic, assign) NSInteger lastRc;
+ (instancetype)parseStatusString:(nullable NSString *)status;
@end

UIView *EldenMakeCardView(CGFloat cornerRadius);
UIView *EldenMakeMetricTile(NSString *title, UILabel * _Nullable __strong * _Nonnull outValueLabel);
UIView *EldenMakeBadgePill(NSString *initialText, UILabel * _Nullable __strong * _Nonnull outBadgeLabel);
void EldenStyleBadgePill(UIView *pill, UILabel *label, NSString *text, UIColor *tint);
NSString *EldenFormatUptime(long long seconds);
UIScrollView *EldenInstallCenteredScrollStack(UIViewController *vc,
                                              CGFloat maxWidth,
                                              UIStackView * _Nullable __strong * _Nonnull outRootStack);

NS_ASSUME_NONNULL_END
