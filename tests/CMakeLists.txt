# One testing-only, standard-library executable serves CLI-only, SDK-only and
# combined fixtures. No library links or install rule belong to this target.
add_executable(lubancore_command_limits_probe support/command_limits_probe.cpp)
target_compile_features(lubancore_command_limits_probe PRIVATE cxx_std_23)
set_target_properties(lubancore_command_limits_probe PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
if(MSVC)
  set_property(TARGET lubancore_command_limits_probe PROPERTY
    MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")
endif()

# Production numeric/material normalization with a child-only failing allocator.
# Link actual runtime utilities; do not link a host or install this probe.
add_executable(lubancore_usage_numeric_fault_probe
  support/usage_numeric_fault_probe.cpp)
target_link_libraries(lubancore_usage_numeric_fault_probe PRIVATE
  lubancode_runtime nlohmann_json::nlohmann_json)
target_include_directories(lubancore_usage_numeric_fault_probe PRIVATE
  "${CMAKE_SOURCE_DIR}/src" "${CMAKE_SOURCE_DIR}/include")
target_compile_features(lubancore_usage_numeric_fault_probe PRIVATE cxx_std_23)
set_target_properties(lubancore_usage_numeric_fault_probe PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
if(MSVC)
  set_property(TARGET lubancore_usage_numeric_fault_probe PROPERTY
    MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")
endif()

if(NOT LUBANCODE_BUILD_CLI)
  if(LUBANCODE_BUILD_SDK)
    include("${CMAKE_SOURCE_DIR}/cmake/LubanCoreTests.cmake")
  endif()
  return()
endif()

# 测试源码按“种类/领域”落位。目录便是清单：添一册 test_*.cpp，
# CMake 会自动编进总测试二进制，并另登一条可单跑的 CTest。
file(GLOB_RECURSE LUBANCODE_TEST_SOURCES CONFIGURE_DEPENDS
  "${CMAKE_CURRENT_SOURCE_DIR}/unit/*/test_*.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/integration/*/test_*.cpp")
list(SORT LUBANCODE_TEST_SOURCES)
if(NOT LUBANCODE_BUILD_SDK)
  list(FILTER LUBANCODE_TEST_SOURCES EXCLUDE REGEX "/(unit|integration)/sdk/")
endif()
# This source gets its own CLI-only executable below. Keep the Runner client
# edge out of the App/SDK aggregate, including when both hosts are enabled.
list(FILTER LUBANCODE_TEST_SOURCES EXCLUDE REGEX "/unit/job_runner/test_runner_release_diagnostic\\.cpp$")

# glob 兜底(2026-08-28):examples 域的册在主树 configure 偶发漏收
# (同 cmake 同 pattern 的独立项目能收,工头 worktree 也能收;增量与全新
# cache 均现)。显式补齐,漏收时打日志留痕。
list(FIND LUBANCODE_TEST_SOURCES
     "${CMAKE_CURRENT_SOURCE_DIR}/integration/examples/test_gui_agent_example.cpp" _gui_example_idx)
if(_gui_example_idx EQUAL -1)
  list(APPEND LUBANCODE_TEST_SOURCES
       "${CMAKE_CURRENT_SOURCE_DIR}/integration/examples/test_gui_agent_example.cpp")
  message(STATUS "tests: glob 漏收 examples 册,已显式补上")
endif()

if(NOT LUBANCODE_TEST_SOURCES)
  message(FATAL_ERROR "tests/unit 与 tests/integration 下没有测试源码")
endif()

# 根目录不许再堆散装测试；新文件必须先选 unit/integration，再选领域。
file(GLOB LUBANCODE_UNCLASSIFIED_TESTS CONFIGURE_DEPENDS
  "${CMAKE_CURRENT_SOURCE_DIR}/test_*.cpp")
if(LUBANCODE_UNCLASSIFIED_TESTS)
  message(FATAL_ERROR
    "发现未分类测试，请移入 unit/<领域> 或 integration/<领域>: "
    "${LUBANCODE_UNCLASSIFIED_TESTS}")
endif()

set(LUBANCODE_TEST_DOMAIN_FILTER "" CACHE STRING
    "可选测试域白名单(逗号或分号分隔 kind/domain,如 unit/agent,unit/runtime);留空编全量")
string(REPLACE "," ";" _lubancode_domain_filter "${LUBANCODE_TEST_DOMAIN_FILTER}")

set(LUBANCODE_SELECTED_TEST_SOURCES)
set(LUBANCODE_TEST_ENTRIES)
set(LUBANCODE_TEST_BASENAMES)
foreach(test_source IN LISTS LUBANCODE_TEST_SOURCES)
  file(RELATIVE_PATH test_relative "${CMAKE_CURRENT_SOURCE_DIR}" "${test_source}")
  string(REPLACE "\\" "/" test_relative "${test_relative}")
  if(NOT test_relative MATCHES
      "^(unit|integration)/([^/]+)/test_([A-Za-z0-9_]+)\\.cpp$")
    message(FATAL_ERROR
      "测试路径不合规，须是 unit|integration/<领域>/test_<名字>.cpp: "
      "${test_relative}")
  endif()

  set(test_kind "${CMAKE_MATCH_1}")
  set(test_domain "${CMAKE_MATCH_2}")
  set(test_stem "${CMAKE_MATCH_3}")
  get_filename_component(test_basename "${test_source}" NAME)

  # doctest 的 --source-file 按文件名筛。重名会让两册一同被拉起，故明令禁止。
  list(FIND LUBANCODE_TEST_BASENAMES "${test_basename}" duplicate_index)
  if(NOT duplicate_index EQUAL -1)
    message(FATAL_ERROR "测试文件重名，无法单册筛选: ${test_basename}")
  endif()
  list(APPEND LUBANCODE_TEST_BASENAMES "${test_basename}")

  if(_lubancode_domain_filter)
    list(FIND _lubancode_domain_filter "${test_kind}/${test_domain}" _domain_idx)
    if(_domain_idx EQUAL -1)
      continue()
    endif()
  endif()

  list(APPEND LUBANCODE_SELECTED_TEST_SOURCES "${test_source}")
  list(APPEND LUBANCODE_TEST_ENTRIES
    "${test_kind}|${test_domain}|${test_stem}|${test_basename}")
endforeach()

if(NOT LUBANCODE_SELECTED_TEST_SOURCES)
  message(FATAL_ERROR
    "LUBANCODE_TEST_DOMAIN_FILTER(${LUBANCODE_TEST_DOMAIN_FILTER}) 未命中任何测试册")
endif()

list(LENGTH LUBANCODE_SELECTED_TEST_SOURCES LUBANCODE_TEST_SOURCE_COUNT)
message(STATUS "lubancode: 收录 ${LUBANCODE_TEST_SOURCE_COUNT} 册测试")

set(LUBANCODE_TEST_COMPILE_SOURCES "${LUBANCODE_TEST_SOURCES}")
if(LUBANCODE_ASAN_TEST_PROFILE)
  include("${CMAKE_SOURCE_DIR}/cmake/LubanCodeAsanTests.cmake")
endif()

add_executable(lubancode_tests
  support/main.cpp
  support/api_fixture.cpp
  # Lua 受控 HTTP 单·阶段 2:本机回环假 HTTP 服务(§13.3 假服务矩阵)。
  support/fake_http_server.cpp
  # QQ 机器人接入单 Q1:本机回环 mock WebSocket 服务端(明文与 mbedTLS
  # 自签两路),供 src/channel/transport 的 WS 客户端/TLS 测试与
  # src/channel/qq 的网关/适配器测试共用。
  support/mock_ws_server.cpp
  # 工业化多协议接入单 P1:交互式子进程夹具(真进程 stdio 协议冒烟——
  # 发一行、等事件、再发一行,保住写端不被 EOF 提前收线)。
  support/interactive_process.cpp
  # 多渠道消息接入单阶段 1:纯内存 Channel Bridge v1 假 sidecar,供
  # tests/unit/channel 冒烟测试与未来真渠道适配器 conformance suite 复用。
  support/fake_channel_sidecar.cpp
  ${LUBANCODE_TEST_COMPILE_SOURCES}
)
target_link_libraries(lubancode_tests PRIVATE lubancode_app doctest::doctest)
add_dependencies(lubancode_tests lubancore_usage_numeric_fault_probe)
target_compile_definitions(lubancode_tests PRIVATE
  LUBANCORE_TEST_USAGE_NUMERIC_FAULT_PROBE="$<TARGET_FILE:lubancore_usage_numeric_fault_probe>")
target_compile_definitions(lubancode_tests PRIVATE
  LUBANCORE_TEST_COMMAND_LIMITS_PROBE="$<TARGET_FILE:lubancore_command_limits_probe>")
add_dependencies(lubancode_tests lubancore_command_limits_probe)
if(TARGET luban_job_runner_client)
  # Use the same production Process owner without adding its platform objects
  # to the App/SDK aggregate. SDK-only and Runner-only return before this block.
  add_executable(luban_runner_release_tests
    support/main.cpp
    unit/job_runner/test_runner_release_diagnostic.cpp)
  target_link_libraries(luban_runner_release_tests PRIVATE luban_job_runner_client doctest::doctest)
  target_compile_features(luban_runner_release_tests PRIVATE cxx_std_23)
  add_test(NAME unit.job_runner.runner_release_diagnostic
    COMMAND luban_runner_release_tests "--source-file=*test_runner_release_diagnostic.cpp")
  set_tests_properties(unit.job_runner.runner_release_diagnostic PROPERTIES
    LABELS "unit;job_runner;unit.job_runner" TIMEOUT 180
    ENVIRONMENT "LUBANCODE_TRAJECTORY_V3_NEW_SESSIONS=0")
endif()
if(LUBANCODE_BUILD_SDK)
  target_link_libraries(lubancode_tests PRIVATE lubancore_sdk)
  target_compile_definitions(lubancode_tests PRIVATE LUBANCORE_TEST_MODEL_SAMPLING=1)
  # Scoped pending/reference tests call private implementation symbols. Compile
  # the real source locally rather than exporting a new private SDK DLL ABI.
  target_sources(lubancode_tests PRIVATE "${CMAKE_SOURCE_DIR}/src/sdk/approval.cpp")
  target_sources(lubancode_tests PRIVATE "${CMAKE_SOURCE_DIR}/src/sdk/memory.cpp")
  target_sources(lubancode_tests PRIVATE "${CMAKE_SOURCE_DIR}/src/sdk/action_dispatch.cpp")
  target_sources(lubancode_tests PRIVATE "${CMAKE_SOURCE_DIR}/src/sdk/operation_ledger.cpp")
  target_sources(lubancode_tests PRIVATE "${CMAKE_SOURCE_DIR}/src/sdk/job_operations.cpp")
  target_sources(lubancode_tests PRIVATE "${CMAKE_SOURCE_DIR}/src/sdk/adapters.cpp")
  target_sources(lubancode_tests PRIVATE "${CMAKE_SOURCE_DIR}/src/sdk/command_jobs.cpp")
  target_sources(lubancode_tests PRIVATE "${CMAKE_SOURCE_DIR}/src/sdk/command_jobs_opening.cpp")
  target_sources(lubancode_tests PRIVATE "${CMAKE_SOURCE_DIR}/src/sdk/named_results.cpp")
  if(WIN32)
    add_custom_command(TARGET lubancode_tests POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E copy_if_different
        $<TARGET_RUNTIME_DLLS:lubancode_tests> $<TARGET_FILE_DIR:lubancode_tests>
      COMMAND_EXPAND_LISTS)
  endif()
endif()
# QQ 机器人接入单 Q1:mock WS/TLS 服务端夹具直接用 mbedTLS(服务端握手与
# 自签证书生成),engine 对 mbedtls 是 PRIVATE 链,这里显式补上(include
# 路径随 target 的 PUBLIC usage 递)。
target_link_libraries(lubancode_tests PRIVATE mbedtls)
# 更新器 C++ 化批一第③单:miniz 冒烟册(tests/unit/updater)直接用
# mz_zip_writer/mz_zip_reader 造一枚 zip 再读回——updater 对 miniz 是
# PRIVATE 链,这里照 mbedTLS 的先例显式补上。
target_link_libraries(lubancode_tests PRIVATE miniz)
# 批二余款:测试共用的回合事件录音器(Callbacks 显示回调退役,观察点
# 改吃事件流)住 support/。
target_include_directories(lubancode_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/support)
# 依赖守门(显示系统剥离单第八步):测试要现扫源码树,把源码根递进去。
target_compile_definitions(lubancode_tests PRIVATE
  LUBANCODE_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/..")
target_compile_features(lubancode_tests PRIVATE cxx_std_23)
_lubancode_apply_pch(lubancode_tests "${CMAKE_CURRENT_SOURCE_DIR}/support/pch.hpp")
# main.cpp 须在包含 doctest 之前定义 DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN；
# SKIP_PRECOMPILE_HEADERS 管得了 PCH，但 LUBANCODE_ENABLE_PCH=OFF 时 _lubancode_apply_pch
# 走 /FI / -include 强插 pch.hpp，因此必须在编译命令行上同步定义宏，否则会缺 _main 与 doctest 实现符号。
set_source_files_properties(support/main.cpp PROPERTIES
  SKIP_PRECOMPILE_HEADERS ON
  COMPILE_DEFINITIONS DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN)
if(MSVC AND CMAKE_GENERATOR MATCHES "^Visual Studio" AND NOT CMAKE_CXX_COMPILER_LAUNCHER)
  target_compile_options(lubancode_tests PRIVATE /MP /FS)
endif()

function(_lubancode_domain_selected out_var)
  if(NOT _lubancode_domain_filter)
    set(${out_var} TRUE PARENT_SCOPE)
    return()
  endif()
  foreach(dom IN LISTS ARGN)
    list(FIND _lubancode_domain_filter "${dom}" _idx)
    if(NOT _idx EQUAL -1)
      set(${out_var} TRUE PARENT_SCOPE)
      return()
    endif()
  endforeach()
  set(${out_var} FALSE PARENT_SCOPE)
endfunction()

# M11:test_network_timeout.cpp 手写了个原始 socket 假服务器(模拟连不上/
# 半路断流),要链 Winsock。
if(WIN32)
  target_link_libraries(lubancode_tests PRIVATE ws2_32)
endif()

# M8:真实 Python 夹具(mcp_test_server.py)测试要知道 tests/fixtures/ 的绝对
# 路径——ctest 跑的时候工作目录不一定是 tests/ 源码目录,不能瞎猜相对路径。
target_compile_definitions(lubancode_tests PRIVATE
  LUBANCODE_TEST_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/fixtures"
  LUBANCODE_TEST_OFFICIAL_SKILLS_DIR="${CMAKE_SOURCE_DIR}/skills"
  LUBANCODE_TEST_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
  # app-server 冒烟(阶段 4):真进程测试要找到 build 树里的主程序。
  LUBANCODE_BINARY_DIR="${CMAKE_BINARY_DIR}")

# M7 起家,plugins 单第 5 步起三平台:真库加载测试的靶子——示例插件
# hello_plugin(直接编 examples/ 里那份源码,顺带验证示例真的能编)+
# abi_tag 填错的 bad_version_plugin。两个库落在同一个输出目录,目录路径
# 喂给测试(LUBANCODE_TEST_PLUGIN_DIR),PluginHost::LoadDirectory 真扫
# 真载。CI 的 windows/ubuntu/macos 三条腿各真编各平台的产物。
_lubancode_domain_selected(_need_plugins_fixture integration/plugins)
if(NOT _need_plugins_fixture)
  set(_plugins_exclude EXCLUDE_FROM_ALL)
else()
  set(_plugins_exclude "")
endif()
add_library(hello_plugin_fixture SHARED ${_plugins_exclude}
  ${CMAKE_SOURCE_DIR}/examples/plugins/hello_plugin/hello_plugin.c)
target_include_directories(hello_plugin_fixture PRIVATE ${CMAKE_SOURCE_DIR}/include)
if(WIN32)
  set_target_properties(hello_plugin_fixture PROPERTIES OUTPUT_NAME hello_plugin PREFIX "")
endif()

add_library(bad_version_plugin SHARED ${_plugins_exclude} fixtures/bad_version_plugin.c)
target_include_directories(bad_version_plugin PRIVATE ${CMAKE_SOURCE_DIR}/include)
if(WIN32)
  set_target_properties(bad_version_plugin PROPERTIES PREFIX "")
endif()

if(_need_plugins_fixture)
  add_dependencies(lubancode_tests hello_plugin_fixture bad_version_plugin)
endif()
target_compile_definitions(lubancode_tests PRIVATE
  LUBANCODE_TEST_PLUGIN_DIR="$<TARGET_FILE_DIR:hello_plugin_fixture>")

# ---- ripgrep 迁移单 P0-4/P0-5:流式 runner 的两只夹具 ----------------------
#
# 1) fake_ripgrep:跨平台小可执行,按 pattern 里的 @场景名 伪造 rg 的
#    stdout/stderr/退出码(坏 JSON、2 MiB 大帧、拒退、stderr 洪水、再生
#    孩子……),BundledRipgrepRunner 经 exe_override 起它——真 rg 不肯
#    配合的路径全靠它。不依赖任何仓库头,独立编。
_lubancode_domain_selected(_need_fake_rg unit/tools integration/tools integration/ptc)
if(NOT _need_fake_rg)
  set(_fake_rg_exclude EXCLUDE_FROM_ALL)
else()
  set(_fake_rg_exclude "")
endif()
add_executable(fake_ripgrep ${_fake_rg_exclude} support/fake_ripgrep.cpp)

_lubancode_domain_selected(_need_memory_fixtures unit/memory integration/memory)
if(NOT _need_memory_fixtures)
  set(_memory_exclude EXCLUDE_FROM_ALL)
else()
  set(_memory_exclude "")
endif()
add_executable(memory_worker_fixture ${_memory_exclude} support/memory_worker_fixture.cpp)
target_link_libraries(memory_worker_fixture PRIVATE lubancode_core)
target_compile_features(memory_worker_fixture PRIVATE cxx_std_23)
if(_need_memory_fixtures)
  add_dependencies(lubancode_tests memory_worker_fixture)
endif()
target_compile_definitions(lubancode_tests PRIVATE
  LUBANCODE_MEMORY_WORKER_EXE="$<TARGET_FILE:memory_worker_fixture>")
target_compile_features(fake_ripgrep PRIVATE cxx_std_20)
if(_need_fake_rg)
  add_dependencies(lubancode_tests fake_ripgrep)
endif()
target_compile_definitions(lubancode_tests PRIVATE
  LUBANCODE_FAKE_RG_EXE="$<TARGET_FILE:fake_ripgrep>")

# ---- 常驻总装 V0:Gateway 锁双进程竞争靶子 --------------------------------
# gateway_lock_racer:真起两只并发抢同一把 gateway.lock 的可执行,跑生产
# 同一份 GatewayLock::TryAcquire。tests/unit/gateway 的竞争册经
# platform::RunProcess 起它,按事件流时间戳对账"至多一只持锁"——不拿
# 同进程顺序单测冒充双进程互斥(总装单 §三/§十一"两个 Gateway 同时启动")。
_lubancode_domain_selected(_need_gateway_racer unit/gateway integration/gateway)
if(NOT _need_gateway_racer)
  set(_gateway_exclude EXCLUDE_FROM_ALL)
else()
  set(_gateway_exclude "")
endif()
add_executable(gateway_lock_racer ${_gateway_exclude} support/gateway_lock_racer.cpp)
target_link_libraries(gateway_lock_racer PRIVATE lubancode_core)
target_compile_features(gateway_lock_racer PRIVATE cxx_std_23)
if(_need_gateway_racer)
  add_dependencies(lubancode_tests gateway_lock_racer)
endif()
target_compile_definitions(lubancode_tests PRIVATE
  LUBANCODE_GATEWAY_RACER_EXE="$<TARGET_FILE:gateway_lock_racer>")

# ---- SV-01(记忆目录锁所有权):worker.lock 跨进程竞争/暴毙靶子 -------------
# memory_lock_racer:真子进程占在 worker.lock 上(hold 等放行令/crash 暴毙
# 不放锁),跑生产同一份 memory::OwnerLock::TryAcquire。tests/unit/memory
# 的锁合同册经 platform::RunProcessBackground 起它,按 ready/release 文件
# 屏障控制交错(照 gateway_lock_racer 的册写法)。
add_executable(memory_lock_racer ${_memory_exclude} support/memory_lock_racer.cpp)
target_link_libraries(memory_lock_racer PRIVATE lubancode_core)
target_compile_features(memory_lock_racer PRIVATE cxx_std_23)
if(_need_memory_fixtures)
  add_dependencies(lubancode_tests memory_lock_racer)
endif()
target_compile_definitions(lubancode_tests PRIVATE
  LUBANCODE_MEMORY_LOCK_RACER_EXE="$<TARGET_FILE:memory_lock_racer>")

# ---- SV-11(workspace manifest 读改写串行化):登记锁跨进程靶子 -------------
# workspace_manifest_racer:真子进程占在 <workspace_dir>/.manifest.lock 上
# (hold 等放行令/crash 暴毙不放锁),或按生产同一条 OpenOrRegisterWorkspace
# 与测试进程真并发开房(register)。tests/integration/workspace 的竞争册经
# platform::RunProcessBackground 起它,按 ready/release/go 文件屏障控制交错
# (照 memory_lock_racer 的册写法)。
_lubancode_domain_selected(_need_workspace_racer unit/workspace integration/workspace)
if(NOT _need_workspace_racer)
  set(_workspace_exclude EXCLUDE_FROM_ALL)
else()
  set(_workspace_exclude "")
endif()
add_executable(workspace_manifest_racer ${_workspace_exclude} support/workspace_manifest_racer.cpp)
target_link_libraries(workspace_manifest_racer PRIVATE lubancode_core)
target_compile_features(workspace_manifest_racer PRIVATE cxx_std_23)
if(_need_workspace_racer)
  add_dependencies(lubancode_tests workspace_manifest_racer)
endif()
target_compile_definitions(lubancode_tests PRIVATE
  LUBANCODE_WORKSPACE_RACER_EXE="$<TARGET_FILE:workspace_manifest_racer>")

# ---- 更新器 C++ 化批二第③单:安装锁双进程竞争靶子 ------------------------
# updater_lock_racer:真起两只并发抢同一把 updates/.lock 的可执行,跑生产
# 同一份 InstallRootLock::TryAcquire。tests/integration/updater 的竞争册经
# platform::RunProcess 起它,按事件流时间戳对账"至多一只持锁"——不拿
# 同进程顺序单测冒充双进程互斥(照 gateway_lock_racer 的册写法)。
_lubancode_domain_selected(_need_updater_fixtures unit/updater integration/updater)
if(NOT _need_updater_fixtures)
  set(_updater_exclude EXCLUDE_FROM_ALL)
else()
  set(_updater_exclude "")
endif()
add_executable(updater_lock_racer ${_updater_exclude} support/updater_lock_racer.cpp)
target_link_libraries(updater_lock_racer PRIVATE lubancode_core)
target_compile_features(updater_lock_racer PRIVATE cxx_std_23)
if(_need_updater_fixtures)
  add_dependencies(lubancode_tests updater_lock_racer)
endif()
target_compile_definitions(lubancode_tests PRIVATE
  LUBANCODE_UPDATER_RACER_EXE="$<TARGET_FILE:updater_lock_racer>")

# ---- 更新器 C++ 化批三第①单:引擎册的假 EXE 探针靶子 ----------------------
# updater_probe_stub:--version 印 "lubancode <版本>"的最小可执行,版本走
# 环境变量 LUBANCODE_PROBE_STUB_VERSION 注入(测试册设好再跑引擎,探针子
# 进程继承)。引擎册的坏包/端到端矩阵用它充当包内 EXE;真 EXE 探针另有
# 专测,直接用 LUBANCODE_BINARY_DIR 的主程序。
add_executable(updater_probe_stub ${_updater_exclude} support/updater_probe_stub.cpp)
target_compile_features(updater_probe_stub PRIVATE cxx_std_23)
if(_need_updater_fixtures)
  add_dependencies(lubancode_tests updater_probe_stub)
endif()
target_compile_definitions(lubancode_tests PRIVATE
  LUBANCODE_UPDATER_PROBE_STUB_EXE="$<TARGET_FILE:updater_probe_stub>")

# The real updater fixture must carry the EXE's actual app-local PE closure.
# Scan after building the EXE; unrelated DLLs beside it do not belong in its ZIP.
if(WIN32)
  if(MSVC)
    get_filename_component(_updater_linker_dir "${CMAKE_LINKER}" DIRECTORY)
    find_program(_updater_pe_command NAMES dumpbin HINTS "${_updater_linker_dir}" REQUIRED)
    set(_updater_pe_tool "dumpbin")
  else()
    if(NOT CMAKE_OBJDUMP)
      message(FATAL_ERROR "Windows updater fixture requires a PE dependency inspector")
    endif()
    set(_updater_pe_command "${CMAKE_OBJDUMP}")
    set(_updater_pe_tool "objdump")
  endif()
  set(_updater_runtime_list "${CMAKE_CURRENT_BINARY_DIR}/updater-runtime-$<CONFIG>.txt")
  add_custom_target(updater_fixture_runtime_files
    COMMAND "${CMAKE_COMMAND}"
      "-DUPDATER_PROBE_EXE=$<TARGET_FILE:lubancode>"
      "-DUPDATER_RUNTIME_LIST=${_updater_runtime_list}"
      "-DCMAKE_GET_RUNTIME_DEPENDENCIES_PLATFORM=windows+pe"
      "-DCMAKE_GET_RUNTIME_DEPENDENCIES_TOOL=${_updater_pe_tool}"
      "-DCMAKE_GET_RUNTIME_DEPENDENCIES_COMMAND=${_updater_pe_command}"
      -P "${CMAKE_CURRENT_SOURCE_DIR}/support/updater_runtime_files.cmake"
    DEPENDS lubancode
    VERBATIM)
  add_dependencies(lubancode_tests updater_fixture_runtime_files)
  target_compile_definitions(lubancode_tests PRIVATE
    LUBANCODE_UPDATER_MAIN_EXE="$<TARGET_FILE:lubancode>"
    LUBANCODE_UPDATER_RUNTIME_LIST="${_updater_runtime_list}")
endif()

# 2) 真 rg 分期入位:LUBANCODE_BUNDLED_RG_DIR 指向已过哈希/版本门的 rg
#    目录(scripts/fetch_ripgrep.sh 的产物,如 build/rg-stage/libexec)。
#    configure 时校一遍版本(与 third_party/ripgrep/manifest.json 对账),
#    再复制进测试运行目录的 libexec/——集成测试走生产同一条定位路
#    (ExecutableDir/libexec)。没设则真 rg 集成组如实跳过,纯单测照跑
#    (设计单 4.3/8.4:不为跑测试开环境变量的洞,也不暗中联网)。
if(LUBANCODE_BUNDLED_RG_DIR)
  if(WIN32)
    set(LUBANCODE_RG_EXE "${LUBANCODE_BUNDLED_RG_DIR}/rg.exe")
    set(LUBANCODE_RG_OUTPUT_NAME "rg.exe")
  else()
    set(LUBANCODE_RG_EXE "${LUBANCODE_BUNDLED_RG_DIR}/rg")
    set(LUBANCODE_RG_OUTPUT_NAME "rg")
  endif()
  if(NOT EXISTS "${LUBANCODE_RG_EXE}")
    message(FATAL_ERROR
      "LUBANCODE_BUNDLED_RG_DIR 指了,但里面没有 rg 可执行文件: ${LUBANCODE_RG_EXE}\n"
      "先跑: bash scripts/fetch_ripgrep.sh --target build/rg-stage --platform <平台>")
  endif()
  # 配置时校版本:首行 "ripgrep <版本>" 与 manifest 对账(不钉 rev 段)。
  file(READ "${CMAKE_SOURCE_DIR}/third_party/ripgrep/manifest.json" _rg_manifest)
  string(REGEX MATCH "\"version\"[ \t]*:[ \t]*\"([0-9]+\\.[0-9]+\\.[0-9]+)\"" _rg_m "${_rg_manifest}")
  if(NOT _rg_m)
    message(FATAL_ERROR "third_party/ripgrep/manifest.json 里读不出 version")
  endif()
  set(LUBANCODE_RG_VERSION "${CMAKE_MATCH_1}")
  if(NOT CMAKE_CROSSCOMPILING)
    execute_process(
      COMMAND "${LUBANCODE_RG_EXE}" --version
      OUTPUT_VARIABLE _rg_version_out OUTPUT_STRIP_TRAILING_WHITESPACE
      ERROR_QUIET TIMEOUT 30)
    if(NOT _rg_version_out MATCHES "^ripgrep ${LUBANCODE_RG_VERSION}")
      message(FATAL_ERROR
        "随包 rg 版本不合: 期望首行 'ripgrep ${LUBANCODE_RG_VERSION}', 实得 '${_rg_version_out}'")
    endif()
  endif()
  add_custom_command(TARGET lubancode_tests POST_BUILD
    COMMAND "${CMAKE_COMMAND}" -E make_directory "$<TARGET_FILE_DIR:lubancode_tests>/libexec"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${LUBANCODE_RG_EXE}"
            "$<TARGET_FILE_DIR:lubancode_tests>/libexec/${LUBANCODE_RG_OUTPUT_NAME}"
    COMMENT "Staging bundled ripgrep ${LUBANCODE_RG_VERSION} into test libexec/"
    VERBATIM)
  target_compile_definitions(lubancode_tests PRIVATE
    LUBANCODE_TEST_HAS_BUNDLED_RG=1)
  message(STATUS "tests: 真 ripgrep ${LUBANCODE_RG_VERSION} 入位 ${LUBANCODE_BUNDLED_RG_DIR} (集成测试启用)")
else()
  # 可执行的缺项诊断(派工单 §6.3):两条真 rg 依赖册(integration.ptc.
  # ptc_tool、unit.tools.observation_filter)不走 LUBANCODE_TEST_HAS_BUNDLED_RG
  # 跳过门——缺 rg 它们会失败,不是跳过;文案把补齐命令写全。
  message(WARNING
    "tests: 未设 LUBANCODE_BUNDLED_RG_DIR 且 <home>/.lubancode/rg-stage 无 rg。\n"
    "  影响: integration.ptc.ptc_tool 与 unit.tools.observation_filter 两册会失败(真 rg 依赖,不跳过);"
    "其余真 rg 集成组跳过,纯单测照跑。\n"
    "  修法(一次,全机 worktree 共享): bash scripts/fetch_ripgrep.sh --platform <平台>\n"
    "  (--target 缺省自动落 <home>/.lubancode/rg-stage)\n"
    "  或 configure 显式传 -DLUBANCODE_BUNDLED_RG_DIR=<fetch_ripgrep.sh 产物目录>。")
endif()

# ---- T16(V3-ADD-02,SessionV3 清理单 §九):CTest 注入按四类分账 -------------
# v3 写侧已翻默认(产品:未设=开);未迁移域的册仍靠注入 0 保 v2 行为断言。
# 撤全局 0 按单内口径"随各批迁移"逐步——本清单只收已迁完域
# (usage/telemetry/insights/memory 桥/lifecycle/compact/T11 + 默认冒烟)的
# 册:这些册不再注入 LUBANCODE_TRAJECTORY_V3_NEW_SESSIONS,ctest 环境与
# 生产一致(父环境不设 = 默认 v3)。册内 EnvGuard 的针对性格式测试照常
# (册内覆盖优先于进程环境,不受撤注入影响)。
#
# 撤 0 门(单 §九 T16 勾三):清单内每册要么册内自证格式(EnvGuard/EnvUnset
# 引用变量,或直检 NewSessionV3WriteEnabled),要么完全不经建场口
# (TrajectorySessionLedger::Open / LaunchSession / SpawnSubagent)——
# scripts/tests/ctest_format_registry.py --check 在 CI 把这道门,防清单
# 笔误把 v2 断言册悄悄推上 v3。后续批次迁完新域再扩本清单;B4(T01 收口)
# 关掉全局 0 注入时,清单与机制一并退役。
set(LUBANCODE_TESTS_V3_DEFAULT_BOOKS
  # usage 域(T06,PR #53):夹具直写 V3Writer/价目表,不经建场口。
  unit.accounting.pricing_cost
  unit.accounting.usage_aggregate
  unit.accounting.usage_contracts
  unit.accounting.v3_session_usage
  unit.trajectory_v3.v3_usage_owner_hooks
  # telemetry 域(T07,PR #102):夹具直写盘账,不经建场口。
  unit.telemetry.telemetry_activation
  unit.telemetry.telemetry_batch_queue
  unit.telemetry.telemetry_contract
  unit.telemetry.telemetry_cursor
  unit.telemetry.telemetry_exporter
  unit.telemetry.telemetry_identity
  unit.telemetry.telemetry_otlp_json
  unit.telemetry.telemetry_projector
  unit.telemetry.telemetry_projector_v3
  unit.telemetry.telemetry_redactor
  unit.telemetry.telemetry_service
  unit.telemetry.telemetry_spool
  integration.telemetry.telemetry_otlp_export
  # insights 域(T14,PR #101):夹具直写/读盘账,不经建场口。
  unit.insights.friction_classifier
  unit.insights.html_renderer
  unit.insights.insights_contracts
  unit.insights.insights_generate
  unit.insights.insights_health
  unit.insights.insights_report_store
  unit.insights.insights_v3_pipeline
  unit.insights.integrity_gate
  unit.insights.prompt_auditor
  unit.insights.redaction_canary
  unit.insights.session_analyzer
  unit.insights.usage_fixture_pipeline
  unit.insights.workspace_aggregator
  # memory 桥域(T08,PR #105):册内全案 EnvGuard("1")。
  # (unit.app.memory_ledger_bridge 是 v2 老路回归册,不在撤 0 范围。)
  unit.trajectory_v3.v3_memory_recall_bridge
  # lifecycle 域(T15,PR #107):册内全案 EnvGuard(v3 案钉 1,v2 回归案钉 0)。
  unit.trajectory.session_admin_v3_delete
  unit.trajectory.session_admin_v3_lifecycle
  # compact 域(T12,PR #109):writer 直驱或册内全案 guard。
  unit.trajectory_v3.v3_compact
  unit.trajectory_v3.v3_compact_block
  unit.trajectory_v3.v3_compact_gates
  unit.trajectory_v3.v3_compact_runtime
  # T11 五域(PR #108):册内全案 EnvGuard("1")。
  unit.trajectory_v3.v3_t11_title
  unit.trajectory_v3.v3_t11_approval_env
  unit.trajectory_v3.v3_t11_verification_budget
  # T16 默认-v3 冒烟(B1 起):册内 EnvUnset 摘变量走真入口。
  unit.trajectory_v3.v3_default_smoke)

# 一册源码一条 CTest。仍只编一只 lubancode_tests，免去重复链接；运行时靠
# doctest 的 source-file 过滤隔离。CI 失败会直报
# integration.process.run_command_process，不再只剩一行 lubancode_tests。
foreach(test_entry IN LISTS LUBANCODE_TEST_ENTRIES)
  string(REPLACE "|" ";" test_fields "${test_entry}")
  list(GET test_fields 0 test_kind)
  list(GET test_fields 1 test_domain)
  list(GET test_fields 2 test_stem)
  list(GET test_fields 3 test_basename)
  set(test_name "${test_kind}.${test_domain}.${test_stem}")

  add_test(NAME "${test_name}"
    COMMAND lubancode_tests "--source-file=*${test_basename}")
  if(test_kind STREQUAL "integration")
    set(test_timeout 300)
  else()
    set(test_timeout 180)
  endif()
  # This real multi-session Journal/child source also runs in the SDK suite.
  # Windows native durability I/O needs the same 300s budget as that registration.
  if(WIN32 AND test_name STREQUAL "unit.runtime.child_history_adoption")
    set(test_timeout 300)
  endif()
  list(FIND LUBANCODE_TESTS_V3_DEFAULT_BOOKS "${test_name}" _v3_default_idx)
  if(_v3_default_idx EQUAL -1)
    # 未迁移域:显式钉 0,保住 v2 老册的行为断言(见上方分账注释)。
    set_tests_properties("${test_name}" PROPERTIES
      LABELS "${test_kind};${test_domain};${test_kind}.${test_domain}"
      TIMEOUT "${test_timeout}"
      ENVIRONMENT "LUBANCODE_TRAJECTORY_V3_NEW_SESSIONS=0")
  else()
    # 已迁移域:不注入格式变量,环境与生产默认一致(未设=开 v3);
    # v3-default 标签供 ctest -L 单跑这组(撤 0 核销面)。
    set_tests_properties("${test_name}" PROPERTIES
      LABELS "${test_kind};${test_domain};${test_kind}.${test_domain};v3-default"
      TIMEOUT "${test_timeout}")
  endif()
  # Keep external CTest load out of the fixed shell-start/timeout measurement.
  # This also applies to CLI-only builds; the source's four-context case stays concurrent.
  if(WIN32 AND test_name STREQUAL "unit.tools.run_command_execution_limits")
    set_tests_properties("${test_name}" PROPERTIES RUN_SERIAL TRUE)
  endif()
  if(test_name STREQUAL "integration.sdk.lubancore_web_fetch" OR test_name STREQUAL "integration.sdk.lubancore_web_search")
    set_property(TEST "${test_name}" APPEND PROPERTY ENVIRONMENT "NO_PROXY=127.0.0.1" "no_proxy=127.0.0.1")
  endif()
endforeach()

# Reuse the SDK test graph in both combined and SDK-only configurations.
if(LUBANCODE_BUILD_SDK)
  # Private production-reader fixture; keep detail symbols out of the SDK ABI.
  target_sources(lubancode_tests PRIVATE "${CMAKE_SOURCE_DIR}/src/sdk/results.cpp")
  target_sources(lubancode_tests PRIVATE "${CMAKE_SOURCE_DIR}/examples/sdk-consumer/subagents.cpp")
  target_sources(lubancode_tests PRIVATE "${CMAKE_SOURCE_DIR}/examples/sdk-consumer/lua.cpp")
  target_sources(lubancode_tests PRIVATE "${CMAKE_SOURCE_DIR}/examples/sdk-consumer/lua_build_profile.cpp")
  target_compile_definitions(lubancode_tests PRIVATE LUBANCORE_CONSUMER_WITH_LUA=1)
  target_sources(lubancode_tests PRIVATE "${CMAKE_SOURCE_DIR}/examples/sdk-consumer/actions.cpp")
  target_sources(lubancode_tests PRIVATE "${CMAKE_SOURCE_DIR}/examples/sdk-consumer/todo_write.cpp")
  target_sources(lubancode_tests PRIVATE "${CMAKE_SOURCE_DIR}/examples/sdk-consumer/agentic_rag.cpp")
  target_sources(lubancode_tests PRIVATE "${CMAKE_SOURCE_DIR}/examples/sdk-consumer/web_fetch.cpp")
  target_sources(lubancode_tests PRIVATE "${CMAKE_SOURCE_DIR}/examples/sdk-consumer/web_search.cpp")
  target_sources(lubancode_tests PRIVATE "${CMAKE_SOURCE_DIR}/examples/sdk-consumer/command_jobs.cpp")
  target_sources(lubancode_tests PRIVATE "${CMAKE_SOURCE_DIR}/examples/sdk-consumer/named_results.cpp")
  target_sources(lubancode_tests PRIVATE "${CMAKE_SOURCE_DIR}/examples/sdk-consumer/journal_owner.cpp")
  include("${CMAKE_SOURCE_DIR}/cmake/LubanCoreTests.cmake")
  include("${CMAKE_SOURCE_DIR}/cmake/LubanCoreHostTests.cmake")
endif()

# 工具文案语言档端到端驱动(不进 ctest,验收手动跑):
#   tool_text_lang_driver <zh-CN|en>
# 把试点工具的模型可见文案按所选语言打到 stdout,供与迁移前原文逐字节
# 比对(缺省 zh-CN)与英文档生效验证(en)。
add_executable(tool_text_lang_driver EXCLUDE_FROM_ALL manual/tool_text_lang_driver.cpp)
target_link_libraries(tool_text_lang_driver PRIVATE lubancode_core)
target_compile_features(tool_text_lang_driver PRIVATE cxx_std_23)

# Prompt Profile 单(阶段 2)的黄金 dump 驱动(不进 ctest,验收手动跑):
#   prompt_profile_driver default    未选 Profile 的 default 拼装全文
#   prompt_profile_driver persona    法替换 core 的对照全文
# 基线与改后各跑一遍 default 落盘 diff,即"未选 Profile 时零 diff"的
# 字节证据;测试册 test_prompt_profile.cpp 的重构断言是数学证据。
add_executable(prompt_profile_driver EXCLUDE_FROM_ALL manual/prompt_profile_driver.cpp)
target_link_libraries(prompt_profile_driver PRIVATE lubancode_core)
target_compile_features(prompt_profile_driver PRIVATE cxx_std_23)

# 自定义 Agent 单·阶段 5(Workflow 接入)的冒烟驱动(不进 ctest,验收手动跑):
#   workflow_custom_agent_driver validate <agents_dir> <workflow_dir>
#       真扫 AgentCatalog 走编译期校验(unknown_agent 正反两面)
#   workflow_custom_agent_driver run <agents_dir> <workflow_dir>
#       假后端跑一幕,打印系统提示首行/工具表/节点回执身份(resolved 名)
# 夹具:tests/fixtures/agents/smoke-probe.yaml 与
# tests/fixtures/workflows/custom-agent-smoke/。
add_executable(workflow_custom_agent_driver EXCLUDE_FROM_ALL manual/workflow_custom_agent_driver.cpp)
target_link_libraries(workflow_custom_agent_driver PRIVATE lubancode_core)
target_compile_features(workflow_custom_agent_driver PRIVATE cxx_std_23)

# DeepSeek 真机 e2e(前缀缓存守恒单):opt-in,不进 ctest——没设
# DEEPSEEK_API_KEY 自己就跳过(exit 0),要跑先导钥匙:
#   deepseek_e2e   (可配 DEEPSEEK_MODEL / DEEPSEEK_BASE_URL)
add_executable(deepseek_e2e EXCLUDE_FROM_ALL manual/deepseek_e2e.cpp)
target_link_libraries(deepseek_e2e PRIVATE lubancode_core)
target_compile_features(deepseek_e2e PRIVATE cxx_std_23)

# 任意 provider 的真端点抽验模板(模型怪癖矩阵单,opt-in,不进 ctest):
#   model_probe_e2e
#     MODEL_PROBE_PROVIDER=<catalog id>(必填) + 该 provider 的 key_env
#     可配 MODEL_PROBE_MODEL / MODEL_PROBE_KEY / MODEL_PROBE_BASE_URL /
#     MODEL_PROBE_EFFORT;MODEL_PROBE_STUB=1 离线自测模板自身(无网络)。
add_executable(model_probe_e2e EXCLUDE_FROM_ALL manual/model_probe_e2e.cpp)
target_link_libraries(model_probe_e2e PRIVATE lubancode_core)
target_compile_features(model_probe_e2e PRIVATE cxx_std_23)

# 手工靶子也得有人守门(模型协议兼容实录矩阵单 P0/P3):stub 模式离线自测
# (MODEL_PROBE_STUB=1,进程内假后端,不发一个网络包)进 ctest——模板年久
# 失修(编译断链/事件序坏/usage 落账丢/manifest 报告链路坏)当场红。
# manifest 模式跑全部哨兵骨架:没钥匙全 SKIP(unavailable/unverified),
# 不算 PASS,退出码 0。真机跑法仍是手动 opt-in(带钥匙指环境变量)。
add_dependencies(lubancode_tests model_probe_e2e)
add_test(NAME manual.model_probe_stub COMMAND model_probe_e2e)

# SearchTool 内置 Ripgrep 后端迁移单 P0-1:场景照相机(不进 ctest,手动跑):
#   search_golden_driver golden <输出JSON路径>   固化 fixtures/search/corpus/
#       这批夹具在当前后端(随包 ripgrep,走生产定位路)上的行为,格式见
#       驱动源码头注释;把驱动 exe 放进发行包/安装位跑,就是对包内布局
#       认不认随包 rg 的最直接 E2E。P0-5 的 diff 子命令(旧内核差分门)
#       已过门,迁移单 P0-8 删。
#   search_golden_driver bench <输出JSON路径> [语料目录=src]
#       当前后端基准(P50/P95、扫描文件数),默认对本仓 src/ 目录跑,
#       P0-7 性能门的驱动件。
add_executable(search_golden_driver EXCLUDE_FROM_ALL manual/search_golden_driver.cpp)
target_link_libraries(search_golden_driver PRIVATE lubancode_core)
target_compile_features(search_golden_driver PRIVATE cxx_std_23)
target_compile_definitions(search_golden_driver PRIVATE
  LUBANCODE_SEARCH_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/fixtures/search"
  LUBANCODE_SOURCE_ROOT_DIR="${CMAKE_SOURCE_DIR}")

# ripgrep 迁移单 P0-7:性能与稳定门驱动(不进 ctest,手动跑——要真 rg、要
# 长跑):
#   search_perf_driver bench  <rg> <输出JSON> [--small-dir/--small-file/
#       --medium/--medium-p01/--large D...] [--rounds N] [--csv P]
#       三档语料 x 五类查询 x direct rg/SearchTool+rg 两列,P50/P95、rg 峰值
#       内存与 CPU(采样线程扫进程表;direct 列另有 Job Object 精确账)、
#       冷(首轮)/热分账。旧内核列由 report 按 P0-1 冻结的
#       old_kernel_bench_src.json 对账,不重跑(内核已删)。
#   search_perf_driver stress <rg> <输出JSON> --corpus D [--rounds 1000]
#       [--large D] [--large-rounds 100]
#       稳定门:短搜压力 + 大树轮跑,看板挂死/孤儿/句柄线程账;Linux 侧即
#       设计单 §3.2 的 15.2.0 资产压力门。
#   search_perf_driver cancel <rg> <输出JSON> --corpus D [--delay-ms 200]
#       取消响应延迟:按停 -> execute 返回 / 进程表无 rg 残留 两段耗时。
#   search_perf_driver report <旧内核bench.json> <新raw.json...> --out P
#       对账提速倍数 + 包装开销过门判(max(20%, 20ms)) + 大树截断亚线性证据。
add_executable(search_perf_driver EXCLUDE_FROM_ALL manual/search_perf_driver.cpp)
target_link_libraries(search_perf_driver PRIVATE lubancode_core)
target_compile_features(search_perf_driver PRIVATE cxx_std_23)
if(MSVC)
  # psapi 的 K32GetProcessMemoryInfo(PSAPI_VERSION=2)在 kernel32,无需另链。
  target_compile_definitions(search_perf_driver PRIVATE
    NOMINMAX WIN32_LEAN_AND_MEAN PSAPI_VERSION=2)
endif()

# Browser MCP 自家测试(MCP 富结果单 P1.8):真 node 子进程起 server.js +
# 真 Playwright,本地验收站(127.0.0.1 动态端口)跑核心 E2E/profile/崩溃
# 矩阵。机器上没有 node 就不注册;有 node 没装 playwright/浏览器时 runner
# 逐项打 SKIP 并退 0——真机项如实标 SKIP,不冒充通过。与 C++ 册分开记,
# 报告不混成一句"全过"。
find_program(LUBANCODE_NODE_EXECUTABLE node)
if(LUBANCODE_NODE_EXECUTABLE)
  add_test(NAME browser.mcp.selftest
    COMMAND "${LUBANCODE_NODE_EXECUTABLE}" "browser/test/run-tests.js"
    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
  set_tests_properties(browser.mcp.selftest PROPERTIES
    LABELS "browser;mcp" TIMEOUT 900
    # 真浏览器起落吃机器:并行 -j 下与其他重测抢资源会抖出假失败,
    # 这条独跑(其余测试照旧并行)。
    RUN_SERIAL TRUE)
endif()
set_tests_properties(manual.model_probe_stub PROPERTIES
  ENVIRONMENT "MODEL_PROBE_STUB=1;MODEL_PROBE_MANIFEST=${CMAKE_CURRENT_SOURCE_DIR}/manual/model_probe_manifest.json;MODEL_PROBE_REPORT_DIR=${CMAKE_BINARY_DIR}/test-evidence/model-probe-stub"
  LABELS "manual;api;manual.api"
  TIMEOUT 120)

# 应用Worker接入单 P4:Node 外部客户端端到端(真 exe + 假模型)。
# examples/node-client 的参考客户端起真 lubancode app-server(stdio),
# 走 握手(钉协议 1.3)→ thread/start(clientOperationId)→ turn/start
# (clientOperationId)→ 终态 → operation/read 复查 → 幂等重发 → 双 Worker
# 并行隔离 → 飞行中硬杀+重启找回 → EOF 孤儿收口 → 空值 env 的 envblock
# 跨进程传递 全链。机器上没有 node 就不注册(如 linux-manylinux 容器)——
# 该腿如实缺这份 e2e 证据,不硬装 node;与 browser.mcp.selftest 同款注册法。
# 注意不挂 foreach 循环的 ENVIRONMENT 注入:客户端自行为 child 钉
# LUBANCODE_TRAJECTORY_V3_NEW_SESSIONS=1(operation/read 的 finalMessages
# 稳定正文走 v3 投影),不吃 ctest 注入的 0。
find_program(LUBANCODE_NODE_E2E_EXECUTABLE node)
if(LUBANCODE_NODE_E2E_EXECUTABLE)
  add_test(NAME e2e.app_server.node_client
    COMMAND "${LUBANCODE_NODE_E2E_EXECUTABLE}"
            "${CMAKE_SOURCE_DIR}/examples/node-client/run_e2e.js"
            --binary "$<TARGET_FILE:lubancode>"
    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
  set_tests_properties(e2e.app_server.node_client PROPERTIES
    LABELS "e2e;app_server;e2e.app_server" TIMEOUT 300
    # 五幕起落多只真进程与本地回环假后端,独跑不与其他重测抢资源。
    RUN_SERIAL TRUE)
else()
  message(STATUS "node 未找到: Node 外部客户端 e2e(app_server P4)不注册,该腿如实缺此证据")
endif()

# 常驻助理 Web 主界面单 W1:助理宿主端到端(真 exe + 假模型,零密钥)。
# web/assistant/run_e2e.js 六幕:启动 URL → 认证门(healthz/静态 401/
# bootstrap 交换与重放/伪造 Origin)→ 聊天链路(initialize 能力声明 →
# 首配模型 → 对话 → 幂等重发零重跑)→ 刷新恢复(thread/read)→ 断线
# 合同(关 WS 后已受理回合跑到 final;占用/接管)→ 重复启动/端口冲突/
# shutdown。没有 node 的环境不注册,该腿如实缺证据(与上同款注册法)。
if(LUBANCODE_NODE_E2E_EXECUTABLE)
  add_test(NAME e2e.assistant.web
    COMMAND "${LUBANCODE_NODE_E2E_EXECUTABLE}"
            "${CMAKE_SOURCE_DIR}/web/assistant/run_e2e.js"
            --binary "$<TARGET_FILE:lubancode>"
    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
  set_tests_properties(e2e.assistant.web PROPERTIES
    LABELS "e2e;assistant;e2e.assistant" TIMEOUT 420
    # 多只真进程 + 假后端 + 端口占用探测,独跑不与其他重测抢资源。
    RUN_SERIAL TRUE)
endif()

# 应用Worker接入单 P1 遗留销账:fetch_ripgrep.sh 的数据根解析离线断言。
# 只跑脚本的 --print-target-root(零网络零下载),矩阵断言
# RuntimePaths 同一套语义(个人布局/应用根默认 data/显式数据根/坏值明拒)。
# 有 bash 且非 Windows 才注册——Windows 的 System32\bash.exe 是 WSL bash,
# 吃不了仓库的 Windows 路径;该腿如实缺证据(与 node e2e 同款注册法),
# POSIX 腿承担验证。
find_program(LUBANCODE_BASH_SMOKE_EXECUTABLE bash)
if(LUBANCODE_BASH_SMOKE_EXECUTABLE AND NOT WIN32)
  add_test(NAME scripts.fetch_ripgrep_paths
    COMMAND "${LUBANCODE_BASH_SMOKE_EXECUTABLE}"
            "${CMAKE_SOURCE_DIR}/scripts/tests/fetch_ripgrep_paths_smoke.sh")
  set_tests_properties(scripts.fetch_ripgrep_paths PROPERTIES
    LABELS "scripts;tools" TIMEOUT 60)
endif()

# Kimi 保留式思考真机探针(Kimi 保留式思考历史回传兼容设计单 P2,
# opt-in,EXCLUDE_FROM_ALL 不进 ctest——没钥匙自己 SKIP 退 0):
#   direct  直打 Moonshot 真端点四案(K3 两轮纯对话/K2.6 两步工具/
#           K2.6 keep=all/K2.7-code 两轮)+ GET /models 对账 catalog
#   resume  真 lubancode.exe + 临时 USERPROFILE(只带 moonshot 一个
#           provider)+ 本地录制代理:/exit 后 --continue 续聊,抓第二笔
#           请求体核对 reasoning_content 逐字回传
# 手动跑法(带钥匙指环境变量):
#   python tests/manual/model_probe_kimi_preserved_thinking.py direct
#   python tests/manual/model_probe_kimi_preserved_thinking.py resume
# 钥匙只认 env MOONSHOT_API_KEY 或用户 config,驱动/报告/证据里都不落。
find_program(LUBANCODE_PYTHON_EXECUTABLE python)
if(LUBANCODE_PYTHON_EXECUTABLE)
  add_custom_target(model_probe_kimi_preserved_thinking
    COMMAND "${LUBANCODE_PYTHON_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/manual/model_probe_kimi_preserved_thinking.py" direct
    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    COMMENT "Kimi preserved thinking live probe (direct; SKIPs without MOONSHOT_API_KEY)"
    EXCLUDE_FROM_ALL VERBATIM)
else()
  message(STATUS "python 未找到: model_probe_kimi_preserved_thinking 探针靶子不注册")
endif()

# Provider 目录生成器(目录分片单第八节):自测 + 一致性对账进 ctest。改了
# 分片/清单/生成器/schema 却没重新生成 catalog/providers.json,或维护源
# 本身不合合同(重复键、路径越界、默认模型悬空、超 2 MiB……),这里先红,
# 不必等发布。python3 优先:macos runner 没有 `python` 这个名字。
find_program(LUBANCODE_CATALOG_PYTHON python3 python)
if(LUBANCODE_CATALOG_PYTHON)
  add_test(NAME catalog.generator.selftest
    COMMAND "${LUBANCODE_CATALOG_PYTHON}"
            "${CMAKE_SOURCE_DIR}/scripts/generate_provider_catalog.py" --self-test
    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
  set_tests_properties(catalog.generator.selftest PROPERTIES
    LABELS "config;catalog" TIMEOUT 300)
  add_test(NAME catalog.consistency
    COMMAND "${LUBANCODE_CATALOG_PYTHON}"
            "${CMAKE_SOURCE_DIR}/scripts/generate_provider_catalog.py" --check
    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
  set_tests_properties(catalog.consistency PROPERTIES
    LABELS "config;catalog" TIMEOUT 60)
else()
  message(STATUS "python 未找到: provider 目录生成器检查不注册")
endif()

# 多行字符公式的视觉小样：直连正式渲染器，不进 ctest。
add_executable(latex_box_experiment EXCLUDE_FROM_ALL manual/latex_box_experiment.cpp)
target_link_libraries(latex_box_experiment PRIVATE lubancode_core)
target_compile_features(latex_box_experiment PRIVATE cxx_std_23)

# Token 账本单 A2:/usage 端到端冒烟(不进 ctest,验收手动跑):
#   usage_smoke_driver <临时目录>
# flag 开:真账本+假后端回合+旁路桥,/usage 三种形态打给肉眼对账,数字与
# 假后端钉死的 usage 逐笔核对;flag 关:降级内存粗账,明说"账未开"。
add_executable(usage_smoke_driver EXCLUDE_FROM_ALL manual/usage_smoke_driver.cpp)
target_link_libraries(usage_smoke_driver PRIVATE lubancode_app)
target_compile_features(usage_smoke_driver PRIVATE cxx_std_23)

# Workspace 收官验收·量级基线驱动(不进 ctest,验收手动跑):
#   workspace_scale_driver <输出.json> [--sessions 1,1000,10000]
#       [--memories 1,1000,10000] [--root <临时根>]
# 真 ledger/索引/召回/折叠跑 1/1k/10k 档,冷热分账,峰值内存记表;产出
# JSON 由 scripts/workspace_scale_baseline.py 渲染成基线表进仓。
add_executable(workspace_scale_driver EXCLUDE_FROM_ALL manual/workspace_scale_driver.cpp)
target_link_libraries(workspace_scale_driver PRIVATE lubancode_app)
target_compile_features(workspace_scale_driver PRIVATE cxx_std_23)

# 0.17.0:集成验证用的刮屏驱动器(AllocConsole + WriteConsoleInput +
# ReadConsoleOutput,真控制台专用),不进 ctest——要真钥匙、要弹控制台
# 窗口,只在集成验证时手动跑:
#   screen_driver <lubancode.exe> <子进程工作目录> <报告文件> [--composer-only]
if(WIN32)
  add_executable(screen_driver EXCLUDE_FROM_ALL manual/screen_driver.cpp)
  target_compile_features(screen_driver PRIVATE cxx_std_23)

  # markdown(0.18.x):markdown 重画专用的刮屏驱动器,同样不进 ctest,
  # 集成验证时手动跑:markdown_screen_driver <lubancode.exe> <工作目录> <报告文件>
  add_executable(markdown_screen_driver EXCLUDE_FROM_ALL manual/markdown_screen_driver.cpp)
  target_compile_features(markdown_screen_driver PRIVATE cxx_std_23)

  # bracketed paste:整段多行内容折成一枚占位符，提交时才展开。
  add_executable(paste_screen_driver EXCLUDE_FROM_ALL manual/paste_screen_driver.cpp)
  target_compile_features(paste_screen_driver PRIVATE cxx_std_23)

  # 流式脚注框化(0.22.x):验流式期间正文下方那个跟 composer 视觉一致的框
  # (上横线/输入行/下横线/状态行)、排队回显、ESC 打断、可视区域自然滚屏时
  # 框还贴得住,同样不进 ctest,集成验证时手动跑:
  #   stream_footer_driver <lubancode.exe> <工作目录> <报告文件>
  add_executable(stream_footer_driver EXCLUDE_FROM_ALL manual/stream_footer_driver.cpp)
  target_compile_features(stream_footer_driver PRIVATE cxx_std_23)
  # 思考流中预览幕的进程内假 SSE 服务要 winsock。
  target_link_libraries(stream_footer_driver PRIVATE ws2_32)

  # 忙碌排队输入框 Tab 补全(0.30.x):验流式期间排队输入框的候选可见、
  # Tab 当场补全/连按轮转带标记、空正文 Tab no-op、轮末队列泵按 slash
  # 分派(不进 SharedEditor 历史)。要真钥匙,不进 ctest,手动跑:
  #   busy_tab_driver <lubancode.exe> <子进程工作目录> <报告文件>
  add_executable(busy_tab_driver EXCLUDE_FROM_ALL manual/busy_tab_driver.cpp)
  target_compile_features(busy_tab_driver PRIVATE cxx_std_23)

  # Esc 取消真机 P50/P95(MiniCPM5-1B 真机巡检单 P1):真 vLLM 长答流式
  # 期间按 Esc,量 Esc→"[已打断]"与 Esc→"Stopped after"两笔时延,轮末
  # 验下一轮可续与半截正文保留。端点用环境变量喂(巡检单"现场配置"节),
  # 不进 ctest,手动跑:
  #   esc_cancel_driver <lubancode.exe> <子进程工作目录> <报告文件> [轮数 1-5]
  add_executable(esc_cancel_driver EXCLUDE_FROM_ALL manual/esc_cancel_driver.cpp)
  target_compile_features(esc_cancel_driver PRIVATE cxx_std_23)

  # /clear、provider 切换清屏、ask_user、diff 残色 + 子代理内层工具展示
  # (重复行/紧凑折叠)专用刮屏驱动器,同样不进 ctest,集成验证时手动跑:
  #   fold_dup_clear_driver <lubancode.exe> <工作目录> <报告文件>
  add_executable(fold_dup_clear_driver EXCLUDE_FROM_ALL manual/fold_dup_clear_driver.cpp)
  target_compile_features(fold_dup_clear_driver PRIVATE cxx_std_23)

  # 子代理面板移到输入框上方(0.28.x):验面板在上横线之上、输入框/状态行
  # 钉底、焦点/查看态短标题/两段确认。数据走 LUBANCODE_AGENT_PANEL_DEMO
  # 假代理钩子,不碰网络:
  #   agent_panel_driver <lubancode.exe> <工作目录> <报告文件>
  add_executable(agent_panel_driver EXCLUDE_FROM_ALL manual/agent_panel_driver.cpp)
  target_compile_features(agent_panel_driver PRIVATE cxx_std_23)

  # 真前台任务 + 真流式监听(本单新增):进程内起假 anthropic SSE 服务,真
  # lubancode.exe 连上去跑一条带 title 的前台 agent 调用,子代理卡在真工具
  # (ping)里数秒,流式期间逐帧断言代理面板/详情/Esc 分层。工作目录建议给
  # 一个空临时目录(避开项目记忆 identity):
  #   agent_stream_driver <lubancode.exe> <工作目录> <报告文件>
  add_executable(agent_stream_driver EXCLUDE_FROM_ALL manual/agent_stream_driver.cpp)
  target_compile_features(agent_stream_driver PRIVATE cxx_std_23)
  target_link_libraries(agent_stream_driver PRIVATE ws2_32)

  # Ctrl+R 提问历史搜索驱动器(实测问题 8:同一条提问列两遍):真控制台
  # 跑真回合真落盘,按真 Ctrl+R 键刮屏断言搜索面板"不重不漏"——两条已落
  # 盘只显两条、未落盘尾巴补上、落盘后不重复、同文两次真发两行都留:
  #   history_search_driver <lubancode.exe> <工作目录> <报告文件>
  add_executable(history_search_driver EXCLUDE_FROM_ALL manual/history_search_driver.cpp)
  target_compile_features(history_search_driver PRIVATE cxx_std_23)
  target_link_libraries(history_search_driver PRIVATE ws2_32)

  # 可视区重排驱动器(多智能体真机回归单):真控制台跑"主回合派两只后台
  # 代理随即收口"的完整回合,断言 composer 顶边/代理坞/状态栏全在可视窗
  # 口里(不许靠改字号/滚轮救场)。五幕:80×24、120×35、全屏、改字号三
  # 时机各十轮、滚动缓冲区非底部;每幕把 viewport 快照写进报告。假
  # anthropic SSE 服务供模型,不碰真网络:
  #   viewport_driver <lubancode.exe> <工作目录> <报告文件>
  add_executable(viewport_driver EXCLUDE_FROM_ALL manual/viewport_driver.cpp)
  target_compile_features(viewport_driver PRIVATE cxx_std_23)
  target_link_libraries(viewport_driver PRIVATE ws2_32)

  # 流式正文渲染冒烟驱动器(真实实测问题 1:粗体不渲染):进程内假
  # anthropic SSE 服务喂"正文段(含 **粗体**、无空行结尾)后直接跟
  # tool_use"的实测形状 + 逐字滴的收尾段,真控制台刮屏断言让路定格、
  # 增量重画、代码块字面量与转义:
  #   body_render_driver <lubancode.exe> <工作目录> <报告文件>
  add_executable(body_render_driver EXCLUDE_FROM_ALL manual/body_render_driver.cpp)
  target_compile_features(body_render_driver PRIVATE cxx_std_23)
  target_link_libraries(body_render_driver PRIVATE ws2_32)

  # 会话标题精修"交互时序四幕"驱动器(通知时序缺陷单·交互时序回归册):
  # 进程内假 anthropic SSE 服务兼可控假标题后端(标题请求 max_tokens=24
  # 单独识别,可扣住择机放行),键直接写进子进程控制台输入队列。四幕:
  # 起飞边界(主 turn 尚开不起飞)/空闲唤醒(不喂键自醒收货)/草稿保护
  # (半句草稿不被抢)/提交竞态(重复轮,正文区绝不出现标题行)。账面断
  # 走子进程 workspaces 的 main.jsonl(无 state.turn_overlap)。要真控制
  # 台,不进 ctest,集成验证手动跑:
  #   title_wake_driver <lubancode.exe> <子进程工作目录> <报告文件> [竞态轮数 1-20]
  add_executable(title_wake_driver EXCLUDE_FROM_ALL manual/title_wake_driver.cpp)
  target_compile_features(title_wake_driver PRIVATE cxx_std_23)
  target_link_libraries(title_wake_driver PRIVATE ws2_32)
endif()

# ---- Q2 量化评测装置(工具与上下文治理量化评测单 P0,opt-in) ------------------
# tests/eval/ 的实验装置与 ctest 注册全挂在这个缓存选项下,默认 OFF——
# 默认构建与 CI 三腿零新目标零新测试(开关不开,eval/ 连 configure 都不进)。
# 打开后 eval 目标/测试才出现,ctest 一键:
#   cmake -B build/eval -DLUBANCODE_BUILD_EVAL=ON <源码根>
#   cmake --build build/eval --target eval_smoke eval_tool_search_threshold
#   ctest --test-dir build/eval -L eval   (多配置生成器加 -C <cfg>)
option(LUBANCODE_BUILD_EVAL
  "Build Q2 eval harnesses under tests/eval/ (adds ctest entries labelled 'eval')" OFF)
if(LUBANCODE_BUILD_EVAL)
  add_subdirectory(eval)
endif()
