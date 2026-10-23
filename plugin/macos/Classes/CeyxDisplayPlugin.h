#import <FlutterMacOS/FlutterMacOS.h>

// Registers native display surfaces (native/src/display) as Flutter external
// textures. Channel "ceyx/display_surface"; see plugin/lib/src/display_surface.dart.
@interface CeyxDisplayPlugin : NSObject <FlutterPlugin>
@end
