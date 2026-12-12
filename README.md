# Lattisu

Lattisu是一款基于 JUCE 8 的声码器插件，0.99 Beta。
支持 macOS（AU / VST3 / Standalone）和 Windows（VST3 / Standalone）。

## 安装
把插件文件放进系统插件目录，重启宿主。
详细步骤见安装包里的说明文件。

## 源码构建
需要 CMake 3.22+ 和 JUCE 8.0.4：
cmake -S juce -B juce/build -DJUCE_PATH=/path/to/JUCE-8.0.4
cmake --build juce/build --config Release

## 协议
AGPL-3.0，见 LICENSE。第三方授权见 NOTICE。

---

# Lattisu

Lattisu is a vocoder plugin built with JUCE 8, version 0.99 Beta.
Available for macOS (AU / VST3 / Standalone) and Windows (VST3 / Standalone).

## Install
Place the plugin files in your system plugin folder, then restart your DAW.
See the instructions in the installer package for details.

## Build from source
Requires CMake 3.22+ and JUCE 8.0.4:
cmake -S juce -B juce/build -DJUCE_PATH=/path/to/JUCE-8.0.4
cmake --build juce/build --config Release

## License
AGPL-3.0. See LICENSE. Third-party attributions are in NOTICE.
