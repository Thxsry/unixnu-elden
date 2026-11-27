/*
 * Use the stock local wallpaper layout when the personalized provider fails to
 * reply. This adapter is installed only in the 24B156 PosterBoard process.
 */
#include <objc/runtime.h>

typedef void (^EldenGalleryReply)(id layout, NSError *error);
typedef void (^EldenDescriptorReply)(BOOL updated, NSError *error);

@protocol EldenWallpaperLayoutProvider <NSObject>
- (void)fetchGalleryLayoutWithCompletion:(EldenGalleryReply)reply;
- (void)regenerateGalleryLayoutWithCompletion:(EldenGalleryReply)reply;
- (void)handlePosterDescriptorsDidChange:(NSDictionary *)descriptors
                         withCompletion:(EldenDescriptorReply)reply;
@optional
- (BOOL)wantsFetchGalleryLayoutAfterHandlePosterDescriptorsDidChange;
@end

@protocol EldenWallpaperGalleryController
@property(readonly) NSString *role;
- (id)galleryLayoutProviderWithError:(NSError **)error;
@end

@protocol EldenWallpaperDescriptorRequest
@property(readonly) NSDictionary *updatedDescriptors;
@end

@protocol EldenWallpaperLayout
@property(readonly) NSArray *sections;
@end

@protocol EldenWallpaperSection
@property(readonly) NSArray *items;
@end

@protocol EldenWallpaperDataStore
- (void)checkForGalleryUpdates;
@end

@protocol EldenWallpaperModal
- (void)_presentGalleryForRole:(NSString *)role;
@end

@interface EldenWallpaperReplyState : NSObject
@property BOOL completed;
@property BOOL triedLocal;
@property BOOL localFailed;
@property BOOL stockAnswered;
@property(strong) id stockLayout;
@property(strong) NSError *stockError;
@end

@implementation EldenWallpaperReplyState
@end

static void (*eldenWallpaperGalleryReport)(const char *);

static NSUInteger eldenWallpaperItemCount(id layout) {
    if (![layout isKindOfClass:NSClassFromString(@"PRSPosterGalleryLayout")]) return 0;
    NSUInteger count = 0;
    for (id<EldenWallpaperSection> section in [(id<EldenWallpaperLayout>)layout sections]) {
        count += section.items.count;
    }
    return count;
}

@interface EldenWallpaperGalleryProvider : NSObject <EldenWallpaperLayoutProvider>
@property(nonatomic, strong) id<EldenWallpaperLayoutProvider> proactive;
@property(atomic, copy) NSDictionary *descriptors;
@end

@implementation EldenWallpaperGalleryProvider

- (void)handlePosterDescriptorsDidChange:(NSDictionary *)descriptors
                        withCompletion:(EldenDescriptorReply)reply {
    self.descriptors = descriptors;
    [self.proactive handlePosterDescriptorsDidChange:descriptors withCompletion:reply];
}

- (BOOL)wantsFetchGalleryLayoutAfterHandlePosterDescriptorsDidChange {
    return [self.proactive respondsToSelector:_cmd] &&
        [self.proactive wantsFetchGalleryLayoutAfterHandlePosterDescriptorsDidChange];
}

- (BOOL)conformsToProtocol:(Protocol *)protocol {
    return [super conformsToProtocol:protocol] || [self.proactive conformsToProtocol:protocol];
}

- (void)requestLayout:(BOOL)regenerate completion:(EldenGalleryReply)reply {
    if (!reply) return;
    NSDictionary *descriptors = self.descriptors;
    if (!descriptors.count) {
        if (eldenWallpaperGalleryReport) eldenWallpaperGalleryReport("waiting for stock descriptors");
        if (regenerate)
            [self.proactive regenerateGalleryLayoutWithCompletion:reply];
        else
            [self.proactive fetchGalleryLayoutWithCompletion:reply];
        return;
    }

    EldenWallpaperReplyState *state = [EldenWallpaperReplyState new];
    EldenGalleryReply finish = ^(id layout, NSError *error) {
        @synchronized (state) {
            if (state.completed) return;
            state.completed = YES;
        }
        reply(layout, error);
    };
    dispatch_queue_t queue = dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0);
    void (^tryLocal)(BOOL) = ^(BOOL deadline) {
        @synchronized (state) {
            if (state.completed || state.triedLocal) return;
            state.triedLocal = YES;
        }
        dispatch_async(queue, ^{
            id<EldenWallpaperLayoutProvider> local =
                [[NSClassFromString(@"PBFBasicPosterGalleryLayoutProvider") alloc] init];
            [local handlePosterDescriptorsDidChange:descriptors withCompletion:^(__unused BOOL updated,
                                                                               __unused NSError *error) {}];
            [local fetchGalleryLayoutWithCompletion:^(id layout, NSError *localError) {
                NSUInteger count = eldenWallpaperItemCount(layout);
                if (count) {
                    char line[64];
                    snprintf(line, sizeof line, "local %s %lu descriptors %lu items",
                             deadline ? "timeout" : "error", (unsigned long)descriptors.count,
                             (unsigned long)count);
                    if (eldenWallpaperGalleryReport) eldenWallpaperGalleryReport(line);
                    finish(layout, nil);
                } else {
                    id stockLayout = nil;
                    NSError *error = nil;
                    BOOL answered;
                    @synchronized (state) {
                        state.localFailed = YES;
                        answered = state.stockAnswered;
                        if (answered) {
                            stockLayout = state.stockLayout;
                            error = state.stockError ?: localError;
                        }
                    }
                    if (answered) finish(stockLayout, error);
                }
            }];
        });
    };
    EldenGalleryReply stockReply = ^(id layout, NSError *error) {
        if (eldenWallpaperItemCount(layout)) finish(layout, nil);
        else {
            BOOL localFailed;
            @synchronized (state) {
                state.stockAnswered = YES;
                state.stockLayout = layout;
                state.stockError = error;
                localFailed = state.localFailed;
            }
            if (localFailed) finish(layout, error);
            else tryLocal(NO);
        }
    };
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 350 * NSEC_PER_MSEC), queue, ^{
        tryLocal(YES);
    });
    if (regenerate)
        [self.proactive regenerateGalleryLayoutWithCompletion:stockReply];
    else
        [self.proactive fetchGalleryLayoutWithCompletion:stockReply];
}

- (void)fetchGalleryLayoutWithCompletion:(EldenGalleryReply)reply {
    [self requestLayout:NO completion:reply];
}

- (void)regenerateGalleryLayoutWithCompletion:(EldenGalleryReply)reply {
    [self requestLayout:YES completion:reply];
}
@end

static Ivar eldenWallpaperObjectIvar(Class type, const char *name) {
    Ivar field = class_getInstanceVariable(type, name);
    return field && ivar_getTypeEncoding(field)[0] == '@' ? field : nullptr;
}

static void eldenInstallWallpaperGallery(void (*report)(const char *)) {
    if (![[NSBundle mainBundle].bundleIdentifier isEqualToString:@"com.apple.PosterBoard"]) return;
    Class controller = NSClassFromString(@"PBFGalleryController");
    Class proactive = NSClassFromString(@"PBFProactivePosterGalleryLayoutProvider");
    Class basic = NSClassFromString(@"PBFBasicPosterGalleryLayoutProvider");
    SEL selector = @selector(galleryLayoutProviderWithError:);
    Method method = class_getInstanceMethod(controller, selector);
    if (!method || !proactive || !basic || method_getNumberOfArguments(method) != 3 ||
        !class_getInstanceMethod(controller, @selector(role))) return;

    Ivar pending = eldenWallpaperObjectIvar(controller, "_stateLock_enqueuedPushToProactive");
    Ivar active = eldenWallpaperObjectIvar(controller, "_stateLock_activePushToProactive");
    Ivar last = eldenWallpaperObjectIvar(controller, "_stateLock_lastSuccessfulPushToProactive");
    Ivar sent = eldenWallpaperObjectIvar(controller, "_stateLock_lastSentPosterDescriptorsForExtensionBundleIdentifier");
    if (!pending || !active || !last || !sent) return;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        eldenWallpaperGalleryReport = report;
        static const char association = 0;
        using GetProvider = id (*)(id, SEL, NSError *__autoreleasing *);
        GetProvider original = reinterpret_cast<GetProvider>(method_getImplementation(method));
        id (^replacement)(id, NSError *__autoreleasing *) = ^id(id owner, NSError *__autoreleasing *error) {
            id provider = original(owner, selector, error);
            if (object_getClass(provider) != proactive ||
                ![[(id<EldenWallpaperGalleryController>)owner role] isEqualToString:@"PRPosterRoleLockScreen"]) {
                return provider;
            }
            EldenWallpaperGalleryProvider *wrapper = objc_getAssociatedObject(owner, &association);
            if (!wrapper) {
                wrapper = [EldenWallpaperGalleryProvider new];
                wrapper.proactive = provider;
                // The stock caller owns the controller's state lock while selecting its provider.
                for (Ivar field : {pending, active, last}) {
                    id<EldenWallpaperDescriptorRequest> request = object_getIvar(owner, field);
                    NSDictionary *descriptors = request.updatedDescriptors;
                    if (descriptors.count) {
                        wrapper.descriptors = descriptors;
                        break;
                    }
                }
                if (!wrapper.descriptors.count)
                    wrapper.descriptors = object_getIvar(owner, sent);
                objc_setAssociatedObject(owner, &association, wrapper, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
            }
            return wrapper;
        };
        method_setImplementation(method, imp_implementationWithBlock(replacement));

        // A modal opened after the initial prewarm can ask the normal DataStore
        // queue to retry, which schedules through the same wrapped provider.
        Class modal = NSClassFromString(@"PBFModalRootViewController");
        SEL presentSEL = @selector(_presentGalleryForRole:);
        Method present = class_getInstanceMethod(modal, presentSEL);
        Ivar dataStore = eldenWallpaperObjectIvar(modal, "_dataStore");
        if (present && dataStore && method_getNumberOfArguments(present) == 3) {
            using Present = void (*)(id, SEL, NSString *);
            Present stockPresent = reinterpret_cast<Present>(method_getImplementation(present));
            method_setImplementation(present, imp_implementationWithBlock(^(id owner, NSString *role) {
                stockPresent(owner, presentSEL, role);
                if ([role isEqualToString:@"PRPosterRoleLockScreen"]) {
                    id<EldenWallpaperDataStore> store = object_getIvar(owner, dataStore);
                    if ([(id)store respondsToSelector:@selector(checkForGalleryUpdates)])
                        [store checkForGalleryUpdates];
                }
            }));
        }
        if (eldenWallpaperGalleryReport) eldenWallpaperGalleryReport("installed stock local fallback");
    });
}

static void eldenInstallWallpaperScreenClassMatch(void) {
    Class bundleCls = NSClassFromString(@"WKWallpaperBundle");
    if (!bundleCls) return;
    SEL sel = NSSelectorFromString(@"shouldLoadWallpaperBundleAtURL:displayContext:");
    Method method = class_getClassMethod(bundleCls, sel);
    if (!method || method_getNumberOfArguments(method) != 4) return;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        using ShouldLoad = BOOL (*)(id, SEL, NSURL *, id);
        ShouldLoad original = reinterpret_cast<ShouldLoad>(method_getImplementation(method));
        method_setImplementation(method, imp_implementationWithBlock(^BOOL(id selfCls, NSURL *url, id displayContext) {
            if (original(selfCls, sel, url, displayContext)) return YES;
            if (!url) return NO;
            // Keep artwork-device-subtype=0x8da (8.8" icon grid), while matching the 1032w-1376h@2x~ipad
            // stock iPadOS_17 collection (PNG-overlaid in system.gpuaddon) without loading duplicate 834w sets.
            NSURL *plistUrl = [url URLByAppendingPathComponent:@"Wallpaper.plist"];
            NSDictionary *info = [NSDictionary dictionaryWithContentsOfURL:plistUrl];
            id cls = [info isKindOfClass:[NSDictionary class]] ? info[@"logicalScreenClass"] : nil;
            return [cls isKindOfClass:[NSString class]] && [cls isEqualToString:@"1032w-1376h@2x~ipad"];
        }));
    });
}
