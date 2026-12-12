#include "MacFocusHelper.h"
#include <juce_core/juce_core.h>

#if ! JUCE_MAC
void lattisuYieldKeyboardFocus (void*)
{
    /* Windows 上 WebView2 不占用宿主 transport 快捷键，无需交出焦点 */
}

void lattisuGrabKeyboardFocus (void*)
{
}

void lattisuSetWantKeys (bool)
{
    /* Windows WebView2 不占宿主 transport 空格，无需拦截 */
}
#endif
