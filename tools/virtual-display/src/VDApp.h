#import <AppKit/AppKit.h>

NS_ASSUME_NONNULL_BEGIN

extern NSString *const VDShowNotification;  // distributed: "bring up the settings window"

@interface VDAppDelegate: NSObject <NSApplicationDelegate>
@property BOOL background;  // started at login or by --start: no window on launch
@end

NS_ASSUME_NONNULL_END
