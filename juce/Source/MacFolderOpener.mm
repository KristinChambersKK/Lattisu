#include <juce_core/juce_core.h>
#import <AppKit/AppKit.h>

/*
 * 在宿主进程里可靠地打开 Finder 目录。
 * JUCE 的 Process::openDocument / File::revealToUser 在 AU/VST3 宿主里
 * 常常静默返回 true 却不把 Finder 带上来，这里直接用 AppKit 打开目录。
 * 只用 NSWorkspace 自身的方法，不做任何应用激活，避免在宿主进程里抛异常。
 */
bool lattisuOpenFolderInFinder (const juce::String& path)
{
    @autoreleasepool
    {
        NSString* p = [NSString stringWithUTF8String: path.toUTF8()];
        NSWorkspace* ws = [NSWorkspace sharedWorkspace];

        /* activateWithOptions: 是 NSApplication 的方法，不属于 NSWorkspace。
           在宿主进程里调错对象会抛 NSInvalidArgumentException 直接把宿主干崩。
           这里只用 NSWorkspace 自己的两个方法，不碰应用激活。 */
        NSURL* url = [NSURL fileURLWithPath: p isDirectory: YES];
        BOOL ok = [ws openURL: url];
        if (! ok)
            ok = [ws selectFile: nil inFileViewerRootedAtPath: p];

        return ok == YES;
    }
}
