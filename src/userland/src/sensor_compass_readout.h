/* SPDX-License-Identifier: MIT
 * Compass's three native readout labels, rasterized as opaque BGRA images.
 * Included after sensor_log/install in inject_sensors.m. All calls are on the
 * main thread, after the original controller has assigned its text/layout.
 * The native labels still own strings, fonts and constraints. A sibling view
 * presents the bitmap and mirrors accessibility while native drawing is muted.
 */
#import <CoreText/CoreText.h>

@interface HSCompassReadout : NSObject
@property(nonatomic,strong) UIView *imageView;
@property(nonatomic,weak) UILabel *label;
@property(nonatomic,copy) NSString *cacheKey;
@property(nonatomic) unsigned renders;
@property(nonatomic) BOOL originalAccessibility;
@property(nonatomic) float originalOpacity;
@end
@implementation HSCompassReadout
- (void)restore{
 if(_imageView){_label.layer.opacity=_originalOpacity;_label.isAccessibilityElement=_originalAccessibility;[_imageView removeFromSuperview];_imageView=nil;}
 _cacheKey=nil;
}
- (void)dealloc{[_imageView removeFromSuperview];}
@end
static char compass_readout_key;
static IMP compass_original_view_load,compass_original_view_layout,compass_original_heading_labels;
extern void HSSensorReadoutDiagnostic(const char *,size_t);
static void compass_readout_log(const char *format,...){
 char line[640];va_list arguments;va_start(arguments,format);int n=vsnprintf(line,sizeof(line),format,arguments);va_end(arguments);
 if(n>0)HSSensorReadoutDiagnostic(line,(size_t)n<sizeof(line)?(size_t)n:sizeof(line)-1);
}

static CGImageRef compass_readout_image(UILabel *label,CGFloat scale,size_t *inkPixels){
 CGSize size=label.bounds.size;
 if(!isfinite(size.width)||!isfinite(size.height)||size.width<=0||size.height<=0||size.width>1024||size.height>256||!isfinite(scale)||scale<1||scale>4)return NULL;
 size_t width=(size_t)ceil(size.width*scale),height=(size_t)ceil(size.height*scale),stride=(width*4+63)&~(size_t)63;
 CGColorSpaceRef space=CGColorSpaceCreateWithName(kCGColorSpaceSRGB);if(!space)return NULL;
 CGContextRef bitmap=CGBitmapContextCreate(NULL,width,height,8,stride,space,kCGImageAlphaPremultipliedFirst|kCGBitmapByteOrder32Little);
 CGColorSpaceRelease(space);if(!bitmap)return NULL;
 CGContextSetRGBFillColor(bitmap,0,0,0,1);CGContextFillRect(bitmap,CGRectMake(0,0,width,height));
 CGContextScaleCTM(bitmap,scale,scale);
 UIFont *font=label.font?:[UIFont systemFontOfSize:64];
 CTFontRef ctfont=CTFontCreateWithName((__bridge CFStringRef)font.fontName,font.pointSize,NULL);
 NSDictionary *attributes=@{(__bridge NSString *)kCTFontAttributeName:(__bridge id)ctfont};
 NSAttributedString *text=[[NSAttributedString alloc] initWithString:label.text?:@"" attributes:attributes];
 CTLineRef line=CTLineCreateWithAttributedString((__bridge CFAttributedStringRef)text);CFRelease(ctfont);
 CGFloat ascent=0,descent=0,leading=0;double advance=CTLineGetTypographicBounds(line,&ascent,&descent,&leading);
 CGFloat fit=1;
 if(label.adjustsFontSizeToFitWidth&&advance>size.width&&advance>0)fit=fmax(fmin(1,label.minimumScaleFactor),size.width/advance);
 CGFloat x=0;
 NSTextAlignment alignment=label.textAlignment;
 if(alignment==NSTextAlignmentNatural)alignment=label.effectiveUserInterfaceLayoutDirection==UIUserInterfaceLayoutDirectionRightToLeft?NSTextAlignmentRight:NSTextAlignmentLeft;
 if(alignment==NSTextAlignmentCenter)x=(size.width-advance*fit)/2;
 else if(alignment==NSTextAlignmentRight)x=size.width-advance*fit;
 CGFloat baseline=(size.height-(ascent+descent)*fit)/2+descent*fit;
 CGContextTranslateCTM(bitmap,x,baseline);CGContextScaleCTM(bitmap,fit,fit);
 UIColor *color=[(label.textColor?:UIColor.whiteColor) resolvedColorWithTraitCollection:label.traitCollection];
 CGContextSetFillColorWithColor(bitmap,color.CGColor);
 /* Fill glyph outlines in the CPU bitmap. This avoids both the UILabel text
  * mask and a second GPU glyph-atlas path. CoreText still shapes/localizes it. */
 CFArrayRef runs=CTLineGetGlyphRuns(line);BOOL complete=YES;
 for(CFIndex r=0;r<CFArrayGetCount(runs)&&complete;r++){
  CTRunRef run=(CTRunRef)CFArrayGetValueAtIndex(runs,r);CFIndex count=CTRunGetGlyphCount(run);
  CTFontRef runfont=(CTFontRef)CFDictionaryGetValue(CTRunGetAttributes(run),kCTFontAttributeName);
  if(count>64||!runfont){complete=NO;break;}
  CGGlyph glyphs[64];CGPoint positions[64];CTRunGetGlyphs(run,CFRangeMake(0,0),glyphs);CTRunGetPositions(run,CFRangeMake(0,0),positions);
  for(CFIndex g=0;g<count;g++){
   CGAffineTransform move=CGAffineTransformMakeTranslation(positions[g].x,positions[g].y);
   CGPathRef path=CTFontCreatePathForGlyph(runfont,glyphs[g],&move);
   if(!path){complete=NO;break;}
   CGContextAddPath(bitmap,path);CGContextFillPath(bitmap);CGPathRelease(path);
  }
 }
 CFRelease(line);
 size_t ink=0;const unsigned char *pixels=CGBitmapContextGetData(bitmap);
 for(size_t y=0;y<height;y++)for(size_t xPixel=0;xPixel<width;xPixel++){
  const unsigned char *p=pixels+y*stride+xPixel*4;if(p[0]>16||p[1]>16||p[2]>16)ink++;
 }
 *inkPixels=ink;
 CGImageRef image=complete&&(!label.text.length||ink)?CGBitmapContextCreateImage(bitmap):NULL;
 CGContextRelease(bitmap);return image;
}

static void compass_readout_refresh(id controller){
 if(!NSThread.isMainThread)return;
 const char *names[]={"_degreesLabel","_degreesSymbolLabel","_directionLabel"};
 for(unsigned k=0;k<3;k++){
  Ivar ivar=class_getInstanceVariable([controller class],names[k]);
  id value=ivar?object_getIvar(controller,ivar):nil;if(![value isKindOfClass:UILabel.class])continue;
  UILabel *label=value;if(CGRectIsEmpty(label.bounds))continue;
  HSCompassReadout *state=objc_getAssociatedObject(label,&compass_readout_key);
  if(!state){state=[HSCompassReadout new];state.label=label;objc_setAssociatedObject(label,&compass_readout_key,state,OBJC_ASSOCIATION_RETAIN_NONATOMIC);}
  if(!label.superview){[state restore];continue;}
  CGFloat scale=label.window.screen.scale?:UIScreen.mainScreen.scale;
  NSString *key=[NSString stringWithFormat:@"%@|%@|%.3f|%@|%.2f|%ld|%d|%.3f|%@",label.text?:@"",label.font.fontName,label.font.pointSize,NSStringFromCGRect(label.bounds),scale,(long)label.textAlignment,label.adjustsFontSizeToFitWidth,label.minimumScaleFactor,[label.textColor resolvedColorWithTraitCollection:label.traitCollection]];
  BOOL changed=![key isEqualToString:state.cacheKey];
  size_t ink=0;CGImageRef image=changed?compass_readout_image(label,scale,&ink):NULL;
  if(changed&&!image){[state restore];compass_readout_log("sensors-api: Compass bitmap failed label=%s\n",names[k]);continue;}
  [CATransaction begin];[CATransaction setDisableActions:YES];
  if(!state.imageView){
   state.originalOpacity=label.layer.opacity;state.originalAccessibility=label.isAccessibilityElement;
   state.imageView=[[UIView alloc] initWithFrame:CGRectZero];state.imageView.userInteractionEnabled=NO;state.imageView.opaque=YES;state.imageView.backgroundColor=UIColor.blackColor;
   state.imageView.layer.opaque=YES;state.imageView.layer.contentsFormat=kCAContentsFormatRGBA8Uint;
  }
  /* The independent sibling survives UILabel replacing/reordering its own text
   * sublayers. Mute the entire native subtree in the same transaction that
   * publishes a valid bitmap, so neither can leak a white intermediate frame. */
  if(state.imageView.superview!=label.superview)[label.superview addSubview:state.imageView];
  CALayer *target=state.imageView.layer,*native=label.layer;
  target.bounds=native.bounds;target.anchorPoint=native.anchorPoint;target.position=native.position;target.transform=native.transform;
  target.zPosition=native.zPosition+1;target.hidden=native.hidden;target.opacity=state.originalOpacity;
  target.contentsScale=scale;if(image)target.contents=(__bridge id)image;
  state.imageView.isAccessibilityElement=state.originalAccessibility;
  state.imageView.accessibilityLabel=label.accessibilityLabel?:label.text;
  state.imageView.accessibilityValue=label.accessibilityValue;state.imageView.accessibilityHint=label.accessibilityHint;
  state.imageView.accessibilityTraits=label.accessibilityTraits;state.imageView.accessibilityLanguage=label.accessibilityLanguage;
  state.imageView.accessibilityIdentifier=label.accessibilityIdentifier;
  label.isAccessibilityElement=NO;native.opacity=0;
  [CATransaction commit];if(image)CGImageRelease(image);state.cacheKey=key;
  if(changed&&(++state.renders<=3||!(state.renders%100)))compass_readout_log("sensors-api: Compass bitmap label=%s text=%s size=%.1fx%.1f ink=%lu render=%u native-muted=1\n",names[k],label.text.UTF8String,label.bounds.size.width,label.bounds.size.height,(unsigned long)ink,state.renders);
 }
}
static void compass_readout_view_load(id controller,SEL selector){
 if(compass_original_view_load)((void(*)(id,SEL))compass_original_view_load)(controller,selector);
 compass_readout_refresh(controller);
}
static void compass_readout_view_layout(id controller,SEL selector){
 if(compass_original_view_layout)((void(*)(id,SEL))compass_original_view_layout)(controller,selector);
 compass_readout_refresh(controller);
}
static void compass_readout_heading_labels(id controller,SEL selector,BOOL force){
 if(compass_original_heading_labels)((void(*)(id,SEL,BOOL))compass_original_heading_labels)(controller,selector,force);
 compass_readout_refresh(controller);
}
static unsigned compass_readout_install(void){
 Class cls=objc_getClass("CompassPageViewController");if(!cls){sensor_log("sensors-api: Compass readout controller missing\n");return 0;}
 unsigned count=0;
 count+=install(cls,"viewDidLoad",(IMP)compass_readout_view_load,"v16@0:8",&compass_original_view_load);
 count+=install(cls,"viewDidLayoutSubviews",(IMP)compass_readout_view_layout,"v16@0:8",&compass_original_view_layout);
 count+=install(cls,"_updateHeadingLabels:",(IMP)compass_readout_heading_labels,"v20@0:8B16",&compass_original_heading_labels);
 sensor_log("sensors-api: Compass bitmap hooks=%u native-labels=3\n",count);return count;
}
