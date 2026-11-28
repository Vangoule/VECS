#pragma once
#include "action.hpp"
#include "sync.hpp"

#include <mutex>
#include <vector>

namespace VECS
{
	/*Queue of deferred generic actions (Universe::defer), applied at a well-defined point in the tick.
	  add/tryAdd are thread-safe; processActions must run on one thread with no concurrent adds
	  (Universe::tick guarantees this). Actions queued while processing run on the next call.*/
	VECS_DLL_WARNINGS_PUSH
	class VECS_API ActionQueue
	{
	public:
		void add(Action action)
		{
			std::lock_guard lock(m_lock);
			m_pending.push_back(std::move(action));
		}

		/*Adds only if it fits in the already allocated capacity (no allocation). Thread-safe.*/
		bool tryAddWithoutAllocating(Action& action)
		{
			std::lock_guard lock(m_lock);
			if (m_pending.size() >= m_pending.capacity())
				return false;
			m_pending.push_back(std::move(action));
			return true;
		}

		void processActions();

		size_t size() const
		{
			std::lock_guard lock(m_lock);
			return m_pending.size();
		}

		void clear()
		{
			std::lock_guard lock(m_lock);
			m_pending.clear();
		}

		void reserve(size_t count) { m_pending.reserve(count); }
		size_t capacity() const { return m_pending.capacity(); }
		size_t memoryUsage() const { return m_pending.capacity() * sizeof(Action); }

		/*The queue keeps its peak capacity so steady-state ticks never allocate; call this after a
		  one-off burst (e.g. level load) to give the memory back.*/
		void shrinkToFit() { m_pending.shrink_to_fit(); }

	private:
		std::vector<Action> m_pending;
		mutable SpinLock m_lock;
	};
	VECS_DLL_WARNINGS_POP
}
