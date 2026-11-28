// Benchmarks for groups, SIMD chunk iteration, parallel iteration/systems, bulk operations and snapshots.
// Build: cl /O2 /arch:AVX2 /std:c++20 /EHsc /DNDEBUG /I include /I bench bench/features_benchmark.cpp src/vecs/core/*.cpp psapi.lib
// Usage: features_benchmark [N] [reps]
#include <vecs/vecs.hpp>
#include "bench_common.hpp"

#include <cmath>
#include <cstdlib>
#include <immintrin.h>

using namespace VECS;

struct Position : Component { float x = 0, y = 0, z = 0; };
struct Velocity : Component { float x = 0, y = 0, z = 0; };
struct Mass : Component { float m = 1; };
static_assert(sizeof(Position) == 12 && sizeof(Velocity) == 12, "flat float views below rely on packed xyz");

/* A component-wise kernel over a chunk: p += v * dt, written over flat float arrays so the compiler
   vectorises it (an array of {x,y,z} is just 3n floats). */
static void integrateFlat(std::span<Position> p, std::span<const Velocity> v, float dt)
{
	float* __restrict pf = &p.data()->x;
	const float* __restrict vf = &v.data()->x;
	const size_t n = p.size() * 3;
	for (size_t i = 0; i < n; ++i)
		pf[i] += vf[i] * dt;
}

/* The same kernel with explicit AVX: 8 floats per instruction. */
static void integrateAvx(std::span<Position> p, std::span<const Velocity> v, float dt)
{
	float* pf = &p.data()->x;
	const float* vf = &v.data()->x;
	const size_t n = p.size() * 3;
	const __m256 d = _mm256_set1_ps(dt);
	size_t i = 0;
	for (; i + 8 <= n; i += 8)
		_mm256_storeu_ps(pf + i, _mm256_fmadd_ps(_mm256_loadu_ps(vf + i), d, _mm256_loadu_ps(pf + i)));
	for (; i < n; ++i)
		pf[i] += vf[i] * dt;
}

/* Compute-heavy per-entity work, to show parallel scaling when not memory bound. */
static inline void heavy(Position& p, const Velocity& v)
{
	float x = p.x;
	for (int k = 0; k < 64; ++k)
		x = std::sqrt(x * x + v.x * 0.5f + 1.0f) * 0.999f;
	p.x = x;
}

static double checksum(Universe& u)
{
	double s = 0;
	u.eachComponent<const Position>([&](const Position& p) { s += p.x + p.y + p.z; });
	return s;
}

int main(int argc, char** argv)
{
	const uint32_t N = argc > 1 ? uint32_t(std::strtoul(argv[1], nullptr, 10)) : 1000000;
	const int REPS = argc > 2 ? std::atoi(argv[2]) : 15;
	std::printf("VECS feature benchmark, N = %u entities, %u hardware threads\n", N, std::thread::hardware_concurrency());
	std::mt19937 rng(42);
	const float dt = 1.0f / 60.0f;

	ECS ecs;
	Universe& u = *ecs.createUniverse({ .reserve = { .entities = N, .actions = N } });
	std::printf("thread pool: %u threads (incl. caller)\n\n", ecs.getThreadPool() ? ecs.getThreadPool()->concurrency() : 1);

	/* ---------------- Bulk creation ---------------- */
	std::printf("Bulk operations\n");
	std::vector<Entity> ents(N);
	bench::printStat("createEntities (bulk)", { bench::timeMs([&] { u.createEntities(ents); }), 0 }, N);
	bench::printStat("attachComponents<Position> (bulk)", { bench::timeMs([&] { u.attachComponents<Position>(ents, Position{}); }), 0 }, N);
	bench::printStat("attachComponentsWith<Velocity> (bulk)", { bench::timeMs([&] {
		u.attachComponentsWith<Velocity>(ents, [](Entity e) { Velocity v; v.x = 1; v.y = float(e.index & 7); v.z = 0.5f; return v; });
	}), 0 }, N);
	{
		EventManager ev;
		Universe loop(ev, { .reserve = { .entities = N } });
		loop.reserveComponents<Position>(N);
		bench::printStat("  vs createEntity + emplaceComponent loop", { bench::timeMs([&] {
			for (uint32_t i = 0; i < N; ++i) loop.emplaceComponent<Position>(loop.createEntity());
		}), 0 }, N);
	}

	/* ---------------- Joins: plain, fragmented, grouped ---------------- */
	std::printf("\nJoins: eachEntity<Position, const Velocity> (p += v * dt)\n");
	auto join = [&] { u.eachEntity<Position, const Velocity>([dt](Position& p, const Velocity& v) { p.x += v.x * dt; p.y += v.y * dt; p.z += v.z * dt; }); };
	bench::printStat("storages filled in the same order", bench::run(REPS, join), N);

	std::vector<Entity> shuffled = ents;
	std::shuffle(shuffled.begin(), shuffled.end(), rng);
	for (Entity e : shuffled) u.detachComponentNow<Velocity>(e);
	std::shuffle(shuffled.begin(), shuffled.end(), rng);
	for (Entity e : shuffled) { Velocity v; v.x = 1; v.y = 2; v.z = 0.5f; u.emplaceComponent<Velocity>(e, v); }
	bench::printStat("fragmented (random attach order)", bench::run(REPS, join), N);

	const double groupMs = bench::timeMs([&] { u.group<Position, Velocity>(); });
	bench::printStat("group<Position, Velocity>() (one-off build)", { groupMs, groupMs }, N);
	bench::printStat("grouped", bench::run(REPS, join), N);

	/* ---------------- SIMD ---------------- */
	std::printf("\nSIMD over the group (same work: p += v * dt)\n");
	bench::printStat("eachChunk + flat float loop (auto-vectorised)", bench::run(REPS, [&] {
		u.eachChunk<Position, const Velocity>([dt](std::span<const Entity>, std::span<Position> p, std::span<const Velocity> v) { integrateFlat(p, v, dt); });
	}), N);
	bench::printStat("eachChunk + AVX2 intrinsics", bench::run(REPS, [&] {
		u.eachChunk<Position, const Velocity>([dt](std::span<const Entity>, std::span<Position> p, std::span<const Velocity> v) { integrateAvx(p, v, dt); });
	}), N);
	bench::printStat("parallelEachChunk + AVX2 (grain 16384)", bench::run(REPS, [&] {
		u.parallelEachChunk<Position, const Velocity>([dt](std::span<const Entity>, std::span<Position> p, std::span<const Velocity> v) { integrateAvx(p, v, dt); }, 16384);
	}), N);
	bench::printStat("single type: eachComponent<Position> (x += 1)", bench::run(REPS, [&] {
		u.eachComponent<Position>([](Position& p) { p.x += 1.0f; });
	}), N);
	bench::printStat("single type: eachChunk<Position> flat (x,y,z += 1)", bench::run(REPS, [&] {
		u.eachChunk<Position>([](std::span<const Entity>, std::span<Position> p) {
			float* f = &p.data()->x;
			for (size_t i = 0, n = p.size() * 3; i < n; ++i) f[i] += 1.0f;
		});
	}), N);

	/* ---------------- Parallel iteration ---------------- */
	std::printf("\nParallel iteration\n");
	bench::printStat("eachEntity, memory bound (p += v * dt)", bench::run(REPS, join), N);
	bench::printStat("parallelEachEntity, memory bound", bench::run(REPS, [&] {
		u.parallelEachEntity<Position, const Velocity>([dt](Position& p, const Velocity& v) { p.x += v.x * dt; p.y += v.y * dt; p.z += v.z * dt; }, 16384);
	}), N);
	const int heavyReps = std::max(3, REPS / 3);
	bench::printStat("eachEntity, compute bound (64 sqrt)", bench::run(heavyReps, [&] { u.eachEntity<Position, const Velocity>(heavy); }), N);
	bench::printStat("parallelEachEntity, compute bound", bench::run(heavyReps, [&] { u.parallelEachEntity<Position, const Velocity>(heavy, 4096); }), N);

	/* ---------------- Exclusion ---------------- */
	for (uint32_t i = 0; i < N; i += 4) u.emplaceComponent<Mass>(ents[i]);
	std::printf("\nExclusion (25%% of entities have Mass)\n");
	bench::printStat("eachEntity<Position, const Velocity>(exclude<Mass>)", bench::run(REPS, [&] {
		u.eachEntity<Position, const Velocity>(exclude<Mass>, [dt](Position& p, const Velocity& v) { p.x += v.x * dt; });
	}), N);

	/* ---------------- Deferred requests from threads ---------------- */
	std::printf("\nDeferred requests (typed buffers)\n");
	auto clearMass = [&] {
		u.tick();
		std::vector<Entity> had;
		u.eachComponent<const Mass>([&](Entity e, const Mass&) { had.push_back(e); });
		for (Entity e : had) u.detachComponentNow<Mass>(e);
	};
	auto queueSerial = [&] { for (Entity e : ents) if (e.index & 1) u.attachComponent(e, Mass{}); };
	bench::printStat("attachComponent serial (queue only)", bench::run(REPS, clearMass, queueSerial), N / 2);
	bench::printStat("attachComponent from parallelEachEntity", bench::run(REPS, clearMass, [&] {
		u.parallelEachEntity<const Position>([&](Entity e, const Position&) { if (e.index & 1) u.attachComponent(e, Mass{}); }, 16384);
	}), N / 2);
	bench::printStat("tick() applying the queued attaches", bench::run(REPS, [&] { clearMass(); queueSerial(); }, [&] { u.tick(); }), N / 2);

	/* ---------------- Grouped maintenance cost ---------------- */
	std::printf("\nAttach/detach cost of grouping\n");
	std::vector<Entity> some(shuffled.begin(), shuffled.begin() + std::min<uint32_t>(N, 100000));
	bench::printStat("detach+attach Velocity (grouped)", bench::run(REPS, [&] {
		for (Entity e : some) u.detachComponentNow<Velocity>(e);
		for (Entity e : some) u.emplaceComponent<Velocity>(e);
	}), static_cast<uint32_t>(some.size()) * 2);
	bench::printStat("detach+attach Mass (ungrouped)", bench::run(REPS, [&] {
		for (Entity e : some) u.detachComponentNow<Mass>(e);
		for (Entity e : some) u.emplaceComponent<Mass>(e);
	}), static_cast<uint32_t>(some.size()) * 2);

	/* ---------------- Snapshots ---------------- */
	std::printf("\nSnapshots (%u entities, Position + Velocity + Mass)\n", N);
	u.tick();
	Snapshot snap;
	snap.reserve(size_t(N) * 64);
	bench::printStat("saveSnapshot", bench::run(REPS, [&] { u.saveSnapshot(snap); }), N);
	std::printf("  snapshot size %.1f MB\n", snap.size() / (1024.0 * 1024.0));
	const double sumBefore = checksum(u);
	u.eachComponent<Position>([](Position& p) { p.x += 100; });
	bench::printStat("loadSnapshot (validate + apply)", bench::run(REPS, [&] { u.loadSnapshot(snap); }), N);
	bench::check("rollback restores state", checksum(u) == sumBefore);

	std::printf("\n%s", u.debugReport().c_str());
	return 0;
}
