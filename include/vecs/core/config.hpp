#pragma once

/* Shared-library builds. VECS is a static library by default and VECS_API is empty.
   To put VECS inside a DLL / shared object (built standalone with -DVECS_BUILD_SHARED=ON, or compiled into
   your own engine DLL), define project-wide:
       VECS_SHARED     everywhere (the library and every module that uses it)
       VECS_EXPORTS    only while compiling the shared library that contains the VECS .cpp files
   Every module then shares one copy of VECS's per-thread state (declared-access checks, request shards,
   thread pool flags), so systems and queries defined in other modules behave exactly like local ones.
   VECS_API may also be predefined to anything you like. */
#ifndef VECS_API
#if defined(VECS_SHARED)
#if defined(_WIN32)
#if defined(VECS_EXPORTS)
#define VECS_API __declspec(dllexport)
#else
#define VECS_API __declspec(dllimport)
#endif
#else
#define VECS_API __attribute__((visibility("default")))
#endif
#else
#define VECS_API
#endif
#endif

/* Exported classes hold standard containers; every module is built with the same toolchain (required for a
   C++ DLL interface anyway), so MSVC's "needs to have dll-interface" warnings are noise. */
#if defined(_MSC_VER) && !defined(__clang__)
#define VECS_DLL_WARNINGS_PUSH __pragma(warning(push)) __pragma(warning(disable : 4251 4275))
#define VECS_DLL_WARNINGS_POP __pragma(warning(pop))
#else
#define VECS_DLL_WARNINGS_PUSH
#define VECS_DLL_WARNINGS_POP
#endif

/* Assertions. By default VECS_ASSERT is the standard assert (debug builds only).
   To route failures into your engine (log, break, throw) in every build type, define VECS_ASSERT_HANDLER
   project-wide to the name of a function you implement:
       /DVECS_ASSERT_HANDLER=myAssertHandler        void myAssertHandler(const char* message, const char* file, int line);
   The definition must be the same in every translation unit, including VECS's own .cpp files.
   In a shared build the handler is declared VECS_API (it lives in the same library as VECS); predefine
   VECS_ASSERT_HANDLER_API to change that. */
#ifndef VECS_ASSERT_HANDLER_API
#define VECS_ASSERT_HANDLER_API VECS_API
#endif
#ifndef VECS_ASSERT
#ifdef VECS_ASSERT_HANDLER
VECS_ASSERT_HANDLER_API void VECS_ASSERT_HANDLER(const char* message, const char* file, int line);
#define VECS_ASSERT(condition, message) do { if (!(condition)) VECS_ASSERT_HANDLER(message, __FILE__, __LINE__); } while (0)
#else
#include <cassert>
#define VECS_ASSERT(condition, message) assert((condition) && message)
#endif
#endif

/* Debug-only safety checks (handle lifetime, declared system access). On by default in debug builds;
   define VECS_DEBUG_CHECKS to 0 or 1 project-wide to force it. Every translation unit must agree. */
#ifndef VECS_DEBUG_CHECKS
#ifdef NDEBUG
#define VECS_DEBUG_CHECKS 0
#else
#define VECS_DEBUG_CHECKS 1
#endif
#endif

/* Alignment of every component array. 64 bytes = one cache line, and enough for AVX-512 loads. */
#ifndef VECS_COMPONENT_ALIGNMENT
#define VECS_COMPONENT_ALIGNMENT 64
#endif
