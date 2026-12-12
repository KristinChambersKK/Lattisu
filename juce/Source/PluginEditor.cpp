#include "PluginEditor.h"
#include "PluginProcessor.h"
#include "MacFocusHelper.h"
#include <BinaryData.h>

#if JUCE_MAC
/* MacFolderOpener.mm：宿主进程里直接调 AppKit 打开 Finder */
bool lattisuOpenFolderInFinder (const juce::String& path);
#endif

/* 诊断日志：宿主里的原生调用常常静默失败，记下来才能定位断在哪一步 */
static void logFolderOpen (const juce::String& line)
{
    auto logFile = juce::File::getSpecialLocation (juce::File::userApplicationDataDirectory)
                     .getChildFile ("Lattisu").getChildFile ("folder-open.log");
    logFile.appendText (juce::Time::getCurrentTime().toISO8601 (true) + "  "
                        + line + "\n", false);
}

namespace
{
juce::File presetRoot()
{
    return juce::File::getSpecialLocation (juce::File::userApplicationDataDirectory)
             .getChildFile ("Lattisu").getChildFile ("Presets");
}

juce::String safePresetName (juce::String s)
{
    s = s.trim();
    juce::String out;
    for (int i = 0; i < s.length(); ++i)
    {
        const auto c = s[i];
        const bool bad = c < 32 || c == '/' || c == '\\' || c == ':' || c == '*'
                          || c == '?' || c == '"' || c == '<' || c == '>' || c == '|';
        out += bad ? '_' : c;
    }
    if (out == "." || out == ".." || out.isEmpty())
        out = "Untitled";

    return out.substring (0, 96);
}

juce::File presetFileFor (const juce::String& name, const juce::String& folder)
{
    auto dir = presetRoot();
    if (folder.isNotEmpty())
        dir = dir.getChildFile (safePresetName (folder));

    return dir.getChildFile (safePresetName (name) + ".json");
}
}

LucidVocoderEditor::LucidVocoderEditor (LucidVocoderProcessor& p)
    : AudioProcessorEditor (&p),
      proc (p),
      web (juce::WebBrowserComponent::Options{}
                .withNativeIntegrationEnabled()
                .withResourceProvider (&LucidVocoderEditor::provideResource)
                .withEventListener ("snapshot",
                                    [this] (const juce::var& v) { proc.applySnapshot (v); })
                /* 键盘焦点采用「原生守门」：timer 每帧检查——只要前端不在文本框打字，
                   就把焦点夺回宿主，空格归 DAW transport。前端只上报 wantKeys 状态。 */
                .withEventListener ("wantKeys", [this] (const juce::var& v)
                {
                    wantKeys.store ((int) v["want"] == 1);
                    guardKeyboardFocus();
                })
                /* 双击进入输入时前端主动抢一次焦点，否则打字时焦点还在宿主手里 */
                .withEventListener ("grabFocus", [this] (const juce::var&)
                {
                    if (auto* peer = web.getPeer())
                        lattisuGrabKeyboardFocus (peer->getNativeHandle());
                })
                .withEventListener ("requestState", [this] (const juce::var&)
                {
                    web.emitEventIfBrowserIsVisible ("state", proc.makeSnapshot());
                    emitPresetFiles();
                })
                .withEventListener ("abSlots", [this] (const juce::var& v)
                {
                    proc.setABSlots (v.toString());
                })
                .withEventListener ("presetMeta", [this] (const juce::var& v)
                {
                    proc.setPresetMeta (v.toString());
                })
                .withEventListener ("openPresetFolder", [this] (const juce::var&)
                {
                    auto dir = presetRoot();
                    dir.createDirectory();
                    const auto fullPath = dir.getFullPathName();
                    logFolderOpen ("event received, path=" + fullPath +
                                   ", exists=" + (dir.isDirectory() ? "yes" : "no"));

#if JUCE_MAC
                    /* AppKit 直开 + 兜底系统 open，两条路都记进日志 */
                    bool opened = lattisuOpenFolderInFinder (fullPath);
                    logFolderOpen (juce::String ("AppKit openFile: ") + (opened ? "OK" : "FAIL"));
#else
                    /* 非 Mac 平台无 AppKit，直接用 JUCE 跨平台打开（资源管理器 / Explorer）*/
                    bool opened = false;
#endif

                    if (! opened)
                    {
                        opened = juce::Process::openDocument (fullPath, {});
                        logFolderOpen (juce::String ("Process::openDocument: ")
                                       + (opened ? "OK" : "FAIL"));
                    }
                    if (! opened)
                    {
                        dir.revealToUser();
                        logFolderOpen ("revealToUser attempted");
                    }
                    logFolderOpen (opened ? "SUCCESS" : "ALL FAILED");

                    web.emitEventIfBrowserIsVisible ("presetFolderResult",
                        juce::var (opened ? fullPath : ("FAILED:" + fullPath)));
                })
                .withEventListener ("presetWrite", [] (const juce::var& v)
                {
                    if (auto* a = v.getArray(); a != nullptr && a->size() >= 3)
                    {
                        auto f = presetFileFor (a->getUnchecked (0).toString(),
                                                a->getUnchecked (1).toString());
                        f.getParentDirectory().createDirectory();
                        f.replaceWithText (a->getUnchecked (2).toString());
                    }
                })
                .withEventListener ("presetDelete", [] (const juce::var& v)
                {
                    if (auto* a = v.getArray(); a != nullptr && a->size() >= 2)
                        presetFileFor (a->getUnchecked (0).toString(),
                                       a->getUnchecked (1).toString()).deleteFile();
                }))
{
    presetRoot().createDirectory();
    setOpaque (true);
    addAndMakeVisible (web);

    web.goToURL (juce::WebBrowserComponent::getResourceProviderRoot());

    setSize (782, 515);   /* 带矩阵占 46 px，窗口跟着长 */
    /* 允许拉伸缩放：波形区吸收多余高度，画布与 dB 刻度跟着重算 */
    setResizable (true, false);
    setResizeLimits (782, 515, 1600, 1100);

    /* 页面加载完把当前状态推给界面：曲线本身存在状态里，不推的话
       一开工程就会拿默认值把存下来的曲线覆盖掉。 */
    /* 带矩阵要跟着声音动，30 Hz 足够（再快也就是多烧一点 WebView 的合成）。
       页面不可见时停掉，宿主后台跑着不必画。 */
    startTimerHz (30);

    juce::Component::SafePointer<LucidVocoderEditor> safeThis (this);
    juce::Timer::callAfterDelay (700, [safeThis]() mutable
    {
        if (auto* ed = safeThis.getComponent())
        {
            ed->web.emitEventIfBrowserIsVisible ("state", ed->proc.makeSnapshot());
            ed->emitPresetFiles();
        }
    });
}

void LucidVocoderEditor::emitPresetFiles()
{
    juce::Array<juce::var> list;
    const auto root = presetRoot();

    for (const auto& f : root.findChildFiles (juce::File::findFiles, true, "*.json"))
    {
        auto rel = f.getRelativePathFrom (root).replaceCharacter ('\\', '/');
        const auto slash = rel.lastIndexOf ("/");
        const auto folder = slash >= 0 ? rel.substring (0, slash) : juce::String();
        const auto base = slash >= 0 ? rel.substring (slash + 1) : rel;

        auto* o = new juce::DynamicObject();
        o->setProperty ("name", base.upToLastOccurrenceOf (".json", false, true));
        o->setProperty ("folder", folder);
        o->setProperty ("state", f.loadFileAsString());
        list.add (juce::var (o));
    }

    web.emitEventIfBrowserIsVisible ("presetFiles", juce::var (list));
}

void LucidVocoderEditor::guardKeyboardFocus()
{
    /* 诊断钩子已撤掉：这里保留接口调用但不做任何焦点抢占，
       避免 WKWebView 初始化/加载期被反复改 firstResponder。 */
    lattisuSetWantKeys (wantKeys.load());
}

void LucidVocoderEditor::timerCallback()
{
    /* 焦点守门放在最前：即使 meter 无数据也不能跳过 */
    guardKeyboardFocus();

    if (! web.isVisible())
        return;

    const int n = proc.readBandMeter (meterScratch, 128);
    if (n <= 0)
        return;

    /* 紧凑串：一个 dB 值一位小数，逗号分隔。比 JSON 数组省一半字节。 */
    juce::String s;
    s.preallocateBytes ((size_t) n * 7);
    for (int b = 0; b < n; ++b)
    {
        if (b > 0) s << ',';
        s << juce::String (juce::jlimit (-90.0f, 12.0f, meterScratch[b]), 1);
    }
    web.emitEventIfBrowserIsVisible ("meters", s);
}

void LucidVocoderEditor::paint (juce::Graphics& g)
{
    g.fillAll (juce::Colour (0xff0b0c0e));
}

void LucidVocoderEditor::resized()
{
    web.setBounds (getLocalBounds());
}

std::optional<juce::WebBrowserComponent::Resource>
LucidVocoderEditor::provideResource (const juce::String& path)
{
    if (path == "/" || path == "/index.html")
    {
        std::vector<std::byte> data ((size_t) LucidUI::index_htmlSize);
        std::memcpy (data.data(), LucidUI::index_html, (size_t) LucidUI::index_htmlSize);
        return juce::WebBrowserComponent::Resource { std::move (data), juce::String ("text/html") };
    }

    return std::nullopt;
}
