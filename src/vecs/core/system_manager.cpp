#include "vecs/system/system_manager.hpp"
#include "vecs/core/thread_pool.hpp"
#include "vecs/core/universe.hpp"

#include <algorithm>

namespace VECS
{
	bool SystemManager::registerSystem(System* system, const SystemOptions& options)
	{
		if (!system)
			return false;
		auto registered = [system](const Entry& e) { return e.system == system && !e.removed; };
		if (std::any_of(m_entries.begin(), m_entries.end(), registered) || std::any_of(m_added.begin(), m_added.end(), registered))
			return false;

		Entry entry{ system, options, SystemAccess{}, m_nextOrder++ };
		system->declareAccess(entry.access);
		system->setUniverse(m_universe);
		system->setEventManager(&m_eventManager);
		(m_running ? m_added : m_entries).push_back(std::move(entry));
		m_dirty = true;
		system->init();
		return true;
	}

	bool SystemManager::removeSystem(System* system)
	{
		auto find = [system](std::vector<Entry>& list) {
			return std::find_if(list.begin(), list.end(), [system](const Entry& e) { return e.system == system && !e.removed; });
		};

		bool found = false;
		if (auto it = find(m_added); it != m_added.end())
		{
			m_added.erase(it);
			found = true;
		}
		else if (auto it2 = find(m_entries); it2 != m_entries.end())
		{
			if (m_running)
				it2->removed = true;
			else
				m_entries.erase(it2);
			found = true;
		}
		if (!found)
			return false;

		m_dirty = true;
		system->shutdown();
		if (m_running)
			m_destroyLater.push_back(system);
		else
			std::erase_if(m_owned, [system](const std::unique_ptr<System>& s) { return s.get() == system; });
		return true;
	}

	void SystemManager::clear()
	{
		VECS_ASSERT(m_running == 0, "SystemManager::clear called while systems are running");
		applyDeferredChanges();
		/*Shut down in reverse registration order.*/
		std::vector<Entry*> ordered;
		for (auto& e : m_entries)
			ordered.push_back(&e);
		std::sort(ordered.begin(), ordered.end(), [](const Entry* a, const Entry* b) { return a->order > b->order; });
		for (Entry* e : ordered)
			e->system->shutdown();
		m_entries.clear();
		m_batches[0].clear();
		m_batches[1].clear();
		m_owned.clear();
		m_dirty = true;
	}

	void SystemManager::setUniverse(Universe* universe)
	{
		m_universe = universe;
		for (auto& e : m_entries)
			e.system->setUniverse(universe);
		for (auto& e : m_added)
			e.system->setUniverse(universe);
	}

	size_t SystemManager::size() const
	{
		size_t n = m_added.size();
		for (const auto& e : m_entries)
			n += e.removed ? 0 : 1;
		return n;
	}

	bool SystemManager::hasSystems(UpdatePhase phase) const
	{
		for (const auto& e : m_entries)
			if (!e.removed && e.options.phase == phase)
				return true;
		for (const auto& e : m_added)
			if (e.options.phase == phase)
				return true;
		return false;
	}

	size_t SystemManager::batchCount(UpdatePhase phase)
	{
		if (m_dirty && !m_running)
			rebuild();
		return m_batches[static_cast<int>(phase)].size();
	}

	void SystemManager::rebuild()
	{
		std::stable_sort(m_entries.begin(), m_entries.end(), [](const Entry& a, const Entry& b) {
			if (a.options.phase != b.options.phase)
				return a.options.phase < b.options.phase;
			if (a.options.priority != b.options.priority)
				return a.options.priority < b.options.priority;
			return a.order < b.order;
		});

		/*Greedy batching that preserves order: a system joins the current batch only if it conflicts with
		  none of its members, so every pair of conflicting systems still runs in priority order.*/
		for (auto& batches : m_batches)
			batches.clear();
		for (uint32_t i = 0; i < m_entries.size(); ++i)
		{
			const Entry& entry = m_entries[i];
			auto& batches = m_batches[static_cast<int>(entry.options.phase)];
			const bool exclusive = entry.access.isExclusive();
			bool join = !batches.empty() && !exclusive && !batches.back().exclusive;
			if (join)
			{
				const Batch& current = batches.back();
				for (uint32_t j = current.first; j < current.first + current.count; ++j)
					if (m_entries[j].access.conflictsWith(entry.access))
					{
						join = false;
						break;
					}
			}
			if (join)
				++batches.back().count;
			else
				batches.push_back({ i, 1, exclusive });
		}
		m_dirty = false;
	}

	void SystemManager::runEntry(Entry& entry, float dt)
	{
		if (entry.removed)
			return;
		detail::AccessScope scope(&entry.access);
		/*Requests are keyed by the system's place in the schedule, not by the thread running it.*/
		detail::RequestScope requests(detail::systemContext(static_cast<uint32_t>(&entry - m_entries.data())));
		entry.system->tick(dt);
	}

	void SystemManager::applyDeferredChanges()
	{
		std::erase_if(m_entries, [](const Entry& e) { return e.removed; });
		for (auto& e : m_added)
			m_entries.push_back(std::move(e));
		m_added.clear();
		for (System* system : m_destroyLater)
			std::erase_if(m_owned, [system](const std::unique_ptr<System>& s) { return s.get() == system; });
		m_destroyLater.clear();
	}

	void SystemManager::runPhase(UpdatePhase phase, float dt)
	{
		if (!m_universe)
			return;
		if (m_dirty && !m_running)
			rebuild();

		++m_running;
		struct Finish
		{
			SystemManager& manager;
			~Finish()
			{
				if (--manager.m_running == 0)
				{
					manager.applyDeferredChanges();
					manager.m_dirty = true;
				}
			}
		} finish{ *this };

		for (const Batch& batch : m_batches[static_cast<int>(phase)])
		{
			if (batch.exclusive)
			{
				runEntry(m_entries[batch.first], dt);
				continue;
			}

			/*Non-exclusive systems always run inside a parallel section (even alone), so a system that makes
			  immediate structural changes is caught in debug builds no matter how it is batched.*/
			Universe::ParallelScope parallel(*m_universe);
			if (batch.count == 1 || !m_threadPool)
			{
				for (uint32_t i = batch.first; i < batch.first + batch.count; ++i)
					runEntry(m_entries[i], dt);
			}
			else
			{
				m_threadPool->parallelFor(batch.count, 1, [&](uint32_t begin, uint32_t end) {
					for (uint32_t i = begin; i < end; ++i)
						runEntry(m_entries[batch.first + i], dt);
				});
			}
		}
	}
}
