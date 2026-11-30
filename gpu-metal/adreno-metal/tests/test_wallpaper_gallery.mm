// SPDX-License-Identifier: BSD-2-Clause-Patent
#import <Foundation/Foundation.h>
#include <dispatch/dispatch.h>
#include <cstdio>
#include <cassert>
#include <atomic>
#include "EldenWallpaperGallery.h"

@interface PRSPosterGalleryLayout : NSObject
@property(strong) NSArray *sections;
@end
@implementation PRSPosterGalleryLayout
@end
@interface TestSection : NSObject
@property(strong) NSArray *items;
@end
@implementation TestSection
@end
static PRSPosterGalleryLayout *validLayout() {
    TestSection *section=[TestSection new];section.items=@[@1];
    PRSPosterGalleryLayout *layout=[PRSPosterGalleryLayout new];layout.sections=@[section];return layout;
}
static std::atomic<bool> localReplies{true};
@interface PBFBasicPosterGalleryLayoutProvider : NSObject<EldenWallpaperLayoutProvider>
@end
@implementation PBFBasicPosterGalleryLayoutProvider
- (void)handlePosterDescriptorsDidChange:(NSDictionary *)d withCompletion:(EldenDescriptorReply)r {(void)d;r(YES,nil);}
- (void)fetchGalleryLayoutWithCompletion:(EldenGalleryReply)r {if(localReplies)r(validLayout(),nil);}
- (void)regenerateGalleryLayoutWithCompletion:(EldenGalleryReply)r {[self fetchGalleryLayoutWithCompletion:r];}
@end
@interface FakeStock : NSObject<EldenWallpaperLayoutProvider>
@property NSInteger mode;
@end
@implementation FakeStock
- (void)handlePosterDescriptorsDidChange:(NSDictionary *)d withCompletion:(EldenDescriptorReply)r {(void)d;r(YES,nil);}
- (void)fetchGalleryLayoutWithCompletion:(EldenGalleryReply)r {if(self.mode==1)r(validLayout(),nil);else if(self.mode==2)r(nil,nil);}
- (void)regenerateGalleryLayoutWithCompletion:(EldenGalleryReply)r {[self fetchGalleryLayoutWithCompletion:r];}
@end
static void runCase(NSInteger mode,bool descriptors,bool local,bool success) {
    FakeStock *stock=[FakeStock new];stock.mode=mode;
    EldenWallpaperGalleryProvider *p=[EldenWallpaperGalleryProvider new];p.proactive=stock;
    if(descriptors)p.descriptors=@{@"test":@1};
    localReplies=local;
    dispatch_semaphore_t done=dispatch_semaphore_create(0);
    __block bool ok=false;__block bool hadError=false;
    [p fetchGalleryLayoutWithCompletion:^(id layout,NSError *error){
        ok=eldenWallpaperItemCount(layout)>0;hadError=error!=nil;dispatch_semaphore_signal(done);
    }];
    assert(dispatch_semaphore_wait(done,dispatch_time(DISPATCH_TIME_NOW,4*NSEC_PER_SEC))==0);
    assert(ok==success);assert(hadError!=success);
}
int main(){@autoreleasepool {
    runCase(1,false,true,true);  // stock success before descriptor delivery
    runCase(2,true,true,true);   // empty stock response -> local provider
    runCase(2,true,false,false);// local fallback timeout must be an error
    runCase(0,false,false,false);// stock never replies and descriptors absent
    std::puts("PASS: wallpaper stock/local success, empty and missing-descriptor timeout errors");
}}
