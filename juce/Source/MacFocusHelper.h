#pragma once

/*
 * WebView 键盘焦点控制。
 *
 * 问题：在 AU/VST3 里 WKWebView 一旦拿到键盘事件，就会吃掉空格，
 * DAW 的 transport（空格播放/停止）收不到。光靠"让出焦点"不可靠——
 * AppKit 会在任意鼠标事件后重新把 WKWebView 设为 first responder。
 *
 * 方案：只做 firstResponder 让出/获取，不使用 Objective-C runtime 方法替换。
 * 空格由 WebKit 与宿主的自然响应链处理；前端只在输入框打字时才声明 wantKeys。
 * nativeViewHandle 传的是 WebBrowserComponent peer 的原生 NSView。
 * 非 Mac 平台是空实现。
 */
void lattisuYieldKeyboardFocus (void* nativeViewHandle);
void lattisuGrabKeyboardFocus (void* nativeViewHandle);

/* 由原生 editor 每帧同步：true=前端正在文本框打字（放行键盘），false=拦空格 */
void lattisuSetWantKeys (bool want);
