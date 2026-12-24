/* Copyright (c) 2006-2007 Christopher J. W. Lloyd <cjwl@objc.net>
                 2009 Markus Hitter <mah@jump-ing.de>

Permission is hereby granted, free of charge, to any person obtaining a copy of this software and associated documentation files (the "Software"), to deal in the Software without restriction, including without limitation the rights to use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of the Software, and to permit persons to whom the Software is furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE. */

#import <AppKit/NSStringDrawer.h>
#import <AppKit/NSTextStorage.h>
#import <AppKit/NSLayoutManager.h>
#import <AppKit/NSTextContainer.h>
#import <AppKit/NSStringDrawing.h>
#import <AppKit/NSAttributedString.h>
#import <AppKit/NSParagraphStyle.h>
#import <AppKit/NSView.h>
#import <AppKit/NSGraphicsContextFunctions.h>
#import <ApplicationServices/ApplicationServices.h>

const float NSStringDrawerLargeDimension=1000000.;

@implementation NSStringDrawer

+(NSStringDrawer *)sharedStringDrawer {
   return NSThreadSharedInstance(@"NSStringDrawer");
}

-(NSStringDrawer *)init {
   self=[super init];
   if (self!=nil) {
    _textStorage=[NSTextStorage new];
    _layoutManager=[NSLayoutManager new];
    _textContainer=[[NSTextContainer alloc] init];
    [_textStorage addLayoutManager:_layoutManager];
    [_layoutManager addTextContainer:_textContainer];
   }
   return self;
}

// A view redraws the same labels every time it is drawn, and each draw was a whole text layout. The last
// ones are kept laid out, found by their text, attributes and container size.
#define LAID_OUT 128
#define LAID_OUT_LENGTH 256

// the attributes as a key: nil when something in them may change behind the key, or draws more than text
static NSDictionary *keyAttributes(NSDictionary *attributes) {
   NSParagraphStyle *style=[attributes objectForKey:NSParagraphStyleAttributeName];
   NSUInteger known=([attributes objectForKey:NSFontAttributeName]!=nil)+([attributes objectForKey:NSForegroundColorAttributeName]!=nil)+(style!=nil);
   NSMutableDictionary *result;

   if([attributes count]!=known)
    return nil;
   if(attributes==nil)
    return [NSDictionary dictionary];
   result=[[attributes mutableCopy] autorelease];
   // a mutable paragraph style is changed in place by its owner
   if(style!=nil)
    [result setObject:[[style copy] autorelease] forKey:NSParagraphStyleAttributeName];
   return result;
}

// the drawer holding the layout for key, and whether it still has to be given the text
-(NSStringDrawer *)_drawerForKey:(NSArray *)key hash:(NSUInteger)hash size:(NSSize)size fresh:(BOOL *)fresh {
   NSUInteger slot=(hash^((NSUInteger)size.width*31)^((NSUInteger)size.height*131))%LAID_OUT;

   if(_laidOut==NULL){
    _laidOut=calloc(LAID_OUT,sizeof(*_laidOut));
    _laidOutKeys=calloc(LAID_OUT,sizeof(*_laidOutKeys));
   }
   if(_laidOut[slot]==nil)
    _laidOut[slot]=[NSStringDrawer new];
   *fresh=![_laidOutKeys[slot] isEqual:key];
   if(*fresh){
    [_laidOutKeys[slot] release];
    _laidOutKeys[slot]=[key retain];
   }
   return _laidOut[slot];
}

-(void)_setString:(NSString *)string attributes:(NSDictionary *)attributes size:(NSSize)size {
   [_textContainer setContainerSize:size];
   [_textStorage beginEditing];
   [_textStorage replaceCharactersInRange:NSMakeRange(0,[_textStorage length]) withString:string];
   [_textStorage setAttributes:attributes range:NSMakeRange(0,[_textStorage length])];
   [_textStorage endEditing];
}

// a drawer with string laid out in a container of size
-(NSStringDrawer *)_drawerForString:(NSString *)string attributes:(NSDictionary *)attributes size:(NSSize)size {
   NSDictionary *kept=[string length]<=LAID_OUT_LENGTH?keyAttributes(attributes):nil;
   NSStringDrawer *drawer=self;
   BOOL fresh=YES;

   if(kept!=nil){
    NSArray *key=[NSArray arrayWithObjects:[[string copy] autorelease],kept,[NSValue valueWithSize:size],nil];
    drawer=[self _drawerForKey:key hash:[string hash] size:size fresh:&fresh];
   }
   if(fresh)
    [drawer _setString:string attributes:attributes size:size];
   return drawer;
}

// the same for an attributed string, keyed by its text and its runs
-(NSStringDrawer *)_drawerForAttributedString:(NSAttributedString *)astring size:(NSSize)size {
   NSUInteger length=[astring length],at=0;
   NSStringDrawer *drawer=self;
   BOOL fresh=YES;

   if(length>0 && length<=LAID_OUT_LENGTH){
    NSMutableArray *key=[NSMutableArray arrayWithObjects:[[[astring string] copy] autorelease],[NSValue valueWithSize:size],nil];

    while(at<length){
     NSRange run;
     NSDictionary *kept=keyAttributes([astring attributesAtIndex:at effectiveRange:&run]);

     if(kept==nil)
      break;
     [key addObject:[NSValue valueWithRange:run]];
     [key addObject:kept];
     at=NSMaxRange(run);
    }
    if(at>=length)
     drawer=[self _drawerForKey:key hash:[[astring string] hash] size:size fresh:&fresh];
   }
   if(fresh){
    [drawer->_textContainer setContainerSize:size];
    [drawer->_textStorage setAttributedString:astring];
   }
   return drawer;
}

-(void)_drawAtPoint:(NSPoint)point {
   NSRange glyphRange=[_layoutManager glyphRangeForTextContainer:_textContainer];

   [_layoutManager drawBackgroundForGlyphRange:glyphRange atPoint:point];
   [_layoutManager drawGlyphsForGlyphRange:glyphRange atPoint:point];
}

-(void)dealloc {
   for(int i=0;_laidOut!=NULL && i<LAID_OUT;i++){
    [_laidOut[i] release];
    [_laidOutKeys[i] release];
   }
   free(_laidOut);
   free(_laidOutKeys);
   [_textStorage release];
   [_layoutManager release];
   [_textContainer release];
   [super dealloc];
}

-(NSSize)sizeOfString:(NSString *)string withAttributes:(NSDictionary *)attributes  inSize:(NSSize)maxSize {
   if(maxSize.width==NSZeroSize.width && maxSize.height==NSZeroSize.height)
    maxSize=NSMakeSize(NSStringDrawerLargeDimension,NSStringDrawerLargeDimension);
   [_textContainer setContainerSize:maxSize];
   [_textStorage beginEditing];
   [_textStorage replaceCharactersInRange:NSMakeRange(0,[_textStorage length]) withString:string];
   [_textStorage setAttributes:attributes range:NSMakeRange(0,[_textStorage length])];
   [_textStorage endEditing];
   return [_layoutManager usedRectForTextContainer:_textContainer].size;
}

-(void)drawString:(NSString *)string withAttributes:(NSDictionary *)attributes inRect:(NSRect)rect {
   [[self _drawerForString:string attributes:attributes size:rect.size] _drawAtPoint:rect.origin];
}

-(void)drawString:(NSString *)string withAttributes:(NSDictionary *)attributes atPoint:(NSPoint)point inSize:(NSSize)maxSize {
   if(maxSize.width==NSZeroSize.width && maxSize.height==NSZeroSize.height)
    maxSize=NSMakeSize(NSStringDrawerLargeDimension,NSStringDrawerLargeDimension);
   [[self _drawerForString:string attributes:attributes size:maxSize] _drawAtPoint:point];
}

-(NSSize)sizeOfAttributedString:(NSAttributedString *)astring inSize:(NSSize)maxSize {
   if(maxSize.width==NSZeroSize.width && maxSize.height==NSZeroSize.height)
    maxSize=NSMakeSize(NSStringDrawerLargeDimension,NSStringDrawerLargeDimension);
   [_textContainer setContainerSize:maxSize];
   [_textStorage setAttributedString:astring];
   return [_layoutManager usedRectForTextContainer:_textContainer].size;
}

-(void)drawAttributedString:(NSAttributedString *)astring inRect:(NSRect)rect {
   NSStringDrawer *drawer=[self _drawerForAttributedString:astring size:rect.size];
   NSRange glyphRange=[drawer->_layoutManager glyphRangeForTextContainer:drawer->_textContainer];

   // a rect shorter than one line still shows that line, clipped
   if(glyphRange.length==0 && [astring length]>0 && rect.size.height>0) {
    CGContextRef port=[[NSGraphicsContext currentContext] graphicsPort];

    [drawer->_textContainer setContainerSize:NSMakeSize(rect.size.width,NSStringDrawerLargeDimension)];
    glyphRange=[drawer->_layoutManager glyphRangeForTextContainer:drawer->_textContainer];
    glyphRange.length=NSMaxRange([drawer->_layoutManager glyphRangeForBoundingRect:NSMakeRect(0,0,rect.size.width,1) inTextContainer:drawer->_textContainer]);
    CGContextSaveGState(port);
    CGContextClipToRect(port,rect);
    [drawer->_layoutManager drawBackgroundForGlyphRange:glyphRange atPoint:rect.origin];
    [drawer->_layoutManager drawGlyphsForGlyphRange:glyphRange atPoint:rect.origin];
    CGContextRestoreGState(port);
    // back to the size it is kept under
    [drawer->_textContainer setContainerSize:rect.size];
    return;
   }
   [drawer->_layoutManager drawBackgroundForGlyphRange:glyphRange atPoint:rect.origin];
   [drawer->_layoutManager drawGlyphsForGlyphRange:glyphRange atPoint:rect.origin];
}

-(void)drawAttributedString:(NSAttributedString *)astring atPoint:(NSPoint)point inSize:(NSSize)maxSize {
   if(maxSize.width==NSZeroSize.width && maxSize.height==NSZeroSize.height)
    maxSize=NSMakeSize(NSStringDrawerLargeDimension,NSStringDrawerLargeDimension);
   [[self _drawerForAttributedString:astring size:maxSize] _drawAtPoint:point];
}

@end

@implementation NSString(NSStringDrawer)

- (void)_clipAndDrawInRect:(NSRect)rect withAttributes:(NSDictionary *)attributes truncatingTail:(BOOL)truncateTail
{
	NSAttributedString *string = [[[NSAttributedString alloc] initWithString:self attributes:attributes] autorelease];
	[string _clipAndDrawInRect:rect truncatingTail: truncateTail];
}

// Draw self in the rect, clipped - add ellipsis if needed 
-(void)_clipAndDrawInRect:(NSRect)rect withAttributes:(NSDictionary *)attributes {
	[self _clipAndDrawInRect: rect withAttributes: attributes truncatingTail: YES];
}

@end

@implementation NSAttributedString(NSStringDrawer)

// Draw self in the rect, clipped - add ellipsis if needed 
-(void)_clipAndDrawInRect:(NSRect)rect truncatingTail:(BOOL)truncateTail
{
   CGContextRef graphicsPort=NSCurrentGraphicsPort();
   CGContextSaveGState(graphicsPort);
   CGContextClipToRect(graphicsPort,rect);
	
	// In a perfect world, we could use the NSLineBreakByTruncatingTail attribute, but that's not supported for now
	// by Cocotron
	NSAttributedString *string = self; 
	NSSize size = [string size];
	if (truncateTail && size.width > rect.size.width && [string length]) {
		// Create a "..." attributed string with the attributes of the last char of this string
		NSDictionary *attributes = [string attributesAtIndex:[string length]-1 effectiveRange:NULL];
		NSAttributedString *ellipsis = [[[NSAttributedString alloc] initWithString:@"..." attributes:attributes] autorelease];
		NSAttributedString *clippedTitle = string;
		do {
			clippedTitle = [clippedTitle attributedSubstringFromRange:NSMakeRange(0,[clippedTitle length]-1)];
			NSMutableAttributedString *tmpString = [[clippedTitle mutableCopy] autorelease];
			[tmpString appendAttributedString:ellipsis];
			string = tmpString;
			size = [string size];
		} while ([clippedTitle length] && size.width > rect.size.width);
	}
	[[NSStringDrawer sharedStringDrawer] drawAttributedString:string inRect:rect];
   CGContextRestoreGState(graphicsPort);
}

-(void)_clipAndDrawInRect:(NSRect)rect
{
	[self _clipAndDrawInRect: rect truncatingTail: YES];
}

@end
