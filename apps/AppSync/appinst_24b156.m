// SPDX-License-Identifier: GPL-3.0-or-later
// iPadOS 27.2.1 (24B156) CLI installer using InstallCoordination (IXAppInstallCoordinator),
// since 24B156 CoreServices stubbed LSApplicationWorkspace::installApplication: to unimpErr (-4).
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#import <dlfcn.h>
#import <sys/stat.h>

@interface NSObject (UniXNUInstall24B156)
- (id)initWithLegacyOptionsDictionary:(NSDictionary *)dict;
+ (void)installApplication:(NSURL *)url
             consumeSource:(BOOL)consumeSource
                   options:(id)options
       legacyProgressBlock:(void (^)(NSDictionary *status))progress
                completion:(void (^)(id result, NSError *error))completion;
@end

int main(int argc, const char **argv) {
    @autoreleasepool {
        if (argc != 2 && argc != 3) {
            fprintf(stderr, "usage: unixnu-appinst [BUNDLE_ID] FILE.ipa\n");
            return 2;
        }
        dlopen("/System/Library/PrivateFrameworks/MobileInstallation.framework/MobileInstallation", RTLD_NOW);
        dlopen("/System/Library/PrivateFrameworks/InstallCoordination.framework/InstallCoordination", RTLD_NOW);
        Class optCls = objc_getClass("MIInstallOptions");
        Class coordCls = objc_getClass("IXAppInstallCoordinator");
        if (!optCls || !coordCls) return 3;

        NSFileManager *files = NSFileManager.defaultManager;
        NSString *directory = [NSString stringWithFormat:@"/private/var/tmp/appinst-%@", NSUUID.UUID.UUIDString];
        NSError *error = nil;
        if (![files createDirectoryAtPath:directory withIntermediateDirectories:YES
                attributes:@{NSFilePosixPermissions: @0755} error:&error]) {
            NSLog(@"%@", error); return 4;
        }
        (void)chmod(directory.fileSystemRepresentation, 0755);
        NSString *copy = [directory stringByAppendingPathComponent:@"install.ipa"];
        __block BOOL installed = NO;
        @try {
            if ([files copyItemAtPath:@(argv[argc - 1]) toPath:copy error:&error]) {
                (void)chmod(copy.fileSystemRepresentation, 0644);
                NSMutableDictionary *legacy = [NSMutableDictionary dictionaryWithDictionary:@{
                    @"PackageType": @"Customer",
                    @"ApplicationType": @"User",
                }];
                if (argc == 3) legacy[@"CFBundleIdentifier"] = @(argv[1]);
                id opts = [[optCls alloc] initWithLegacyOptionsDictionary:legacy];
                dispatch_semaphore_t sem = dispatch_semaphore_create(0);
                __block NSError *ixErr = nil;
                [coordCls installApplication:[NSURL fileURLWithPath:copy]
                               consumeSource:NO
                                     options:opts
                         legacyProgressBlock:nil
                                  completion:^(id result, NSError *err) {
                                      (void)result;
                                      ixErr = err;
                                      installed = (err == nil);
                                      dispatch_semaphore_signal(sem);
                                  }];
                dispatch_semaphore_wait(sem, DISPATCH_TIME_FOREVER);
                if (!installed) NSLog(@"Install failed: %@", ixErr);
            } else {
                NSLog(@"Copy failed: %@", error);
            }
        } @catch (NSException *exception) {
            NSLog(@"Install exception: %@", exception);
        } @finally {
            [files removeItemAtPath:directory error:NULL];
        }
        return installed ? 0 : 1;
    }
}
