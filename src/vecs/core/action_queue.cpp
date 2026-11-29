#include "vecs/utils/stable_sort.hpp"
#include "vecs/core/action_queue.hpp"

#include <algorithm>

namespace VECS
{
	void ActionQueue::processActions()
	{
		/*Single buffer processed in place: actions queued while processing are appended after `count`
		  and run on the next call. Each action is moved out (under the lock) before it runs, so appends that
		  reallocate the buffer never move the action that is currently executing.*/
		size_t count;
		{
			std::lock_guard lock(m_lock);
			count = m_pending.size();
			/*Key order, so actions deferred from worker threads run in the same order every time.*/
			detail::stableSort(m_pending, m_sortScratch, [](const Entry& a, const Entry& b) { return a.key < b.key; });
		}
		size_t processed = 0;

		/*Drop processed actions even if one throws, so they are not replayed.*/
		struct Cleanup
		{
			ActionQueue& queue;
			size_t& processed;
			~Cleanup()
			{
				std::lock_guard lock(queue.m_lock);
				queue.m_pending.erase(queue.m_pending.begin(), queue.m_pending.begin() + static_cast<std::ptrdiff_t>(processed));
			}
		} cleanup{ *this, processed };

		while (processed < count)
		{
			Action action;
			{
				std::lock_guard lock(m_lock);
				action = std::move(m_pending[processed].action);
			}
			++processed;
			action.call();
		}
	}
}
