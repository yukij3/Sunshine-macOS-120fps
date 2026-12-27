#import "VDApp.h"
#import "VDConfig.h"

#import <AppKit/AppKit.h>

BOOL VDIsCLICommand(const char *arg);
int VDRunCLI(int argc, const char **argv);

int main(int argc, const char **argv) {
  @autoreleasepool {
    // CLI commands never touch NSApplication, so they don't register as a second app instance.
    if (argc > 1 && VDIsCLICommand(argv[1])) {
      return VDRunCLI(argc, argv);
    }

    BOOL background = NO;
    for (int i = 1; i < argc; i++) {
      background |= strcmp(argv[i], "--background") == 0;
    }

    if (!VDAcquireInstanceLock()) {
      // Already running (e.g. started by launchd, then opened from Finder): just show it.
      if (!background) {
        CFNotificationCenterPostNotification(CFNotificationCenterGetDistributedCenter(), (__bridge CFStringRef) VDShowNotification, NULL, NULL, true);
      }
      VDLog(@"another instance is running, exiting");
      return 0;
    }

    [NSApplication sharedApplication];
    VDAppDelegate *delegate = [VDAppDelegate new];
    delegate.background = background;
    NSApp.delegate = delegate;
    [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];

    // launchctl bootout or --quit: quit normally (exit 0, launchd won't restart us).
    signal(SIGTERM, SIG_IGN);
    dispatch_source_t term =
      dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGTERM, 0, dispatch_get_main_queue());
    dispatch_source_set_event_handler(term, ^{ [NSApp terminate:nil]; });
    dispatch_resume(term);

    [NSApp run];
  }
  return 0;
}
