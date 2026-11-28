// A "game" module: systems and queries compiled here run on an ECS created by the host, with VECS in a third
// module. Template code (queries, access checks, request shards) is instantiated here and must use the
// library's per-thread state, not copies of its own.
#define VECS_SHARED_TEST_BUILDING_MODULE
#include "shared_types.hpp"

#include <atomic>

namespace
{
	ModuleReport g_report;
	std::atomic<int> g_workerJobs{ 0 };
	const uint64_t HEALTH = VECS::runtimeTypeId(SHARED_HEALTH_NAME);

	struct MoveSystem : VECS::System
	{
		void declareAccess(VECS::SystemAccess& access) override { m_access = &access.writes<SharedPosition>().reads<SharedVelocity>(); }

		void tick(float dt) override
		{
			++g_report.ticks;
			g_report.ticksWithAccess += VECS::detail::currentAccess() != nullptr && VECS::detail::currentAccess()->canWrite(VECS::typeHash<SharedPosition>);
			m_universe->parallelEachEntity<SharedPosition, const SharedVelocity>([dt](SharedPosition& p, const SharedVelocity& v) {
				p.x += v.x * dt;
				p.y += v.y * dt;
				if (VECS::ThreadPool::insideParallelWork())
					g_workerJobs.fetch_add(1, std::memory_order_relaxed);
			}, 64);
		}

		const VECS::SystemAccess* m_access = nullptr;
	};

	/*Works only through the raw API, like a C# system would.*/
	struct RegenSystem : VECS::System
	{
		void declareAccess(VECS::SystemAccess& access) override { access.writes(HEALTH).reads<SharedPosition>(); }

		void tick(float) override
		{
			const uint64_t ids[] = { HEALTH, VECS::typeHash<SharedPosition> };
			m_universe->eachChunkRaw({ ids, {}, 0b01 }, [&](const VECS::RawChunk& chunk) {
				++g_report.rawChunks;
				for (uint32_t i = 0; i < chunk.count; ++i)
				{
					static_cast<SharedHealthLayout*>(chunk.component(0, i))->hp += 1;
					/*Deferred structural change from a parallel section: goes through the library's request shards.*/
					if (static_cast<const SharedPosition*>(chunk.component(1, i))->x > 0.5f)
						m_universe->attachComponent(chunk.entities[i], SharedSpawned{ {}, 1 });
				}
			});
		}
	};

	/*Declares read-only access but writes: the debug access check must catch it from this module.*/
	struct CheatSystem : VECS::System
	{
		void declareAccess(VECS::SystemAccess& access) override { access.reads<SharedVelocity>(); }
		void tick(float) override { m_universe->eachComponent<SharedVelocity>([](SharedVelocity&) {}); }
	};
}

extern "C" void moduleRegister(VECS::ECS* ecs, bool includeCheater)
{
	VECS::Universe* universe = ecs->getUniverse();
	universe->registerRuntimeComponent({ 0, SHARED_HEALTH_NAME, sizeof(SharedHealthLayout), alignof(SharedHealthLayout) });
	universe->registerComponents<SharedSpawned>();
	VECS::SystemManager* systems = ecs->getSystemManager();
	systems->addSystem<MoveSystem>();
	systems->addSystem<RegenSystem>();
	if (includeCheater)
		systems->addSystem<CheatSystem>();
}

extern "C" const ModuleReport* moduleReport()
{
	g_report.workerJobs = g_workerJobs.load();
	return &g_report;
}
