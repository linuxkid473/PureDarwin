/* Copyright (c) 2006-2007 Christopher J. W. Lloyd
                 2009 Markus Hitter <mah@jump-ing.de>

Permission is hereby granted, free of charge, to any person obtaining a copy of this software and associated documentation files (the "Software"), to deal in the Software without restriction, including without limitation the rights to use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of the Software, and to permit persons to whom the Software is furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE. */

// Original - Christopher Lloyd <cjwl@objc.net>
#import <AppKit/NSStringDrawing.h>
#import <AppKit/NSStringDrawer.h>
#import <AppKit/NSRaise.h>
#import <AppKit/NSFont.h>
#import <AppKit/NSColor.h>
#import <AppKit/NSAttributedString.h>
#import <AppKit/NSGraphicsContext.h>
#import <ApplicationServices/ApplicationServices.h>

// the size of a string depends on its font and not on its colour, a view that scrolls asks for the same
// ones over and over and each answer is a whole text layout
#define SIZE_FONTS 16
static NSSize plainSize(NSString *string,NSDictionary *attributes) {
   static NSFont *fonts[SIZE_FONTS];
   static NSMutableDictionary *sizes[SIZE_FONTS];
   static NSObject *lock;
   static dispatch_once_t once;
   static int next;
   NSFont  *font=[attributes objectForKey:NSFontAttributeName];
   NSValue *found;
   NSSize   size;
   NSUInteger others=[attributes count]-(font!=nil)-([attributes objectForKey:NSForegroundColorAttributeName]!=nil);
   int i;

   // any other attribute may change the layout
   if(font==nil || others!=0 || [string length]>512)
    return [[NSStringDrawer sharedStringDrawer] sizeOfString:string withAttributes:attributes inSize:NSZeroSize];
   dispatch_once(&once,^{
    lock=[NSObject new];
   });
   @synchronized(lock){
    for(i=0;i<SIZE_FONTS && fonts[i]!=nil;i++)
     if(fonts[i]==font || [fonts[i] isEqual:font])
      break;
    if(i<SIZE_FONTS && fonts[i]!=nil){
     found=[sizes[i] objectForKey:string];
     if(found!=nil)
      return [found sizeValue];
    }
   }
   size=[[NSStringDrawer sharedStringDrawer] sizeOfString:string withAttributes:attributes inSize:NSZeroSize];
   @synchronized(lock){
    for(i=0;i<SIZE_FONTS && fonts[i]!=nil;i++)
     if(fonts[i]==font || [fonts[i] isEqual:font])
      break;
    if(i==SIZE_FONTS){
     i=next;
     next=(next+1)%SIZE_FONTS;
     [fonts[i] release];
     fonts[i]=nil;
     [sizes[i] removeAllObjects];
    }
    if(fonts[i]==nil){
     fonts[i]=[font retain];
     if(sizes[i]==nil)
      sizes[i]=[NSMutableDictionary new];
    }
    if([sizes[i] count]>=500)
     [sizes[i] removeAllObjects];
    [sizes[i] setObject:[NSValue valueWithSize:size] forKey:string];
   }
   return size;
}

// NO when nothing drawn in rect could reach the pixels being redrawn
static BOOL reachesClip(NSRect rect) {
   CGContextRef port=(CGContextRef)[[NSGraphicsContext currentContext] graphicsPort];
   CGRect clip;

   if(port==NULL)
    return YES;
   clip=CGContextGetClipBoundingBox(port);
   if(CGRectIsEmpty(clip))
    return YES;
   // overhanging glyphs and shadows
   return NSIntersectsRect(NSInsetRect(rect,-8,-8),NSRectFromCGRect(clip));
}

@implementation NSString(NSStringDrawing)

-(void)drawAtPoint:(NSPoint)point withAttributes:(NSDictionary *)attributes {
   NSSize size=plainSize(self,attributes);

   if(!reachesClip(NSMakeRect(point.x,point.y,size.width,size.height)))
    return;
   [[NSStringDrawer sharedStringDrawer] drawString:self withAttributes:attributes atPoint:point inSize:NSZeroSize];
}

-(void)drawInRect:(NSRect)rect withAttributes:(NSDictionary *)attributes {
   if(!reachesClip(rect))
    return;
   [[NSStringDrawer sharedStringDrawer] drawString:self withAttributes:attributes inRect:rect];
}

-(NSSize)sizeWithAttributes:(NSDictionary *)attributes {
   return plainSize(self,attributes);
}

// laid out in a container of size, a zero dimension being unbounded, as macOS treats it
- (NSRect)boundingRectWithSize:(NSSize)size options:(NSStringDrawingOptions)options attributes:(NSDictionary *)attributes {
	extern const float NSStringDrawerLargeDimension;
	NSSize box = NSMakeSize(size.width > 0 ? size.width : NSStringDrawerLargeDimension,
	                        size.height > 0 ? size.height : NSStringDrawerLargeDimension);
	NSSize used = [[NSStringDrawer sharedStringDrawer] sizeOfString:self withAttributes:attributes inSize:box];
	return NSMakeRect(0, 0, used.width, used.height);
}

@end

@implementation NSAttributedString(NSStringDrawing)

-(void)drawAtPoint:(NSPoint)point {
   [[NSStringDrawer sharedStringDrawer] drawAttributedString:self atPoint:point inSize:NSZeroSize];
}

-(void)drawInRect:(NSRect)rect {
   [[NSStringDrawer sharedStringDrawer] drawAttributedString:self inRect:rect];
}

-(NSSize)size {
   return [[NSStringDrawer sharedStringDrawer] sizeOfAttributedString:self inSize:NSZeroSize];
}

-(void)drawWithRect:(NSRect)rect options:(NSStringDrawingOptions)options {
   NSUnimplementedMethod();
}

@end
