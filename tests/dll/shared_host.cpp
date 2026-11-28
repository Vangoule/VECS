// Host of the shared-library test: owns the ECS (VECS lives in vecs_shared_lib), loads systems from
// vecs_shared_module and checks they behave exactly like systems defined in the host.
#include "shared_types.hpp"

#include <cstdio>

static int g_failures = 0;
#define EXPECT(...) do { if (!(__VA_ARGS__)) { ++g_failures; std::printf("  [FAIL] %s:%d  %s\n", __FILE__, __LINE__, #__VA_ARGS__); } } while (0)

int main()
{
	VECS::ECS ecs({ .workerThreads = 3 });
	VECS::Universe* universe = ecs.createUniverse();
	constexpr int COUNT = 2000;
	for (int i = 0; i < COUNT; ++i)
	{
		VECS::Entity e = universe->createEntity();
		universe->emplaceComponent<SharedPosition>(e);
		universe->emplaceComponent<SharedVelocity>(e, SharedVelocity{ {}, 1.0f, 2.0f });
	}

	moduleRegister(&ecs, VECS_DEBUG_CHECKS != 0);
	const uint64_t health = VECS::runtimeTypeId(SHARED_HEALTH_NAME);
	EXPECT(universe->getComponentTypeInfo(health).runtime); // registered by the module, visible here
	universe->eachComponent<SharedPosition>([&](VECS::Entity e, SharedPosition&) { universe->attachComponentRaw(e, health); });
	ecs.flush();

	const int assertsBefore = vecsSharedTestAssertCount();
	for (int frame = 0; frame < 3; ++frame)
		ecs.tick(0.25f);

	const ModuleReport* report = moduleReport();
	EXPECT(report->ticks == 3);
	EXPECT(report->ticksWithAccess == 3); // the module sees the access declaration set by the library
	EXPECT(report->rawChunks > 0);
	if (ecs.getThreadPool() && ecs.getThreadPool()->concurrency() > 1)
		EXPECT(report->workerJobs > 0); // insideParallelWork() is true in workers for module code

	bool moved = true, regenerated = true;
	universe->eachEntity<const SharedPosition>([&](VECS::Entity e, const SharedPosition& p) {
		moved &= p.x == 0.75f && p.y == 1.5f;
		const auto* h = static_cast<const SharedHealthLayout*>(universe->readComponentRaw(e, health));
		regenerated &= h && h->hp == 3;
	});
	EXPECT(moved);
	EXPECT(regenerated);

	// Deferred attaches queued by module code on worker threads were merged and applied by the library.
	ecs.flush();
	uint32_t spawned = 0;
	universe->eachComponent<const SharedSpawned>([&](const SharedSpawned&) { ++spawned; });
	EXPECT(spawned == COUNT);

	// The cheating system (debug builds) is caught by the access check although it was compiled in another module.
	const int asserts = vecsSharedTestAssertCount() - assertsBefore;
	EXPECT(asserts == (VECS_DEBUG_CHECKS ? 3 : 0)); // once per tick

	// Snapshots include the module's run-time type.
	VECS::Snapshot snapshot;
	EXPECT(universe->saveSnapshot(snapshot));
	EXPECT(universe->loadSnapshot(snapshot));

	std::printf("  [%s] systems, queries and run-time types across a shared VECS library\n", g_failures ? "FAIL" : "PASS");
	return g_failures == 0 ? 0 : 1;
}
