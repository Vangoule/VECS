#pragma once
#include "config.hpp"
#include "request_order.hpp"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <mutex>
#include <thread>
#include <type_traits>
#include <vector>

namespace VECS
{
	/* Optional external parallel executor: lets an engine run VECS's parallelFor chunks on its own
	   job system without VECS spawning worker threads or depending on any external threading library. */
	struct ParallelExecutor
	{
		using ChunkFn = void (*)(void* chunkCtx, uint32_t chunk);
		/* Must call fn(chunkCtx, chunk) once for every chunk in [0, chunkCount) and wait until all
		   chunks have finished before returning. Chunks may run on any thread, in any order. */
		void (*runChunks)(void* user, uint32_t chunkCount, ChunkFn fn, void* chunkCtx) = nullptr;
		void* user = nullptr;
		/* Threads that execute work, including the caller (reported by ThreadPool::concurrency()). */
		uint32_t concurrency = 1;
	};

	/* Fixed set of worker threads (or an external ParallelExecutor) that run one parallelFor at a time.
	   The calling thread works too. parallelFor never allocates. A parallelFor started from inside another
	   one (e.g. a parallel system that calls parallelEachComponent), or while another thread's job is
	   running, runs inline on the caller, so nesting is always safe and can never deadlock. */
	VECS_DLL_WARNINGS_PUSH
	class VECS_API ThreadPool
	{
	public:
		/* Hardware threads minus one, because the calling thread participates. */
		static uint32_t defaultWorkerCount()
		{
			const uint32_t hardware = std::thread::hardware_concurrency();
			return hardware > 1 ? hardware - 1 : 0;
		}

		explicit ThreadPool(uint32_t workerThreads = defaultWorkerCount());
		explicit ThreadPool(const ParallelExecutor& executor);
		~ThreadPool();
		ThreadPool(const ThreadPool&) = delete;
		ThreadPool& operator=(const ThreadPool&) = delete;

		/* Threads that execute work, including the caller. */
		uint32_t concurrency() const
		{
			return m_executor.runChunks ? std::max<uint32_t>(m_executor.concurrency, 1u)
			                            : static_cast<uint32_t>(m_workers.size()) + 1;
		}

		/* Calls func(begin, end) for consecutive ranges of [0, count) of at most `grain` items, spread across
		   all threads, and returns when every range is done. Exceptions are rethrown on the caller. */
		template<typename Function>
		void parallelFor(uint32_t count, uint32_t grain, Function&& func)
		{
			if (count == 0)
				return;
			grain = std::max<uint32_t>(grain, 1);
			const uint32_t chunks = (count + grain - 1) / grain;
			/*Inside a chunk, nested work runs inline and keeps queuing requests under the chunk's key.*/
			if (detail::insideRequestChunk())
			{
				func(0u, count);
				return;
			}
			/*Each chunk queues its deferred requests under its own key, so the result is the same however
			  the chunks are spread over threads, including when they all run inline here.*/
			const RequestKey fork = detail::forkRequests();
			const bool hasExecutor = m_executor.runChunks != nullptr;
			if ((!hasExecutor && m_workers.empty()) || chunks == 1 || insideParallelWork() || !m_submitLock.try_lock())
			{
				runInline(count, grain, chunks, fork, func);
				return;
			}

			using Fn = std::remove_reference_t<Function>;
			Job job;
			job.fork = fork;
			job.context = &func;
			job.invoke = [](void* context, uint32_t begin, uint32_t end) { (*static_cast<Fn*>(context))(begin, end); };
			job.count = count;
			job.grain = grain;
			job.chunks = chunks;
			submitAndWait(job);
		}

		/* True on a thread that is currently executing parallelFor work. Not inline: the flag is a
		   thread-local inside the library, shared by every module. */
		static bool insideParallelWork();

		/*Runs the chunks of a parallelFor one after another on this thread, with the same request keys
		  the thread pool would give them. Also used by Universe without a thread pool.*/
		template<typename Function>
		static void runInline(uint32_t count, uint32_t grain, uint32_t chunks, const RequestKey& fork, Function& func)
		{
			for (uint32_t chunk = 0; chunk < chunks; ++chunk)
			{
				detail::RequestScope scope(detail::chunkContext(fork, chunk));
				const uint32_t begin = chunk * grain;
				func(begin, std::min(begin + grain, count));
			}
		}

	private:
		struct Job
		{
			void (*invoke)(void*, uint32_t, uint32_t) = nullptr;
			void* context = nullptr;
			uint32_t count = 0;
			uint32_t grain = 0;
			uint32_t chunks = 0;
			RequestKey fork;
			std::atomic<uint32_t> nextChunk{ 0 };
			std::atomic<uint32_t> completedChunks{ 0 };
			uint32_t activeWorkers = 0; /*guarded by m_mutex*/
			std::exception_ptr error;   /*guarded by errorLock*/
			std::mutex errorLock;
		};

		void submitAndWait(Job& job);
		static void runChunk(Job& job, uint32_t chunk);
		static void runExternalChunk(void* chunkCtx, uint32_t chunk);
		void runChunks(Job& job);
		void workerLoop();

		ParallelExecutor m_executor;
		std::vector<std::thread> m_workers;
		std::mutex m_mutex;
		std::condition_variable m_wake;
		std::condition_variable m_done;
		Job* m_job = nullptr;
		uint64_t m_generation = 0;
		bool m_stop = false;
		std::mutex m_submitLock;
	};
	VECS_DLL_WARNINGS_POP
}
