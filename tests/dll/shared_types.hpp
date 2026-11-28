// Shared by the shared-library test: VECS lives in vecs_shared_lib (built with VECS_SHARED + VECS_EXPORTS),
// systems and queries are defined in vecs_shared_module, and vecs_shared_host owns the ECS and ticks it.
// This is the layout of an engine DLL containing VECS, used by a game DLL and an executable.
#pragma once
#include <vecs/vecs.hpp>

#include <string_view>

#if defined(_WIN32)
#if defined(VECS_SHARED_TEST_BUILDING_MODULE)
#define VECS_SHARED_TEST_MODULE_API __declspec(dllexport)
#else
#define VECS_SHARED_TEST_MODULE_API __declspec(dllimport)
#endif
#else
#define VECS_SHARED_TEST_MODULE_API __attribute__((visibility("default")))
#endif

struct SharedPosition : VECS::Component { float x = 0, y = 0; };
struct SharedVelocity : VECS::Component { float x = 0, y = 0; };
struct SharedSpawned : VECS::Component { int frame = 0; };

/* A run-time component type, as a scripting language would register it. */
struct SharedHealthLayout { int hp; };
inline constexpr std::string_view SHARED_HEALTH_NAME = "Managed:SharedTest.Health";

/* Implemented in the library next to the assert handler (vecsSharedTestAssert counts instead of aborting). */
VECS_API int vecsSharedTestAssertCount();

/* What the module's systems observed while running on the host's thread pool. */
struct ModuleReport
{
	int ticks = 0;
	int ticksWithAccess = 0;   /*systems saw their own declaration through detail::currentAccess()*/
	int workerJobs = 0;        /*parallel callbacks that saw ThreadPool::insideParallelWork()*/
	int rawChunks = 0;
};

/* Registers the run-time type and the module's systems in an ECS owned by the host. */
extern "C" VECS_SHARED_TEST_MODULE_API void moduleRegister(VECS::ECS* ecs, bool includeCheater);
extern "C" VECS_SHARED_TEST_MODULE_API const ModuleReport* moduleReport();
