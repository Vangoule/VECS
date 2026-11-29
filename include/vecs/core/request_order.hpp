#pragma once
#include "config.hpp"

#include <cstdint>
#include <tuple>

namespace VECS
{
	/*Where a deferred request (attach, detach, destroy, defer, queued event) was made. tick() applies
	  requests sorted by this key, so the order never depends on which worker thread queued them:
	    system - the system's position in the schedule (UINT32_MAX outside systems)
	    outer  - the request's position in the system's (or thread's) own sequence
	    chunk  - for work inside a parallelFor chunk: the chunk index, with `outer` the position where
	             the parallelFor was started
	    inner  - the request's position within that chunk
	  The result is program order with every parallelFor treated as if its chunks ran one after another,
	  whatever thread each chunk actually ran on. Requests made outside systems are ordered by their
	  thread's own sequence, which is deterministic only when they come from one thread.*/
	struct RequestKey
	{
		uint32_t system = UINT32_MAX;
		uint32_t chunk = 0;
		uint64_t outer = 0;
		uint64_t inner = 0;

		friend bool operator<(const RequestKey& a, const RequestKey& b)
		{
			return std::tie(a.system, a.outer, a.chunk, a.inner) < std::tie(b.system, b.outer, b.chunk, b.inner);
		}
		friend bool operator==(const RequestKey&, const RequestKey&) = default;
	};

	namespace detail
	{
		/*This thread's request context: the key the next request gets, and whether it is inside a chunk.*/
		struct RequestContext
		{
			RequestKey key;
			bool inChunk = false;
		};

		/*The key for a new request on this thread (advances the thread's sequence).*/
		VECS_API RequestKey nextRequestKey();
		/*Replaces this thread's request context and returns the previous one.*/
		VECS_API RequestContext exchangeRequestContext(const RequestContext& context);
		/*True while this thread runs a parallelFor chunk. Nested parallel work then runs inline under the
		  chunk's context, so its requests stay in order without needing a deeper key.*/
		VECS_API bool insideRequestChunk();

		/*Starts a parallelFor: reserves its place in this thread's sequence and returns the context the
		  chunks are built from.*/
		inline RequestKey forkRequests() { return nextRequestKey(); }
		inline RequestContext chunkContext(const RequestKey& fork, uint32_t chunk)
		{
			return RequestContext{ RequestKey{ fork.system, chunk, fork.outer, 0 }, true };
		}
		/*The context a system's tick runs in.*/
		inline RequestContext systemContext(uint32_t position)
		{
			return RequestContext{ RequestKey{ position, 0, 0, 0 }, false };
		}

		struct RequestScope
		{
			explicit RequestScope(const RequestContext& context) : previous(exchangeRequestContext(context)) {}
			~RequestScope() { exchangeRequestContext(previous); }
			RequestScope(const RequestScope&) = delete;
			RequestScope& operator=(const RequestScope&) = delete;
			RequestContext previous;
		};
	}
}
