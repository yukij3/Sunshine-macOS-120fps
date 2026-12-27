#import "VDConfig.h"

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

NSString *const VDBundleID = @"dev.lizardbyte.app.Sunshine.vdisplay";
NSString *const VDApplyNotification = @"dev.lizardbyte.app.Sunshine.vdisplay.apply";

void VDLog(NSString *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  NSString *s = [[NSString alloc] initWithFormat:fmt arguments:ap];
  va_end(ap);
  NSDateFormatter *f = [NSDateFormatter new];
  f.dateFormat = @"yyyy-MM-dd HH:mm:ss";
  fprintf(stderr, "[%s] %s\n", [f stringFromDate:NSDate.date].UTF8String, s.UTF8String);
}

#pragma mark - Ratios

@implementation VDRatio

- (instancetype)initWithKey:(NSString *)key label:(NSString *)label num:(int)n den:(int)d {
  if ((self = [super init])) {
    _key = key;
    _label = label;
    _num = n;
    _den = d;
  }
  return self;
}

+ (NSArray<VDRatio *> *)all {
  static NSArray *all;
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    all = @[
      [[VDRatio alloc] initWithKey:@"16:9"
                             label:@"16:9"
                               num:16
                               den:9],
      [[VDRatio alloc] initWithKey:@"16:10"
                             label:@"16:10"
                               num:16
                               den:10],
      [[VDRatio alloc] initWithKey:@"21:9"
                             label:@"21:9"
                               num:64
                               den:27],
      [[VDRatio alloc] initWithKey:@"3:2"
                             label:@"3:2"
                               num:3
                               den:2],
      [[VDRatio alloc] initWithKey:@"4:3"
                             label:@"4:3"
                               num:4
                               den:3],
      [[VDRatio alloc] initWithKey:@"5:4"
                             label:@"5:4"
                               num:5
                               den:4],
      [[VDRatio alloc] initWithKey:@"1:1"
                             label:@"1:1"
                               num:1
                               den:1],
      [[VDRatio alloc] initWithKey:@"32:27"
                             label:@"32:27 · ⅔ of 16:9"
                               num:32
                               den:27],
      [[VDRatio alloc] initWithKey:@"8:9"
                             label:@"8:9 · ½ of 16:9"
                               num:8
                               den:9],
      [[VDRatio alloc] initWithKey:@"16:27"
                             label:@"16:27 · ⅓ of 16:9"
                               num:16
                               den:27],
      [[VDRatio alloc] initWithKey:@"9:16"
                             label:@"9:16 · portrait"
                               num:9
                               den:16],
    ];
  });
  return all;
}

+ (VDRatio *)withKey:(NSString *)key {
  for (VDRatio *r in self.all) {
    if ([r.key isEqualToString:key]) {
      return r;
    }
  }
  return nil;
}

- (NSArray<NSValue *> *)resolutions {
  static const int heights[] = {720, 900, 1080, 1200, 1440, 1600, 2160};
  NSMutableArray *out = [NSMutableArray array];
  for (size_t i = 0; i < sizeof heights / sizeof heights[0]; i++) {
    int h = heights[i];
    int w = 2 * (int) lround((double) h * self.num / self.den / 2.0);  // even width
    if (w < 400 || w > 3840) {
      continue;
    }
    [out addObject:[NSValue valueWithSize:NSMakeSize(w, h)]];
  }
  return out;
}

@end

// Offered in the settings window; --hz takes any rate from 24 to 500.
NSArray<NSNumber *> *VDRefreshRates(void) {
  return @[@60, @120, @144];
}

NSString *VDSizeLabel(int w, int h) {
  return [NSString stringWithFormat:@"%d × %d", w, h];
}

#pragma mark - Persisted settings

static int prefInt(NSString *key, int fallback) {
  Boolean ok = false;
  CFIndex v = CFPreferencesGetAppIntegerValue((__bridge CFStringRef) key, (__bridge CFStringRef) VDBundleID, &ok);
  return ok && v > 0 ? (int) v : fallback;
}

@implementation VDConfig

+ (VDConfig *)load {
  CFPreferencesAppSynchronize((__bridge CFStringRef) VDBundleID);
  VDConfig *c = [VDConfig new];
  NSString *ratio = CFBridgingRelease(
    CFPreferencesCopyAppValue(CFSTR("ratio"), (__bridge CFStringRef) VDBundleID)
  );
  c.ratioKey = [ratio isKindOfClass:NSString.class] && [VDRatio withKey:ratio] ? ratio : @"16:9";
  c.width = prefInt(@"width", 1920);
  c.height = prefInt(@"height", 1080);
  c.hz = prefInt(@"hz", 60);
  c.hidpi = CFPreferencesGetAppBooleanValue(CFSTR("hidpi"), (__bridge CFStringRef) VDBundleID, NULL);
  return c;
}

- (void)save {
  CFStringRef app = (__bridge CFStringRef) VDBundleID;
  CFPreferencesSetAppValue(CFSTR("ratio"), (__bridge CFStringRef) self.ratioKey, app);
  CFPreferencesSetAppValue(CFSTR("width"), (__bridge CFNumberRef) @(self.width), app);
  CFPreferencesSetAppValue(CFSTR("height"), (__bridge CFNumberRef) @(self.height), app);
  CFPreferencesSetAppValue(CFSTR("hz"), (__bridge CFNumberRef) @(self.hz), app);
  CFPreferencesSetAppValue(CFSTR("hidpi"), self.hidpi ? kCFBooleanTrue : kCFBooleanFalse, app);
  CFPreferencesAppSynchronize(app);
}

@end

#pragma mark - Single instance

static NSString *lockPath(void) {
  return [NSHomeDirectory() stringByAppendingPathComponent:
                              @"Library/Caches/dev.lizardbyte.app.Sunshine.vdisplay.lock"];
}

static int lockFD = -1;  // kept open while running; the kernel also drops the lock on exit

void VDReleaseInstanceLock(void) {
  if (lockFD < 0) {
    return;
  }
  flock(lockFD, LOCK_UN);
  close(lockFD);
  lockFD = -1;
}

BOOL VDAcquireInstanceLock(void) {
  if (lockFD >= 0) {
    return YES;
  }
  int f = open(lockPath().fileSystemRepresentation, O_RDWR | O_CREAT, 0644);
  if (f < 0) {
    return YES;  // can't lock: don't refuse to start over it
  }
  // VDRunningInstancePID holds a shared lock for an instant; retry so it is not taken for an instance.
  for (int i = 0; flock(f, LOCK_EX | LOCK_NB) != 0; i++) {
    if (i == 5) {
      close(f);
      return NO;
    }
    usleep(20 * 1000);
  }
  char buf[32];
  int n = snprintf(buf, sizeof buf, "%d\n", getpid());
  ftruncate(f, 0);
  pwrite(f, buf, n, 0);
  lockFD = f;
  return YES;
}

pid_t VDRunningInstancePID(void) {
  int f = open(lockPath().fileSystemRepresentation, O_RDONLY);
  if (f < 0) {
    return 0;
  }
  pid_t pid = 0;
  if (flock(f, LOCK_SH | LOCK_NB) != 0) {  // someone holds the exclusive lock: app is running
    char buf[32] = {0};
    if (pread(f, buf, sizeof buf - 1, 0) > 0) {
      pid = atoi(buf);
    }
    if (pid <= 0) {
      pid = -1;  // running, pid unknown
    }
  }
  close(f);
  return pid;
}
