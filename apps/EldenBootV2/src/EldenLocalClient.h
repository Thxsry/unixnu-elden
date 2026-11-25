// SPDX-License-Identifier: BSD-2-Clause-Patent
#import <Foundation/Foundation.h>

NS_ASSUME_NONNULL_BEGIN

@interface EldenLocalResponse : NSObject
@property (nonatomic, assign) BOOL connected;
@property (nonatomic, assign) NSInteger httpStatus;
@property (nonatomic, assign) int socketErrno;
@property (nonatomic, assign) double latencyMs;
@property (nonatomic, copy, nullable) NSDictionary<NSString *, id> *json;
@property (nonatomic, copy, nullable) NSString *errorMessage;
@end

@interface EldenLocalClient : NSObject

/// GET http://127.0.0.1:8080/local/status over pure POSIX BSD socket (Airplane Mode safe).
+ (void)fetchStatusWithCompletion:(void (^)(EldenLocalResponse *response))completion;

/// GET http://127.0.0.1:8080/local/hwstatus over pure POSIX BSD socket (Airplane Mode safe).
+ (void)fetchHwStatusWithCompletion:(void (^)(EldenLocalResponse *response))completion;

/// POST http://127.0.0.1:8080<path> with header X-Elden-Confirm: <confirm>.
+ (void)triggerActionAtPath:(NSString *)path
              confirmHeader:(NSString *)confirm
                 completion:(void (^)(EldenLocalResponse *response))completion;

/// POST http://127.0.0.1:8080/local/haptics with validated command body (plain text).
+ (void)triggerHapticsCommand:(NSString *)command
                   completion:(nullable void (^)(EldenLocalResponse *response))completion;

@end

NS_ASSUME_NONNULL_END
