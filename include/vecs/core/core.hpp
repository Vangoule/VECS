#pragma once
#include "../system/system_manager.hpp"
#include "event_manager.hpp"
#include "thread_pool.hpp"
#include "universe.hpp"

#include <chrono>
#include <cstdint>
#include <memory>

namespace VECS
{
	struct ECSConfig
	{
		/*Worker threads in addition to the calling thread (0 = run everything on the calling thread).
		  Ignored when `executor.runChunks` is set.*/
		uint32_t workerThreads = ThreadPool::defaultWorkerCount();
		/*Optional external parallel executor (e.g. an engine job system). When set, VECS spawns no
		  worker threads of its own and runs parallelFor chunks through it.*/
		ParallelExecutor executor;
		/*Seconds per UpdatePhase::Fixed step.*/
		float fixedTimestep = 1.0f / 60.0f;
		/*Upper bound on fixed steps in one tick; time beyond it is dropped so a slow frame cannot snowball.*/
		uint32_t maxFixedStepsPerTick = 8;
	};

	/*Top level object: owns the event manager, the thread pool, the systems and (at most) one universe.*/
	VECS_DLL_WARNINGS_PUSH
	class VECS_API ECS
	{
	public:
		explicit ECS(const ECSConfig& config = {});
		~ECS();
		ECS(const ECS&) = delete;
		ECS& operator=(const ECS&) = delete;

		/*Creates the universe, returns nullptr if one already exists.*/
		Universe* createUniverse(const UniverseConfig& config = {});

		/*Destroys the universe; systems keep running only once a new one is created.*/
		void destroyUniverse();

		/*Destroys and recreates the universe with the same config, run-time component types and reservations
		  (entity, action and component capacities), returns the new one. Resources are not kept.*/
		Universe* resetUniverse();

		Universe* getUniverse() { return m_universe.get(); }
		SystemManager* getSystemManager() { return &m_systemManager; }
		EventManager* getEventManager() { return &m_eventManager; }
		ThreadPool* getThreadPool() { return m_threadPool.get(); }
		const ECSConfig& getConfig() const { return m_config; }

		/*Advances the simulation by dt seconds:
		    1. apply deferred requests and deliver queued events,
		    2. run the Fixed phase as many times as the accumulated time allows (applying requests after each step),
		    3. run the Variable phase once with dt.
		  Requests made by Variable systems are applied at the start of the next tick. Does nothing without a universe.*/
		void tick(float dt);

		/*Like tick(dt) with dt measured from the previous call (0 on the first call).*/
		void tick();

		/*Fraction of a fixed step accumulated but not yet simulated, in [0, 1): interpolate rendering with it.*/
		float getFixedAlpha() const { return m_config.fixedTimestep > 0 ? m_accumulator / m_config.fixedTimestep : 0.0f; }

		/*Applies deferred requests and delivers queued events now.*/
		void flush();

	private:
		ECSConfig m_config;
		/*Declaration order matters: the event manager outlives everything that emits into it, and the
		  thread pool outlives the systems and universe that use it.*/
		EventManager m_eventManager;
		std::unique_ptr<ThreadPool> m_threadPool;
		SystemManager m_systemManager;
		std::unique_ptr<Universe> m_universe;
		float m_accumulator = 0.0f;
		std::chrono::steady_clock::time_point m_lastTick{};
		bool m_hasLastTick = false;
	};
	VECS_DLL_WARNINGS_POP
}
