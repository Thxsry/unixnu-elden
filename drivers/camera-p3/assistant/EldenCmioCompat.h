/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* CoreMediaIO CMIOExtension + IOKitLib compatibility header for iPadOS 27.2.1 (24B156) & macOS.
 *
 * iPhoneOS27.2.sdk exports all CMIOExtension classes/constants in CoreMediaIO.tbd and all
 * IOKitLib entry points in IOKit.tbd (verified against stock /usr/libexec/UVCAssistant on 24B156),
 * while omitting the public Headers/ files from the public iOS SDK. This header mirrors the exact
 * public MacOSX27.2.sdk declarations when compiling for TARGET_OS_IPHONE. */
#pragma once

#import <Foundation/Foundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <IOSurface/IOSurfaceRef.h>
#import <TargetConditionals.h>
#include <mach/mach.h>

#if !TARGET_OS_IPHONE

#import <CoreMediaIO/CoreMediaIO.h>
#include <IOKit/IOKitLib.h>

#else /* TARGET_OS_IPHONE (iPadOS 24B156 arm64e) */

#ifdef __cplusplus
extern "C" {
#endif

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wnullability-completeness"

/* IOKitLib symbols exported by iPhoneOS27.2.sdk/System/Library/Frameworks/IOKit.framework/IOKit.tbd */
typedef kern_return_t IOReturn;
typedef mach_port_t io_object_t;
typedef io_object_t io_service_t;
typedef io_object_t io_connect_t;
typedef struct IONotificationPort *IONotificationPortRef;
typedef uint32_t IOOptionBits;

#ifndef kIOReturnBadArgument
#define kIOReturnBadArgument ((IOReturn)0xe00002c2)
#endif
#ifndef kIOReturnNotOpen
#define kIOReturnNotOpen ((IOReturn)0xe00002cd)
#endif
#ifndef kIOReturnNotFound
#define kIOReturnNotFound ((IOReturn)0xe00002f0)
#endif

#ifndef kIOMainPortDefault
#define kIOMainPortDefault MACH_PORT_NULL
#endif
#ifndef kIOMapAnywhere
#define kIOMapAnywhere 0x00000001u
#endif
#ifndef kIOMapReadOnly
#define kIOMapReadOnly 0x00001000u
#endif
#ifndef kOSAsyncRef64Count
#define kOSAsyncRef64Count 8
#endif
#ifndef kIOAsyncCalloutFuncIndex
#define kIOAsyncCalloutFuncIndex 1
#endif
#ifndef kIOAsyncCalloutRefconIndex
#define kIOAsyncCalloutRefconIndex 2
#endif

typedef uint64_t io_user_reference_t;
typedef void (*IOAsyncCallback)(void *refcon, IOReturn result, void **args, uint32_t numArgs);

extern CFMutableDictionaryRef IOServiceMatching(const char *name);
extern io_service_t IOServiceGetMatchingService(mach_port_t mainPort, CFDictionaryRef matching);
extern kern_return_t IOServiceOpen(io_service_t service, task_port_t owningTask, uint32_t type, io_connect_t *connect);
extern kern_return_t IOServiceClose(io_connect_t connect);
extern kern_return_t IOObjectRelease(io_object_t object);

extern IONotificationPortRef IONotificationPortCreate(mach_port_t mainPort);
extern void IONotificationPortDestroy(IONotificationPortRef notify);
extern mach_port_t IONotificationPortGetMachPort(IONotificationPortRef notify);
extern void IONotificationPortSetDispatchQueue(IONotificationPortRef notify, dispatch_queue_t queue);

extern kern_return_t IOConnectCallMethod(
    mach_port_t connection, uint32_t selector,
    const uint64_t *input, uint32_t inputCnt,
    const void *inputStruct, size_t inputStructCnt,
    uint64_t *output, uint32_t *outputCnt,
    void *outputStruct, size_t *outputStructCnt);

extern kern_return_t IOConnectCallAsyncMethod(
    mach_port_t connection, uint32_t selector,
    mach_port_t wake_port, uint64_t *reference, uint32_t referenceCnt,
    const uint64_t *input, uint32_t inputCnt,
    const void *inputStruct, size_t inputStructCnt,
    uint64_t *output, uint32_t *outputCnt,
    void *outputStruct, size_t *outputStructCnt);

extern kern_return_t IOConnectMapMemory64(
    io_connect_t connect, uint32_t memoryType, task_port_t intoTask,
    mach_vm_address_t *atAddress, mach_vm_size_t *ofSize, IOOptionBits options);

extern kern_return_t IOConnectUnmapMemory64(
    io_connect_t connect, uint32_t memoryType, task_port_t fromTask,
    mach_vm_address_t atAddress);

#pragma clang diagnostic pop

#ifdef __cplusplus
}
#endif

NS_ASSUME_NONNULL_BEGIN

/* CoreMediaIO CMIOExtension classes & constants exported by iPhoneOS27.2.sdk CoreMediaIO.tbd. */
typedef NSString *CMIOExtensionProperty NS_TYPED_ENUM;

FOUNDATION_EXTERN CMIOExtensionProperty const CMIOExtensionPropertyProviderName;
FOUNDATION_EXTERN CMIOExtensionProperty const CMIOExtensionPropertyProviderManufacturer;
FOUNDATION_EXTERN CMIOExtensionProperty const CMIOExtensionPropertyDeviceModel;
FOUNDATION_EXTERN CMIOExtensionProperty const CMIOExtensionPropertyDeviceIsSuspended;
FOUNDATION_EXTERN CMIOExtensionProperty const CMIOExtensionPropertyDeviceTransportType;
FOUNDATION_EXTERN CMIOExtensionProperty const CMIOExtensionPropertyDeviceLinkedCoreAudioDeviceUID;
FOUNDATION_EXTERN CMIOExtensionProperty const CMIOExtensionPropertyDeviceCanBeDefaultInputDevice;
FOUNDATION_EXTERN CMIOExtensionProperty const CMIOExtensionPropertyDeviceLatency;
FOUNDATION_EXTERN CMIOExtensionProperty const CMIOExtensionPropertyStreamActiveFormatIndex;
FOUNDATION_EXTERN CMIOExtensionProperty const CMIOExtensionPropertyStreamFrameDuration;
FOUNDATION_EXTERN CMIOExtensionProperty const CMIOExtensionPropertyStreamMaxFrameDuration;
FOUNDATION_EXTERN CMIOExtensionProperty const CMIOExtensionPropertyStreamLatency;

typedef NS_ENUM(NSInteger, CMIOExtensionStreamDirection) {
    CMIOExtensionStreamDirectionSource = 0,
    CMIOExtensionStreamDirectionSink   = 1,
};

typedef NS_ENUM(NSInteger, CMIOExtensionStreamClockType) {
    CMIOExtensionStreamClockTypeHostTime                 = 0,
    CMIOExtensionStreamClockTypeLinkedCoreAudioDeviceUID = 1,
    CMIOExtensionStreamClockTypeCustom                   = 2,
};

typedef NS_OPTIONS(uint32_t, CMIOExtensionStreamDiscontinuityFlags) {
    CMIOExtensionStreamDiscontinuityFlagNone          = 0,
    CMIOExtensionStreamDiscontinuityFlagUnknown       = (1u << 0),
    CMIOExtensionStreamDiscontinuityFlagTime          = (1u << 1),
    CMIOExtensionStreamDiscontinuityFlagSampleDropped = (1u << 6),
};

@class CMIOExtensionClient;
@class CMIOExtensionDevice;
@class CMIOExtensionStream;

@interface CMIOExtensionPropertyAttributes<ObjectType> : NSObject<NSCopying, NSSecureCoding>
+ (instancetype)propertyAttributesWithMinValue:(nullable ObjectType)minValue
                                      maxValue:(nullable ObjectType)maxValue
                                   validValues:(nullable NSArray<ObjectType> *)validValues
                                      readOnly:(BOOL)readOnly;
@property(class, readonly) CMIOExtensionPropertyAttributes *readOnlyPropertyAttribute;
@end

@interface CMIOExtensionPropertyState<ObjectType> : NSObject<NSCopying, NSSecureCoding>
+ (instancetype)propertyStateWithValue:(nullable ObjectType)value;
+ (instancetype)propertyStateWithValue:(nullable ObjectType)value
                            attributes:(nullable CMIOExtensionPropertyAttributes<ObjectType> *)attributes;
@property(atomic, readonly, copy, nullable) ObjectType value;
@end

@interface CMIOExtensionStreamFormat : NSObject<NSCopying, NSSecureCoding>
+ (instancetype)streamFormatWithFormatDescription:(CMFormatDescriptionRef)formatDescription
                                 maxFrameDuration:(CMTime)maxFrameDuration
                                 minFrameDuration:(CMTime)minFrameDuration
                              validFrameDurations:(nullable NSArray<NSDictionary *> *)validFrameDurations;
@property(atomic, readonly, strong) __attribute__((NSObject)) CMFormatDescriptionRef formatDescription;
@property(atomic, readonly) CMTime minFrameDuration;
@property(atomic, readonly) CMTime maxFrameDuration;
@end

@interface CMIOExtensionClient : NSObject<NSCopying>
@property(atomic, readonly, copy) NSUUID *clientID;
@property(atomic, readonly) pid_t pid;
@end

@interface CMIOExtensionProviderProperties : NSObject
+ (instancetype)providerPropertiesWithDictionary:(NSDictionary<CMIOExtensionProperty, CMIOExtensionPropertyState *> *)propertiesDictionary;
@property(atomic, strong, nullable) NSString *name;
@property(atomic, strong, nullable) NSString *manufacturer;
- (void)setPropertyState:(nullable CMIOExtensionPropertyState *)propertyState forProperty:(CMIOExtensionProperty)property;
@end

@protocol CMIOExtensionProviderSource <NSObject>
@required
- (BOOL)connectClient:(CMIOExtensionClient *)client error:(NSError * _Nullable *)outError;
- (void)disconnectClient:(CMIOExtensionClient *)client;
@property(atomic, readonly, copy) NSSet<CMIOExtensionProperty> *availableProperties;
- (nullable CMIOExtensionProviderProperties *)providerPropertiesForProperties:(NSSet<CMIOExtensionProperty> *)properties error:(NSError * _Nullable *)outError;
- (BOOL)setProviderProperties:(CMIOExtensionProviderProperties *)providerProperties error:(NSError * _Nullable *)outError;
@end

@interface CMIOExtensionProvider : NSObject
+ (void)startServiceWithProvider:(CMIOExtensionProvider *)provider;
+ (void)stopServiceWithProvider:(CMIOExtensionProvider *)provider;
+ (void)ignoreSIGTERM;
+ (instancetype)providerWithSource:(id<CMIOExtensionProviderSource>)source clientQueue:(nullable dispatch_queue_t)clientQueue;
- (BOOL)addDevice:(CMIOExtensionDevice *)device error:(NSError * _Nullable *)outError;
- (BOOL)removeDevice:(CMIOExtensionDevice *)device error:(NSError * _Nullable *)outError;
- (void)notifyPropertiesChanged:(NSDictionary<CMIOExtensionProperty, CMIOExtensionPropertyState *> *)propertyStates;
@end

@interface CMIOExtensionDeviceProperties : NSObject
+ (instancetype)devicePropertiesWithDictionary:(NSDictionary<CMIOExtensionProperty, CMIOExtensionPropertyState *> *)propertiesDictionary;
@property(atomic, strong, nullable) NSString *model;
@property(atomic, strong, nullable) NSNumber *suspended;
@property(atomic, strong, nullable) NSNumber *transportType;
- (void)setPropertyState:(nullable CMIOExtensionPropertyState *)propertyState forProperty:(CMIOExtensionProperty)property;
@end

@protocol CMIOExtensionDeviceSource <NSObject>
@required
@property(atomic, readonly, copy) NSSet<CMIOExtensionProperty> *availableProperties;
- (nullable CMIOExtensionDeviceProperties *)devicePropertiesForProperties:(NSSet<CMIOExtensionProperty> *)properties error:(NSError * _Nullable *)outError;
- (BOOL)setDeviceProperties:(CMIOExtensionDeviceProperties *)deviceProperties error:(NSError * _Nullable *)outError;
@end

@interface CMIOExtensionDevice : NSObject
+ (instancetype)deviceWithLocalizedName:(NSString *)localizedName
                               deviceID:(NSUUID *)deviceID
                         legacyDeviceID:(nullable NSString *)legacyDeviceID
                                 source:(id<CMIOExtensionDeviceSource>)source;
- (BOOL)addStream:(CMIOExtensionStream *)stream error:(NSError * _Nullable *)outError;
- (BOOL)removeStream:(CMIOExtensionStream *)stream error:(NSError * _Nullable *)outError;
- (void)notifyPropertiesChanged:(NSDictionary<CMIOExtensionProperty, CMIOExtensionPropertyState *> *)propertyStates;
@end

@interface CMIOExtensionStreamProperties : NSObject
+ (instancetype)streamPropertiesWithDictionary:(NSDictionary<CMIOExtensionProperty, CMIOExtensionPropertyState *> *)propertiesDictionary;
@property(atomic, strong, nullable) NSNumber *activeFormatIndex;
@property(atomic, strong, nullable) NSDictionary *frameDuration;
@property(atomic, strong, nullable) NSDictionary *maxFrameDuration;
- (void)setPropertyState:(nullable CMIOExtensionPropertyState *)propertyState forProperty:(CMIOExtensionProperty)property;
@end

@protocol CMIOExtensionStreamSource <NSObject>
@required
@property(atomic, readonly) NSArray<CMIOExtensionStreamFormat *> *formats;
@property(atomic, readonly, copy) NSSet<CMIOExtensionProperty> *availableProperties;
- (nullable CMIOExtensionStreamProperties *)streamPropertiesForProperties:(NSSet<CMIOExtensionProperty> *)properties error:(NSError * _Nullable *)outError;
- (BOOL)setStreamProperties:(CMIOExtensionStreamProperties *)streamProperties error:(NSError * _Nullable *)outError;
- (BOOL)authorizedToStartStreamForClient:(CMIOExtensionClient *)client;
- (BOOL)startStreamAndReturnError:(NSError * _Nullable *)outError;
- (BOOL)stopStreamAndReturnError:(NSError * _Nullable *)outError;
@end

@interface CMIOExtensionStream : NSObject
+ (instancetype)streamWithLocalizedName:(NSString *)localizedName
                               streamID:(NSUUID *)streamID
                              direction:(CMIOExtensionStreamDirection)direction
                              clockType:(CMIOExtensionStreamClockType)clockType
                                 source:(id<CMIOExtensionStreamSource>)source;
- (void)notifyPropertiesChanged:(NSDictionary<CMIOExtensionProperty, CMIOExtensionPropertyState *> *)propertyStates;
- (void)sendSampleBuffer:(CMSampleBufferRef)sampleBuffer
           discontinuity:(CMIOExtensionStreamDiscontinuityFlags)discontinuity
   hostTimeInNanoseconds:(uint64_t)hostTimeInNanoseconds;
@end

NS_ASSUME_NONNULL_END

#endif /* TARGET_OS_IPHONE */
