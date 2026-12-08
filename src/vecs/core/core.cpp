#include "vecs/core/core.hpp"

namespace VECS
{
	ECS::ECS(const ECSConfig& config)
		: m_config(config),
		  m_threadPool(config.executor.runChunks ? std::make_unique<ThreadPool>(config.executor)
		               : (config.workerThreads > 0 ? std::make_unique<ThreadPool>(config.workerThreads) : nullptr)),
		  m_systemManager(m_eventManager)
	{
		m_systemManager.setThreadPool(m_threadPool.get());
	}

	ECS::~ECS()
	{
		/*Systems shut down while the universe still exists.*/
		m_systemManager.clear();
		m_universe.reset();
	}

	Universe* ECS::createUniverse(const UniverseConfig& config)
	{
		if (m_universe)
			return nullptr;

		m_universe = std::make_unique<Universe>(m_eventManager, config);
		m_universe->setThreadPool(m_threadPool.get());
		m_systemManager.setUniverse(m_universe.get());
		return m_universe.get();
	}

	void ECS::destroyUniverse()
	{
		m_systemManager.setUniverse(nullptr);
		m_universe.reset();
	}

	Universe* ECS::resetUniverse()
	{
		if (!m_universe)
			return createUniverse();

		const UniverseConfig config = m_universe->getConfig();
		const auto reservations = m_universe->getComponentReservations();
		const auto runtimeTypes = m_universe->getRuntimeComponents();
		destroyUniverse();
		Universe* universe = createUniverse(config);
		for (const RuntimeComponentType& type : runtimeTypes)
			universe->registerRuntimeComponent(type.desc());
		universe->applyReservations(reservations);
		return universe;
	}

	void ECS::flush()
	{
		if (!m_universe)
			return;
		m_universe->tick();
		m_eventManager.dispatchQueued();
	}

	void ECS::tick(float dt)
	{
		if (!m_universe)
			return;

		flush();

		if (m_systemManager.hasSystems(UpdatePhase::Fixed) && m_config.fixedTimestep > 0)
		{
			m_accumulator += dt;
			uint32_t steps = 0;
			while (m_accumulator >= m_config.fixedTimestep && steps < m_config.maxFixedStepsPerTick)
			{
				m_systemManager.runPhase(UpdatePhase::Fixed, m_config.fixedTimestep);
				m_accumulator -= m_config.fixedTimestep;
				++steps;
				if (!m_universe)
					return;
				flush();
			}
			if (m_accumulator >= m_config.fixedTimestep)
				m_accumulator = 0.0f; /*too far behind: drop the backlog instead of spiralling*/
		}

		m_systemManager.runPhase(UpdatePhase::Variable, dt);
	}

	void ECS::tick()
	{
		const auto now = std::chrono::steady_clock::now();
		const float dt = m_hasLastTick ? std::chrono::duration<float>(now - m_lastTick).count() : 0.0f;
		m_lastTick = now;
		m_hasLastTick = true;
		tick(dt);
	}
}
