// Types and the exported function shared by the DLL type-ID test (dll_host.cpp + dll_module.cpp).
#pragma once
#include <vecs/vecs.hpp>

#if defined(_WIN32)
#if defined(VECS_TEST_BUILDING_MODULE)
#define VECS_TEST_API __declspec(dllexport)
#else
#define VECS_TEST_API __declspec(dllimport)
#endif
#else
#define VECS_TEST_API __attribute__((visibility("default")))
#endif

struct DllPosition : VECS::Component { float x = 0, y = 0; };
struct DllHealth : VECS::Component { int hp = 0; };
struct DllEvent : VECS::Event { int value = 0; };

/* Implemented in the shared library: attaches components, emits an event and reads a resource
   in a universe owned by the executable. */
extern "C" VECS_TEST_API int moduleWork(VECS::Universe* universe, VECS::Entity entity);
