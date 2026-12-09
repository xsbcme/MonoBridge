cmake_minimum_required(VERSION 3.24)
project(MonoBridge VERSION 0.1.2 LANGUAGES CXX)

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)
find_package(Threads REQUIRED)

option(MONOBRIDGE_BINARY_PACKAGE "Require the generated binary package manifest" OFF)
option(MONOBRIDGE_BUILD_MONO "Build the Mono symbol-based backend" ON)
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
    src/scope.cpp
    src/invocation.cpp
    src/scheduler.cpp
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
        endif()
    endif()
endif()

install(DIRECTORY managed/MonoBridge.Managed managed/MonoBridge.Managed.Tests
    DESTINATION ${CMAKE_INSTALL_DATADIR}/monobridge/managed
    PATTERN "*.bak*" EXCLUDE PATTERN "*~" EXCLUDE
    PATTERN "bin" EXCLUDE PATTERN "obj" EXCLUDE)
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
