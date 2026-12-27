// Command-line side of the same binary: remote control of the running app.
// Foundation only (see VDConfig.h for why).
#import "VDConfig.h"

#include <signal.h>

static NSString *bundlePath(void) {
  return NSBundle.mainBundle.bundlePath;
}

static int run(NSString *tool, NSArray<NSString *> *args) {
  NSTask *t = [NSTask new];
  t.executableURL = [NSURL fileURLWithPath:tool];
  t.arguments = args;
  t.standardOutput = NSFileHandle.fileHandleWithNullDevice;
  t.standardError = NSFileHandle.fileHandleWithNullDevice;
  if (![t launchAndReturnError:nil]) {
    return -1;
  }
  [t waitUntilExit];
  return t.terminationStatus;
}

// Start through launchd when the LaunchAgent is loaded, so a crash gets the display back;
// fall back to LaunchServices otherwise.
static int startApp(BOOL showWindow) {
  if (VDRunningInstancePID() == 0) {
    NSString *job = [NSString stringWithFormat:@"gui/%d/%@", getuid(), VDBundleID];
    if (run(@"/bin/launchctl", @[@"kickstart", job]) != 0) {
      run(@"/usr/bin/open", @[@"-g", @"-a", bundlePath(), @"--args", @"--background"]);
    }
    for (int i = 0; i < 50 && VDRunningInstancePID() == 0; i++) {
      usleep(100 * 1000);
    }
  }
  if (showWindow) {
    return run(@"/usr/bin/open", @[@"-a", bundlePath()]);  // reopen → window
  }
  return VDRunningInstancePID() != 0 ? 0 : 1;
}

static int quitApp(void) {
  pid_t pid = VDRunningInstancePID();
  if (pid > 0) {
    kill(pid, SIGTERM);
  }
  for (int i = 0; i < 50 && VDRunningInstancePID() != 0; i++) {
    usleep(100 * 1000);
  }
  return VDRunningInstancePID() == 0 ? 0 : 1;
}

static int setConfig(int argc, const char **argv) {
  VDConfig *c = [VDConfig load];
  for (int i = 2; i + 1 < argc; i += 2) {
    NSString *k = @(argv[i]), *v = @(argv[i + 1]);
    if ([k isEqualToString:@"--ratio"]) {
      if (![VDRatio withKey:v]) {
        fprintf(stderr, "unknown ratio %s\n", argv[i + 1]);
        return 2;
      }
      c.ratioKey = v;
    } else if ([k isEqualToString:@"--size"]) {
      int w = 0, h = 0;
      if (sscanf(v.UTF8String, "%dx%d", &w, &h) != 2 || w < 320 || h < 320 || w > 3840 || h > 2160) {
        fprintf(stderr, "bad size %s (WxH, up to 3840x2160)\n", argv[i + 1]);
        return 2;
      }
      c.width = w;
      c.height = h;
    } else if ([k isEqualToString:@"--retina"]) {
      if (![v isEqualToString:@"on"] && ![v isEqualToString:@"off"]) {
        fprintf(stderr, "--retina takes on or off\n");
        return 2;
      }
      c.hidpi = [v isEqualToString:@"on"];
    } else if ([k isEqualToString:@"--hz"]) {
      int hz = v.intValue;
      if (hz < 24 || hz > 500) {
        fprintf(stderr, "bad refresh rate %s\n", argv[i + 1]);
        return 2;
      }
      c.hz = hz;
    } else {
      fprintf(stderr, "unknown option %s\n", argv[i]);
      return 2;
    }
  }
  [c save];
  if (VDRunningInstancePID() != 0) {
    CFNotificationCenterPostNotification(CFNotificationCenterGetDistributedCenter(), (__bridge CFStringRef) VDApplyNotification, NULL, NULL, true);
    return 0;
  }
  return startApp(NO);  // starts with the settings just saved
}

#pragma mark - Entry

BOOL VDIsCLICommand(const char *arg) {
  static const char *cmds[] = {"--set", "--start", "--open", "--quit", "--help"};
  for (size_t i = 0; i < sizeof cmds / sizeof cmds[0]; i++) {
    if (strcmp(arg, cmds[i]) == 0) {
      return YES;
    }
  }
  return NO;
}

int VDRunCLI(int argc, const char **argv) {
  NSString *cmd = @(argv[1]);
  if ([cmd isEqualToString:@"--set"]) {
    return setConfig(argc, argv);
  }
  if ([cmd isEqualToString:@"--start"]) {
    return startApp(NO);
  }
  if ([cmd isEqualToString:@"--open"]) {
    return startApp(YES);
  }
  if ([cmd isEqualToString:@"--quit"]) {
    return quitApp();
  }
  printf(
    "usage: VDisplay [--background]           run the app (owns the display)\n"
    "       VDisplay --set [--ratio 16:9] [--size 1920x1080] [--hz 60] [--retina on|off]\n"
    "       VDisplay --start | --open | --quit\n"
  );
  return 0;
}
