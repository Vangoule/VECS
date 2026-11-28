#pragma once
// Shared helpers for the VECS benchmarks (timing, memory, reporting).
// Windows only (uses GetProcessMemoryInfo for memory measurements).

#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <psapi.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <numeric>
#include <random>
#include <vector>

namespace bench
{
	inline size_t workingSetBytes()
	{
		PROCESS_MEMORY_COUNTERS_EX pmc{};
		GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc));
		return pmc.WorkingSetSize;
	}

	inline size_t privateBytes()
	{
		PROCESS_MEMORY_COUNTERS_EX pmc{};
		GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc));
		return pmc.PrivateUsage;
	}

	struct Memory
	{
		size_t ws = workingSetBytes();
		size_t priv = privateBytes();
	};

	inline void printMemory(const char* name, const Memory& before, const Memory& after, double divisor = 1.0)
	{
		auto kb = [&](size_t a, size_t b) { return (double(a) - double(b)) / 1024.0 / divisor; };
		std::printf("  %-44s %10.1f KB working set  %10.1f KB private\n", name, kb(after.ws, before.ws), kb(after.priv, before.priv));
	}

	template<class F>
	double timeMs(F&& f)
	{
		auto start = std::chrono::steady_clock::now();
		f();
		auto end = std::chrono::steady_clock::now();
		return std::chrono::duration<double, std::milli>(end - start).count();
	}

	struct Stat
	{
		double medianMs;
		double minMs;
	};

	/* Runs setup (untimed) then f (timed) `reps` times and returns median/min. */
	template<class Setup, class F>
	Stat run(int reps, Setup&& setup, F&& f)
	{
		std::vector<double> times;
		times.reserve(reps);
		for (int i = 0; i < reps; ++i)
		{
			setup();
			times.push_back(timeMs(f));
		}
		std::sort(times.begin(), times.end());
		return { times[times.size() / 2], times.front() };
	}

	template<class F>
	Stat run(int reps, F&& f)
	{
		return run(reps, [] {}, std::forward<F>(f));
	}

	inline void printStat(const char* name, const Stat& s, size_t ops)
	{
		std::printf("  %-44s %10.3f ms  %10.2f ns/op   (min %.3f ms)\n", name, s.medianMs, s.medianMs * 1e6 / double(ops), s.minMs);
	}

	inline void check(const char* name, bool ok)
	{
		std::printf("  [%s] %s\n", ok ? "PASS" : "FAIL", name);
	}

	/* Prevents the optimiser from discarding results. */
	inline volatile double g_sink = 0;
	inline void sink(double v) { g_sink = g_sink + v; }
}
