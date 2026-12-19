// 版本号单一出处:PrintVersion/--help/横幅、WebFetch 的 User-Agent、
// 更新检查都用这一份,别处不许再抄写一遍字符串字面量。
// 发布流水线构建预发布标签(如 v0.26.283-beta.3)时由 CMake 注入
// LUBANCODE_BUILD_VERSION,让启动横幅、--version 与更新检查原样展示完整预发布后缀;
// 常规源码构建未注入时沿用下方基础版本。

#pragma once

#include <string_view>

namespace lubancode::app {

#ifdef LUBANCODE_BUILD_VERSION
inline constexpr std::string_view kVersion = LUBANCODE_BUILD_VERSION;
#else
inline constexpr std::string_view kVersion = "0.26.283";
#endif

}  // namespace lubancode::app
