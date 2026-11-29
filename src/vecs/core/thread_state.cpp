// Per-thread state that must exist exactly once per program. It is defined here, inside the library,
// instead of as inline / function-local statics in headers: with VECS in a DLL, header statics would be
// duplicated in every module that includes them (see VECS_SHARED in config.hpp).
#include "vecs/component/component_storage.hpp"
#include "vecs/core/request_order.hpp"
#include "vecs/system/system_access.hpp"

#include <atomic>

namespace VECS::detail
{
	namespace
	{
		std::atomic<uint32_t> g_nextShard{ 0 };
		thread_local uint32_t t_shard = UINT32_MAX;
		thread_local const SystemAccess* t_currentAccess = nullptr;
		thread_local RequestContext t_request;
	}

	RequestKey nextRequestKey()
	{
		RequestKey key = t_request.key;
		if (t_request.inChunk)
			++t_request.key.inner;
		else
			++t_request.key.outer;
		return key;
	}

	RequestContext exchangeRequestContext(const RequestContext& context)
	{
		const RequestContext previous = t_request;
		t_request = context;
		return previous;
	}

	bool insideRequestChunk()
	{
		return t_request.inChunk;
	}

	uint32_t threadShard()
	{
		if (t_shard == UINT32_MAX)
			t_shard = g_nextShard.fetch_add(1, std::memory_order_relaxed) % REQUEST_SHARDS;
		return t_shard;
	}

	const SystemAccess* currentAccess()
	{
		return t_currentAccess;
	}

	const SystemAccess* exchangeCurrentAccess(const SystemAccess* access)
	{
		const SystemAccess* previous = t_currentAccess;
		t_currentAccess = access;
		return previous;
	}
}
