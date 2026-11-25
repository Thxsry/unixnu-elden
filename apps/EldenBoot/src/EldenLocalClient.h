// SPDX-License-Identifier: BSD-2-Clause-Patent
#import <Foundation/Foundation.h>

NS_ASSUME_NONNULL_BEGIN

@interface EldenLocalResponse : NSObject
@property (nonatomic, assign) BOOL connected;
@property (nonatomic, assign) NSInteger httpStatus;
@property (nonatomic, assign) int socketErrno;
@property (nonatomic, copy, nullable) NSDictionary<NSString *, id> *json;
@property (nonatomic, copy, nullable) NSString *errorMessage;
@end

@interface EldenLocalClient : NSObject

/// Fetches GET http://127.0.0.1:8080/local/status over a plain POSIX BSD socket.
/// Always invokes completion on the main queue. Works offline / in Airplane Mode.
+ (void)fetchStatusWithCompletion:(void (^)(EldenLocalResponse *response))completion;

/// Sends POST http://127.0.0.1:8080<path> with header X-Elden-Confirm: <confirm>
/// over a plain POSIX BSD socket. Always invokes completion on the main queue.
+ (void)triggerActionAtPath:(NSString *)path
              confirmHeader:(NSString *)confirm
                 completion:(void (^)(EldenLocalResponse *response))completion;

@end

NS_ASSUME_NONNULL_END
