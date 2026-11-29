#include "vecs/core/thread_pool.hpp"

namespace VECS
{
	namespace
	{
		thread_local bool t_insideJob = false;
	}

	bool ThreadPool::insideParallelWork()
	{
		return t_insideJob;
	}

	ThreadPool::ThreadPool(uint32_t workerThreads)
	{
		m_workers.reserve(workerThreads);
		for (uint32_t i = 0; i < workerThreads; ++i)
			m_workers.emplace_back([this] { workerLoop(); });
	}

	ThreadPool::~ThreadPool()
	{
		{
			std::lock_guard lock(m_mutex);
			m_stop = true;
		}
		m_wake.notify_all();
		for (auto& worker : m_workers)
			worker.join();
	}

	void ThreadPool::runChunks(Job& job)
	{
		const bool wasInside = t_insideJob;
		t_insideJob = true;
		for (uint32_t chunk; (chunk = job.nextChunk.fetch_add(1, std::memory_order_relaxed)) < job.chunks;)
		{
			const uint32_t begin = chunk * job.grain;
			const uint32_t end = std::min(begin + job.grain, job.count);
			detail::RequestScope scope(detail::chunkContext(job.fork, chunk));
			try
			{
				job.invoke(job.context, begin, end);
			}
			catch (...)
			{
				std::lock_guard lock(job.errorLock);
				if (!job.error)
					job.error = std::current_exception();
			}
			job.completedChunks.fetch_add(1, std::memory_order_acq_rel);
		}
		t_insideJob = wasInside;
	}

	void ThreadPool::submitAndWait(Job& job)
	{
		std::lock_guard submit(m_submitLock, std::adopt_lock);
		{
			std::lock_guard lock(m_mutex);
			m_job = &job;
			++m_generation;
		}
		m_wake.notify_all();

		runChunks(job);

		{
			std::unique_lock lock(m_mutex);
			m_done.wait(lock, [&] {
				return job.completedChunks.load(std::memory_order_acquire) == job.chunks && job.activeWorkers == 0;
			});
			m_job = nullptr;
		}

		if (job.error)
			std::rethrow_exception(job.error);
	}

	void ThreadPool::workerLoop()
	{
		uint64_t seenGeneration = 0;
		for (;;)
		{
			Job* job = nullptr;
			{
				std::unique_lock lock(m_mutex);
				m_wake.wait(lock, [&] { return m_stop || (m_job != nullptr && m_generation != seenGeneration); });
				if (m_stop)
					return;
				seenGeneration = m_generation;
				job = m_job;
				++job->activeWorkers;
			}

			runChunks(*job);

			{
				std::lock_guard lock(m_mutex);
				--job->activeWorkers;
			}
			m_done.notify_all();
		}
	}
}
