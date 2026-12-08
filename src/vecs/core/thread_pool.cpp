#include "vecs/core/thread_pool.hpp"

namespace VECS
{
	namespace
	{
		thread_local bool t_insideJob = false;

		struct InsideJobGuard
		{
			bool previous = t_insideJob;
			InsideJobGuard() { t_insideJob = true; }
			~InsideJobGuard() { t_insideJob = previous; }
		};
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

	ThreadPool::ThreadPool(const ParallelExecutor& executor)
		: m_executor(executor)
	{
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

	void ThreadPool::runChunk(Job& job, uint32_t chunk)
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
	}

	void ThreadPool::runExternalChunk(void* chunkCtx, uint32_t chunk)
	{
		InsideJobGuard guard;
		runChunk(*static_cast<Job*>(chunkCtx), chunk);
	}

	void ThreadPool::runChunks(Job& job)
	{
		InsideJobGuard guard;
		for (uint32_t chunk; (chunk = job.nextChunk.fetch_add(1, std::memory_order_relaxed)) < job.chunks;)
		{
			runChunk(job, chunk);
			job.completedChunks.fetch_add(1, std::memory_order_acq_rel);
		}
	}

	void ThreadPool::submitAndWait(Job& job)
	{
		std::lock_guard submit(m_submitLock, std::adopt_lock);
		if (m_executor.runChunks)
		{
			m_executor.runChunks(m_executor.user, job.chunks, &ThreadPool::runExternalChunk, &job);
			if (job.error)
				std::rethrow_exception(job.error);
			return;
		}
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
