# This graph has no CLI executable, CLI resources or host test dependency.
# Combined builds reuse exactly the same source files and per-file CTests.
if(NOT LUBANCODE_BUILD_SDK)
  message(FATAL_ERROR "LubanCoreTests requires LUBANCODE_BUILD_SDK=ON")
endif()
set(_lubancore_tests_root "${CMAKE_SOURCE_DIR}/tests")
# This private child-process fixture has only standard/platform dependencies,
# is never installed, and cannot enter the SDK library's dependency closure.
add_executable(lubancore_sdk_search_probe
  "${_lubancore_tests_root}/support/sdk_search_probe.cpp")
target_compile_features(lubancore_sdk_search_probe PRIVATE cxx_std_23)
set_target_properties(lubancore_sdk_search_probe PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
if(MSVC)
  set_property(TARGET lubancore_sdk_search_probe PROPERTY
    MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")
endif()
file(GLOB LUBANCORE_FOCUSED_TEST_SOURCES CONFIGURE_DEPENDS
  "${_lubancore_tests_root}/integration/sdk/test_*.cpp")
list(SORT LUBANCORE_FOCUSED_TEST_SOURCES)
if(NOT LUBANCORE_FOCUSED_TEST_SOURCES)
  message(FATAL_ERROR "SDK build requires registered integration/sdk tests")
endif()
list(APPEND LUBANCORE_FOCUSED_TEST_SOURCES
  "${_lubancore_tests_root}/unit/api/test_usage_numeric_allocations.cpp"
  "${_lubancore_tests_root}/unit/packages/test_package_manifest.cpp"
  "${_lubancore_tests_root}/unit/tools/test_tool_job_coordinator.cpp"
  "${_lubancore_tests_root}/unit/tools/test_tool_job_start_transaction.cpp"
  "${_lubancore_tests_root}/unit/tools/test_tool_job_hold_recovery.cpp"
  "${_lubancore_tests_root}/unit/tools/test_tool_job_owned_registration.cpp"
  "${_lubancore_tests_root}/unit/tools/test_tool_job_owned_adoption.cpp"
  "${_lubancore_tests_root}/unit/tools/test_tool_job_post_live_invocation.cpp"
  "${_lubancore_tests_root}/unit/tools/test_run_command_execution_limits.cpp"
  "${_lubancore_tests_root}/unit/trajectory/test_session_recovery_view.cpp"
  "${_lubancore_tests_root}/unit/trajectory/test_journal_native_receipts.cpp"
  "${_lubancore_tests_root}/unit/trajectory/test_managed_session_ownership.cpp"
  "${_lubancore_tests_root}/unit/trajectory/test_managed_session_reservation.cpp"
  "${_lubancore_tests_root}/unit/memory/test_memory_project_commit_handoff.cpp"
  "${_lubancore_tests_root}/unit/trajectory_v3/test_v3_journal_receipts.cpp"
  "${_lubancore_tests_root}/unit/trajectory_v3/test_v3_journal_owner.cpp"
  "${_lubancore_tests_root}/unit/platform/test_atomic_write.cpp"
  "${_lubancore_tests_root}/unit/tools/test_lua_protected.cpp"
  "${_lubancore_tests_root}/unit/trajectory_v3/test_v3_result_store.cpp"
  "${_lubancore_tests_root}/unit/trajectory_v3/test_v3_result_immutable_publication.cpp"
  "${_lubancore_tests_root}/unit/runtime/test_session_resources.cpp"
  "${_lubancore_tests_root}/unit/runtime/test_session_execution.cpp"
  "${_lubancore_tests_root}/unit/runtime/test_execution_owner.cpp"
  "${_lubancore_tests_root}/unit/runtime/test_subagent_terminal_receipt.cpp"
  "${_lubancore_tests_root}/unit/runtime/test_child_foreground_integration.cpp"
  "${_lubancore_tests_root}/unit/runtime/test_child_parent_observation.cpp"
  "${_lubancore_tests_root}/unit/runtime/test_child_history_adoption.cpp"
  "${_lubancore_tests_root}/unit/runtime/test_scoped_turn_bindings.cpp")
list(APPEND LUBANCORE_FOCUSED_TEST_SOURCES
  "${_lubancore_tests_root}/unit/runtime/test_owned_job_admission.cpp"
  "${_lubancore_tests_root}/unit/runtime/test_middleware_native_receipts.cpp"
  "${_lubancore_tests_root}/unit/hooks/test_middleware_dispatch_cause.cpp"
  "${_lubancore_tests_root}/unit/hooks/test_middleware_job_post_contract.cpp")
if(NOT LUBANCORE_WITH_LUA)
  list(FILTER LUBANCORE_FOCUSED_TEST_SOURCES EXCLUDE REGEX "/test_(lubancore_lua|lua_protected)\\.cpp$")
endif()
set(_lubancore_tests_exclude)
if(LUBANCODE_BUILD_CLI)
  set(_lubancore_tests_exclude EXCLUDE_FROM_ALL)
endif()
add_executable(lubancore_sdk_tests ${_lubancore_tests_exclude}
  "${_lubancore_tests_root}/support/main.cpp"
  "${_lubancore_tests_root}/support/fake_http_server.cpp"
  # The result-component fixtures call the production reader without exporting
  # its private symbols from the SDK DLL. Session and installed-host cases call
  # the SDK's hidden reader through the public Session API.
  "${CMAKE_SOURCE_DIR}/src/sdk/results.cpp"
  # The private pending implementation is compiled into the reference fixture;
  # its symbols stay hidden in the SDK DLL. Public Session cases use the DLL.
  "${CMAKE_SOURCE_DIR}/src/sdk/approval.cpp"
  # The CAS fixture uses the real SDK Memory opening/report module privately.
  "${CMAKE_SOURCE_DIR}/src/sdk/memory.cpp"
  # Real private Action host adapters exercise native sink receipts without
  # exporting new private symbols or adding a public writer-fault option.
  "${CMAKE_SOURCE_DIR}/src/sdk/action_dispatch.cpp"
  # The internal turn-binding fixture calls the same producer/strict reader;
  # it grants no extra shared-library ABI or alternate execution stack.
  "${CMAKE_SOURCE_DIR}/src/sdk/operation_ledger.cpp"
  # The same private Job producer is used by reference fixtures, not exported.
  "${CMAKE_SOURCE_DIR}/src/sdk/job_operations.cpp"
  "${CMAKE_SOURCE_DIR}/src/sdk/adapters.cpp"
  "${CMAKE_SOURCE_DIR}/src/sdk/command_jobs.cpp"
  "${CMAKE_SOURCE_DIR}/src/sdk/command_jobs_opening.cpp"
  # The private storage guards exercise the real adapter without exporting it
  # from the shared SDK. Public Session fixtures still call the shared library.
  "${CMAKE_SOURCE_DIR}/src/sdk/named_results.cpp"
  # The public-only child acceptance source is also built after relocation. It
  # belongs to these fixture executables, never the SDK library closure.
  "${CMAKE_SOURCE_DIR}/examples/sdk-consumer/subagents.cpp"
  "${CMAKE_SOURCE_DIR}/examples/sdk-consumer/lua_build_profile.cpp"
  "${CMAKE_SOURCE_DIR}/examples/sdk-consumer/actions.cpp"
  "${CMAKE_SOURCE_DIR}/examples/sdk-consumer/todo_write.cpp"
  "${CMAKE_SOURCE_DIR}/examples/sdk-consumer/agentic_rag.cpp"
  "${CMAKE_SOURCE_DIR}/examples/sdk-consumer/web_fetch.cpp"
  "${CMAKE_SOURCE_DIR}/examples/sdk-consumer/web_search.cpp"
  "${CMAKE_SOURCE_DIR}/examples/sdk-consumer/command_jobs.cpp"
  "${CMAKE_SOURCE_DIR}/examples/sdk-consumer/named_results.cpp"
  "${CMAKE_SOURCE_DIR}/examples/sdk-consumer/journal_owner.cpp"
  ${LUBANCORE_FOCUSED_TEST_SOURCES})
if(LUBANCORE_WITH_LUA)
  target_sources(lubancore_sdk_tests PRIVATE "${CMAKE_SOURCE_DIR}/examples/sdk-consumer/lua.cpp")
endif()
target_link_libraries(lubancore_sdk_tests PRIVATE
  lubancode_runtime lubancore_sdk doctest::doctest)
target_include_directories(lubancore_sdk_tests PRIVATE "${_lubancore_tests_root}/support")
target_compile_definitions(lubancore_sdk_tests PRIVATE
  LUBANCORE_CONSUMER_WITH_LUA=$<BOOL:${LUBANCORE_WITH_LUA}>
  LUBANCORE_TEST_JOB_POST_SDK=1
  LUBANCORE_TEST_USAGE_NUMERIC_FAULT_PROBE="$<TARGET_FILE:lubancore_usage_numeric_fault_probe>"
  LUBANCODE_TEST_FIXTURES_DIR="${_lubancore_tests_root}/fixtures"
  LUBANCORE_TEST_SEARCH_PROBE="$<TARGET_FILE:lubancore_sdk_search_probe>"
  LUBANCORE_TEST_COMMAND_LIMITS_PROBE="$<TARGET_FILE:lubancore_command_limits_probe>")
add_dependencies(lubancore_sdk_tests lubancore_sdk_search_probe lubancore_command_limits_probe)
add_dependencies(lubancore_sdk_tests lubancore_usage_numeric_fault_probe)
target_compile_features(lubancore_sdk_tests PRIVATE cxx_std_23)
if(CMAKE_DL_LIBS)
  target_link_libraries(lubancore_sdk_tests PRIVATE ${CMAKE_DL_LIBS})
endif()
target_compile_definitions(lubancore_sdk_tests PRIVATE
  LUBANCORE_TEST_SHARED_MODULE="$<TARGET_FILE:lubancore_sdk>"
  LUBANCORE_TEST_ALLOCATION_EVIDENCE_ROOT="${CMAKE_BINARY_DIR}/test-evidence/sdk-focused/allocation-matrix")
_lubancode_apply_pch(lubancore_sdk_tests "${_lubancore_tests_root}/support/pch.hpp")
# With PCH OFF the header is force-included, so main.cpp needs its doctest
# implementation macro on the command line (same as lubancode_tests).
set_source_files_properties("${_lubancore_tests_root}/support/main.cpp"
  PROPERTIES SKIP_PRECOMPILE_HEADERS ON
  COMPILE_DEFINITIONS DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN)
# MSVC appends Release/Debug, beside the SDK DLL and its app-local dependencies.
set_target_properties(lubancore_sdk_tests PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
if(WIN32)
  target_link_libraries(lubancore_sdk_tests PRIVATE ws2_32)
endif()
if(MSVC)
  # /FS keeps concurrent PDB writers safe; /MP only where it helps (VS without
  # a compiler launcher), since sccache cannot cache multi-file /MP calls.
  target_compile_options(lubancore_sdk_tests PRIVATE /FS)
  _lubancode_apply_msvc_mp(lubancore_sdk_tests)
endif()
if(TARGET lubancode_tests)
  if(CMAKE_DL_LIBS)
    target_link_libraries(lubancode_tests PRIVATE ${CMAKE_DL_LIBS})
  endif()
  if(WIN32)
    # tests/CMakeLists.txt stages runtime DLLs beside lubancode_tests.exe,
    # so Windows loads that adjacent copy rather than the top-level build DLL.
    set(_lubancore_tests_shared_module "$<TARGET_FILE_DIR:lubancode_tests>/$<TARGET_FILE_NAME:lubancore_sdk>")
  else()
    set(_lubancore_tests_shared_module "$<TARGET_FILE:lubancore_sdk>")
  endif()
  target_compile_definitions(lubancode_tests PRIVATE
    LUBANCORE_TEST_SHARED_MODULE="${_lubancore_tests_shared_module}"
    LUBANCORE_TEST_ALLOCATION_EVIDENCE_ROOT="${CMAKE_BINARY_DIR}/test-evidence/sdk-focused/allocation-matrix")
  if(LUBANCODE_ASAN_TEST_PROFILE)
    add_dependencies(lubancode_tests lubancore_sdk_search_probe)
  else()
    add_dependencies(lubancode_tests lubancore_sdk_tests)
  endif()
  target_compile_definitions(lubancode_tests PRIVATE
    LUBANCORE_TEST_JOB_POST_SDK=1
    LUBANCORE_TEST_SEARCH_PROBE="$<TARGET_FILE:lubancore_sdk_search_probe>")
endif()
# CI sweep plan for test_lubancore_allocation_owner.cpp. Defaults keep the one
# original exhaustive registration. SHARDS>1 registers one CTest per shard (each
# a separate process with its own evidence tree) so ctest --parallel spreads the
# sweep; STRIDE samples refusal ordinals; MATERIAL_STRIDE samples archived
# materials. scripts/ci/check_sdk_focused.py reads the same cache values.
set(LUBANCORE_ALLOCATION_SWEEP_SHARDS 1 CACHE STRING "Allocation refusal sweep CTest shards (CI)")
set(LUBANCORE_ALLOCATION_SWEEP_STRIDE 1 CACHE STRING "Allocation refusal sweep ordinal stride (CI)")
set(LUBANCORE_ALLOCATION_MATERIAL_STRIDE 1 CACHE STRING "Allocation refusal material archive stride (CI)")
foreach(_lubancore_plan_value IN ITEMS ${LUBANCORE_ALLOCATION_SWEEP_SHARDS}
    ${LUBANCORE_ALLOCATION_SWEEP_STRIDE} ${LUBANCORE_ALLOCATION_MATERIAL_STRIDE})
  if(NOT _lubancore_plan_value MATCHES "^[1-9][0-9]*$")
    message(FATAL_ERROR "Allocation sweep plan values must be positive integers")
  endif()
endforeach()
set(_lubancore_allocation_plan_env)
if(NOT LUBANCORE_ALLOCATION_SWEEP_STRIDE EQUAL 1 OR NOT LUBANCORE_ALLOCATION_MATERIAL_STRIDE EQUAL 1)
  list(APPEND _lubancore_allocation_plan_env
    "LUBANCORE_ALLOCATION_SWEEP_STRIDE=${LUBANCORE_ALLOCATION_SWEEP_STRIDE}"
    "LUBANCORE_ALLOCATION_MATERIAL_STRIDE=${LUBANCORE_ALLOCATION_MATERIAL_STRIDE}")
endif()
set(_lubancore_allocation_sharded FALSE)
foreach(sdk_source IN LISTS LUBANCORE_FOCUSED_TEST_SOURCES)
  get_filename_component(sdk_basename "${sdk_source}" NAME)
  if(sdk_basename STREQUAL "test_lubancore_allocation_owner.cpp" AND LUBANCORE_ALLOCATION_SWEEP_SHARDS GREATER 1)
    set(_lubancore_allocation_sharded TRUE)  # registered as shards after this loop
    continue()
  endif()
  if(NOT sdk_basename MATCHES "^test_([A-Za-z0-9_]+)\\.cpp$")
    message(FATAL_ERROR "Invalid SDK test filename: ${sdk_basename}")
  endif()
  set(sdk_stem "${CMAKE_MATCH_1}")
  set(sdk_test "sdk.focused.${sdk_stem}")
  add_test(NAME "${sdk_test}"
    COMMAND lubancore_sdk_tests "--source-file=*${sdk_basename}")
  set_tests_properties("${sdk_test}" PROPERTIES
    LABELS "sdk-focused" TIMEOUT 300
    ENVIRONMENT "LUBANCODE_TRAJECTORY_V3_NEW_SESSIONS=0")
  if(sdk_basename STREQUAL "test_lubancore_allocation_owner.cpp")
    # Actual three-path baselines contain thousands of points each. Preserve
    # every fresh Runtime and the original integration/ASan source registration.
    set_tests_properties("${sdk_test}" PROPERTIES TIMEOUT 3600 RESOURCE_LOCK "sdk-allocation-matrix")
    if(TEST "integration.sdk.lubancore_allocation_owner")
      set_tests_properties("integration.sdk.lubancore_allocation_owner" PROPERTIES TIMEOUT 3600 RESOURCE_LOCK "sdk-allocation-matrix")
    endif()
  endif()
  if(sdk_basename STREQUAL "test_lubancore_web_fetch.cpp" OR sdk_basename STREQUAL "test_lubancore_web_search.cpp")
    set_property(TEST "${sdk_test}" APPEND PROPERTY ENVIRONMENT "NO_PROXY=127.0.0.1" "no_proxy=127.0.0.1")
  endif()
  # SDK-only and combined builds keep this fixed-duration shell fixture isolated
  # from other CTest processes, while its own four concurrent contexts still run.
  if(WIN32 AND sdk_basename STREQUAL "test_run_command_execution_limits.cpp")
    set_tests_properties("${sdk_test}" PROPERTIES RUN_SERIAL TRUE)
  endif()
  if(sdk_basename STREQUAL "test_atomic_write.cpp")
    set(sdk_original_test "unit.platform.atomic_write")
    set_tests_properties("${sdk_test}" PROPERTIES RESOURCE_LOCK "platform-atomic-write")
    if(TEST "${sdk_original_test}")
      set_tests_properties("${sdk_original_test}" PROPERTIES RESOURCE_LOCK "platform-atomic-write")
    endif()
  elseif(sdk_basename STREQUAL "test_package_manifest.cpp")
    set(sdk_original_test "unit.packages.package_manifest")
  elseif(sdk_basename STREQUAL "test_session_recovery_view.cpp")
    set(sdk_original_test "unit.trajectory.session_recovery_view")
  elseif(sdk_basename STREQUAL "test_memory_project_commit_handoff.cpp")
    set(sdk_original_test "unit.memory.memory_project_commit_handoff")
    set_tests_properties("${sdk_test}" PROPERTIES RESOURCE_LOCK "memory-project-handoff")
    if(TEST "${sdk_original_test}")
      set_tests_properties("${sdk_original_test}" PROPERTIES RESOURCE_LOCK "memory-project-handoff")
    endif()
  elseif(sdk_basename STREQUAL "test_managed_session_ownership.cpp" OR
         sdk_basename STREQUAL "test_managed_session_reservation.cpp")
    set(sdk_original_test "unit.trajectory.${sdk_stem}")
    set_tests_properties("${sdk_test}" PROPERTIES RESOURCE_LOCK "managed-session-opening")
    if(TEST "${sdk_original_test}")
      set_tests_properties("${sdk_original_test}" PROPERTIES RESOURCE_LOCK "managed-session-opening")
    endif()
  elseif(sdk_basename STREQUAL "test_v3_result_store.cpp")
    set(sdk_original_test "unit.trajectory_v3.v3_result_store")
    set_tests_properties("${sdk_test}" PROPERTIES RESOURCE_LOCK "trajectory-v3-result-store")
    if(TEST "${sdk_original_test}")
      set_tests_properties("${sdk_original_test}" PROPERTIES RESOURCE_LOCK "trajectory-v3-result-store")
    endif()
  elseif(sdk_basename STREQUAL "test_v3_result_immutable_publication.cpp")
    set(sdk_original_test "unit.trajectory_v3.v3_result_immutable_publication")
    set_tests_properties("${sdk_test}" PROPERTIES RESOURCE_LOCK "platform-atomic-write")
    if(TEST "${sdk_original_test}")
      set_tests_properties("${sdk_original_test}" PROPERTIES RESOURCE_LOCK "platform-atomic-write")
    endif()
  elseif(sdk_basename STREQUAL "test_lubancore_named_result_guards.cpp")
    set(sdk_original_test "integration.sdk.lubancore_named_result_guards")
    set_tests_properties("${sdk_test}" PROPERTIES RESOURCE_LOCK "platform-atomic-write")
    if(TEST "${sdk_original_test}")
      set_tests_properties("${sdk_original_test}" PROPERTIES RESOURCE_LOCK "platform-atomic-write")
    endif()
  elseif(sdk_basename STREQUAL "test_v3_journal_receipts.cpp")
    set(sdk_original_test "unit.trajectory_v3.v3_journal_receipts")
    set_tests_properties("${sdk_test}" PROPERTIES RESOURCE_LOCK "trajectory-v3-journal-receipts")
    if(TEST "${sdk_original_test}")
      set_tests_properties("${sdk_original_test}" PROPERTIES RESOURCE_LOCK "trajectory-v3-journal-receipts")
    endif()
  elseif(sdk_basename STREQUAL "test_lubancore_owned_job_deadline.cpp")
    set(sdk_original_test "integration.sdk.lubancore_owned_job_deadline")
    set_tests_properties("${sdk_test}" PROPERTIES RESOURCE_LOCK "sdk-owned-job-deadline")
    if(TEST "${sdk_original_test}")
      set_tests_properties("${sdk_original_test}" PROPERTIES RESOURCE_LOCK "sdk-owned-job-deadline")
    endif()
  elseif(sdk_basename STREQUAL "test_lubancore_job_operations.cpp")
    set(sdk_original_test "integration.sdk.lubancore_job_operations")
    set_tests_properties("${sdk_test}" PROPERTIES RESOURCE_LOCK "sdk-job-operations")
    if(TEST "${sdk_original_test}")
      set_tests_properties("${sdk_original_test}" PROPERTIES RESOURCE_LOCK "sdk-job-operations")
    endif()
  elseif(sdk_basename STREQUAL "test_lubancore_memory_learning.cpp")
    set(sdk_original_test "integration.sdk.lubancore_memory_learning")
    set_tests_properties("${sdk_test}" PROPERTIES RESOURCE_LOCK "sdk-memory-learning")
    if(TEST "${sdk_original_test}")
      set_tests_properties("${sdk_original_test}" PROPERTIES RESOURCE_LOCK "sdk-memory-learning")
    endif()
  elseif(sdk_basename STREQUAL "test_lubancore_package_inventory.cpp")
    set(sdk_original_test "integration.sdk.lubancore_package_inventory")
    set_tests_properties("${sdk_test}" PROPERTIES RESOURCE_LOCK "sdk-package-inventory")
    if(TEST "${sdk_original_test}")
      set_tests_properties("${sdk_original_test}" PROPERTIES RESOURCE_LOCK "sdk-package-inventory")
    endif()
  elseif(sdk_basename STREQUAL "test_lubancore_lua_build_profile.cpp")
    set(sdk_original_test "integration.sdk.lubancore_lua_build_profile")
    set_tests_properties("${sdk_test}" PROPERTIES RESOURCE_LOCK "sdk-lua-build-profile")
    if(TEST "${sdk_original_test}")
      set_tests_properties("${sdk_original_test}" PROPERTIES RESOURCE_LOCK "sdk-lua-build-profile")
    endif()
  elseif(sdk_basename STREQUAL "test_lua_protected.cpp")
    set(sdk_original_test "unit.tools.lua_protected")
  elseif(sdk_basename STREQUAL "test_tool_job_coordinator.cpp" OR
         sdk_basename STREQUAL "test_tool_job_start_transaction.cpp" OR
         sdk_basename STREQUAL "test_tool_job_hold_recovery.cpp" OR
         sdk_basename STREQUAL "test_tool_job_owned_registration.cpp" OR
         sdk_basename STREQUAL "test_tool_job_owned_adoption.cpp" OR
         sdk_basename STREQUAL "test_tool_job_post_live_invocation.cpp" OR
         sdk_basename STREQUAL "test_run_command_execution_limits.cpp")
    set(sdk_original_test "unit.tools.${sdk_stem}")
    set_tests_properties("${sdk_test}" PROPERTIES RESOURCE_LOCK "tools-${sdk_stem}")
    if(TEST "${sdk_original_test}")
      set_tests_properties("${sdk_original_test}" PROPERTIES RESOURCE_LOCK "tools-${sdk_stem}")
    endif()
  elseif(sdk_basename STREQUAL "test_middleware_dispatch_cause.cpp" OR
         sdk_basename STREQUAL "test_middleware_job_post_contract.cpp")
    set(sdk_original_test "unit.hooks.${sdk_stem}")
  elseif(sdk_basename STREQUAL "test_session_resources.cpp" OR
         sdk_basename STREQUAL "test_session_execution.cpp" OR
         sdk_basename STREQUAL "test_execution_owner.cpp" OR
         sdk_basename STREQUAL "test_subagent_terminal_receipt.cpp" OR
         sdk_basename STREQUAL "test_child_foreground_integration.cpp" OR
         sdk_basename STREQUAL "test_child_parent_observation.cpp" OR
         sdk_basename STREQUAL "test_child_history_adoption.cpp" OR
         sdk_basename STREQUAL "test_owned_job_admission.cpp" OR
         sdk_basename STREQUAL "test_middleware_native_receipts.cpp" OR
         sdk_basename STREQUAL "test_scoped_turn_bindings.cpp")
    set(sdk_original_test "unit.runtime.${sdk_stem}")
  else()
    set(sdk_original_test "integration.sdk.${sdk_stem}")
  endif()
  if(TEST "${sdk_original_test}")
    get_test_property("${sdk_original_test}" ENVIRONMENT sdk_test_environment)
    if(NOT sdk_test_environment STREQUAL "NOTFOUND")
      set_tests_properties("${sdk_test}" PROPERTIES ENVIRONMENT "${sdk_test_environment}")
    endif()
  endif()
  if(sdk_basename STREQUAL "test_lubancore_allocation_owner.cpp" AND _lubancore_allocation_plan_env)
    set_property(TEST "${sdk_test}" APPEND PROPERTY ENVIRONMENT ${_lubancore_allocation_plan_env})
  endif()
endforeach()
# Sharded allocation sweep registration (see the plan cache values above).
if(_lubancore_allocation_sharded)
  set(sdk_basename "test_lubancore_allocation_owner.cpp")
  math(EXPR _lubancore_last_shard "${LUBANCORE_ALLOCATION_SWEEP_SHARDS} - 1")
  foreach(_lubancore_shard RANGE 0 ${_lubancore_last_shard})
    set(_lubancore_shard_test "sdk.focused.lubancore_allocation_owner.shard${_lubancore_shard}")
    add_test(NAME "${_lubancore_shard_test}"
      COMMAND lubancore_sdk_tests "--source-file=*${sdk_basename}")
    # COST starts the long shards first; no shared lock, each shard owns
    # allocation-matrix/shard-<i> and a private scratch root.
    set_tests_properties("${_lubancore_shard_test}" PROPERTIES
      LABELS "sdk-focused" TIMEOUT 3600 COST 100000
      ENVIRONMENT "LUBANCODE_TRAJECTORY_V3_NEW_SESSIONS=0")
    set_property(TEST "${_lubancore_shard_test}" APPEND PROPERTY ENVIRONMENT
      "LUBANCORE_ALLOCATION_SWEEP_SHARD=${_lubancore_shard}/${LUBANCORE_ALLOCATION_SWEEP_SHARDS}"
      "LUBANCORE_ALLOCATION_SWEEP_STRIDE=${LUBANCORE_ALLOCATION_SWEEP_STRIDE}"
      "LUBANCORE_ALLOCATION_MATERIAL_STRIDE=${LUBANCORE_ALLOCATION_MATERIAL_STRIDE}")
    if(TEST "integration.sdk.lubancore_allocation_owner")
      set_tests_properties("${_lubancore_shard_test}" PROPERTIES RESOURCE_LOCK "sdk-allocation-matrix")
    endif()
  endforeach()
  if(TEST "integration.sdk.lubancore_allocation_owner")
    set_tests_properties("integration.sdk.lubancore_allocation_owner" PROPERTIES TIMEOUT 3600 RESOURCE_LOCK "sdk-allocation-matrix")
  endif()
endif()
