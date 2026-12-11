cmake_minimum_required(VERSION 3.22)

# OBJCXX 只给 Apple 平台开：只有 MacFolderOpener.mm 需要它，Windows 的 MSVC 不认这门语言
if(APPLE)
    project(LucidVocoder VERSION 0.99 LANGUAGES C CXX OBJCXX)
else()
    project(LucidVocoder VERSION 0.99 LANGUAGES C CXX)
endif()

set(CMAKE_CXX_STANDARD 17)
if(APPLE)
    set(CMAKE_OSX_DEPLOYMENT_TARGET "12.0" CACHE STRING "" FORCE)
endif()

# JUCE 路径：默认本机那份（Mac 原样）；云端或从别处构建时可用 -DJUCE_PATH=... 覆盖
if(NOT DEFINED JUCE_PATH)
    set(JUCE_PATH "/Users/a123/JUCE-8.0.4")
endif()
add_subdirectory("${JUCE_PATH}" JUCE)

# AU 是 Apple 专属格式；Windows 上只编 VST3 + Standalone
if(APPLE)
    set(LATTISU_FORMATS AU VST3 Standalone)
    set(LATTISU_COPY_AFTER TRUE)   # Mac 原样：构建后覆盖本机安装
else()
    set(LATTISU_FORMATS VST3 Standalone)
    set(LATTISU_COPY_AFTER FALSE)  # 云端无系统插件目录可复制，产物走 artifact
endif()

juce_add_plugin(LucidVocoder
    COMPANY_NAME "LUMISUMI"
    BUNDLE_ID "com.lumisumi.lattisu"
    IS_SYNTH FALSE
    NEEDS_MIDI_INPUT FALSE
    NEEDS_MIDI_OUTPUT FALSE
    IS_MIDI_EFFECT FALSE
    COPY_PLUGIN_AFTER_BUILD ${LATTISU_COPY_AFTER}
    PLUGIN_MANUFACTURER_CODE LmSm
    PLUGIN_CODE Ltts
    FORMATS ${LATTISU_FORMATS}
    PRODUCT_NAME "Lattisu")

juce_generate_juce_header(LucidVocoder)

# 改了 ../index.html 后自动重跑 configure，否则打包进去的还是旧页面
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/../index.html")

# UI：把 ../index.html 复制进来打包成二进制资源（打包后插件不依赖外部文件）
file(COPY "${CMAKE_CURRENT_SOURCE_DIR}/../index.html"
     DESTINATION "${CMAKE_CURRENT_SOURCE_DIR}/Resources")

juce_add_binary_data(LucidUI
    SOURCES Resources/index.html
    HEADER_NAME BinaryData.h
    NAMESPACE LucidUI)

target_sources(LucidVocoder PRIVATE
    Source/PluginProcessor.cpp
    Source/PluginEditor.cpp
    Source/VocoderEngine.cpp)

# AppKit 打开 Finder 的实现只在 Mac 编；Windows 走 PluginEditor 里的跨平台兜底
if(APPLE)
    target_sources(LucidVocoder PRIVATE Source/MacFolderOpener.mm)
endif()

target_compile_definitions(LucidVocoder PUBLIC
    JUCE_WEB_BROWSER=1
    JUCE_USE_CURL=0
    JUCE_DISPLAY_SPLASH_SCREEN=0
    JUCE_REPORT_APP_USAGE=0
    JUCE_MODAL_LOOPS_PERMITTED=0)

target_include_directories(LucidVocoder PRIVATE Source)

target_link_libraries(LucidVocoder
    PRIVATE
        juce::juce_audio_utils
        juce::juce_dsp
        LucidUI
    PUBLIC
        juce::juce_recommended_config_flags
        juce::juce_recommended_warning_flags)

# 离线渲染验证（不参与插件打包）
juce_add_console_app(LucidRender PRODUCT_NAME "LucidRender")
target_sources(LucidRender PRIVATE
    Tools/RenderTest.cpp
    Source/VocoderEngine.cpp)
target_include_directories(LucidRender PRIVATE Source)
target_compile_definitions(LucidRender PRIVATE
    JUCE_USE_CURL=0
    JUCE_DISPLAY_SPLASH_SCREEN=0)
target_link_libraries(LucidRender
    PRIVATE
        juce::juce_audio_formats
        juce::juce_dsp
    PUBLIC
        juce::juce_recommended_config_flags
        juce::juce_recommended_warning_flags)
