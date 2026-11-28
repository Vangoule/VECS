// Compiled into the VECS shared library: the assert handler every module uses (VECS_ASSERT_HANDLER is VECS_API).
#include "shared_types.hpp"

#include <atomic>
#include <cstdio>

namespace
{
	std::atomic<int> g_assertCount{ 0 };
}

void vecsSharedTestAssert(const char* message, const char* file, int line)
{
	g_assertCount.fetch_add(1);
	std::printf("    (expected) VECS assert: %s (%s:%d)\n", message, file, line);
}

int vecsSharedTestAssertCount()
{
	return g_assertCount.load();
}
