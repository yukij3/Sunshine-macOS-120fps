#import "VDDisplay.h"

#import "CGVirtualDisplay.h"
#import "VDConfig.h"

// Stable identity, so macOS keeps treating it as the same monitor across restarts.
static const unsigned kVendorID = 0xF0F0;
static const unsigned kProductID = 0x0240;
static const unsigned kSerial = 1;
// Points up to 4K; Retina doubles that to 8K pixels.
static const unsigned kMaxWide = 7680, kMaxHigh = 4320;
static const double kPixelsPerMM = 4.29;  // ~109 ppi, a 27" 1440p panel

@implementation VDDisplay {
  CGVirtualDisplay *_vd;
  int _w, _h, _hz;  // what we asked for (points)
  BOOL _hidpi;
  NSUInteger _generation;  // which display a termination notice belongs to
  int _recreates;  // in-place reconfigure fallbacks in a row, to avoid loops
  NSUInteger _token;  // invalidates pending mode-selection retries
}

static void reconfigured(CGDirectDisplayID d, CGDisplayChangeSummaryFlags flags, void *ctx) {
  if (flags & kCGDisplayBeginConfigurationFlag) {
    return;
  }
  VDDisplay *self = (__bridge VDDisplay *) ctx;
  if (d != self.displayID || !(flags & kCGDisplaySetModeFlag)) {
    return;
  }
  dispatch_async(dispatch_get_main_queue(), ^{
    if (self.onModeChange) {
      self.onModeChange();
    }
  });
}

- (instancetype)init {
  if ((self = [super init])) {
    CGDisplayRegisterReconfigurationCallback(reconfigured, (__bridge void *) self);
  }
  return self;
}

- (CGDirectDisplayID)displayID {
  return _vd ? _vd.displayID : 0;
}

// Modes are in points. With hiDPI set macOS also publishes each one as a 2x mode (same points,
// twice the pixels) as long as that fits maxPixels, and that is the one we select. Passing the
// pixel size instead gives a 2x mode macOS marks unusable (verified 2026-11-20, macOS 27).
static CGVirtualDisplaySettings *settingsFor(int w, int h, int hz, BOOL hidpi) {
  // The first mode is what macOS picks for a fresh display; the rest let System Settings switch Hz.
  NSMutableArray *m = [NSMutableArray arrayWithObject:
                                        [[CGVirtualDisplayMode alloc] initWithWidth:w
                                                                             height:h
                                                                        refreshRate:hz]];
  for (NSNumber *r in VDRefreshRates()) {
    if (r.intValue != hz) {
      [m addObject:[[CGVirtualDisplayMode alloc] initWithWidth:w height:h refreshRate:r.intValue]];
    }
  }
  CGVirtualDisplaySettings *s = [CGVirtualDisplaySettings new];
  s.hiDPI = hidpi ? 1 : 0;
  s.modes = m;
  return s;
}

- (BOOL)create {
  CGVirtualDisplayDescriptor *d = [CGVirtualDisplayDescriptor new];
  d.queue = dispatch_get_main_queue();
  d.name = @"VDisplay";
  d.maxPixelsWide = kMaxWide;
  d.maxPixelsHigh = kMaxHigh;
  d.sizeInMillimeters = CGSizeMake(_w / kPixelsPerMM, _h / kPixelsPerMM);
  d.vendorID = kVendorID;
  d.productID = kProductID;
  d.serialNum = kSerial;
  __weak VDDisplay *weak = self;
  NSUInteger generation = ++_generation;
  d.terminationHandler = ^(id sender, CGVirtualDisplay *display) {
    dispatch_async(dispatch_get_main_queue(), ^{ [weak systemTerminated:generation]; });
  };
  _vd = [[CGVirtualDisplay alloc] initWithDescriptor:d];
  if (!_vd) {
    VDLog(@"CGVirtualDisplay init failed");
    return NO;
  }
  if (![_vd applySettings:settingsFor(_w, _h, _hz, _hidpi)]) {
    VDLog(@"applySettings failed for %dx%d%@", _w, _h, _hidpi ? @" (Retina)" : @"");
    [self drop];
    return NO;
  }
  VDLog(@"display %u created", _vd.displayID);
  return YES;
}

- (void)drop {
  _vd = nil;  // releasing the object removes the display
}

- (void)systemTerminated:(NSUInteger)generation {
  if (generation != _generation || !_vd) {  // a display we have already dropped
    return;
  }
  VDLog(@"display was terminated by the system, recreating");
  [self drop];
  [self recreateLater];
}

- (void)recreateLater {
  NSUInteger token = ++_token;
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 500 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
    if (token != self->_token || self->_vd) {
      return;
    }
    if ([self create]) {
      [self selectModeAttempt:0 token:self->_token];
    }
  });
}

- (void)applyWidth:(int)w height:(int)h hz:(int)hz hidpi:(BOOL)hidpi {
  // A rate outside the standard list is published only by the settings that asked for it.
  BOOL newRate = hz != _hz && ![VDRefreshRates() containsObject:@(hz)];
  BOOL republish = (w != _w || h != _h || hidpi != _hidpi || newRate);
  _w = w;
  _h = h;
  _hz = hz;
  _hidpi = hidpi;
  _recreates = 0;
  NSUInteger token = ++_token;
  if (!_vd) {
    if ([self create]) {
      [self selectModeAttempt:0 token:token];
    }
    return;
  }
  if (republish) {
    if (![_vd applySettings:settingsFor(w, h, hz, hidpi)]) {
      VDLog(@"in-place change to %dx%d @ %d Hz refused, recreating the display", w, h, hz);
      [self drop];
      [self recreateLater];
      return;
    }
  }
  [self selectModeAttempt:0 token:token];
}

// Wait until macOS publishes the requested mode, then switch to it (for this session only;
// our own settings are what persists).
- (void)selectModeAttempt:(int)attempt token:(NSUInteger)token {
  if (token != _token || !_vd) {
    return;
  }
  CGDirectDisplayID d = _vd.displayID;
  // Include the 1x duplicates of 2x modes, or a non-Retina size could be hidden behind one.
  NSDictionary *opts = @{(__bridge NSString *) kCGDisplayShowDuplicateLowResolutionModes: @YES};
  CFArrayRef modes = CGDisplayCopyAllDisplayModes(d, (__bridge CFDictionaryRef) opts);
  int scale = _hidpi ? 2 : 1;
  CGDisplayModeRef best = NULL;
  for (CFIndex i = 0; modes && i < CFArrayGetCount(modes); i++) {
    CGDisplayModeRef m = (CGDisplayModeRef) CFArrayGetValueAtIndex(modes, i);
    if ((int) CGDisplayModeGetWidth(m) != _w || (int) CGDisplayModeGetHeight(m) != _h || (int) CGDisplayModeGetPixelWidth(m) != _w * scale || (int) CGDisplayModeGetPixelHeight(m) != _h * scale) {
      continue;
    }
    double r = CGDisplayModeGetRefreshRate(m);
    if (!best || fabs(r - _hz) < fabs(CGDisplayModeGetRefreshRate(best) - _hz)) {
      best = m;
    }
  }
  // The old rates may still be listed right after a change: give the new one a second to show up.
  BOOL wrongRate = best && fabs(CGDisplayModeGetRefreshRate(best) - _hz) >= 0.5;
  if (!best || (wrongRate && attempt < 10)) {
    if (modes) {
      CFRelease(modes);
    }
    if (attempt < 30) {
      dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 100 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{ [self selectModeAttempt:attempt + 1 token:token]; });
    } else if (_recreates++ < 1) {
      VDLog(@"%dx%d never showed up after an in-place change, recreating the display", _w, _h);
      [self drop];
      [self recreateLater];
    } else {
      VDLog(@"giving up on %dx%d%@", _w, _h, _hidpi ? @" (Retina)" : @"");
    }
    return;
  }
  CGDisplayModeRef cur = CGDisplayCopyDisplayMode(d);
  BOOL same = cur && CGDisplayModeGetWidth(cur) == CGDisplayModeGetWidth(best) &&
              CGDisplayModeGetPixelWidth(cur) == CGDisplayModeGetPixelWidth(best) &&
              CGDisplayModeGetPixelHeight(cur) == CGDisplayModeGetPixelHeight(best) &&
              fabs(CGDisplayModeGetRefreshRate(cur) - CGDisplayModeGetRefreshRate(best)) < 0.5;
  if (!same) {
    CGDisplayConfigRef cfg;
    CGBeginDisplayConfiguration(&cfg);
    CGConfigureDisplayWithDisplayMode(cfg, d, best, NULL);
    CGError e = CGCompleteDisplayConfiguration(cfg, kCGConfigureForSession);
    if (e != kCGErrorSuccess) {
      VDLog(@"mode switch failed: CGError %d", e);
    }
  }
  if (cur) {
    CGDisplayModeRelease(cur);
  }
  CFRelease(modes);
  int w, h, pw, ph;
  double hz;
  if ([self activeWidth:&w height:&h pixelsWide:&pw high:&ph hz:&hz]) {
    VDLog(@"display %u: %dx%d (%dx%d px) @ %.0f Hz", d, w, h, pw, ph, hz);
  }
  if (self.onModeChange) {
    self.onModeChange();
  }
}

- (BOOL)activeWidth:(int *)w height:(int *)h pixelsWide:(int *)pw high:(int *)ph hz:(double *)hz {
  if (!_vd) {
    return NO;
  }
  CGDisplayModeRef cur = CGDisplayCopyDisplayMode(_vd.displayID);
  if (!cur) {
    return NO;
  }
  *w = (int) CGDisplayModeGetWidth(cur);
  *h = (int) CGDisplayModeGetHeight(cur);
  *pw = (int) CGDisplayModeGetPixelWidth(cur);
  *ph = (int) CGDisplayModeGetPixelHeight(cur);
  *hz = CGDisplayModeGetRefreshRate(cur);
  CGDisplayModeRelease(cur);
  return YES;
}

- (void)teardown {
  ++_token;
  [self drop];
}

- (void)dealloc {
  CGDisplayRemoveReconfigurationCallback(reconfigured, (__bridge void *) self);
}

@end
