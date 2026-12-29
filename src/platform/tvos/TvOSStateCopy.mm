#include "cache/StateCopy.h"

#import <Foundation/Foundation.h>

namespace Spool {
namespace {
    struct Defaults final : StateCopyStore {
        NSString *key;

        QByteArray read() override
        {
            @autoreleasepool {
                id value = CFBridgingRelease(
                    CFPreferencesCopyAppValue((__bridge CFStringRef)key, kCFPreferencesCurrentApplication));
                if (![value isKindOfClass:NSData.class])
                    return {};
                NSData *data = value;
                return QByteArray(static_cast<const char *>(data.bytes), qsizetype(data.length));
            }
        }

        bool write(const QByteArray& bytes) override
        {
            @autoreleasepool {
                NSData *data = nil;
                if (!bytes.isEmpty()) {
                    data = [NSData dataWithBytes:bytes.constData() length:bytes.size()];
                    // tvOS warns at 512 KiB and terminates the app at 1 MiB, for
                    // the entire defaults domain including other preferences.
                    NSMutableDictionary *domain =
                        [CFBridgingRelease(CFPreferencesCopyMultiple(nullptr, kCFPreferencesCurrentApplication,
                            kCFPreferencesCurrentUser, kCFPreferencesAnyHost)) mutableCopy];
                    if (!domain)
                        domain = [NSMutableDictionary dictionary];
                    domain[key] = data;
                    NSData *plist = [NSPropertyListSerialization dataWithPropertyList:domain
                                                                               format:NSPropertyListBinaryFormat_v1_0
                                                                              options:0
                                                                                error:nil];
                    if (!plist || plist.length > 480 * 1024)
                        return false;
                }
                CFPreferencesSetAppValue(
                    (__bridge CFStringRef)key, (__bridge CFDataRef)data, kCFPreferencesCurrentApplication);
                return CFPreferencesAppSynchronize(kCFPreferencesCurrentApplication);
            }
        }
    };
}

std::shared_ptr<StateCopyStore> tvStateCopy(const QString& key)
{
    auto store = std::make_shared<Defaults>();
    store->key = key.toNSString();
    return store;
}
} // namespace Spool
