// SPDX-License-Identifier: BSD-2-Clause-Patent
#import <UIKit/UIKit.h>
#import "EldenBootPowerVC.h"
#import "EldenHapticsLabVC.h"
#import "EldenHardwareStatusVC.h"

@interface EldenV2SceneDelegate : UIResponder <UIWindowSceneDelegate>
@property (strong, nonatomic) UIWindow *window;
@end

@implementation EldenV2SceneDelegate

- (UINavigationController *)wrapTab:(UIViewController *)vc
                              title:(NSString *)title
                         symbolName:(NSString *)symbolName
                                tag:(NSInteger)tag {
    UINavigationController *nav = [[UINavigationController alloc] initWithRootViewController:vc];
    nav.navigationBar.prefersLargeTitles = NO;
    UIImage *img = [UIImage systemImageNamed:symbolName];
    nav.tabBarItem = [[UITabBarItem alloc] initWithTitle:title image:img tag:tag];
    return nav;
}

- (void)scene:(UIScene *)scene
willConnectToSession:(UISceneSession *)session
      options:(UISceneConnectionOptions *)connectionOptions {
    (void)session;
    (void)connectionOptions;
    if (![scene isKindOfClass:[UIWindowScene class]]) return;

    UIWindowScene *ws = (UIWindowScene *)scene;
    self.window = [[UIWindow alloc] initWithWindowScene:ws];

    UITabBarController *tabs = [[UITabBarController alloc] init];
    tabs.viewControllers = @[
        [self wrapTab:[[EldenBootPowerVC alloc] init]      title:@"Boot & Power"    symbolName:@"power"         tag:0],
        [self wrapTab:[[EldenHapticsLabVC alloc] init]     title:@"Haptics Lab"     symbolName:@"waveform.path" tag:1],
        [self wrapTab:[[EldenHardwareStatusVC alloc] init] title:@"Hardware Status" symbolName:@"cpu"           tag:2],
    ];
    self.window.rootViewController = tabs;
    [self.window makeKeyAndVisible];
}

@end

@interface EldenV2AppDelegate : UIResponder <UIApplicationDelegate>
@end

@implementation EldenV2AppDelegate

- (UISceneConfiguration *)application:(UIApplication *)application
configurationForConnectingSceneSession:(UISceneSession *)connectingSceneSession
                               options:(UISceneConnectionOptions *)options {
    (void)application;
    (void)options;
    UISceneConfiguration *cfg = [[UISceneConfiguration alloc] initWithName:@"Default"
                                                              sessionRole:connectingSceneSession.role];
    cfg.delegateClass = [EldenV2SceneDelegate class];
    return cfg;
}

@end

int main(int argc, char *argv[]) {
    @autoreleasepool {
        return UIApplicationMain(argc, argv, nil, NSStringFromClass([EldenV2AppDelegate class]));
    }
}
