#include "MacFocusHelper.h"

#include <juce_core/juce_core.h>
#import <AppKit/AppKit.h>

/* 安全版：不做任何 Objective-C 方法替换，不碰 NSApplication / NSWindow /
   WebKit 私有类。只按前端状态让出或获取 WebView 的键盘焦点。 */
static BOOL isDescendant (NSView* view, NSView* ancestor)
{
    for (NSView* v = view; v != nil; v = [v superview])
        if (v == ancestor)
            return YES;
    return NO;
}

void lattisuSetWantKeys (bool)
{
    /* 原生层不拦键，空格完全交给 WebKit / 宿主的自然响应链。 */
}

void lattisuYieldKeyboardFocus (void* nativeViewHandle)
{
    if (nativeViewHandle == nullptr)
        return;

    @autoreleasepool
    {
        NSView* view = static_cast<NSView*> (nativeViewHandle);
        NSWindow* window = [view window];
        if (window == nil)
            return;

        id first = [window firstResponder];
        if ([first isKindOfClass: [NSView class]] && isDescendant ((NSView*) first, view))
            [window makeFirstResponder: nil];
    }
}

void lattisuGrabKeyboardFocus (void* nativeViewHandle)
{
    if (nativeViewHandle == nullptr)
        return;

    @autoreleasepool
    {
        NSView* view = static_cast<NSView*> (nativeViewHandle);
        NSWindow* window = [view window];
        if (window != nil && [window firstResponder] != view)
            [window makeFirstResponder: view];
    }
}
