// Shared model: aspect ratios, resolution lists, persisted settings, single-instance lock.
// Foundation-only on purpose: the CLI side (--set, --quit) must not touch
// AppKit, or LaunchServices would register it as a second copy of the app.
#import <Foundation/Foundation.h>

NS_ASSUME_NONNULL_BEGIN

extern NSString *const VDBundleID;  // dev.lizardbyte.app.Sunshine.vdisplay (prefs domain)
extern NSString *const VDApplyNotification;  // distributed: "settings changed, apply them"

void VDLog(NSString *fmt, ...) NS_FORMAT_FUNCTION(1, 2);

@interface VDRatio: NSObject
@property (readonly) NSString *key;  // "8:9"
@property (readonly) NSString *label;  // "8:9 · half of 16:9"
@property (readonly) int num;
@property (readonly) int den;
+ (NSArray<VDRatio *> *)all;
+ (nullable VDRatio *)withKey:(NSString *)key;
// Resolutions for this ratio: fixed set of heights, width rounded to an even number.
- (NSArray<NSValue *> *)resolutions;  // NSValue(size:)
@end

NSArray<NSNumber *> *VDRefreshRates(void);
NSString *VDSizeLabel(int w, int h);  // "1280 × 1440"

@interface VDConfig: NSObject
@property (copy) NSString *ratioKey;
@property int width;
@property int height;
@property int hz;
@property BOOL hidpi;  // Retina: render 2x the pixels (supersampling for the stream)
+ (VDConfig *)load;
- (void)save;  // writes + synchronizes, so other processes see it immediately
@end

// Single-instance lock. The running app holds an exclusive flock and its pid is in the file.
BOOL VDAcquireInstanceLock(void);  // app side; NO if another instance holds it
void VDReleaseInstanceLock(void);  // app side, on quit
pid_t VDRunningInstancePID(void);  // CLI side; 0 when the app isn't running

NS_ASSUME_NONNULL_END
