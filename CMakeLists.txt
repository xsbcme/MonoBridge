cmake_minimum_required(VERSION 3.24)
project(MonoBridge VERSION 0.1.3 LANGUAGES CXX)

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)
find_package(Threads REQUIRED)

option(MONOBRIDGE_BINARY_PACKAGE "Require the generated binary package manifest" OFF)
option(MONOBRIDGE_BUILD_MONO "Build the Mono symbol-based backend" ON)
option(MONOBRIDGE_BUILD_HOOKS "Build managed method-hook session support" ON)
option(MONOBRIDGE_BUILD_NATIVE_HOOKS "Build the default native method-hook provider" ON)
option(MONOBRIDGE_BUILD_RUNTIMEDETOUR_COMPAT "Build the optional managed RuntimeDetour compatibility adapter tests" OFF)
set(MONOBRIDGE_MONO_RUNTIME_DLL "" CACHE FILEPATH "Mono runtime DLL used for embedded managed hook tests")
set(MONOBRIDGE_MONO_CONFIG_DIR "" CACHE PATH "Mono etc directory used for embedded managed hook tests")
set(MONOBRIDGE_MONO_ASSEMBLY_PATH "" CACHE STRING "Additional Mono assembly search paths for embedded managed hook tests")
option(MONOBRIDGE_BUILD_EXAMPLES "Build the standalone example" ${PROJECT_IS_TOP_LEVEL})
option(MONOBRIDGE_BUILD_TESTS "Build framework contract tests" ${PROJECT_IS_TOP_LEVEL})
option(MONOBRIDGE_WARNINGS_AS_ERRORS "Treat framework warnings as errors" OFF)

if(MONOBRIDGE_BUILD_TESTS)
    include(CTest)
endif()

function(monobridge_configure target export_name)
    set_target_properties(${target} PROPERTIES EXPORT_NAME ${export_name})
    target_compile_features(${target} PUBLIC cxx_std_17)
    target_include_directories(${target} PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
    if(MSVC)
        target_compile_options(${target} PRIVATE /W4 /permissive- /EHsc /utf-8)
        if(MONOBRIDGE_WARNINGS_AS_ERRORS)
            target_compile_options(${target} PRIVATE /WX)
        endif()
    else()
        target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
        if(MONOBRIDGE_WARNINGS_AS_ERRORS)
            target_compile_options(${target} PRIVATE -Werror)
        endif()
    endif()
endfunction()

add_library(monobridge_runtime STATIC
    src/runtime.cpp
    src/runtime_state.cpp
    src/hook_safe_runtime.cpp
    src/scope.cpp
    src/invocation.cpp
    src/scheduler.cpp
    src/AccessDiagnostics.cpp
    src/BindingRegistry.cpp
    src/WritePolicy.cpp
    src/error.cpp)
add_library(MonoBridge::Runtime ALIAS monobridge_runtime)
monobridge_configure(monobridge_runtime Runtime)
target_link_libraries(monobridge_runtime PUBLIC Threads::Threads)
add_library(monobridge_executor_serial STATIC src/executor.cpp)
add_library(MonoBridge::Executor.Serial ALIAS monobridge_executor_serial)
monobridge_configure(monobridge_executor_serial Executor.Serial)
target_link_libraries(monobridge_executor_serial PUBLIC MonoBridge::Runtime)
add_library(monobridge_application STATIC src/capabilities.cpp src/resources.cpp src/features.cpp)
add_library(MonoBridge::Application ALIAS monobridge_application)
monobridge_configure(monobridge_application Application)
target_link_libraries(monobridge_application PUBLIC MonoBridge::Runtime)
set(monobridge_install_targets monobridge_runtime monobridge_application monobridge_executor_serial)

if(MONOBRIDGE_BUILD_HOOKS)
    add_library(monobridge_hooks STATIC src/hooks.cpp src/hooks/HookSafeAccess.cpp)
    add_library(MonoBridge::Hooks ALIAS monobridge_hooks)
    monobridge_configure(monobridge_hooks Hooks)
    target_link_libraries(monobridge_hooks PUBLIC MonoBridge::Runtime)
    list(APPEND monobridge_install_targets monobridge_hooks)
endif()

if(MONOBRIDGE_BUILD_NATIVE_HOOKS)
    if(NOT WIN32 OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
        message(STATUS "Native hook provider requires Windows x64; skipping")
    elseif(NOT MONOBRIDGE_BUILD_HOOKS)
        message(FATAL_ERROR "MONOBRIDGE_BUILD_NATIVE_HOOKS requires MONOBRIDGE_BUILD_HOOKS")
    else()
        add_library(monobridge_hooks_native STATIC
            src/hooks/NativeHookProvider.cpp
            src/hooks/HookDiagnostics.cpp
            src/hooks/PatchChain.cpp
            src/hooks/native/NativeMethodHook.cpp
            src/hooks/native/MethodEntryResolver.cpp
            third_party/hde64/hde64.cpp)
        add_library(MonoBridge::Hooks.Native ALIAS monobridge_hooks_native)
        monobridge_configure(monobridge_hooks_native Hooks.Native)
        target_include_directories(monobridge_hooks_native PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/third_party/hde64")
        target_link_libraries(monobridge_hooks_native PUBLIC MonoBridge::Hooks)
        list(APPEND monobridge_install_targets monobridge_hooks_native)
    endif()
endif()

if(MONOBRIDGE_BUILD_MONO)
    add_library(monobridge_mono_host STATIC
        backends/mono/mono_backend.cpp
        backends/mono/bridge_session.cpp)
    add_library(MonoBridge::Mono.Host ALIAS monobridge_mono_host)
    monobridge_configure(monobridge_mono_host Mono.Host)
    target_link_libraries(monobridge_mono_host PUBLIC MonoBridge::Runtime)
    if(WIN32)
        target_sources(monobridge_mono_host PRIVATE platform/win32/loaded_module.cpp)
    endif()
    add_library(monobridge_mono STATIC backends/mono/mono_default.cpp)
    add_library(MonoBridge::Mono ALIAS monobridge_mono)
    monobridge_configure(monobridge_mono Mono)
    target_link_libraries(monobridge_mono PUBLIC MonoBridge::Mono.Host MonoBridge::Executor.Serial)
    list(APPEND monobridge_install_targets monobridge_mono_host monobridge_mono)
endif()

add_library(monobridge_full INTERFACE)
add_library(MonoBridge::Full ALIAS monobridge_full)
set_target_properties(monobridge_full PROPERTIES EXPORT_NAME Full)
target_link_libraries(monobridge_full INTERFACE
    MonoBridge::Runtime
    MonoBridge::Executor.Serial
    MonoBridge::Application)
if(TARGET MonoBridge::Hooks)
    target_link_libraries(monobridge_full INTERFACE MonoBridge::Hooks)
endif()
if(MONOBRIDGE_BUILD_MONO)
    target_link_libraries(monobridge_full INTERFACE MonoBridge::Mono)
endif()
if(TARGET MonoBridge::Hooks.Native)
    target_link_libraries(monobridge_full INTERFACE MonoBridge::Hooks.Native)
endif()
list(APPEND monobridge_install_targets monobridge_full)

if(MONOBRIDGE_BUILD_EXAMPLES)
    add_executable(monobridge_layered_counter samples/layered_counter.cpp)
    target_link_libraries(monobridge_layered_counter PRIVATE MonoBridge::Application)
    if(MSVC)
        target_compile_options(monobridge_layered_counter PRIVATE /W4 /EHsc /utf-8)
    endif()
    add_executable(monobridge_counter samples/native_counter.cpp)
    target_link_libraries(monobridge_counter PRIVATE MonoBridge::Runtime)
    target_include_directories(monobridge_counter PRIVATE samples)
    if(MSVC)
        target_compile_options(monobridge_counter PRIVATE /W4 /EHsc /utf-8)
    endif()
endif()

if(MONOBRIDGE_BUILD_TESTS AND BUILD_TESTING)
    if(TARGET monobridge_layered_counter)
        add_test(NAME monobridge.layered_example COMMAND monobridge_layered_counter)
    endif()
    add_executable(monobridge_application_tests tests/application_tests.cpp)
    target_link_libraries(monobridge_application_tests PRIVATE MonoBridge::Application)
    target_include_directories(monobridge_application_tests PRIVATE samples)
    if(MSVC)
        target_compile_options(monobridge_application_tests PRIVATE /W4 /EHsc /utf-8)
    endif()
    add_test(NAME monobridge.application_contracts COMMAND monobridge_application_tests)
    set_tests_properties(monobridge.application_contracts PROPERTIES TIMEOUT 30)
    add_executable(monobridge_contract_tests tests/runtime_tests.cpp)
    target_link_libraries(monobridge_contract_tests PRIVATE MonoBridge::Runtime)
    target_include_directories(monobridge_contract_tests PRIVATE samples)
    if(MSVC)
        target_compile_options(monobridge_contract_tests PRIVATE /W4 /EHsc /utf-8)
    endif()
    add_test(NAME monobridge.contracts COMMAND monobridge_contract_tests)
    set_tests_properties(monobridge.contracts PROPERTIES TIMEOUT 30)
    add_executable(monobridge_lifecycle_regression_tests tests/lifecycle_regression_tests.cpp)
    target_link_libraries(monobridge_lifecycle_regression_tests PRIVATE MonoBridge::Runtime)
    monobridge_configure(monobridge_lifecycle_regression_tests LifecycleTests)
    add_test(NAME monobridge.lifecycle_regressions COMMAND monobridge_lifecycle_regression_tests)
    set_tests_properties(monobridge.lifecycle_regressions PROPERTIES TIMEOUT 30 LABELS "runtime;lifecycle;local")

    # Local access-layer harness: binding generation, write verification,
    # diagnostics and hook-safe scalar field access. No game or Mono DLL needed.
    if(TARGET MonoBridge::Hooks)
        add_executable(monobridge_access_local_tests tests/access_local_tests.cpp)
        target_link_libraries(monobridge_access_local_tests PRIVATE MonoBridge::Runtime MonoBridge::Hooks)
        if(MSVC)
            target_compile_options(monobridge_access_local_tests PRIVATE /W4 /EHsc /utf-8)
        endif()
        add_test(NAME monobridge.access_local COMMAND monobridge_access_local_tests)
        set_tests_properties(monobridge.access_local PROPERTIES TIMEOUT 60 LABELS "runtime;access;local")
    endif()

    if(TARGET MonoBridge::Hooks)
        # Resource-lifecycle tests replace the platform implementation with a
        # deterministic fake; no executable memory or external process is used.
        add_executable(monobridge_provider_lifecycle_tests
            tests/provider_lifecycle_tests.cpp src/hooks/NativeHookProvider.cpp src/hooks/HookDiagnostics.cpp)
        target_link_libraries(monobridge_provider_lifecycle_tests PRIVATE MonoBridge::Hooks)
        monobridge_configure(monobridge_provider_lifecycle_tests ProviderLifecycleTests)
        add_test(NAME monobridge.provider_lifecycle COMMAND monobridge_provider_lifecycle_tests)
        set_tests_properties(monobridge.provider_lifecycle PROPERTIES TIMEOUT 30 LABELS "lifecycle;local")
        add_executable(monobridge_hook_tests tests/hook_tests.cpp)
        target_link_libraries(monobridge_hook_tests PRIVATE MonoBridge::Hooks)
        target_include_directories(monobridge_hook_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/samples)
        if(MSVC)
            target_compile_options(monobridge_hook_tests PRIVATE /W4 /EHsc /utf-8)
        endif()
        add_test(NAME monobridge.hooks COMMAND monobridge_hook_tests)
        set_tests_properties(monobridge.hooks PROPERTIES TIMEOUT 30)
    endif()
    if(TARGET MonoBridge::Hooks.Native)
        add_executable(monobridge_native_hook_tests tests/native_hook_tests.cpp)
        target_link_libraries(monobridge_native_hook_tests PRIVATE MonoBridge::Hooks.Native)
        if(MSVC)
            target_compile_options(monobridge_native_hook_tests PRIVATE /W4 /EHsc /utf-8)
        endif()
        add_test(NAME monobridge.native_hooks COMMAND monobridge_native_hook_tests)
        set_tests_properties(monobridge.native_hooks PROPERTIES TIMEOUT 30)

        # Local full-chain harness: fake Mono backend + detour + diagnostics.
        # Runs on any Windows x64 host; no game process or Mono runtime needed.
        add_executable(monobridge_hook_local_tests tests/hook_local_tests.cpp)
        target_link_libraries(monobridge_hook_local_tests PRIVATE MonoBridge::Hooks.Native)
        if(MSVC)
            target_compile_options(monobridge_hook_local_tests PRIVATE /W4 /EHsc /utf-8)
        endif()
        add_test(NAME monobridge.hook_local COMMAND monobridge_hook_local_tests)
        set_tests_properties(monobridge.hook_local PROPERTIES TIMEOUT 60 LABELS "native;hooks;local")
    endif()
    add_executable(monobridge_object_lifecycle_tests tests/object_lifecycle_tests.cpp)
    target_link_libraries(monobridge_object_lifecycle_tests PRIVATE MonoBridge::Runtime)
    if(MSVC)
        target_compile_options(monobridge_object_lifecycle_tests PRIVATE /W4 /EHsc /utf-8)
    endif()
    add_test(NAME monobridge.object_lifecycle COMMAND monobridge_object_lifecycle_tests)
    set_tests_properties(monobridge.object_lifecycle PROPERTIES TIMEOUT 30)
    if(MONOBRIDGE_BUILD_MONO)
        add_executable(monobridge_host_link_tests tests/host_link_tests.cpp)
        target_link_libraries(monobridge_host_link_tests PRIVATE MonoBridge::Mono.Host)
        add_test(NAME monobridge.host_link COMMAND monobridge_host_link_tests)
        add_executable(monobridge_mono_tests tests/mono_backend_tests.cpp)
        target_link_libraries(monobridge_mono_tests PRIVATE MonoBridge::Mono)
        if(MSVC)
            target_compile_options(monobridge_mono_tests PRIVATE /W4 /EHsc /utf-8)
        endif()
        add_test(NAME monobridge.mono_contracts COMMAND monobridge_mono_tests)
        set_tests_properties(monobridge.mono_contracts PROPERTIES TIMEOUT 30)
        add_executable(monobridge_bridge_protocol_tests tests/bridge_protocol_tests.cpp)
        target_link_libraries(monobridge_bridge_protocol_tests PRIVATE MonoBridge::Mono)
        target_include_directories(monobridge_bridge_protocol_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/backends/mono)
        if(MSVC)
            target_compile_options(monobridge_bridge_protocol_tests PRIVATE /W4 /EHsc /utf-8)
        endif()
        add_test(NAME monobridge.bridge_protocol COMMAND monobridge_bridge_protocol_tests)
        set_tests_properties(monobridge.bridge_protocol PROPERTIES TIMEOUT 30)

        # Managed tests use the Windows .NET Framework 4 C# compiler. Kept as an
        # explicit target (not a CTest case) so configurations without csc.exe still
        # configure and run the native suite.
        if(WIN32)
            add_custom_target(monobridge_managed_tests
                COMMAND "${CMAKE_CURRENT_SOURCE_DIR}/scripts/build_managed_tests.cmd"
                WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
                COMMENT "Compile and run managed ObjectTable tests via csc.exe"
                VERBATIM)
            if(TARGET MonoBridge::Hooks)
                find_program(MONOBRIDGE_CSC_EXECUTABLE NAMES csc.exe
                    PATHS "$ENV{WINDIR}/Microsoft.NET/Framework64/v4.0.30319"
                          "$ENV{WINDIR}/Microsoft.NET/Framework/v4.0.30319")
                find_program(MONOBRIDGE_POWERSHELL_EXECUTABLE NAMES pwsh.exe powershell.exe powershell)
                if(MONOBRIDGE_CSC_EXECUTABLE AND MONOBRIDGE_POWERSHELL_EXECUTABLE)
                    set(_managed_hook_root "${CMAKE_CURRENT_BINARY_DIR}/managed-hooks")
                    set(_managed_core_tests "${_managed_hook_root}/core/MonoBridge.Hooks.Tests.exe")
                    add_custom_command(OUTPUT "${_managed_core_tests}" "${_managed_hook_root}/core/MonoBridge.Hooks.dll"
                        COMMAND "${MONOBRIDGE_POWERSHELL_EXECUTABLE}" -NoProfile -ExecutionPolicy Bypass
                            -File "${CMAKE_CURRENT_SOURCE_DIR}/scripts/build_managed_hook_tests.ps1"
                            -OutputDirectory "${_managed_hook_root}"
                        DEPENDS scripts/build_managed_hook_tests.ps1
                            managed/MonoBridge.Hooks/HookCatalog.cs managed/MonoBridge.Hooks/HookSession.cs
                            managed/MonoBridge.Hooks/Providers.cs managed/MonoBridge.Hooks/Bridge.cs
                            managed/MonoBridge.Hooks.Tests/CoreTests.cs
                        COMMENT "Compile dependency-free managed Hook contracts"
                        VERBATIM)
                    add_custom_target(monobridge_managed_hook_tests ALL DEPENDS "${_managed_core_tests}")
                    add_test(NAME monobridge.managed_hook_contracts COMMAND "${_managed_core_tests}")
                    set_tests_properties(monobridge.managed_hook_contracts PROPERTIES TIMEOUT 30 LABELS "managed;contracts;local")
                    add_executable(monobridge_mono_hook_runner tests/mono_hook_runner.cpp)
                    if(MSVC)
                        target_compile_options(monobridge_mono_hook_runner PRIVATE /W4 /EHsc /utf-8)
                    endif()
                    if(MONOBRIDGE_MONO_RUNTIME_DLL AND MONOBRIDGE_MONO_CONFIG_DIR)
                        if(NOT EXISTS "${MONOBRIDGE_MONO_RUNTIME_DLL}" OR
                           NOT IS_DIRECTORY "${MONOBRIDGE_MONO_CONFIG_DIR}")
                            message(FATAL_ERROR "Configured Mono runtime DLL or config directory does not exist")
                        endif()
                        set(_managed_core_paths "${_managed_hook_root}/core")
                        if(MONOBRIDGE_MONO_ASSEMBLY_PATH)
                            string(APPEND _managed_core_paths ";${MONOBRIDGE_MONO_ASSEMBLY_PATH}")
                        endif()
                        add_test(NAME monobridge.mono_hook_contracts COMMAND monobridge_mono_hook_runner
                            "${MONOBRIDGE_MONO_RUNTIME_DLL}" "${MONOBRIDGE_MONO_CONFIG_DIR}"
                            "${_managed_core_paths}" "${_managed_core_tests}")
                        set_tests_properties(monobridge.mono_hook_contracts PROPERTIES TIMEOUT 60 LABELS "mono;managed;contracts")
                    endif()
                    if(MONOBRIDGE_BUILD_RUNTIMEDETOUR_COMPAT)
                        find_program(MONOBRIDGE_NUGET_EXECUTABLE NAMES nuget.exe nuget REQUIRED)
                        add_custom_target(monobridge_managed_hook_compat_tests ALL
                            COMMAND "${MONOBRIDGE_POWERSHELL_EXECUTABLE}" -NoProfile -ExecutionPolicy Bypass
                                -File "${CMAKE_CURRENT_SOURCE_DIR}/scripts/build_managed_hook_tests.ps1"
                                -OutputDirectory "${_managed_hook_root}"
                                -NuGetExecutable "${MONOBRIDGE_NUGET_EXECUTABLE}" -IncludeRuntimeDetour
                            COMMENT "Compile explicitly enabled RuntimeDetour compatibility fixtures"
                            VERBATIM)
                        add_dependencies(monobridge_managed_hook_compat_tests monobridge_managed_hook_tests)
                        if(MONOBRIDGE_MONO_RUNTIME_DLL AND MONOBRIDGE_MONO_CONFIG_DIR)
                            set(_managed_compat_paths "${_managed_hook_root}/runtime-detour")
                            if(MONOBRIDGE_MONO_ASSEMBLY_PATH)
                                string(APPEND _managed_compat_paths ";${MONOBRIDGE_MONO_ASSEMBLY_PATH}")
                            endif()
                            add_test(NAME monobridge.mono_hooks COMMAND monobridge_mono_hook_runner
                                "${MONOBRIDGE_MONO_RUNTIME_DLL}" "${MONOBRIDGE_MONO_CONFIG_DIR}"
                                "${_managed_compat_paths}"
                                "${_managed_hook_root}/runtime-detour/MonoBridge.Hooks.RuntimeDetour.Tests.exe")
                            set_tests_properties(monobridge.mono_hooks PROPERTIES TIMEOUT 60 LABELS "mono;managed;compatibility")
                        endif()
                    endif()
                else()
                    message(STATUS "Managed Hook contract tests require csc.exe and PowerShell; native tests remain enabled")
                endif()
            endif()
        endif()
    endif()
endif()

if(MONOBRIDGE_BUILD_TESTS AND BUILD_TESTING AND WIN32 AND TARGET MonoBridge::Mono
   AND MONOBRIDGE_MONO_RUNTIME_DLL AND MONOBRIDGE_MONO_CONFIG_DIR)
    set(_owned_fixture_paths "${CMAKE_CURRENT_BINARY_DIR}/owned-fixture")
    if(MONOBRIDGE_MONO_ASSEMBLY_PATH)
        string(APPEND _owned_fixture_paths ";${MONOBRIDGE_MONO_ASSEMBLY_PATH}")
    endif()
    find_program(MONOBRIDGE_CSC_EXECUTABLE NAMES csc.exe
        PATHS "$ENV{WINDIR}/Microsoft.NET/Framework64/v4.0.30319"
              "$ENV{WINDIR}/Microsoft.NET/Framework/v4.0.30319")
    if(NOT MONOBRIDGE_CSC_EXECUTABLE)
        message(FATAL_ERROR "csc.exe is required for the owned Mono lifecycle fixture")
    endif()
    set(_owned_fixture "${CMAKE_CURRENT_BINARY_DIR}/owned-fixture/OwnedLifecycleFixture.dll")
    file(TO_NATIVE_PATH "${_owned_fixture}" _owned_fixture_native)
    file(TO_NATIVE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/OwnedLifecycleFixture.cs" _owned_fixture_source)
    add_custom_command(OUTPUT "${_owned_fixture}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/owned-fixture"
        COMMAND "${CMAKE_COMMAND}" -E env --unset=LIB
            "${MONOBRIDGE_CSC_EXECUTABLE}" /nologo /target:library
            "/out:${_owned_fixture_native}" "${_owned_fixture_source}"
        DEPENDS tests/fixtures/OwnedLifecycleFixture.cs VERBATIM)
    add_custom_target(monobridge_owned_mono_fixture DEPENDS "${_owned_fixture}")
    add_executable(monobridge_mono_lifecycle_smoke tests/mono_lifecycle_smoke.cpp)
    target_link_libraries(monobridge_mono_lifecycle_smoke PRIVATE MonoBridge::Mono)
    monobridge_configure(monobridge_mono_lifecycle_smoke MonoLifecycleSmoke)
    add_dependencies(monobridge_mono_lifecycle_smoke monobridge_owned_mono_fixture)
    add_test(NAME monobridge.mono_lifecycle_smoke COMMAND monobridge_mono_lifecycle_smoke
        "${MONOBRIDGE_MONO_RUNTIME_DLL}" "${MONOBRIDGE_MONO_CONFIG_DIR}"
        "${_owned_fixture_paths}" "${_owned_fixture}")
    set_tests_properties(monobridge.mono_lifecycle_smoke PROPERTIES TIMEOUT 60 LABELS "mono;lifecycle;local")
endif()

install(DIRECTORY managed/MonoBridge.Managed managed/MonoBridge.Managed.Tests
    DESTINATION ${CMAKE_INSTALL_DATADIR}/monobridge/managed
    PATTERN "*.bak*" EXCLUDE PATTERN "*~" EXCLUDE
    PATTERN "bin" EXCLUDE PATTERN "obj" EXCLUDE)
if(MONOBRIDGE_BUILD_HOOKS)
    install(DIRECTORY managed/MonoBridge.Hooks
        DESTINATION ${CMAKE_INSTALL_DATADIR}/monobridge/managed
        PATTERN "*.bak*" EXCLUDE PATTERN "bin" EXCLUDE PATTERN "obj" EXCLUDE)
endif()
if(MONOBRIDGE_BUILD_HOOKS AND MONOBRIDGE_BUILD_RUNTIMEDETOUR_COMPAT)
    install(DIRECTORY managed/MonoBridge.Hooks.RuntimeDetour
        DESTINATION ${CMAKE_INSTALL_DATADIR}/monobridge/managed
        PATTERN "bin" EXCLUDE PATTERN "obj" EXCLUDE)
endif()
install(TARGETS ${monobridge_install_targets}
    EXPORT MonoBridgeTargets ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}/$<CONFIG>)
if(MSVC)
    foreach(target IN LISTS monobridge_install_targets)
        set_target_properties(${target} PROPERTIES
            COMPILE_PDB_NAME "${target}"
            COMPILE_PDB_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/pdb")
        install(FILES "${CMAKE_CURRENT_BINARY_DIR}/pdb/$<CONFIG>/${target}.pdb"
            DESTINATION ${CMAKE_INSTALL_LIBDIR}/$<CONFIG>
            CONFIGURATIONS Debug RelWithDebInfo OPTIONAL)
    endforeach()
endif()
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
    PATTERN "mono.hpp" EXCLUDE PATTERN "*.bak*" EXCLUDE PATTERN "*~" EXCLUDE)
if(MONOBRIDGE_BUILD_MONO)
    install(FILES include/monobridge/mono.hpp
        DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/monobridge)
endif()
install(EXPORT MonoBridgeTargets NAMESPACE MonoBridge::
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/MonoBridge)
install(FILES docs/architecture.md docs/architecture.en.md
    docs/host-object-architecture.md docs/host-object-architecture.en.md
    docs/integration.md docs/integration.en.md
    docs/lifecycle-regressions.md docs/lifecycle-regressions.en.md
    docs/managed-hook-boundaries.md docs/managed-hook-boundaries.en.md
    docs/validation.md docs/validation.en.md
    DESTINATION ${CMAKE_INSTALL_DATADIR}/monobridge/docs COMPONENT Documentation)
configure_package_config_file(cmake/MonoBridgeConfig.cmake.in
    ${CMAKE_CURRENT_BINARY_DIR}/MonoBridgeConfig.cmake
    INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/MonoBridge)
write_basic_package_version_file(
    ${CMAKE_CURRENT_BINARY_DIR}/MonoBridgeConfigVersion.cmake
    VERSION ${PROJECT_VERSION} COMPATIBILITY SameMinorVersion)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/MonoBridgeConfig.cmake
    ${CMAKE_CURRENT_BINARY_DIR}/MonoBridgeConfigVersion.cmake
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/MonoBridge)

install(FILES LICENSE DESTINATION ${CMAKE_INSTALL_DATADIR}/monobridge)
