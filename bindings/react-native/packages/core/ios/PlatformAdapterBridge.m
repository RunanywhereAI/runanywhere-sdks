/**
 * PlatformAdapterBridge.m
 *
 * C bridge to call Swift PlatformAdapter/KeychainManager from C++.
 * This bridge is necessary because C++ cannot directly call Swift code.
 */

#import <Foundation/Foundation.h>
#import <Security/Security.h>
#import <UIKit/UIKit.h>
#include <errno.h>
#include <sys/stat.h>
#import "PlatformDownloadBridge.h"
#import "PlatformAdapterBridge.h"  // own header: PlatformDirectoryEntry + PlatformAdapter_listDirectory decls

// Import the generated Swift header from the pod
#if __has_include(<RunAnywhereCore/RunAnywhereCore-Swift.h>)
#import <RunAnywhereCore/RunAnywhereCore-Swift.h>
#elif __has_include("RunAnywhereCore-Swift.h")
#import "RunAnywhereCore-Swift.h"
#else
// Forward declare the Swift classes if header not found
@interface KeychainManager : NSObject
+ (KeychainManager * _Nonnull)shared;
- (BOOL)set:(NSString * _Nonnull)value forKey:(NSString * _Nonnull)key;
- (NSString * _Nullable)getRequiredValueForKey:(NSString * _Nonnull)key
                                         error:(NSError * _Nullable * _Nullable)error;
- (BOOL)deleteForKey:(NSString * _Nonnull)key;
@end

@interface PlatformAdapter : NSObject
+ (PlatformAdapter * _Nonnull)shared;
- (NSString * _Nullable)getModelBaseDirectory;
@end
#endif

// =============================================================================
// HTTP Download (Platform Adapter Fallback)
//
// Public RN model downloads bypass this Objective-C path and call
// HybridRunAnywhereCore::downloadModel -> rac_http_download_execute. This
// fallback remains registered on the RACommons platform adapter for
// platform-adapter-only consumers that request an async download before going
// through the Nitro public API.
// =============================================================================

static const int RAC_SUCCESS = 0;
static const int RAC_ERROR_NULL_POINTER = -260;
static const int RAC_ERROR_INVALID_PARAMETER = -106;
static const int RAC_ERROR_DOWNLOAD_FAILED = -153;
static const int RAC_ERROR_FILE_NOT_FOUND = -183;
static const int RAC_ERROR_OUT_OF_MEMORY = -221;
static const int RAC_ERROR_SECURE_STORAGE_FAILED = -333;
static const int RAC_ERROR_CANCELLED = -380;

@interface RunAnywhereHttpDownloadTaskInfo : NSObject
@property(nonatomic, copy) NSString* taskId;
@property(nonatomic, copy) NSString* destinationPath;
@property(nonatomic, assign) BOOL cancelled;
@end

@implementation RunAnywhereHttpDownloadTaskInfo
@end

@interface RunAnywhereHttpDownloadManager : NSObject <NSURLSessionDownloadDelegate>
@property(nonatomic, strong) NSURLSession* session;
@property(nonatomic, strong) NSMutableDictionary<NSNumber*, RunAnywhereHttpDownloadTaskInfo*>* taskInfoByIdentifier;
@property(nonatomic, strong) NSMutableDictionary<NSString*, NSURLSessionDownloadTask*>* taskById;
@property(nonatomic, strong) NSMutableDictionary<NSString*, NSString*>* completedPathById;
+ (instancetype)shared;
- (int)startDownload:(NSString*)url destination:(NSString*)destination taskId:(NSString*)taskId;
- (BOOL)cancelDownload:(NSString*)taskId;
@end

@implementation RunAnywhereHttpDownloadManager

+ (instancetype)shared {
    static RunAnywhereHttpDownloadManager* instance = nil;
    static dispatch_once_t onceToken;
    dispatch_once(&onceToken, ^{
        instance = [[RunAnywhereHttpDownloadManager alloc] init];
    });
    return instance;
}

- (instancetype)init {
    self = [super init];
    if (self) {
        NSURLSessionConfiguration* config = [NSURLSessionConfiguration defaultSessionConfiguration];
        NSOperationQueue* queue = [[NSOperationQueue alloc] init];
        queue.maxConcurrentOperationCount = 4;
        _session = [NSURLSession sessionWithConfiguration:config delegate:self delegateQueue:queue];
        _taskInfoByIdentifier = [NSMutableDictionary dictionary];
        _taskById = [NSMutableDictionary dictionary];
        _completedPathById = [NSMutableDictionary dictionary];
    }
    return self;
}

- (int)startDownload:(NSString*)url destination:(NSString*)destination taskId:(NSString*)taskId {
    if (url.length == 0 || destination.length == 0 || taskId.length == 0) {
        return RAC_ERROR_INVALID_PARAMETER;
    }

    NSURL* downloadURL = [NSURL URLWithString:url];
    if (!downloadURL) {
        return RAC_ERROR_INVALID_PARAMETER;
    }

    NSURLSessionDownloadTask* task = [self.session downloadTaskWithURL:downloadURL];
    RunAnywhereHttpDownloadTaskInfo* info = [[RunAnywhereHttpDownloadTaskInfo alloc] init];
    info.taskId = taskId;
    info.destinationPath = destination;
    info.cancelled = NO;

    @synchronized (self) {
        self.taskInfoByIdentifier[@(task.taskIdentifier)] = info;
        self.taskById[taskId] = task;
    }

    [task resume];
    return RAC_SUCCESS;
}

- (BOOL)cancelDownload:(NSString*)taskId {
    if (taskId.length == 0) {
        return NO;
    }

    NSURLSessionDownloadTask* task = nil;
    @synchronized (self) {
        task = self.taskById[taskId];
        if (task) {
            RunAnywhereHttpDownloadTaskInfo* info = self.taskInfoByIdentifier[@(task.taskIdentifier)];
            if (info) {
                info.cancelled = YES;
            }
        }
    }

    if (!task) {
        return NO;
    }

    [task cancel];
    return YES;
}

#pragma mark - NSURLSessionDownloadDelegate

- (void)URLSession:(NSURLSession*)session
      downloadTask:(NSURLSessionDownloadTask*)downloadTask
 didWriteData:(int64_t)bytesWritten
 totalBytesWritten:(int64_t)totalBytesWritten
totalBytesExpectedToWrite:(int64_t)totalBytesExpectedToWrite {
    (void)session;
    RunAnywhereHttpDownloadTaskInfo* info = nil;
    @synchronized (self) {
        info = self.taskInfoByIdentifier[@(downloadTask.taskIdentifier)];
    }
    if (!info) {
        return;
    }
    RunAnywhereHttpDownloadReportProgress(
        info.taskId.UTF8String,
        totalBytesWritten,
        totalBytesExpectedToWrite > 0 ? totalBytesExpectedToWrite : 0
    );
}

- (void)URLSession:(NSURLSession*)session
      downloadTask:(NSURLSessionDownloadTask*)downloadTask
didFinishDownloadingToURL:(NSURL*)location {
    (void)session;
    RunAnywhereHttpDownloadTaskInfo* info = nil;
    @synchronized (self) {
        info = self.taskInfoByIdentifier[@(downloadTask.taskIdentifier)];
    }
    if (!info) {
        return;
    }

    NSString* destination = info.destinationPath;
    NSString* destinationDir = [destination stringByDeletingLastPathComponent];
    NSError* error = nil;
    [[NSFileManager defaultManager] createDirectoryAtPath:destinationDir
                              withIntermediateDirectories:YES
                                               attributes:nil
                                                    error:&error];
    if (error) {
        return;
    }

    if ([[NSFileManager defaultManager] fileExistsAtPath:destination]) {
        [[NSFileManager defaultManager] removeItemAtPath:destination error:nil];
    }

    if ([[NSFileManager defaultManager] moveItemAtURL:location
                                                toURL:[NSURL fileURLWithPath:destination]
                                                error:&error]) {
        @synchronized (self) {
            self.completedPathById[info.taskId] = destination;
        }
    }
}

- (void)URLSession:(NSURLSession*)session
              task:(NSURLSessionTask*)task
didCompleteWithError:(NSError*)error {
    (void)session;
    RunAnywhereHttpDownloadTaskInfo* info = nil;
    NSString* completedPath = nil;

    @synchronized (self) {
        info = self.taskInfoByIdentifier[@(task.taskIdentifier)];
        if (info) {
            [self.taskInfoByIdentifier removeObjectForKey:@(task.taskIdentifier)];
            [self.taskById removeObjectForKey:info.taskId];
            completedPath = self.completedPathById[info.taskId];
            if (completedPath) {
                [self.completedPathById removeObjectForKey:info.taskId];
            }
        }
    }

    if (!info) {
        return;
    }

    int result = RAC_SUCCESS;
    if (error) {
        if (info.cancelled || error.code == NSURLErrorCancelled) {
            result = RAC_ERROR_CANCELLED;
        } else {
            result = RAC_ERROR_DOWNLOAD_FAILED;
        }
    } else if (!completedPath) {
        result = RAC_ERROR_DOWNLOAD_FAILED;
    }

    const char* pathCString = completedPath ? completedPath.UTF8String : NULL;
    RunAnywhereHttpDownloadReportComplete(info.taskId.UTF8String, result, pathCString);
}

@end

// ============================================================================
// Secure Storage (Keychain)
// ============================================================================

/**
 * Set a value in the Keychain
 * @param key The key to store under
 * @param value The value to store
 * @return true if successful
 */
bool PlatformAdapter_secureSet(const char* key, const char* value) {
    @autoreleasepool {
        if (key == NULL || value == NULL) {
            NSLog(@"[PlatformAdapterBridge] secureSet: Invalid null key or value");
            return false;
        }

        NSString* keyStr = [NSString stringWithUTF8String:key];
        NSString* valueStr = [NSString stringWithUTF8String:value];

        if (keyStr == nil || valueStr == nil) {
            NSLog(@"[PlatformAdapterBridge] secureSet: Failed to create NSString");
            return false;
        }

        @try {
            BOOL result = [[KeychainManager shared] set:valueStr forKey:keyStr];
            return result;
        } @catch (NSException *exception) {
            NSLog(@"[PlatformAdapterBridge] secureSet exception: %@", exception);
            return false;
        }
    }
}

/**
 * Get a value from the Keychain
 * @param key The key to retrieve
 * @param outValue Pointer to store the result (must be freed by caller)
 * @return RAC_SUCCESS if found, RAC_ERROR_FILE_NOT_FOUND for a clean miss,
 *         or RAC_ERROR_SECURE_STORAGE_FAILED on Keychain/authentication errors
 */
int PlatformAdapter_secureGet(const char* key, char** outValue) {
    @autoreleasepool {
        if (key == NULL || outValue == NULL) {
            NSLog(@"[PlatformAdapterBridge] secureGet: Invalid null key or outValue");
            return RAC_ERROR_NULL_POINTER;
        }

        *outValue = NULL;

        NSString* keyStr = [NSString stringWithUTF8String:key];
        if (keyStr == nil) {
            NSLog(@"[PlatformAdapterBridge] secureGet: Failed to create NSString for key");
            return RAC_ERROR_SECURE_STORAGE_FAILED;
        }

        @try {
            NSError* error = nil;
            NSString* value = [[KeychainManager shared] getRequiredValueForKey:keyStr
                                                                          error:&error];
            if (value == nil) {
                if (error != nil && error.code == errSecItemNotFound) {
                    return RAC_ERROR_FILE_NOT_FOUND;
                }
                NSLog(@"[PlatformAdapterBridge] secureGet failed with status=%ld",
                      (long)error.code);
                return RAC_ERROR_SECURE_STORAGE_FAILED;
            }

            const char* utf8Value = [value UTF8String];
            if (utf8Value == NULL) {
                return RAC_ERROR_SECURE_STORAGE_FAILED;
            }

            *outValue = strdup(utf8Value);
            return *outValue != NULL ? RAC_SUCCESS : RAC_ERROR_OUT_OF_MEMORY;
        } @catch (NSException *exception) {
            NSLog(@"[PlatformAdapterBridge] secureGet exception: %@", exception);
            return RAC_ERROR_SECURE_STORAGE_FAILED;
        }
    }
}

/**
 * Delete a value from the Keychain
 * @param key The key to delete
 * @return true if successful
 */
bool PlatformAdapter_secureDelete(const char* key) {
    @autoreleasepool {
        if (key == NULL) {
            NSLog(@"[PlatformAdapterBridge] secureDelete: Invalid null key");
            return false;
        }

        NSString* keyStr = [NSString stringWithUTF8String:key];
        if (keyStr == nil) {
            return false;
        }

        @try {
            BOOL result = [[KeychainManager shared] deleteForKey:keyStr];
            return result;
        } @catch (NSException *exception) {
            NSLog(@"[PlatformAdapterBridge] secureDelete exception: %@", exception);
            return false;
        }
    }
}

// ============================================================================
// Native Directories
// ============================================================================

bool PlatformAdapter_getModelBaseDirectory(char** outValue) {
    @autoreleasepool {
        if (outValue == NULL) {
            return false;
        }

        *outValue = NULL;

        @try {
            NSString* path = [[PlatformAdapter shared] getModelBaseDirectory];
            if (path == nil || path.length == 0) {
                NSLog(@"[PlatformAdapterBridge] getModelBaseDirectory: Documents directory unavailable");
                return false;
            }

            const char* utf8Value = [path UTF8String];
            if (utf8Value == NULL) {
                return false;
            }

            *outValue = strdup(utf8Value);
            NSLog(@"[PlatformAdapterBridge] getModelBaseDirectory: %@", path);
            return *outValue != NULL;
        } @catch (NSException* exception) {
            NSLog(@"[PlatformAdapterBridge] getModelBaseDirectory exception: %@", exception);
            return false;
        }
    }
}

// ============================================================================
// Device Info (Synchronous)
// ============================================================================

#import <sys/utsname.h>
#import <sys/sysctl.h>
#import <mach/mach.h>

/**
 * Get the raw machine identifier (e.g., "iPhone17,1")
 */
static NSString* getMachineIdentifier(void) {
    struct utsname systemInfo;
    uname(&systemInfo);
    return [NSString stringWithCString:systemInfo.machine encoding:NSUTF8StringEncoding];
}

/**
 * Get human-readable device model name.
 * Mirrors HybridRunAnywhereDeviceInfo.swift deviceModels.
 */
static NSString* getDeviceModelName(NSString* identifier) {
    NSDictionary* models = @{
        // iPhone 17 (2025)
        @"iPhone18,1": @"iPhone 17 Pro",
        @"iPhone18,2": @"iPhone 17 Pro Max",
        @"iPhone18,3": @"iPhone 17",
        @"iPhone18,4": @"iPhone 17 Plus",
        // iPhone 16 (2024)
        @"iPhone17,1": @"iPhone 16 Pro",
        @"iPhone17,2": @"iPhone 16 Pro Max",
        @"iPhone17,3": @"iPhone 16",
        @"iPhone17,4": @"iPhone 16 Plus",
        // iPhone 15 (2023)
        @"iPhone16,1": @"iPhone 15 Pro",
        @"iPhone16,2": @"iPhone 15 Pro Max",
        @"iPhone15,4": @"iPhone 15",
        @"iPhone15,5": @"iPhone 15 Plus",
        // iPhone 14 (2022)
        @"iPhone15,2": @"iPhone 14 Pro",
        @"iPhone15,3": @"iPhone 14 Pro Max",
        @"iPhone14,7": @"iPhone 14",
        @"iPhone14,8": @"iPhone 14 Plus",
        // iPhone 13 (2021)
        @"iPhone14,2": @"iPhone 13 Pro",
        @"iPhone14,3": @"iPhone 13 Pro Max",
        @"iPhone14,4": @"iPhone 13 mini",
        @"iPhone14,5": @"iPhone 13",
        // iPhone 12 (2020)
        @"iPhone13,1": @"iPhone 12 mini",
        @"iPhone13,2": @"iPhone 12",
        @"iPhone13,3": @"iPhone 12 Pro",
        @"iPhone13,4": @"iPhone 12 Pro Max",
        // iPhone SE
        @"iPhone14,6": @"iPhone SE (3rd gen)",
        @"iPhone12,8": @"iPhone SE (2nd gen)",
        // iPad Pro M4 (2024)
        @"iPad16,3": @"iPad Pro 11-inch (M4)",
        @"iPad16,4": @"iPad Pro 11-inch (M4)",
        @"iPad16,5": @"iPad Pro 13-inch (M4)",
        @"iPad16,6": @"iPad Pro 13-inch (M4)",
        // iPad Pro M2 (2022)
        @"iPad14,3": @"iPad Pro 11-inch (M2)",
        @"iPad14,4": @"iPad Pro 11-inch (M2)",
        @"iPad14,5": @"iPad Pro 12.9-inch (M2)",
        @"iPad14,6": @"iPad Pro 12.9-inch (M2)",
        // iPad Air
        @"iPad14,8": @"iPad Air (M2)",
        @"iPad14,9": @"iPad Air (M2)",
        @"iPad13,16": @"iPad Air (5th gen)",
        @"iPad13,17": @"iPad Air (5th gen)",
        // Simulator
        @"x86_64": @"Simulator",
        @"arm64": @"Simulator",
    };

    NSString* name = models[identifier];
    return name ?: identifier;
}

/**
 * Get chip name for device model.
 * Mirrors HybridRunAnywhereDeviceInfo.swift getChipNameForModel(_:).
 */
static NSString* getChipNameForModel(NSString* identifier) {
    if ([identifier hasPrefix:@"iPhone18,"]) return @"A19 Pro";
    if ([identifier hasPrefix:@"iPhone17,1"] || [identifier hasPrefix:@"iPhone17,2"]) return @"A18 Pro";
    if ([identifier hasPrefix:@"iPhone17,"]) return @"A18";
    if ([identifier hasPrefix:@"iPhone16,"]) return @"A17 Pro";
    if ([identifier hasPrefix:@"iPhone15,"]) return @"A16 Bionic";
    if ([identifier hasPrefix:@"iPhone14,"]) return @"A15 Bionic";
    if ([identifier hasPrefix:@"iPhone13,"]) return @"A14 Bionic";
    if ([identifier hasPrefix:@"iPhone12,"]) return @"A13 Bionic";
    if ([identifier hasPrefix:@"iPad16,"]) return @"M4";
    if ([identifier hasPrefix:@"iPad14,3"] || [identifier hasPrefix:@"iPad14,4"] ||
        [identifier hasPrefix:@"iPad14,5"] || [identifier hasPrefix:@"iPad14,6"] ||
        [identifier hasPrefix:@"iPad14,8"] || [identifier hasPrefix:@"iPad14,9"]) return @"M2";
    if ([identifier hasPrefix:@"iPad13,"]) return @"M1";

#if __arm64__
    return @"Apple Silicon";
#else
    return @"Intel";
#endif
}

bool PlatformAdapter_getDeviceModel(char** outValue) {
    @autoreleasepool {
        if (!outValue) return false;
        *outValue = NULL;

        @try {
            NSString* identifier = getMachineIdentifier();

            // Check for simulator
            #if TARGET_OS_SIMULATOR
            NSDictionary* env = [[NSProcessInfo processInfo] environment];
            NSString* simModelId = env[@"SIMULATOR_MODEL_IDENTIFIER"];
            if (simModelId) {
                identifier = simModelId;
            }
            #endif

            NSString* modelName = getDeviceModelName(identifier);
            *outValue = strdup([modelName UTF8String]);
            return *outValue != NULL;
        } @catch (NSException* exception) {
            return false;
        }
    }
}

bool PlatformAdapter_getOSVersion(char** outValue) {
    @autoreleasepool {
        if (!outValue) return false;
        *outValue = NULL;

        @try {
            NSString* version = [[UIDevice currentDevice] systemVersion];
            *outValue = strdup([version UTF8String]);
            return *outValue != NULL;
        } @catch (NSException* exception) {
            return false;
        }
    }
}

bool PlatformAdapter_getChipName(char** outValue) {
    @autoreleasepool {
        if (!outValue) return false;
        *outValue = NULL;

        @try {
            NSString* identifier = getMachineIdentifier();

            // Check for simulator
            #if TARGET_OS_SIMULATOR
            NSDictionary* env = [[NSProcessInfo processInfo] environment];
            NSString* simModelId = env[@"SIMULATOR_MODEL_IDENTIFIER"];
            if (simModelId) {
                identifier = simModelId;
            }
            #endif

            NSString* chipName = getChipNameForModel(identifier);
            *outValue = strdup([chipName UTF8String]);
            return *outValue != NULL;
        } @catch (NSException* exception) {
            return false;
        }
    }
}

uint64_t PlatformAdapter_getTotalMemory(void) {
    return [NSProcessInfo processInfo].physicalMemory;
}

uint64_t PlatformAdapter_getAvailableMemory(void) {
    vm_statistics64_data_t vmStats;
    mach_msg_type_number_t infoCount = HOST_VM_INFO64_COUNT;
    kern_return_t result = host_statistics64(mach_host_self(), HOST_VM_INFO64,
                                              (host_info64_t)&vmStats, &infoCount);
    if (result != KERN_SUCCESS) {
        return 0;
    }

    uint64_t pageSize = vm_page_size;
    uint64_t freeMemory = vmStats.free_count * pageSize;
    uint64_t inactiveMemory = vmStats.inactive_count * pageSize;

    return freeMemory + inactiveMemory;
}

int PlatformAdapter_getCoreCount(void) {
    return (int)[[NSProcessInfo processInfo] processorCount];
}

bool PlatformAdapter_getArchitecture(char** outValue) {
    @autoreleasepool {
        if (!outValue) return false;
        *outValue = NULL;

        @try {
            #if __arm64__
            *outValue = strdup("arm64");
            #elif __x86_64__
            *outValue = strdup("x86_64");
            #else
            *outValue = strdup("unknown");
            #endif
            return *outValue != NULL;
        } @catch (NSException* exception) {
            return false;
        }
    }
}

bool PlatformAdapter_getGPUFamily(char** outValue) {
    @autoreleasepool {
        if (!outValue) return false;
        *outValue = NULL;

        @try {
            // All iOS/macOS devices use Apple's custom GPUs
            *outValue = strdup("apple");
            return *outValue != NULL;
        } @catch (NSException* exception) {
            return false;
        }
    }
}

/**
 * Check if device is a tablet
 * Uses UIDevice.userInterfaceIdiom to determine form factor
 * Matches Swift SDK: device.userInterfaceIdiom == .pad
 */
bool PlatformAdapter_isTablet(void) {
    @autoreleasepool {
        @try {
            UIUserInterfaceIdiom idiom = [[UIDevice currentDevice] userInterfaceIdiom];
            return idiom == UIUserInterfaceIdiomPad;
        } @catch (NSException* exception) {
            NSLog(@"[PlatformAdapterBridge] isTablet exception: %@", exception);
            return false;
        }
    }
}

bool PlatformAdapter_getDeviceName(char** outValue) {
    @autoreleasepool {
        if (!outValue) return false;
        *outValue = NULL;

        @try {
            NSString* name = [[UIDevice currentDevice] name];
            if (name == nil || name.length == 0) {
                return false;
            }
            const char* utf8Value = [name UTF8String];
            if (!utf8Value) {
                return false;
            }
            *outValue = strdup(utf8Value);
            return *outValue != NULL;
        } @catch (NSException* exception) {
            return false;
        }
    }
}

/**
 * UIDevice battery monitoring must be toggled on the main thread; battery
 * reads are only meaningful afterwards.
 */
static void ensureBatteryMonitoringEnabled(void) {
    if ([NSThread isMainThread]) {
        [UIDevice currentDevice].batteryMonitoringEnabled = YES;
    } else {
        dispatch_sync(dispatch_get_main_queue(), ^{
            [UIDevice currentDevice].batteryMonitoringEnabled = YES;
        });
    }
}

float PlatformAdapter_getBatteryLevel(void) {
    @autoreleasepool {
        @try {
            ensureBatteryMonitoringEnabled();
            float level = [UIDevice currentDevice].batteryLevel;
            // -1.0 when monitoring unavailable (e.g. simulator)
            return level >= 0.0f ? level : -1.0f;
        } @catch (NSException* exception) {
            NSLog(@"[PlatformAdapterBridge] getBatteryLevel exception: %@", exception);
            return -1.0f;
        }
    }
}

bool PlatformAdapter_getBatteryState(char** outValue) {
    @autoreleasepool {
        if (!outValue) return false;
        *outValue = NULL;

        @try {
            ensureBatteryMonitoringEnabled();
            UIDeviceBatteryState state = [UIDevice currentDevice].batteryState;
            const char* value = NULL;
            switch (state) {
                case UIDeviceBatteryStateCharging: value = "charging"; break;
                case UIDeviceBatteryStateFull: value = "full"; break;
                case UIDeviceBatteryStateUnplugged: value = "unplugged"; break;
                case UIDeviceBatteryStateUnknown:
                default: break;
            }
            if (!value) {
                return false;
            }
            *outValue = strdup(value);
            return *outValue != NULL;
        } @catch (NSException* exception) {
            NSLog(@"[PlatformAdapterBridge] getBatteryState exception: %@", exception);
            return false;
        }
    }
}

bool PlatformAdapter_isLowPowerMode(void) {
    @autoreleasepool {
        @try {
            return [NSProcessInfo processInfo].lowPowerModeEnabled;
        } @catch (NSException* exception) {
            return false;
        }
    }
}

/**
 * Performance (P) core count via sysctl hw.perflevel0.logicalcpu.
 * Returns -1 when the kernel does not expose per-level counts.
 */
int PlatformAdapter_getPerformanceCores(void) {
    uint32_t value = 0;
    size_t size = sizeof(value);
    if (sysctlbyname("hw.perflevel0.logicalcpu", &value, &size, NULL, 0) == 0 && value > 0) {
        return (int)value;
    }
    return -1;
}

/**
 * Efficiency (E) core count via sysctl hw.perflevel1.logicalcpu.
 * Returns -1 when the kernel does not expose per-level counts.
 */
int PlatformAdapter_getEfficiencyCores(void) {
    uint32_t value = 0;
    size_t size = sizeof(value);
    if (sysctlbyname("hw.perflevel1.logicalcpu", &value, &size, NULL, 0) == 0) {
        return (int)value;
    }
    return -1;
}

// ============================================================================
// App / Client Info
// ============================================================================

static bool PlatformAdapter_copyNSString(NSString* value, char** outValue) {
    if (!outValue) {
        return false;
    }
    *outValue = NULL;
    if (value == nil || value.length == 0) {
        return false;
    }
    const char* utf8Value = [value UTF8String];
    if (!utf8Value) {
        return false;
    }
    *outValue = strdup(utf8Value);
    return *outValue != NULL;
}

bool PlatformAdapter_getAppIdentifier(char** outValue) {
    @autoreleasepool {
        return PlatformAdapter_copyNSString([[NSBundle mainBundle] bundleIdentifier], outValue);
    }
}

bool PlatformAdapter_getAppName(char** outValue) {
    @autoreleasepool {
        NSBundle* bundle = [NSBundle mainBundle];
        NSString* displayName = [bundle objectForInfoDictionaryKey:@"CFBundleDisplayName"];
        NSString* bundleName = [bundle objectForInfoDictionaryKey:@"CFBundleName"];
        return PlatformAdapter_copyNSString(displayName ?: bundleName, outValue);
    }
}

bool PlatformAdapter_getAppVersion(char** outValue) {
    @autoreleasepool {
        NSString* version = [[NSBundle mainBundle] objectForInfoDictionaryKey:@"CFBundleShortVersionString"];
        return PlatformAdapter_copyNSString(version, outValue);
    }
}

bool PlatformAdapter_getAppBuild(char** outValue) {
    @autoreleasepool {
        NSString* build = [[NSBundle mainBundle] objectForInfoDictionaryKey:@"CFBundleVersion"];
        return PlatformAdapter_copyNSString(build, outValue);
    }
}

bool PlatformAdapter_getLocaleIdentifier(char** outValue) {
    @autoreleasepool {
        NSString* locale = [[[NSLocale currentLocale] localeIdentifier] stringByReplacingOccurrencesOfString:@"_"
                                                                                                  withString:@"-"];
        return PlatformAdapter_copyNSString(locale, outValue);
    }
}

bool PlatformAdapter_getTimezoneIdentifier(char** outValue) {
    @autoreleasepool {
        return PlatformAdapter_copyNSString([[NSTimeZone localTimeZone] name], outValue);
    }
}

// ============================================================================
// HTTP Download (Async Platform Adapter Fallback)
// ============================================================================

int PlatformAdapter_httpDownload(
    const char* url,
    const char* destinationPath,
    const char* taskId
) {
    @autoreleasepool {
        if (!url || !destinationPath || !taskId) {
            return RAC_ERROR_INVALID_PARAMETER;
        }

        NSString* urlStr = [NSString stringWithUTF8String:url];
        NSString* destStr = [NSString stringWithUTF8String:destinationPath];
        NSString* taskStr = [NSString stringWithUTF8String:taskId];

        if (!urlStr || !destStr || !taskStr) {
            return RAC_ERROR_INVALID_PARAMETER;
        }

        return [[RunAnywhereHttpDownloadManager shared] startDownload:urlStr
                                                          destination:destStr
                                                               taskId:taskStr];
    }
}

bool PlatformAdapter_httpDownloadCancel(const char* taskId) {
    @autoreleasepool {
        if (!taskId) {
            return false;
        }

        NSString* taskStr = [NSString stringWithUTF8String:taskId];
        if (!taskStr) {
            return false;
        }

        return [[RunAnywhereHttpDownloadManager shared] cancelDownload:taskStr];
    }
}

// ============================================================================
// Directory Enumeration (Platform Adapter Slots)
//
// Cross-SDK parity with Swift CppBridge+PlatformAdapter (the source of truth)
// and the Kotlin / Flutter siblings. The same logic
// powers the C++ model-registry refresh path (rescan_local) and the
// rac_model_info_make_proto is_downloaded probe for multi-file artifacts.
// ============================================================================

#define PLATFORM_DIRECTORY_ENTRY_NAME_MAX 512  // RAC_DIRECTORY_ENTRY_NAME_MAX

void PlatformAdapter_listDirectory(const char* dirPath,
                                   PlatformDirectoryEntry* outEntries,
                                   size_t* inOutCount,
                                   int* outResult) {
    @autoreleasepool {
        if (!outResult) {
            return;
        }
        if (!dirPath || !inOutCount) {
            *outResult = -106;  // RAC_ERROR_INVALID_ARGUMENT
            return;
        }

        NSString* pathStr = [NSString stringWithUTF8String:dirPath];
        if (!pathStr) {
            *outResult = -106;
            return;
        }

        // stat follows symlinks so a link to a real directory enumerates.
        // A confirmed missing target maps to FILE_NOT_FOUND; denied/other
        // probes stay inconclusive.
        const char* pathFs = [pathStr fileSystemRepresentation];
        struct stat pathInfo;
        if (!pathFs || stat(pathFs, &pathInfo) != 0) {
            *outResult = (errno == ENOENT || errno == ENOTDIR) ? -183 : -184;
            return;
        }
        if (!S_ISDIR(pathInfo.st_mode)) {
            *outResult = -183;  // RAC_ERROR_FILE_NOT_FOUND
            return;
        }

        NSFileManager* fm = [NSFileManager defaultManager];
        NSError* error = nil;
        NSArray<NSString*>* entries = [fm contentsOfDirectoryAtPath:pathStr error:&error];
        if (!entries) {
            NSLog(@"[PlatformAdapterBridge] listDirectory error: %@", error);
            *outResult = -184;  // RAC_ERROR_FILE_READ_FAILED
            return;
        }

        if (!outEntries) {
            *inOutCount = entries.count;
            *outResult = 0;
            return;
        }

        const size_t capacity = *inOutCount;
        const size_t total = entries.count;
        if (total > capacity) {
            // A partial fill is not a complete listing.
            *outResult = -184;
            return;
        }
        size_t written = 0;

        for (size_t i = 0; i < total; i++) {
            NSString* entryName = entries[i];
            const char* utf8Name = [entryName UTF8String];
            if (!utf8Name) {
                *outResult = -184;
                return;
            }
            size_t nameLen = strlen(utf8Name);
            if (nameLen + 1 > PLATFORM_DIRECTORY_ENTRY_NAME_MAX) {
                // The RN ObjC bridge is below the commons adapter log slot;
                // NSLog is this file's existing channel. The contract-visible
                // result below is what callers rely on.
                NSLog(@"[PlatformAdapterBridge] listDirectory: oversized entry name in %@", pathStr);
                *outResult = -184;
                return;
            }

            NSString* fullPath = [pathStr stringByAppendingPathComponent:entryName];
            const char* fullPathFs = [fullPath fileSystemRepresentation];
            bool isDanglingSymlink = false;
            struct stat childInfo;
            if (!fullPathFs || stat(fullPathFs, &childInfo) != 0) {
                if (fullPathFs && (errno == ENOENT || errno == ENOTDIR) &&
                    lstat(fullPathFs, &childInfo) == 0) {
                    // Dangling symlink: a non-directory entry.
                    isDanglingSymlink = true;
                } else {
                    *outResult = -184;
                    return;
                }
            }
            const BOOL entryIsDir = S_ISDIR(childInfo.st_mode);
            if (!isDanglingSymlink && !entryIsDir && !S_ISREG(childInfo.st_mode)) {
                NSLog(@"[PlatformAdapterBridge] listDirectory: unsupported entry type in %@", pathStr);
                *outResult = -184;
                return;
            }

            memset(outEntries[written].name, 0, PLATFORM_DIRECTORY_ENTRY_NAME_MAX);
            memcpy(outEntries[written].name, utf8Name, nameLen);
            outEntries[written].is_dir = entryIsDir ? true : false;
            outEntries[written].size_bytes = entryIsDir ? 0 : (int64_t)childInfo.st_size;
            written++;
        }

        *inOutCount = written;
        *outResult = 0;
    }
}

bool PlatformAdapter_isNonEmptyDirectory(const char* path) {
    @autoreleasepool {
        if (!path) {
            return false;
        }
        NSString* pathStr = [NSString stringWithUTF8String:path];
        if (!pathStr) {
            return false;
        }

        NSFileManager* fm = [NSFileManager defaultManager];
        BOOL isDirectory = NO;
        if (![fm fileExistsAtPath:pathStr isDirectory:&isDirectory] || !isDirectory) {
            return false;
        }

        NSError* error = nil;
        NSArray<NSString*>* entries = [fm contentsOfDirectoryAtPath:pathStr error:&error];
        if (!entries) {
            return false;
        }
        return entries.count > 0;
    }
}

int PlatformAdapter_getVendorId(char* outBuffer, size_t bufferSize) {
    @autoreleasepool {
        if (!outBuffer) {
            return -101;  // RAC_ERROR_NULL_POINTER
        }
        if (bufferSize < 37) {
            return -261;  // RAC_ERROR_BUFFER_TOO_SMALL
        }

        @try {
            NSUUID* vendorId = [[UIDevice currentDevice] identifierForVendor];
            if (!vendorId) {
                return -423;  // RAC_ERROR_NOT_FOUND
            }
            NSString* uuidString = [vendorId UUIDString];
            const char* utf8 = [uuidString UTF8String];
            if (!utf8) {
                return -805;  // RAC_ERROR_INTERNAL
            }
            size_t len = strlen(utf8);
            if (len + 1 > bufferSize) {
                return -261;
            }
            memcpy(outBuffer, utf8, len + 1);
            return 0;  // RAC_SUCCESS
        } @catch (NSException* exception) {
            NSLog(@"[PlatformAdapterBridge] getVendorId exception: %@", exception);
            return -805;
        }
    }
}
