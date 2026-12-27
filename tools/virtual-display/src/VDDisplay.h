// Owns the virtual display. It exists for as long as this object (and the process) does.
#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>

NS_ASSUME_NONNULL_BEGIN

@interface VDDisplay: NSObject
@property (readonly) CGDirectDisplayID displayID;  // 0 while there is no display
// Called on the main queue whenever the display's active mode changes (ours or System Settings).
@property (copy, nullable) void (^onModeChange)(void);

// Create the display, or reconfigure it in place: new resolution, refresh rate or Retina.
// width/height are the "looks like" size in points; with hidpi the display has 2x the pixels.
- (void)applyWidth:(int)width height:(int)height hz:(int)hz hidpi:(BOOL)hidpi;
- (void)teardown;
// Active mode as macOS reports it: size in points, in pixels, refresh rate. NO while there is no display.
- (BOOL)activeWidth:(int *)w height:(int *)h pixelsWide:(int *)pw high:(int *)ph hz:(double *)hz;
@end

NS_ASSUME_NONNULL_END
