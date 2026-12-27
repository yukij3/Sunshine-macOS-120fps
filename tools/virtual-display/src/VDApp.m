#import "VDApp.h"

#import "VDConfig.h"
#import "VDDisplay.h"

NSString *const VDShowNotification = @"dev.lizardbyte.app.Sunshine.vdisplay.show";

#pragma mark - Settings window

@interface VDSettingsWindow: NSObject
@property (readonly) NSWindow *window;
@property (copy) void (^onApply)(VDConfig *config);
- (void)loadConfig:(VDConfig *)config;
- (void)setStatus:(NSString *)status;
@end

@implementation VDSettingsWindow {
  NSPopUpButton *_ratio, *_res, *_hz;
  NSButton *_retina;
  NSTextField *_status;
  VDConfig *_config;
}

- (instancetype)init {
  if (!(self = [super init])) {
    return nil;
  }
  _window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 400, 200)
                                        styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                                  NSWindowStyleMaskMiniaturizable
                                          backing:NSBackingStoreBuffered
                                            defer:YES];
  _window.title = @"VDisplay";
  _window.releasedWhenClosed = NO;

  _ratio = [self popup:@selector(ratioChanged:)];
  _res = [self popup:NULL];
  _hz = [self popup:NULL];
  for (VDRatio *r in VDRatio.all) {
    [_ratio addItemWithTitle:r.label];
    _ratio.lastItem.representedObject = r.key;
  }
  for (NSNumber *hz in VDRefreshRates()) {
    [_hz addItemWithTitle:[NSString stringWithFormat:@"%@ Hz", hz]];
    _hz.lastItem.tag = hz.integerValue;
  }

  _retina = [NSButton checkboxWithTitle:@"Retina (2× pixels, sharper stream)" target:nil action:NULL];
  _retina.toolTip =
    @"Renders twice the pixels in each direction. Screen capture delivers at most 60 fps in this mode.";

  NSGridView *grid = [NSGridView gridViewWithViews:@[
    @[[self label:@"Aspect ratio:"], _ratio],
    @[[self label:@"Resolution:"], _res],
    @[[self label:@"Refresh rate:"], _hz],
    @[NSGridCell.emptyContentView, _retina],
  ]];
  grid.rowSpacing = 10;
  grid.columnSpacing = 8;
  grid.rowAlignment = NSGridRowAlignmentFirstBaseline;
  [grid columnAtIndex:0].xPlacement = NSGridCellPlacementTrailing;

  _status = [NSTextField labelWithString:@""];
  _status.textColor = NSColor.secondaryLabelColor;
  _status.font = [NSFont systemFontOfSize:NSFont.smallSystemFontSize];
  NSButton *apply = [NSButton buttonWithTitle:@"Apply" target:self action:@selector(apply:)];
  apply.keyEquivalent = @"\r";
  NSStackView *bottom = [NSStackView stackViewWithViews:@[_status, apply]];
  bottom.distribution = NSStackViewDistributionEqualCentering;

  NSStackView *root = [NSStackView stackViewWithViews:@[grid, bottom]];
  root.orientation = NSUserInterfaceLayoutOrientationVertical;
  root.alignment = NSLayoutAttributeLeading;
  root.spacing = 18;
  root.edgeInsets = NSEdgeInsetsMake(20, 20, 20, 20);
  [bottom.widthAnchor constraintEqualToAnchor:grid.widthAnchor].active = YES;
  _window.contentView = root;
  return self;
}

- (NSPopUpButton *)popup:(SEL)action {
  NSPopUpButton *p = [[NSPopUpButton alloc] initWithFrame:NSZeroRect pullsDown:NO];
  p.target = self;
  p.action = action;
  [p.widthAnchor constraintGreaterThanOrEqualToConstant:230].active = YES;
  return p;
}

- (NSTextField *)label:(NSString *)s {
  return [NSTextField labelWithString:s];
}

- (void)loadConfig:(VDConfig *)config {
  _config = config;
  NSInteger ri = [_ratio indexOfItemWithRepresentedObject:config.ratioKey];
  [_ratio selectItemAtIndex:ri >= 0 ? ri : 0];
  [self fillResolutionsPreferring:NSMakeSize(config.width, config.height)];
  NSInteger hi = [_hz indexOfItemWithTag:config.hz];
  if (hi < 0) {  // a rate picked outside our list (System Settings); show it anyway
    [_hz addItemWithTitle:[NSString stringWithFormat:@"%d Hz", config.hz]];
    _hz.lastItem.tag = config.hz;
    hi = _hz.numberOfItems - 1;
  }
  [_hz selectItemAtIndex:hi];
  _retina.state = config.hidpi ? NSControlStateValueOn : NSControlStateValueOff;
}

// Fill the resolution list for the selected ratio; keep the wanted size if it's there,
// otherwise pick the one with the closest height (so 1440 stays 1440 across ratios).
- (void)fillResolutionsPreferring:(NSSize)want {
  VDRatio *r = [VDRatio withKey:_ratio.selectedItem.representedObject];
  [_res removeAllItems];
  NSMutableArray<NSValue *> *sizes = [r.resolutions mutableCopy];
  BOOL isCurrentRatio = [r.key isEqualToString:_config.ratioKey];
  BOOL listed = NO;
  for (NSValue *v in sizes) {
    listed |= NSEqualSizes(v.sizeValue, want);
  }
  if (!listed && isCurrentRatio && want.width > 0) {
    [sizes addObject:[NSValue valueWithSize:want]];
  }
  NSInteger best = 0;
  CGFloat bestDist = CGFLOAT_MAX;
  for (NSUInteger i = 0; i < sizes.count; i++) {
    NSSize s = sizes[i].sizeValue;
    [_res addItemWithTitle:VDSizeLabel((int) s.width, (int) s.height)];
    _res.lastItem.representedObject = sizes[i];
    CGFloat dist = NSEqualSizes(s, want) ? -1 : fabs(s.height - want.height);
    if (dist < bestDist) {
      bestDist = dist;
      best = i;
    }
  }
  [_res selectItemAtIndex:best];
}

- (void)ratioChanged:(id)sender {
  [self fillResolutionsPreferring:[_res.selectedItem.representedObject sizeValue]];
}

- (void)apply:(id)sender {
  VDConfig *c = [VDConfig new];
  c.ratioKey = _ratio.selectedItem.representedObject;
  NSSize s = [_res.selectedItem.representedObject sizeValue];
  c.width = (int) s.width;
  c.height = (int) s.height;
  c.hz = (int) _hz.selectedItem.tag;
  c.hidpi = _retina.state == NSControlStateValueOn;
  _config = c;
  if (self.onApply) {
    self.onApply(c);
  }
}

- (void)setStatus:(NSString *)status {
  _status.stringValue = status;
}

@end

#pragma mark - App

@implementation VDAppDelegate {
  VDConfig *_config;
  VDDisplay *_display;
  VDSettingsWindow *_settings;
}

- (void)applicationDidFinishLaunching:(NSNotification *)note {
  [self buildMenu];
  [NSProcessInfo.processInfo disableAutomaticTermination:@"keeps the virtual display alive"];

  // Observe before loading: --set saves first and then notifies, so no change is missed.
  NSDistributedNotificationCenter *dnc = NSDistributedNotificationCenter.defaultCenter;
  [dnc addObserver:self
              selector:@selector(externalApply:)
                  name:VDApplyNotification
                object:nil
    suspensionBehavior:NSNotificationSuspensionBehaviorDeliverImmediately];
  [dnc addObserver:self
              selector:@selector(showSettings:)
                  name:VDShowNotification
                object:nil
    suspensionBehavior:NSNotificationSuspensionBehaviorDeliverImmediately];

  _config = [VDConfig load];
  _display = [VDDisplay new];
  __weak VDAppDelegate *weak = self;
  _display.onModeChange = ^{ [weak displayModeChanged]; };
  [_display applyWidth:_config.width height:_config.height hz:_config.hz hidpi:_config.hidpi];

  if (!self.background) {
    [self showSettings:nil];
  }
}

- (void)buildMenu {
  NSMenu *main = [NSMenu new];
  NSMenu *app = [NSMenu new];
  [app addItemWithTitle:@"About VDisplay" action:@selector(orderFrontStandardAboutPanel:) keyEquivalent:@""];
  [app addItem:NSMenuItem.separatorItem];
  [app addItemWithTitle:@"Settings…" action:@selector(showSettings:) keyEquivalent:@","].target = self;
  [app addItem:NSMenuItem.separatorItem];
  [app addItemWithTitle:@"Hide VDisplay" action:@selector(hide:) keyEquivalent:@"h"];
  [app addItem:NSMenuItem.separatorItem];
  [app addItemWithTitle:@"Quit VDisplay" action:@selector(terminate:) keyEquivalent:@"q"];
  [main addItemWithTitle:@"" action:NULL keyEquivalent:@""].submenu = app;

  NSMenu *win = [[NSMenu alloc] initWithTitle:@"Window"];
  [win addItemWithTitle:@"Close" action:@selector(performClose:) keyEquivalent:@"w"];
  [win addItemWithTitle:@"Minimize" action:@selector(performMiniaturize:) keyEquivalent:@"m"];
  [main addItemWithTitle:@"Window" action:NULL keyEquivalent:@""].submenu = win;
  NSApp.mainMenu = main;
  NSApp.windowsMenu = win;
}

- (void)showSettings:(id)sender {
  if (!_settings) {
    _settings = [VDSettingsWindow new];
    __weak VDAppDelegate *weak = self;
    _settings.onApply = ^(VDConfig *c) { [weak applyConfig:c]; };
    [_settings.window center];
  }
  [_settings loadConfig:_config];
  [self updateStatus];
  [_settings.window makeKeyAndOrderFront:nil];
  [NSApp activate];
}

- (void)applyConfig:(VDConfig *)c {
  _config = c;
  [c save];
  [_display applyWidth:c.width height:c.height hz:c.hz hidpi:c.hidpi];
}

// The CLI wrote new settings.
- (void)externalApply:(NSNotification *)note {
  _config = [VDConfig load];
  [_display applyWidth:_config.width height:_config.height hz:_config.hz hidpi:_config.hidpi];
  if (_settings.window.visible) {
    [_settings loadConfig:_config];
  }
}

// Mode changed: by us, or by the user in System Settings → Displays. In the latter case
// remember the refresh rate they picked.
- (void)displayModeChanged {
  int w, h, pw, ph;
  double hz;
  if ([_display activeWidth:&w height:&h pixelsWide:&pw high:&ph hz:&hz] && w == _config.width && h == _config.height && (pw > w) == _config.hidpi && (int) lround(hz) != _config.hz) {
    _config.hz = (int) lround(hz);
    [_config save];
    if (_settings.window.visible) {
      [_settings loadConfig:_config];
    }
  }
  [self updateStatus];
}

- (void)updateStatus {
  int w, h, pw, ph;
  double hz;
  if ([_display activeWidth:&w height:&h pixelsWide:&pw high:&ph hz:&hz]) {
    [_settings setStatus:[NSString stringWithFormat:@"Active: %@%@ @ %.0f Hz", VDSizeLabel(w, h), pw > w ? @" ×2" : @"", hz]];
  } else {
    [_settings setStatus:@"Display is starting…"];
  }
}

- (BOOL)applicationShouldHandleReopen:(NSApplication *)app hasVisibleWindows:(BOOL)visible {
  [self showSettings:nil];  // Dock icon click
  return NO;
}

- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication *)app {
  return NO;  // closing the window keeps the display; Quit turns it off
}

- (void)applicationWillTerminate:(NSNotification *)note {
  [_display teardown];
  VDReleaseInstanceLock();
}

@end
