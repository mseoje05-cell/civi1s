// flatwall OUTDIR W H STATE PACKAGE.ca...: the packages, one over the other, in STATE, W x H about their middle, as OUTDIR/STATE.png.
// The packages' pictures have to be turned over first (sips -f vertical): the Mac draws them for a tree whose y points up.
#import <Cocoa/Cocoa.h>
#import <QuartzCore/QuartzCore.h>
#import <Metal/Metal.h>
@interface CAPackage : NSObject
+ (id)packageWithContentsOfURL:(NSURL *)u type:(NSString *)t options:(NSDictionary *)o error:(NSError **)e;
@property(readonly) CALayer *rootLayer; @property(readonly) BOOL geometryFlipped;
@end
@interface CAStateController : NSObject
- (id)initWithLayer:(CALayer *)l; - (void)setInitialStatesOfLayer:(CALayer *)l; - (void)setState:(id)s ofLayer:(CALayer *)l transitionSpeed:(float)f;
@end
@interface CALayer (S) - (id)stateWithName:(NSString *)n; @end
int main(int c, char **v) { @autoreleasepool {
 int W = atoi(v[2]), H = atoi(v[3]); NSString *name = @(v[4]); id<MTLDevice> d = MTLCreateSystemDefaultDevice();
 CALayer *top = [CALayer layer]; top.bounds = CGRectMake(0, 0, W, H); top.position = CGPointMake(W/2., H/2.); top.geometryFlipped = YES; top.masksToBounds = YES; NSMutableArray *keep = [NSMutableArray array];
 for (int i = 5; i < c; i++) {
  NSError *e = nil; CAPackage *p = [CAPackage packageWithContentsOfURL:[NSURL fileURLWithPath:@(v[i])] type:@"com.apple.coreanimation-bundle" options:nil error:&e];
  if (!p) { NSLog(@"%s: %@", v[i], e); return 1; }
  CALayer *r = p.rootLayer; r.position = CGPointMake(W/2., H/2.); [top addSublayer:r];
  CAStateController *s = [[CAStateController alloc] initWithLayer:r]; id st = [r stateWithName:name]; if (!st) { NSLog(@"no state %@", name); return 1; }
  [s setInitialStatesOfLayer:r]; [s setState:st ofLayer:r transitionSpeed:0]; [keep addObject:p]; [keep addObject:s];
 }
 MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:W height:H mipmapped:NO]; td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeManaged;
 id<MTLTexture> t = [d newTextureWithDescriptor:td]; CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB); id<MTLCommandQueue> q = [d newCommandQueue];
 CARenderer *r = [CARenderer rendererWithMTLTexture:t options:@{kCARendererColorSpace: (__bridge id)cs, kCARendererMetalCommandQueue: q}]; r.layer = top; r.bounds = CGRectMake(0, 0, W, H); [CATransaction flush];
 for (int i = 0; i < 3; i++) { [r beginFrameAtTime:CACurrentMediaTime()+10*i timeStamp:NULL]; [r addUpdateRect:r.bounds]; [r render]; [r endFrame]; }
 id<MTLCommandBuffer> b = [q commandBuffer]; id<MTLBlitCommandEncoder> bl = [b blitCommandEncoder]; [bl synchronizeResource:t]; [bl endEncoding]; [b commit]; [b waitUntilCompleted];
 NSMutableData *m = [NSMutableData dataWithLength:W*H*4]; [t getBytes:m.mutableBytes bytesPerRow:W*4 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
 CGContextRef g = CGBitmapContextCreate(m.mutableBytes, W, H, 8, W*4, cs, (CGBitmapInfo)kCGImageAlphaNoneSkipFirst | kCGBitmapByteOrder32Little); CGImageRef im = CGBitmapContextCreateImage(g);
 NSURL *o = [NSURL fileURLWithPath:[NSString stringWithFormat:@"%s/%@.png", v[1], name]]; CGImageDestinationRef w = CGImageDestinationCreateWithURL((__bridge CFURLRef)o, CFSTR("public.png"), 1, NULL); CGImageDestinationAddImage(w, im, NULL); return !CGImageDestinationFinalize(w);
} }
