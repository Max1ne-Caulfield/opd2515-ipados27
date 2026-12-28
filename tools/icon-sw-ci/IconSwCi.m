// SPDX-License-Identifier: BSD-2-Clause-Patent
// Force Core Image software rendering for iconservicesagent on boards without a usable Metal path.
#import <Foundation/Foundation.h>
#import <CoreImage/CoreImage.h>
#import <objc/runtime.h>

static IMP gOriginalInitWithOptions;

static id IconSwCiInitWithOptions(id self, SEL _cmd, NSDictionary *options)
{
    NSMutableDictionary *merged = options ? [options mutableCopy] : [NSMutableDictionary dictionary];
    if (merged[@"software_renderer"] == nil) {
        merged[@"software_renderer"] = @2;
    }
    id (*original)(id, SEL, NSDictionary *) = (id (*)(id, SEL, NSDictionary *))gOriginalInitWithOptions;
    return original(self, _cmd, merged);
}

__attribute__((constructor))
static void IconSwCiInstall(void)
{
    Class cls = NSClassFromString(@"CIContext");
    if (!cls) return;
    Method method = class_getInstanceMethod(cls, @selector(initWithOptions:));
    if (!method) return;
    gOriginalInitWithOptions = method_getImplementation(method);
    method_setImplementation(method, (IMP)IconSwCiInitWithOptions);
}
