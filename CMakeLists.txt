cmake_minimum_required(VERSION 3.21)
project(VECS VERSION 0.6.1 DESCRIPTION "Vangoule's Entity Component System" LANGUAGES CXX)

option(VECS_BUILD_TESTS "Build the VECS tests" ${PROJECT_IS_TOP_LEVEL})
option(VECS_BUILD_BENCHMARKS "Build the VECS benchmarks (Windows only)" OFF)
option(VECS_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" OFF)
option(VECS_BUILD_SHARED "Build VECS as a shared library (DLL / .so). Consumers get VECS_SHARED automatically" OFF)
option(VECS_REQUIRE_TRIVIAL_COMPONENTS "Reject components that are not trivially copyable (strict mode)" OFF)
set(VECS_SANITIZE "" CACHE STRING "Sanitizers for every target: address, undefined, thread (GCC/Clang), address (MSVC)")

include(GNUInstallDirs)
find_package(Threads REQUIRED)

if(VECS_SANITIZE)
	if(MSVC)
		add_compile_options(/fsanitize=${VECS_SANITIZE} /Zi)
		add_link_options(/INCREMENTAL:NO)
	else()
		add_compile_options(-fsanitize=${VECS_SANITIZE} -fno-omit-frame-pointer -g)
		add_link_options(-fsanitize=${VECS_SANITIZE})
	endif()
endif()

set(VECS_SOURCES
	${CMAKE_CURRENT_SOURCE_DIR}/src/vecs/component/runtime_storage.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/vecs/core/action_queue.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/vecs/core/core.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/vecs/core/system_manager.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/vecs/core/thread_pool.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/vecs/core/thread_state.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/vecs/core/universe.cpp)

function(vecs_set_warnings target)
	if(MSVC)
		target_compile_options(${target} PRIVATE /W4 /permissive- /utf-8)
		if(VECS_WARNINGS_AS_ERRORS)
			target_compile_options(${target} PRIVATE /WX)
		endif()
	else()
		target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
		if(VECS_WARNINGS_AS_ERRORS)
			target_compile_options(${target} PRIVATE -Werror)
		endif()
	endif()
endfunction()

if(VECS_BUILD_SHARED)
	add_library(vecs SHARED ${VECS_SOURCES})
	target_compile_definitions(vecs PUBLIC VECS_SHARED PRIVATE VECS_EXPORTS)
	set_target_properties(vecs PROPERTIES CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON)
else()
	add_library(vecs STATIC ${VECS_SOURCES})
endif()
add_library(VECS::vecs ALIAS vecs)
target_include_directories(vecs PUBLIC
	$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
	$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_compile_features(vecs PUBLIC cxx_std_20)
target_link_libraries(vecs PUBLIC Threads::Threads)
if(VECS_REQUIRE_TRIVIAL_COMPONENTS)
	target_compile_definitions(vecs PUBLIC VECS_REQUIRE_TRIVIAL_COMPONENTS)
endif()
set_target_properties(vecs PROPERTIES POSITION_INDEPENDENT_CODE ON)
vecs_set_warnings(vecs)

# A program built from the VECS sources directly, for configurations that need different defines than the
# library target (every translation unit, including VECS's own, must agree on VECS_* defines).
function(vecs_add_program name)
	cmake_parse_arguments(ARG "" "" "SOURCES;DEFINES;LIBS" ${ARGN})
	add_executable(${name} ${ARG_SOURCES} ${VECS_SOURCES})
	target_include_directories(${name} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
	target_compile_features(${name} PRIVATE cxx_std_20)
	target_compile_definitions(${name} PRIVATE ${ARG_DEFINES})
	target_link_libraries(${name} PRIVATE Threads::Threads ${ARG_LIBS})
	vecs_set_warnings(${name})
endfunction()

if(VECS_BUILD_TESTS)
	enable_testing()
	vecs_add_program(vecs_tests SOURCES tests/tests.cpp DEFINES VECS_ASSERT_HANDLER=vecsTestAssert)
	vecs_add_program(vecs_strict_tests SOURCES tests/trivial_components_test.cpp DEFINES VECS_REQUIRE_TRIVIAL_COMPONENTS)
	vecs_add_program(vecs_stress_test SOURCES tests/stress_test.cpp DEFINES VECS_ASSERT_HANDLER=vecsTestAssert)
	add_test(NAME tests COMMAND vecs_tests)
	add_test(NAME strict_tests COMMAND vecs_strict_tests)
	add_test(NAME stress_seed_1 COMMAND vecs_stress_test 1 50000)
	add_test(NAME stress_seed_2 COMMAND vecs_stress_test 2 50000)
	add_test(NAME stress_seed_3 COMMAND vecs_stress_test 3 50000)

	# Type IDs must agree across shared library boundaries.
	add_library(vecs_test_module SHARED tests/dll/dll_module.cpp ${VECS_SOURCES})
	target_include_directories(vecs_test_module PRIVATE include)
	target_compile_features(vecs_test_module PRIVATE cxx_std_20)
	target_link_libraries(vecs_test_module PRIVATE Threads::Threads)
	set_target_properties(vecs_test_module PROPERTIES CXX_VISIBILITY_PRESET hidden)
	add_executable(vecs_dll_test tests/dll/dll_host.cpp)
	target_link_libraries(vecs_dll_test PRIVATE vecs vecs_test_module)
	add_test(NAME dll_type_ids COMMAND vecs_dll_test)

	# VECS inside a shared library used by two other modules (engine DLL + game DLL + executable): systems,
	# queries, access checks, request shards and run-time types defined in one module, run by another.
	add_library(vecs_shared_lib SHARED ${VECS_SOURCES} tests/dll/shared_assert.cpp)
	target_include_directories(vecs_shared_lib PUBLIC include)
	target_compile_features(vecs_shared_lib PUBLIC cxx_std_20)
	target_compile_definitions(vecs_shared_lib PUBLIC VECS_SHARED VECS_ASSERT_HANDLER=vecsSharedTestAssert PRIVATE VECS_EXPORTS)
	target_link_libraries(vecs_shared_lib PUBLIC Threads::Threads)
	add_library(vecs_shared_module SHARED tests/dll/shared_module.cpp)
	target_link_libraries(vecs_shared_module PRIVATE vecs_shared_lib)
	add_executable(vecs_shared_host tests/dll/shared_host.cpp)
	target_link_libraries(vecs_shared_host PRIVATE vecs_shared_lib vecs_shared_module)
	set_target_properties(vecs_shared_lib vecs_shared_module PROPERTIES CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON)
	foreach(target vecs_shared_lib vecs_shared_module vecs_shared_host)
		vecs_set_warnings(${target})
	endforeach()
	add_test(NAME dll_shared_library COMMAND vecs_shared_host)

	if(WIN32)
		set_target_properties(vecs_test_module vecs_dll_test vecs_shared_lib vecs_shared_module vecs_shared_host PROPERTIES
			RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin RUNTIME_OUTPUT_DIRECTORY_DEBUG ${CMAKE_BINARY_DIR}/bin
			RUNTIME_OUTPUT_DIRECTORY_RELEASE ${CMAKE_BINARY_DIR}/bin)
	endif()
endif()

if(VECS_BUILD_BENCHMARKS AND WIN32)
	foreach(bench benchmark features_benchmark)
		add_executable(vecs_${bench} bench/${bench}.cpp)
		target_include_directories(vecs_${bench} PRIVATE bench)
		target_link_libraries(vecs_${bench} PRIVATE vecs psapi)
		if(MSVC)
			target_compile_options(vecs_${bench} PRIVATE /arch:AVX2)
		else()
			target_compile_options(vecs_${bench} PRIVATE -mavx2 -mfma)
		endif()
	endforeach()
endif()

# Install: find_package(VECS) then target_link_libraries(app PRIVATE VECS::vecs)
if(PROJECT_IS_TOP_LEVEL)
	include(CMakePackageConfigHelpers)
	install(TARGETS vecs EXPORT VECSTargets
		ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
		LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
		RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
	install(DIRECTORY include/vecs DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
	install(EXPORT VECSTargets NAMESPACE VECS:: DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/VECS)
	file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/VECSConfig.cmake.in
		"@PACKAGE_INIT@\ninclude(CMakeFindDependencyMacro)\nfind_dependency(Threads)\ninclude(\"\${CMAKE_CURRENT_LIST_DIR}/VECSTargets.cmake\")\n")
	configure_package_config_file(${CMAKE_CURRENT_BINARY_DIR}/VECSConfig.cmake.in ${CMAKE_CURRENT_BINARY_DIR}/VECSConfig.cmake
		INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/VECS)
	write_basic_package_version_file(${CMAKE_CURRENT_BINARY_DIR}/VECSConfigVersion.cmake COMPATIBILITY SameMinorVersion)
	install(FILES ${CMAKE_CURRENT_BINARY_DIR}/VECSConfig.cmake ${CMAKE_CURRENT_BINARY_DIR}/VECSConfigVersion.cmake
		DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/VECS)
endif()
