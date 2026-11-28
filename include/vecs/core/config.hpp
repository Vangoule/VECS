#pragma once

/* Assertions. By default VECS_ASSERT is the standard assert (debug builds only).
   To route failures into your engine (log, break, throw) in every build type, define VECS_ASSERT_HANDLER
   project-wide to the name of a function you implement:
       /DVECS_ASSERT_HANDLER=myAssertHandler        void myAssertHandler(const char* message, const char* file, int line);
   The definition must be the same in every translation unit, including VECS's own .cpp files. */
#ifndef VECS_ASSERT
#ifdef VECS_ASSERT_HANDLER
void VECS_ASSERT_HANDLER(const char* message, const char* file, int line);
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
