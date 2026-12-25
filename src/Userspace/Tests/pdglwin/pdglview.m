// SPDX-License-Identifier: MIT
// pdglview: the same turning triangle in an NSOpenGLView, drawn with desktop GL through CGL
// pdglview [width height [seconds]] [layer]: 640 480 and no end, with layer the view is backed by a CALayer
#import <AppKit/AppKit.h>
#import <OpenGL/gl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static double seconds;

@interface PDGLView : NSOpenGLView {
	NSTimeInterval _began, _since;
	unsigned _frames, _total;
}
@end

@implementation PDGLView

- (void)drawRect:(NSRect)dirty
{
	NSTimeInterval now = [NSDate timeIntervalSinceReferenceDate];
	NSRect b = [self bounds];

	[[self openGLContext] makeCurrentContext];
	if (_total == 0) {
		_began = _since = now;
		printf("pdglview: GL_RENDERER %s\npdglview: GL_VERSION %s\n", glGetString(GL_RENDERER), glGetString(GL_VERSION));
	}
	glViewport(0, 0, (GLsizei)b.size.width, (GLsizei)b.size.height);
	glClearColor(0.05f, 0.1f, 0.35f, 1);
	glClear(GL_COLOR_BUFFER_BIT);
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
	glRotatef((float)(now - _began) * 57.3f, 0, 0, 1);
	glBegin(GL_TRIANGLES);
	glColor3f(1, 0, 0);
	glVertex2f(-0.6f, -0.5f);
	glColor3f(0, 1, 0);
	glVertex2f(0.6f, -0.5f);
	glColor3f(1, 1, 0);
	glVertex2f(0, 0.7f);
	glEnd();
	[[self openGLContext] flushBuffer];
	_frames++;
	_total++;
	if (now - _since >= 5) {
		printf("pdglview: %.0fx%.0f, %.1f frames a second\n", b.size.width, b.size.height, _frames / (now - _since));
		_since = now;
		_frames = 0;
	}
	if (seconds > 0 && now - _began >= seconds) {
		printf("pdglview: %u frames in %.1f s, glGetError 0x%x\n", _total, now - _began, glGetError());
		exit(0);
	}
}

- (void)step
{
	[self setNeedsDisplay:YES];
}

@end

int main(int argc, char **argv)
{
	@autoreleasepool {
		BOOL layer = argc > 1 && !strcmp(argv[argc - 1], "layer");

		if (layer)
			argc--;
		NSRect frame = NSMakeRect(0, 0, argc > 2 ? atoi(argv[1]) : 640, argc > 2 ? atoi(argv[2]) : 480);
		seconds = argc > 3 ? atof(argv[3]) : 0;
		setvbuf(stdout, NULL, _IOLBF, 0);

		[NSApplication sharedApplication];
		[NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
		NSWindow *window = [[NSWindow alloc] initWithContentRect:NSOffsetRect(frame, 900, 300)
		                                               styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable
		                                                 backing:NSBackingStoreBuffered
		                                                   defer:NO];
		NSOpenGLPixelFormatAttribute attributes[] = { NSOpenGLPFADoubleBuffer, NSOpenGLPFAColorSize, 24, 0 };
		NSOpenGLPixelFormat *format = [[NSOpenGLPixelFormat alloc] initWithAttributes:attributes];
		PDGLView *view = [[PDGLView alloc] initWithFrame:frame pixelFormat:format];

		[window setTitle:@"pdglview"];
		if (layer)
			[view setWantsLayer:YES];
		[window setContentView:view];
		[window makeKeyAndOrderFront:nil];
		[NSApp activateIgnoringOtherApps:YES];
		[NSTimer scheduledTimerWithTimeInterval:1.0 / 60 target:view selector:@selector(step) userInfo:nil repeats:YES];
		[NSApp run];
	}
	return 0;
}
