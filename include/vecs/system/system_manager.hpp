#pragma once
#include "system.hpp"
#include "system_access.hpp"

#include <concepts>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

namespace VECS
{
	class EventManager;
	class ThreadPool;
	class Universe;

	/*Runs systems ordered by priority (then registration order), separately for each UpdatePhase.
	  Consecutive systems whose declared access does not conflict form a batch that runs in parallel on
	  the thread pool; exclusive systems (the default) run alone on the calling thread, so a program that
	  never declares access behaves exactly like a sequential loop.
	  Registering/removing systems is main-thread only; it is allowed from inside an exclusive system's
	  tick and takes effect from the next phase (a removed system is shut down immediately and not ticked again).*/
	VECS_DLL_WARNINGS_PUSH
	class VECS_API SystemManager
	{
	public:
		explicit SystemManager(EventManager& eventManager) : m_eventManager(eventManager) {}
		~SystemManager() { clear(); }
		SystemManager(const SystemManager&) = delete;
		SystemManager& operator=(const SystemManager&) = delete;

		/*Registers a system owned by the caller; it must stay alive until removed or the ECS is destroyed.
		  Returns false if it is already registered.*/
		bool registerSystem(System* system, const SystemOptions& options = {});

		/*Creates and registers a system owned by the manager.*/
		template<std::derived_from<System> SystemType, typename... Args>
		SystemType& addSystem(Args&&... args)
		{
			return addSystemWith<SystemType>(SystemOptions{}, std::forward<Args>(args)...);
		}

		template<std::derived_from<System> SystemType, typename... Args>
		SystemType& addSystemWith(const SystemOptions& options, Args&&... args)
		{
			auto owned = std::make_unique<SystemType>(std::forward<Args>(args)...);
			SystemType& ref = *owned;
			m_owned.push_back(std::move(owned));
			registerSystem(&ref, options);
			return ref;
		}

		/*Shuts down and unregisters a system (destroying it if owned, after the current phase if running).
		  Returns false if not registered.*/
		bool removeSystem(System* system);

		/*Shuts down and removes every system (reverse order).*/
		void clear();

		/*Points every system at a new universe (or nullptr).*/
		void setUniverse(Universe* universe);

		/*Thread pool used for parallel batches; nullptr runs everything on the calling thread.*/
		void setThreadPool(ThreadPool* pool) { m_threadPool = pool; }

		/*Runs every system of one phase once.*/
		void runPhase(UpdatePhase phase, float dt);

		/*Runs the Fixed phase then the Variable phase once, both with dt (for use without ECS).*/
		void tick(float dt)
		{
			runPhase(UpdatePhase::Fixed, dt);
			runPhase(UpdatePhase::Variable, dt);
		}

		size_t size() const;

		bool hasSystems(UpdatePhase phase) const;

		/*Number of batches the phase runs as (systems in one batch run in parallel). For tests and profiling.*/
		size_t batchCount(UpdatePhase phase);

	private:
		struct Entry
		{
			System* system;
			SystemOptions options;
			SystemAccess access;
			uint64_t order;
			bool removed = false;
		};

		struct Batch
		{
			uint32_t first;
			uint32_t count;
			bool exclusive;
		};

		void rebuild();
		void runEntry(Entry& entry, float dt);
		void applyDeferredChanges();

		EventManager& m_eventManager;
		Universe* m_universe = nullptr;
		ThreadPool* m_threadPool = nullptr;
		std::vector<Entry> m_entries;        /*sorted by (phase, priority, order) after rebuild*/
		std::vector<Entry> m_added;          /*registered while running*/
		std::vector<Batch> m_batches[2];     /*per phase, indices into m_entries*/
		std::vector<std::unique_ptr<System>> m_owned;
		std::vector<System*> m_destroyLater; /*owned systems removed while running*/
		uint64_t m_nextOrder = 0;
		bool m_dirty = true;
		uint32_t m_running = 0;
	};
	VECS_DLL_WARNINGS_POP
}
